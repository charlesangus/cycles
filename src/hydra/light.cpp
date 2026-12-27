/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/light.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "kernel/types.h"
#include "scene/light.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/hash.h"
#include "util/ies.h"
#include "util/path.h"
#include "util/transform.h"

#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/visibilitySchema.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/usd/sdf/assetPath.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    (visibleInPrimaryRay)
    (treatAsPoint)
    (falloff)
    (mirroredBall)
);
// clang-format on

namespace {

/* UsdLux's blackbody colour, the Catmull-Rom spline through its table normalized to the luma of
 * white, as Storm and the other UsdLux renderers tint a light. Cycles' blackbody node is the
 * physical spectrum and gives a different tint. */
float3 UsdLuxBlackbody(const float kelvin)
{
  static const float3 table[] = {
      make_float3(1.000000f, 0.027490f, 0.000000f), make_float3(1.000000f, 0.027490f, 0.000000f),
      make_float3(1.000000f, 0.149664f, 0.000000f), make_float3(1.000000f, 0.256644f, 0.008095f),
      make_float3(1.000000f, 0.372033f, 0.067450f), make_float3(1.000000f, 0.476725f, 0.153601f),
      make_float3(1.000000f, 0.570376f, 0.259196f), make_float3(1.000000f, 0.653480f, 0.377155f),
      make_float3(1.000000f, 0.726878f, 0.501606f), make_float3(1.000000f, 0.791543f, 0.628050f),
      make_float3(1.000000f, 0.848462f, 0.753228f), make_float3(1.000000f, 0.898581f, 0.874905f),
      make_float3(1.000000f, 0.942771f, 0.991642f), make_float3(0.906947f, 0.890456f, 1.000000f),
      make_float3(0.828247f, 0.841838f, 1.000000f), make_float3(0.765791f, 0.801896f, 1.000000f),
      make_float3(0.715255f, 0.768579f, 1.000000f), make_float3(0.673683f, 0.740423f, 1.000000f),
      make_float3(0.638992f, 0.716359f, 1.000000f), make_float3(0.609681f, 0.695588f, 1.000000f),
      make_float3(0.609681f, 0.695588f, 1.000000f), make_float3(0.609681f, 0.695588f, 1.000000f),
  };
  constexpr int knots = sizeof(table) / sizeof(table[0]);
  constexpr int segments = knots - 4;

  const float x = clamp((kelvin - 1000.0f) / 9000.0f, 0.0f, 1.0f) * segments;
  const int segment = min(int(floorf(x)), segments);
  const float t = x - segment;
  const float3 k0 = table[segment];
  const float3 k1 = table[segment + 1];
  const float3 k2 = table[segment + 2];
  const float3 k3 = table[segment + 3];

  const float3 a = -0.5f * k0 + 1.5f * k1 - 1.5f * k2 + 0.5f * k3;
  const float3 b = k0 - 2.5f * k1 + 2.0f * k2 - 0.5f * k3;
  const float3 c = -0.5f * k0 + 0.5f * k2;
  float3 rgb = ((a * t + b) * t + c) * t + k1;
  rgb /= dot(rgb, make_float3(0.2126f, 0.7152f, 0.0722f));
  return max(rgb, zero_float3());
}

/* Cycles scales a profile's candela by this to turn them into its radiometric strength. */
constexpr float kIesCandelaToStrength = 0.0706650768394f;

class IesProfile : public IESFile {
 public:
  /* The profile's intensity averaged over the sphere, in Cycles' units: linear between its angles
   * and zero outside them. */
  float MeanIntensity() const
  {
    if (h_angles.size() < 2 || v_angles.size() < 2) {
      return 0.0f;
    }
    double sum = 0.0;
    for (size_t h = 0; h + 1 < h_angles.size(); h++) {
      const double width = h_angles[h + 1] - h_angles[h];
      for (size_t v = 0; v + 1 < v_angles.size(); v++) {
        const double v0 = v_angles[v];
        const double v1 = v_angles[v + 1];
        if (v1 <= v0) {
          continue;
        }
        /* The integrals of sin and of (angle - v0) sin over the interval. */
        const double base = cos(v0) - cos(v1);
        const double ramp = (-(v1 - v0) * cos(v1) + sin(v1) - sin(v0)) / (v1 - v0);
        for (const size_t column : {h, h + 1}) {
          const double i0 = intensity[column][v];
          const double i1 = intensity[column][v + 1];
          sum += 0.5 * width * (i0 * base + (i1 - i0) * ramp);
        }
      }
    }
    return float(sum / (4.0 * M_PI));
  }
};

float IesMeanIntensity(const std::string &filename)
{
  std::string content;
  if (!path_read_text(filename, content)) {
    return 0.0f;
  }
  IesProfile profile;
  if (!profile.load(content)) {
    return 0.0f;
  }
  return profile.MeanIntensity();
}

void MoveLink(ShaderGraph *graph, ShaderInput *from, ShaderInput *to)
{
  if (ShaderOutput *const link = from->link) {
    graph->disconnect(from);
    graph->connect(link, to);
  }
}

/* Multiplies what input receives by factor. An input left at one takes factor as it is. */
void MultiplyInput(ShaderGraph *graph, ShaderInput *input, ShaderOutput *factor)
{
  if (!input) {
    return;
  }
  ShaderNode *const node = input->parent;
  if (input->type() == SocketType::FLOAT) {
    const float value = node->get_float(input->socket_type);
    if (!input->link && value == 1.0f) {
      graph->connect(factor, input);
      return;
    }
    MathNode *math = graph->create_node<MathNode>();
    math->set_math_type(NODE_MATH_MULTIPLY);
    math->set_value1(value);
    MoveLink(graph, input, math->input("Value1"));
    graph->connect(factor, math->input("Value2"));
    graph->connect(math->output("Value"), input);
    return;
  }
  const float3 value = node->get_float3(input->socket_type);
  if (!input->link && value == one_float3()) {
    graph->connect(factor, input);
    return;
  }
  VectorMathNode *math = graph->create_node<VectorMathNode>();
  math->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
  math->set_vector1(value);
  MoveLink(graph, input, math->input("Vector1"));
  graph->connect(factor, math->input("Vector2"));
  graph->connect(math->output("Vector"), input);
}

void MultiplyInput(ShaderGraph *graph, ShaderInput *input, const float3 factor)
{
  if (!input) {
    return;
  }
  if (!input->link) {
    ShaderNode *const node = input->parent;
    node->set(input->socket_type, node->get_float3(input->socket_type) * factor);
    return;
  }
  VectorMathNode *math = graph->create_node<VectorMathNode>();
  math->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
  math->set_vector2(factor);
  MoveLink(graph, input, math->input("Vector1"));
  graph->connect(math->output("Vector"), input);
}

ShaderOutput *MathOutput(ShaderGraph *graph,
                         const NodeMathType type,
                         ShaderOutput *value1,
                         const float value2,
                         const float value3 = 0.0f)
{
  MathNode *math = graph->create_node<MathNode>();
  math->set_math_type(type);
  math->set_value2(value2);
  math->set_value3(value3);
  graph->connect(value1, math->input("Value1"));
  return math->output("Value");
}

/* The light-space nodes of a light's emission: its direction away from the light, and the
 * cosine and angle of that direction off the light's -Z axis, each made once when first asked.
 * The direction is the shading point's incoming vector, which on a light is the ray's way out of
 * it; the light's normal is the emitter's surface normal, which on a sphere light is not. */
class EmissionDirection {
 public:
  explicit EmissionDirection(ShaderGraph *graph) : _graph(graph) {}

  ShaderOutput *Direction()
  {
    if (!_direction) {
      GeometryNode *geometry = _graph->create_node<GeometryNode>();
      VectorTransformNode *toLight = _graph->create_node<VectorTransformNode>();
      toLight->set_transform_type(NODE_VECTOR_TRANSFORM_TYPE_VECTOR);
      toLight->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
      toLight->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT);
      _graph->connect(geometry->output("Incoming"), toLight->input("Vector"));
      VectorMathNode *normalize = _graph->create_node<VectorMathNode>();
      normalize->set_math_type(NODE_VECTOR_MATH_NORMALIZE);
      _graph->connect(toLight->output("Vector"), normalize->input("Vector1"));
      _direction = normalize->output("Vector");
    }
    return _direction;
  }

  ShaderOutput *OffAxisCosine()
  {
    if (!_cosine) {
      SeparateXYZNode *separate = _graph->create_node<SeparateXYZNode>();
      _graph->connect(Direction(), separate->input("Vector"));
      _cosine = MathOutput(_graph, NODE_MATH_MULTIPLY, separate->output("Z"), -1.0f);
    }
    return _cosine;
  }

  ShaderOutput *OffAxisAngle()
  {
    if (!_angle) {
      _angle = MathOutput(_graph, NODE_MATH_ARCCOSINE, OffAxisCosine(), 0.0f);
    }
    return _angle;
  }

 private:
  ShaderGraph *_graph;
  ShaderOutput *_direction = nullptr;
  ShaderOutput *_cosine = nullptr;
  ShaderOutput *_angle = nullptr;
};

/* The light-space direction the IES profile is read toward for angleScale: the emission
 * direction with its angle off the axis remapped as UsdLux does, and a factor that is zero
 * where the remapped angle leaves [0, pi], which the profile has no value for. */
std::pair<ShaderOutput *, ShaderOutput *> IesScaledDirection(ShaderGraph *graph,
                                                             EmissionDirection &emission,
                                                             const float angleScale)
{
  const float scale = angleScale > 0.0f ? 1.0f / angleScale : -1.0f / angleScale;
  const float offset = angleScale > 0.0f ? 0.0f : M_PI_F * (1.0f - scale);
  ShaderOutput *const angle = MathOutput(
      graph, NODE_MATH_MULTIPLY_ADD, emission.OffAxisAngle(), scale, offset);
  ShaderOutput *const inRange = MathOutput(graph, NODE_MATH_COMPARE, angle, M_PI_2_F, M_PI_2_F);

  VectorMathNode *flatten = graph->create_node<VectorMathNode>();
  flatten->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
  flatten->set_vector2(make_float3(1.0f, 1.0f, 0.0f));
  graph->connect(emission.Direction(), flatten->input("Vector1"));
  VectorMathNode *around = graph->create_node<VectorMathNode>();
  around->set_math_type(NODE_VECTOR_MATH_NORMALIZE);
  graph->connect(flatten->output("Vector"), around->input("Vector1"));

  CombineXYZNode *axial = graph->create_node<CombineXYZNode>();
  graph->connect(
      MathOutput(
          graph, NODE_MATH_MULTIPLY, MathOutput(graph, NODE_MATH_COSINE, angle, 0.0f), -1.0f),
      axial->input("Z"));

  VectorMathNode *direction = graph->create_node<VectorMathNode>();
  direction->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
  graph->connect(around->output("Vector"), direction->input("Vector1"));
  graph->connect(MathOutput(graph, NODE_MATH_SINE, angle, 0.0f), direction->input("Vector2"));
  graph->connect(axial->output("Vector"), direction->input("Vector3"));

  return {direction->output("Vector"), inRange};
}

}  // namespace

float3 HdCyclesLightRadiance(const HdContainerDataSourceHandle &lightContainer)
{
  const GfVec3f color = GetTypedValue<GfVec3f>(
      lightContainer, HdLightTokens->color, GfVec3f(1.0f, 1.0f, 1.0f));
  float3 radiance = make_float3(color[0], color[1], color[2]);
  radiance *= exp2(GetTypedValue<float>(lightContainer, HdLightTokens->exposure, 0.0f));
  radiance *= GetTypedValue<float>(lightContainer, HdLightTokens->intensity, 1.0f);
  return radiance;
}

std::optional<float> HdCyclesLightColorTemperature(
    const HdContainerDataSourceHandle &lightContainer)
{
  if (!GetTypedValue<bool>(lightContainer, HdLightTokens->enableColorTemperature, false)) {
    return std::nullopt;
  }
  if (auto ds = HdFloatDataSource::Cast(lightContainer->Get(HdLightTokens->colorTemperature))) {
    return ds->GetTypedValue(0.0f);
  }
  return std::nullopt;
}

/* The USD light data source looks unrecognised names up as attribute names, so the input is
 * asked for by its full name; the bare name covers delegates that strip the `inputs:` prefix. */
std::string HdCyclesLightgroup(const HdContainerDataSourceHandle &primDs)
{
  static const TfToken lightgroupToken("cycles:lightgroup", TfToken::Immortal);
  static const TfToken lightgroupInputToken("inputs:cycles:lightgroup", TfToken::Immortal);

  const HdContainerDataSourceHandle lightDs = HdLightSchema::GetFromParent(primDs).GetContainer();
  for (const TfToken &name : {lightgroupInputToken, lightgroupToken}) {
    if (auto ds = HdSampledDataSource::Cast(lightDs ? lightDs->Get(name) : nullptr)) {
      std::string lightgroup = LightgroupName(ds->GetValue(0.0f));
      if (!lightgroup.empty()) {
        return lightgroup;
      }
    }
  }
  return LightgroupName(ReadPrimvar(HdPrimvarsSchema::GetFromParent(primDs), lightgroupToken));
}

HdCyclesLight::HdCyclesLight(const SdfPath &sprimId, const TfToken &lightType)
    : HdLight(sprimId), _lightType(lightType)
{
}

HdCyclesLight::~HdCyclesLight() = default;

HdDirtyBits HdCyclesLight::GetInitialDirtyBitsMask() const
{
  return DirtyBits::DirtyTransform | DirtyBits::DirtyParams;
}

void HdCyclesLight::Sync(HdSceneDelegate *sceneDelegate,
                         HdRenderParam *renderParam,
                         HdDirtyBits *dirtyBits)
{
  if (*dirtyBits == DirtyBits::Clean) {
    return;
  }

  SyncPrim(GetPrim(sceneDelegate, GetId()), renderParam, *dirtyBits);

  *dirtyBits = DirtyBits::Clean;
}

void HdCyclesLight::SyncLevels(HdRenderIndex *renderIndex, HdRenderParam *renderParam)
{
  const HdSceneIndexBaseRefPtr sceneIndex = renderIndex->GetTerminalSceneIndex();
  if (!sceneIndex) {
    return;
  }

  SyncPrim(sceneIndex->GetPrim(GetId()), renderParam, DirtyBits::DirtyParams);
}

void HdCyclesLight::SyncPrim(const HdSceneIndexPrim &prim,
                             HdRenderParam *renderParam,
                             const HdDirtyBits dirtyBits)
{
  Initialize(renderParam);

  const SceneLock lock(renderParam);

  const HdContainerDataSourceHandle &primDs = prim.dataSource;
  const HdContainerDataSourceHandle lightDs = HdLightSchema::GetFromParent(primDs).GetContainer();

  if (dirtyBits & DirtyBits::DirtyTransform) {
    const float metersPerUnit =
        static_cast<HdCyclesSession *>(renderParam)->GetStageMetersPerUnit();

    GfMatrix4d xform(1.0);
    if (auto matrixDs = HdXformSchema::GetFromParent(primDs).GetMatrix()) {
      xform = matrixDs->GetTypedValue(0.0f);
    }

    const Transform tfm = transform_scale(make_float3(metersPerUnit)) * convert_transform(xform);
    _object->set_tfm(tfm);
  }

  if (dirtyBits & DirtyBits::DirtyParams) {
    float3 strength = HdCyclesLightRadiance(lightDs);

    const bool matchLightLevels = static_cast<HdCyclesSession *>(renderParam)->matchLightLevels;
    if (_lightType == HdPrimTypeTokens->distantLight) {
      /* Cycles' sun already gives the UsdLux irradiance, so the 4x makes it 4 times brighter. */
      if (!matchLightLevels) {
        strength *= 4.0f;
      }
    }
    else if (_lightType == HdPrimTypeTokens->domeLight) {
      /* The background takes radiance as it is, so the conversion to radiant flux the other
       * lights need makes the dome pi too bright. */
      if (!matchLightLevels) {
        strength *= M_PI_F;
      }
    }
    else {
      /* Convert from intensity to radiant flux. */
      strength *= M_PI_F;
    }

    _light->set_normalize(GetTypedValue<bool>(lightDs, HdLightTokens->normalize, false));

    if (auto ds = GetTypedDataSource<bool>(lightDs, _tokens->visibleInPrimaryRay)) {
      if (ds->GetTypedValue(0.0f)) {
        _object->set_visibility(_object->get_visibility() | PATH_RAY_VISIBILITY_CAMERA);
      }
      else {
        _object->set_visibility(_object->get_visibility() & ~PATH_RAY_VISIBILITY_CAMERA);
      }
    }

    if (_lightType != HdPrimTypeTokens->domeLight) {
      /* Cycles has no diffuse or specular multiplier on a light, only ray visibility, which gives
       * UsdLux's multipliers at zero. */
      uint visibility = _object->get_visibility() | PATH_RAY_VISIBILITY_DIFFUSE |
                        PATH_RAY_VISIBILITY_GLOSSY;
      if (matchLightLevels) {
        if (GetTypedValue<float>(lightDs, HdLightTokens->diffuse, 1.0f) == 0.0f) {
          visibility &= ~PATH_RAY_VISIBILITY_DIFFUSE;
        }
        if (GetTypedValue<float>(lightDs, HdLightTokens->specular, 1.0f) == 0.0f) {
          visibility &= ~PATH_RAY_VISIBILITY_GLOSSY;
        }
      }
      _object->set_visibility(visibility);
    }

    if (auto ds = GetTypedDataSource<bool>(lightDs, HdLightTokens->shadowEnable)) {
      _light->set_cast_shadow(ds->GetTypedValue(0.0f));
    }

    if (_lightType == HdPrimTypeTokens->distantLight) {
      if (auto ds = GetTypedDataSource<float>(lightDs, HdLightTokens->angle)) {
        static_cast<SunLight *>(_light)->set_angle(GfDegreesToRadians(ds->GetTypedValue(0.0f)));
      }
    }
    else if (_lightType == HdPrimTypeTokens->diskLight) {
      AreaLight *area_light = static_cast<AreaLight *>(_light);
      if (auto ds = GetTypedDataSource<float>(lightDs, HdLightTokens->radius)) {
        const float size = ds->GetTypedValue(0.0f) * 2.0f;
        area_light->set_sizeu(size);
        area_light->set_sizev(size);
      }
    }
    else if (_lightType == HdPrimTypeTokens->rectLight) {
      AreaLight *area_light = static_cast<AreaLight *>(_light);
      if (auto ds = GetTypedDataSource<float>(lightDs, HdLightTokens->width)) {
        area_light->set_sizeu(ds->GetTypedValue(0.0f));
      }
      if (auto ds = GetTypedDataSource<float>(lightDs, HdLightTokens->height)) {
        area_light->set_sizev(ds->GetTypedValue(0.0f));
      }
    }
    else if (_lightType == HdPrimTypeTokens->sphereLight) {
      SpotLight *spot_light = static_cast<SpotLight *>(_light);
      const bool treatAsPoint = GetTypedValue<bool>(lightDs, _tokens->treatAsPoint, false);
      if (treatAsPoint) {
        spot_light->set_radius(0.0f);
      }
      else if (auto ds = GetTypedDataSource<float>(lightDs, HdLightTokens->radius)) {
        spot_light->set_radius(ds->GetTypedValue(0.0f));
      }

      bool shaping = false;

      if (auto ds = GetTypedDataSource<float>(lightDs, HdLightTokens->shapingConeAngle)) {
        spot_light->set_angle(GfDegreesToRadians(ds->GetTypedValue(0.0f)) * 2.0f);
        shaping = true;
      }

      if (auto ds = GetTypedDataSource<float>(lightDs, HdLightTokens->shapingConeSoftness)) {
        /* Cycles blends the cone edge in cosine, UsdLux in angle; the shader graph gives the
         * UsdLux edge, so the spot keeps a hard one. */
        spot_light->set_smooth(matchLightLevels ? 0.0f : ds->GetTypedValue(0.0f));
        shaping = true;
      }

      /* Cycles bounds a spot light's samples by the tangent of its half angle, which leaves a cone
       * wider than a hemisphere with no samples at all; such a cone is a point light cut in its
       * shader instead. */
      const bool wideCone = spot_light->get_angle() > M_PI_F;
      _light->set_light_type(shaping && !wideCone ? LIGHT_SPOT : LIGHT_POINT);
    }

    bool visible = true;
    if (auto ds = HdVisibilitySchema::GetFromParent(primDs).GetVisibility()) {
      visible = ds->GetTypedValue(0.0f);
    }
    // Disable invisible lights by zeroing the strength
    // So 'LightManager::test_enabled_lights' updates the enabled flag correctly
    if (!visible) {
      strength = zero_float3();
    }

    if (_lightType == HdPrimTypeTokens->domeLight) {
      /* Camera and BSDF rays evaluate only the background shader, while light sampling multiplies
       * it by the light strength, so the strength goes in the shader alone. */
      _domeStrength = strength;
      _light->set_strength(visible ? one_float3() : zero_float3());
    }
    else {
      _light->set_strength(strength);
    }
    _light->set_is_enabled(visible);

    const std::string lightgroup = HdCyclesLightgroup(primDs);
    if (_object->visibility_is_modified()) {
      _object->tag_update(lock.scene);
    }
    if (_object->get_lightgroup() != ustring(lightgroup)) {
      _object->set_lightgroup(ustring(lightgroup));
      _object->tag_update(lock.scene);
      // The background takes a dome light's group when the light manager updates
      lock.scene->light_manager->tag_update(lock.scene, LightManager::LIGHT_MODIFIED);
    }

    /* The same lookup order as the light group: the input, the bare name, then the primvar. */
    static const TfToken useCausticsToken("cycles:light:use_caustics", TfToken::Immortal);
    static const TfToken useCausticsInputToken("inputs:cycles:light:use_caustics",
                                               TfToken::Immortal);
    std::optional<bool> useCaustics;
    for (const TfToken &name : {useCausticsInputToken, useCausticsToken}) {
      if (auto ds = HdSampledDataSource::Cast(lightDs ? lightDs->Get(name) : nullptr)) {
        useCaustics = ConstantBool(ds->GetValue(0.0f));
      }
      if (useCaustics) {
        break;
      }
    }
    if (!useCaustics) {
      useCaustics = ConstantBool(
          ReadPrimvar(HdPrimvarsSchema::GetFromParent(primDs), useCausticsToken));
    }
    _light->set_use_caustics(useCaustics.value_or(
        *static_cast<const bool *>(_light->get_use_caustics_socket()->default_value)));

    const TfToken lightLink = GetTypedValue<TfToken>(lightDs, HdTokens->lightLink);
    const TfToken shadowLink = GetTypedValue<TfToken>(lightDs, HdTokens->shadowLink);
    if (_lightType == HdPrimTypeTokens->domeLight) {
      /* Rays that reach the background see it whatever the light's sets, so with sets a dome
       * would lose only the part of its light that is sampled directly. */
      const bool linked = !lightLink.IsEmpty() || !shadowLink.IsEmpty();
      if (linked && !_warnedDomeLinks) {
        TF_WARN("Ignoring the light and shadow links of %s: Cycles cannot link a dome light",
                GetId().GetText());
      }
      _warnedDomeLinks = linked;
    }
    else {
      static_cast<HdCyclesSession *>(renderParam)
          ->SetLightLinks(GetId(), _object, lightLink, shadowLink);
    }

    PopulateShaderGraph(lightDs, matchLightLevels);
  }
  // Need to update shader graph when transform changes in case transform was baked into it
  else if (_object->tfm_is_modified() && (_lightType == HdPrimTypeTokens->domeLight ||
                                          _light->get_shader()->has_surface_spatial_varying))
  {
    PopulateShaderGraph(lightDs, static_cast<HdCyclesSession *>(renderParam)->matchLightLevels);
  }

  if (_light->is_modified()) {
    _light->tag_update(lock.scene);
  }
}

void HdCyclesLight::PopulateShaderGraph(const HdContainerDataSourceHandle &lightContainer,
                                        const bool matchLightLevels)
{
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  ShaderNode *outputNode = nullptr;

  if (_lightType == HdPrimTypeTokens->domeLight) {
    BackgroundNode *bgNode = graph->create_node<BackgroundNode>();
    bgNode->set_color(_domeStrength);

    graph->connect(bgNode->output("Background"), graph->output()->input("Surface"));

    outputNode = bgNode;
  }
  else if (lightContainer) {
    if (auto ds = HdStringDataSource::Cast(lightContainer->Get(_tokens->falloff))) {
      const std::string strVal = ds->GetTypedValue(0.0f);
      if (strVal == "Constant" || strVal == "Linear" || strVal == "Quadratic") {
        LightFalloffNode *lfoNode = graph->create_node<LightFalloffNode>();
        lfoNode->set_strength(1.f);
        graph->connect(lfoNode->output(strVal.c_str()), graph->output()->input("Surface"));
        outputNode = lfoNode;
      }
    }
  }

  if (outputNode == nullptr) {
    EmissionNode *emissionNode = graph->create_node<EmissionNode>();
    emissionNode->set_color(one_float3());
    emissionNode->set_strength(1.0f);

    graph->connect(emissionNode->output("Emission"), graph->output()->input("Surface"));

    outputNode = emissionNode;
  }

  bool hasSpatialVarying = false;

  ShaderInput *const colorInput = outputNode->input("Color");
  ShaderInput *const strengthInput = outputNode->input("Strength");

  if (lightContainer) {
    if (const std::optional<float> temperature = HdCyclesLightColorTemperature(lightContainer)) {
      if (matchLightLevels) {
        MultiplyInput(graph.get(), colorInput, UsdLuxBlackbody(*temperature));
      }
      else {
        BlackbodyNode *blackbodyNode = graph->create_node<BlackbodyNode>();
        blackbodyNode->set_temperature(*temperature);
        MultiplyInput(graph.get(), colorInput, blackbodyNode->output("Color"));
      }
    }

    EmissionDirection emission(graph.get());

    const bool spot = _light->get_light_type() == LIGHT_SPOT;
    const bool coneInShader = !spot && _lightType == HdPrimTypeTokens->sphereLight &&
                              GetTypedDataSource<float>(
                                  lightContainer, HdLightTokens->shapingConeAngle) != nullptr;
    if ((matchLightLevels && spot) || coneInShader) {
      const float cutoff = static_cast<SpotLight *>(_light)->get_angle() * 0.5f;
      const float softness = clamp(
          GetTypedValue<float>(lightContainer, HdLightTokens->shapingConeSoftness, 0.0f),
          0.0f,
          1.0f);
      if (coneInShader && softness == 0.0f && cutoff < M_PI_F) {
        MultiplyInput(
            graph.get(),
            strengthInput,
            MathOutput(graph.get(), NODE_MATH_LESS_THAN, emission.OffAxisAngle(), cutoff));
      }
      if (softness > 0.0f) {
        MapRangeNode *edge = graph->create_node<MapRangeNode>();
        edge->set_range_type(NODE_MAP_RANGE_SMOOTHSTEP);
        edge->set_from_min(cutoff * (1.0f - softness));
        edge->set_from_max(cutoff);
        edge->set_to_min(1.0f);
        edge->set_to_max(0.0f);
        graph->connect(emission.OffAxisAngle(), edge->input("Value"));
        MultiplyInput(graph.get(), strengthInput, edge->output("Result"));
      }
    }

    const bool shapeable = _lightType != HdPrimTypeTokens->domeLight &&
                           _lightType != HdPrimTypeTokens->distantLight;

    if (matchLightLevels && shapeable) {
      const float focus = GetTypedValue<float>(lightContainer, HdLightTokens->shapingFocus, 0.0f);
      const GfVec3f tint = GetTypedValue<GfVec3f>(
          lightContainer, HdLightTokens->shapingFocusTint, GfVec3f(0.0f));
      if (focus > 0.0f && tint != GfVec3f(1.0f)) {
        ShaderOutput *const factor = MathOutput(
            graph.get(),
            NODE_MATH_POWER,
            MathOutput(graph.get(), NODE_MATH_ABSOLUTE, emission.OffAxisCosine(), 0.0f),
            focus);
        if (tint == GfVec3f(0.0f)) {
          MultiplyInput(graph.get(), strengthInput, factor);
        }
        else {
          const float3 offAxis = make_float3(tint[0], tint[1], tint[2]);
          VectorMathNode *focusColor = graph->create_node<VectorMathNode>();
          focusColor->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
          focusColor->set_vector2(one_float3() - offAxis);
          focusColor->set_vector3(offAxis);
          graph->connect(factor, focusColor->input("Vector1"));
          MultiplyInput(graph.get(), colorInput, focusColor->output("Vector"));
        }
      }
    }

    if (auto ds = HdAssetPathDataSource::Cast(lightContainer->Get(HdLightTokens->shapingIesFile)))
    {
      const SdfAssetPath assetPath = ds->GetTypedValue(0.0f);
      std::string filename = assetPath.GetResolvedPath();
      if (filename.empty()) {
        filename = assetPath.GetAssetPath();
      }

      if (!filename.empty()) {
        IESLightNode *iesNode = graph->create_node<IESLightNode>();
        iesNode->set_filename(ustring(filename));

        ShaderOutput *lookup = emission.Direction();
        if (matchLightLevels) {
          /* The profile's candela scale the radiance as they are, which Cycles' conversion of
           * them to its light strength would scale again. */
          float strength = 1.0f / kIesCandelaToStrength;
          if (GetTypedValue<bool>(lightContainer, HdLightTokens->shapingIesNormalize, false)) {
            const float mean = IesMeanIntensity(filename);
            if (mean > 0.0f) {
              strength = 1.0f / mean;
            }
          }
          iesNode->set_strength(strength);

          const float angleScale = GetTypedValue<float>(
              lightContainer, HdLightTokens->shapingIesAngleScale, 0.0f);
          if (angleScale != 0.0f) {
            const auto [scaled, inRange] = IesScaledDirection(graph.get(), emission, angleScale);
            lookup = scaled;
            MultiplyInput(graph.get(), strengthInput, inRange);
          }
        }

        graph->connect(lookup, iesNode->input("Vector"));
        MultiplyInput(graph.get(), strengthInput, iesNode->output("Fac"));

        hasSpatialVarying = true;
      }
    }

    if (auto ds = HdAssetPathDataSource::Cast(lightContainer->Get(HdLightTokens->textureFile))) {
      const SdfAssetPath assetPath = ds->GetTypedValue(0.0f);
      std::string filename = assetPath.GetResolvedPath();
      if (filename.empty()) {
        filename = assetPath.GetAssetPath();
      }

      if (!filename.empty()) {
        ImageSlotTextureNode *textureNode = nullptr;
        if (_lightType == HdPrimTypeTokens->domeLight) {
          Transform tfm = _object->get_tfm();
          /* DomeLight_1 turns the dome to its pole axis by this offset, applied to the dome only
           * and before its transform, as Storm does. */
          if (auto offsetDs = HdSampledDataSource::Cast(
                  lightContainer->Get(HdLightTokens->domeOffset)))
          {
            const VtValue offset = offsetDs->GetValue(0.0f);
            if (offset.IsHolding<GfMatrix4d>()) {
              tfm = tfm * convert_transform(offset.UncheckedGet<GfMatrix4d>());
            }
          }
          const bool mirroredBall = matchLightLevels &&
                                    GetTypedValue<TfToken>(lightContainer,
                                                           HdLightTokens->textureFormat) ==
                                        _tokens->mirroredBall;
          if (mirroredBall) {
            /* The ball's centre looks along the dome's +Z, with +X to its right and +Y up; the
             * environment texture's ball centre looks along -Y, with +X to its right and +Z up.
             * So the texture's X, Y and Z are the dome's X, -Z and Y. */
            // clang-format off
            tfm = tfm * make_transform(1.0f, 0.0f, 0.0f, 0.0f,
                                       0.0f, 0.0f, 1.0f, 0.0f,
                                       0.0f, -1.0f, 0.0f, 0.0f);
            // clang-format on
          }
          else {
            /* A USD dome's latlong map has its pole on local +Y, longitude 0 on +Z and longitude
             * pi/2 on +X; the environment texture puts its pole on +Z, its centre on +X and a
             * quarter turn left on +Y. So the texture's X, Y and Z are the dome's Z, X and Y. */
            // clang-format off
            tfm = tfm * make_transform(0.0f, 1.0f, 0.0f, 0.0f,
                                       0.0f, 0.0f, 1.0f, 0.0f,
                                       1.0f, 0.0f, 0.0f, 0.0f);
            // clang-format on
          }
          transform_set_column(&tfm, 3, zero_float3());  // Remove translation

          TextureCoordinateNode *coordNode = graph->create_node<TextureCoordinateNode>();
          coordNode->set_ob_tfm(tfm);
          coordNode->set_use_transform(true);

          EnvironmentTextureNode *environment = graph->create_node<EnvironmentTextureNode>();
          environment->set_filename(ustring(filename));
          if (mirroredBall) {
            environment->set_projection(NODE_ENVIRONMENT_MIRROR_BALL);
          }
          textureNode = environment;

          graph->connect(coordNode->output("Object"), textureNode->input("Vector"));

          hasSpatialVarying = true;
        }
        else {
          GeometryNode *coordNode = graph->create_node<GeometryNode>();

          textureNode = graph->create_node<ImageTextureNode>();
          static_cast<ImageTextureNode *>(textureNode)->set_filename(ustring(filename));

          graph->connect(coordNode->output("Parametric"), textureNode->input("Vector"));
        }

        MultiplyInput(graph.get(), colorInput, textureNode->output("Color"));
      }
    }
  }

  Shader *const shader = _light->get_shader();
  shader->set_graph(std::move(graph));
  shader->tag_update((Scene *)_light->get_owner());

  shader->has_surface_spatial_varying = hasSpatialVarying;
}

void HdCyclesLight::Finalize(HdRenderParam *renderParam)
{
  if (!_light) {
    return;
  }

  const SceneLock lock(renderParam);
  auto *const session = static_cast<HdCyclesSession *>(renderParam);
  session->RemoveLightLinks(GetId());

  if (!session->keep_nodes) {
    /* The object goes first: removing it reads its light's volume state. */
    lock.scene->delete_node(_object);
    lock.scene->delete_node(_light);
  }

  _light = nullptr;
  _object = nullptr;
}

void HdCyclesLight::Initialize(HdRenderParam *renderParam)
{
  if (_light) {
    return;
  }

  const SceneLock lock(renderParam);

  _object = lock.scene->create_node<Object>();
  _object->name = GetId().GetString();

  if (_lightType == HdPrimTypeTokens->domeLight) {
    _light = lock.scene->create_node<BackgroundLight>();
  }
  else if (_lightType == HdPrimTypeTokens->distantLight) {
    _light = lock.scene->create_node<SunLight>();
  }
  else if (_lightType == HdPrimTypeTokens->diskLight) {
    _light = lock.scene->create_node<AreaLight>();
    static_cast<AreaLight *>(_light)->set_ellipse(true);
  }
  else if (_lightType == HdPrimTypeTokens->rectLight) {
    _light = lock.scene->create_node<AreaLight>();
    static_cast<AreaLight *>(_light)->set_ellipse(false);
  }
  else if (_lightType == HdPrimTypeTokens->sphereLight) {
    /* We can't know in advance if this is spot light or point light, so we set to derived class
     * SpotLight and change the type later. */
    _light = lock.scene->create_node<SpotLight>();
  }

  _light->set_use_mis(true);
  _light->name = GetId().GetString();

  _object->set_geometry(_light);
  _object->set_random_id(hash_uint2(hash_string(_light->name.c_str()), 0));
  _object->set_visibility(PATH_RAY_VISIBILITY_ALL & ~PATH_RAY_VISIBILITY_CAMERA);
  /* On a light the flag says whether it lights the shadow catcher pass, as Blender's lights do by
   * default. The object default leaves every light out of the pass's unshadowed lighting, which
   * the catcher's lit colour is divided by, and unshadowed ground then reads far above 1. */
  _object->set_is_shadow_catcher(true);

  Shader *const shader = lock.scene->create_node<Shader>();
  array<Node *> used_shaders;
  used_shaders.push_back_slow(shader);
  _light->set_used_shaders(used_shaders);

  // Create default shader graph
  PopulateShaderGraph(HdContainerDataSourceHandle(), false);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

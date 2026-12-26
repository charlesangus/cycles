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
);
// clang-format on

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
        spot_light->set_smooth(ds->GetTypedValue(0.0f));
        shaping = true;
      }

      _light->set_light_type(shaping ? LIGHT_SPOT : LIGHT_POINT);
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

    PopulateShaderGraph(lightDs);
  }
  // Need to update shader graph when transform changes in case transform was baked into it
  else if (_object->tfm_is_modified() && (_lightType == HdPrimTypeTokens->domeLight ||
                                          _light->get_shader()->has_surface_spatial_varying))
  {
    PopulateShaderGraph(lightDs);
  }

  if (_light->is_modified()) {
    _light->tag_update(lock.scene);
  }
}

void HdCyclesLight::PopulateShaderGraph(const HdContainerDataSourceHandle &lightContainer)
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
  bool hasColorTemperature = false;

  if (lightContainer) {
    if (const std::optional<float> temperature = HdCyclesLightColorTemperature(lightContainer)) {
      BlackbodyNode *blackbodyNode = graph->create_node<BlackbodyNode>();
      blackbodyNode->set_temperature(*temperature);

      if (_lightType == HdPrimTypeTokens->domeLight) {
        VectorMathNode *mathNode = graph->create_node<VectorMathNode>();
        mathNode->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
        mathNode->set_vector2(_domeStrength);

        graph->connect(blackbodyNode->output("Color"), mathNode->input("Vector1"));
        graph->connect(mathNode->output("Vector"), outputNode->input("Color"));
      }
      else {
        graph->connect(blackbodyNode->output("Color"), outputNode->input("Color"));
      }

      hasColorTemperature = true;
    }

    if (auto ds = HdAssetPathDataSource::Cast(lightContainer->Get(HdLightTokens->shapingIesFile)))
    {
      const SdfAssetPath assetPath = ds->GetTypedValue(0.0f);
      std::string filename = assetPath.GetResolvedPath();
      if (filename.empty()) {
        filename = assetPath.GetAssetPath();
      }

      if (!filename.empty()) {
        TextureCoordinateNode *coordNode = graph->create_node<TextureCoordinateNode>();
        coordNode->set_ob_tfm(_object->get_tfm());
        coordNode->set_use_transform(true);

        IESLightNode *iesNode = graph->create_node<IESLightNode>();
        iesNode->set_filename(ustring(filename));

        graph->connect(coordNode->output("Normal"), iesNode->input("Vector"));
        graph->connect(iesNode->output("Fac"), outputNode->input("Strength"));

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
          /* A USD dome's latlong map has its pole on local +Y, longitude 0 on +Z and longitude
           * pi/2 on +X; the environment texture puts its pole on +Z, its centre on +X and a
           * quarter turn left on +Y. So the texture's X, Y and Z are the dome's Z, X and Y. */
          tfm = tfm * make_transform(0.0f, 1.0f, 0.0f, 0.0f,
                                     0.0f, 0.0f, 1.0f, 0.0f,
                                     1.0f, 0.0f, 0.0f, 0.0f);
          transform_set_column(&tfm, 3, zero_float3());  // Remove translation

          TextureCoordinateNode *coordNode = graph->create_node<TextureCoordinateNode>();
          coordNode->set_ob_tfm(tfm);
          coordNode->set_use_transform(true);

          textureNode = graph->create_node<EnvironmentTextureNode>();
          static_cast<EnvironmentTextureNode *>(textureNode)->set_filename(ustring(filename));

          graph->connect(coordNode->output("Object"), textureNode->input("Vector"));

          hasSpatialVarying = true;
        }
        else {
          GeometryNode *coordNode = graph->create_node<GeometryNode>();

          textureNode = graph->create_node<ImageTextureNode>();
          static_cast<ImageTextureNode *>(textureNode)->set_filename(ustring(filename));

          graph->connect(coordNode->output("Parametric"), textureNode->input("Vector"));
        }

        if (hasColorTemperature) {
          VectorMathNode *mathNode = graph->create_node<VectorMathNode>();
          mathNode->set_math_type(NODE_VECTOR_MATH_MULTIPLY);

          graph->connect(textureNode->output("Color"), mathNode->input("Vector1"));
          ShaderInput *const outputNodeInput = outputNode->input("Color");
          graph->connect(outputNodeInput->link, mathNode->input("Vector2"));
          graph->disconnect(outputNodeInput);
          graph->connect(mathNode->output("Vector"), outputNodeInput);
        }
        else if (_lightType == HdPrimTypeTokens->domeLight) {
          VectorMathNode *mathNode = graph->create_node<VectorMathNode>();
          mathNode->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
          mathNode->set_vector2(_domeStrength);

          graph->connect(textureNode->output("Color"), mathNode->input("Vector1"));
          graph->connect(mathNode->output("Vector"), outputNode->input("Color"));
        }
        else {
          graph->connect(textureNode->output("Color"), outputNode->input("Color"));
        }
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
  PopulateShaderGraph(HdContainerDataSourceHandle());
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

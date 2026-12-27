/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/geometry.h"
#include "hydra/instancer.h"
#include "hydra/light.h"
#include "hydra/material.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "scene/geometry.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "util/hash.h"

#include <pxr/imaging/hd/categoriesSchema.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/materialBindingSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/xformSchema.h>

#include <type_traits>
#include <utility>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);

template<typename Base, typename CyclesBase>
HdCyclesGeometry<Base, CyclesBase>::HdCyclesGeometry(const SdfPath &rprimId)
    : Base(rprimId), _geomTransform(1.0)
{
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::_InitRepr(const TfToken &reprToken,
                                                   HdDirtyBits *dirtyBits)
{
  TF_UNUSED(reprToken);
  TF_UNUSED(dirtyBits);
}

template<typename Base, typename CyclesBase>
HdDirtyBits HdCyclesGeometry<Base, CyclesBase>::GetInitialDirtyBitsMask() const
{
  return HdChangeTracker::DirtyPrimID | HdChangeTracker::DirtyTransform |
         HdChangeTracker::DirtyMaterialId | HdChangeTracker::DirtyVisibility |
         HdChangeTracker::DirtyInstancer | HdChangeTracker::DirtyPrimvar |
         HdChangeTracker::DirtyCategories;
}

template<typename Base, typename CyclesBase>
HdDirtyBits HdCyclesGeometry<Base, CyclesBase>::_PropagateDirtyBits(HdDirtyBits bits) const
{
  return bits;
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::Sync(HdSceneDelegate *sceneDelegate,
                                              HdRenderParam *renderParam,
                                              HdDirtyBits *dirtyBits,
                                              const TfToken &reprToken)
{
  TF_UNUSED(reprToken);

  if (*dirtyBits == HdChangeTracker::Clean) {
    return;
  }

  Initialize(renderParam);
  _session = static_cast<const HdCyclesSession *>(renderParam);

  Base::_UpdateInstancer(sceneDelegate, dirtyBits);
  HdInstancer::_SyncInstancerAndParents(sceneDelegate->GetRenderIndex(), Base::GetInstancerId());
  Base::_UpdateVisibility(sceneDelegate, dirtyBits);

  const SdfPath &id = Base::GetId();
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
  const HdContainerDataSourceHandle &primDs = prim.dataSource;

  /* An instancer's categories have no bit of their own: they make its prims' instancer dirty.
   * Evaluating links takes time, so it is done before the lock holds back the other prims. */
  const bool categoriesDirty = (*dirtyBits & HdChangeTracker::DirtyCategories) ||
                               HdChangeTracker::IsInstancerDirty(*dirtyBits, id);
  TfTokenVector categories;
  std::vector<TfTokenVector> instanceCategories;
  if (categoriesDirty) {
    const VtArray<TfToken> names =
        HdCategoriesSchema::GetFromParent(primDs).GetIncludedCategoryNames();
    categories.assign(names.begin(), names.end());

    if (const auto *const instancer = static_cast<const HdCyclesInstancer *>(
            sceneDelegate->GetRenderIndex().GetInstancer(Base::GetInstancerId())))
    {
      instancer->AppendCategories(categories);
      instanceCategories = instancer->ComputeInstanceCategories(id);
    }
  }

  const SceneLock lock(renderParam);

  auto *const session = static_cast<HdCyclesSession *>(renderParam);
  _shutterOpen = session->GetMotionShutterOpen();
  _shutterClose = session->GetMotionShutterClose();

  const bool primvarsDirty = *dirtyBits & HdChangeTracker::DirtyPrimvar;
  if (primvarsDirty) {
    const HdCyclesObjectSettings settings = ReadObjectSettings(
        HdPrimvarsSchema::GetFromParent(primDs));
    if (settings.useMotionBlur != _objectSettings.useMotionBlur) {
      *dirtyBits |= HdChangeTracker::DirtyTransform | HdChangeTracker::DirtyPoints;
    }
    _objectSettings = settings;
  }
  /* A closed shutter samples no transform or point motion, so the geometry is left without
   * motion steps and its instances without motion. */
  if (!_objectSettings.useMotionBlur) {
    _shutterOpen = 0.0f;
    _shutterClose = 0.0f;
  }

  if (*dirtyBits & HdChangeTracker::DirtyMaterialId) {
    SdfPath materialId;
    /* Purpose here matches #HdCyclesDelegate::GetMaterialBindingPurpose. */
    if (auto pathDs =
            HdMaterialBindingsSchema::GetFromParent(primDs).GetMaterialBinding().GetPath())
    {
      materialId = pathDs->GetTypedValue(0.0f);
    }
    Base::SetMaterialId(materialId);
  }

  /* The light inputs and the bound material's network reach the prim as primvar edits. */
  const bool materialDirty = *dirtyBits & HdChangeTracker::DirtyMaterialId;
  if (materialDirty || primvarsDirty) {
    ReadLight(primDs);
    session->SetGeometryLight(id, _light.has_value());
  }
  if (materialDirty || (primvarsDirty && (_light || _lightShader))) {
    if (materialDirty) {
      array<Node *> noShaders;
      _geom->set_used_shaders(noShaders);
    }
    SyncLightShader(sceneDelegate->GetRenderIndex(), lock.scene);
  }

  if (HdChangeTracker::IsPrimIdDirty(*dirtyBits, id)) {
    // This needs to be corrected in the AOV
    _instances[0]->set_pass_id(Base::GetPrimId() + 1);
  }

  if (HdChangeTracker::IsTransformDirty(*dirtyBits, id)) {
    _geomTransform = GfMatrix4d(1.0);
    _geomMotion.clear();
    if (auto matrixDs = HdXformSchema::GetFromParent(primDs).GetMatrix()) {
      _geomTransform = matrixDs->GetTypedValue(0.0f);
      for (const float time : MotionSampleTimes(matrixDs, _shutterOpen, _shutterClose)) {
        _geomMotion.push_back(matrixDs->GetTypedValue(time));
      }
    }
  }

  if (HdChangeTracker::IsTransformDirty(*dirtyBits, id) ||
      HdChangeTracker::IsInstancerDirty(*dirtyBits, id))
  {
    auto *const instancer = static_cast<HdCyclesInstancer *>(
        sceneDelegate->GetRenderIndex().GetInstancer(Base::GetInstancerId()));

    // Make sure the first object attribute is the instanceId
    assert(_instances[0]->attributes.size() >= 1 &&
           _instances[0]->attributes.front().name() == HdAovTokens->instanceId.GetString());

    VtMatrix4dArray transforms;
    if (instancer) {
      transforms = instancer->ComputeInstanceTransforms(id);
      _instances[0]->attributes.front() = ParamValue(HdAovTokens->instanceId.GetString(), +0.0f);
    }
    else {
      // Default to a single instance with an identity transform
      transforms.push_back(GfMatrix4d(1.0));
      _instances[0]->attributes.front() = ParamValue(HdAovTokens->instanceId.GetString(), -1.0f);
    }

    const size_t oldSize = _instances.size();
    const size_t newSize = transforms.size();

    // Resize instance list
    for (size_t i = newSize; i < oldSize; ++i) {
      lock.scene->delete_node(_instances[i]);
    }
    _instances.resize(newSize);
    for (size_t i = oldSize; i < newSize; ++i) {
      _instances[i] = lock.scene->create_node<Object>();
      InitializeInstance(static_cast<int>(i));
    }

    // Update transforms of all instances
    const float metersPerUnit = session->GetStageMetersPerUnit();
    const Transform scale = transform_scale(make_float3(metersPerUnit));
    for (size_t i = 0; i < transforms.size(); ++i) {
      _instances[i]->set_tfm(scale * convert_transform(_geomTransform * transforms[i]));

      array<Transform> motion(_geomMotion.size());
      for (size_t step = 0; step < _geomMotion.size(); ++step) {
        motion[step] = scale * convert_transform(_geomMotion[step] * transforms[i]);
      }
      _instances[i]->set_motion(motion);
    }
  }

  if (categoriesDirty) {
    session->SetGeometryCategories(
        id, _instances, std::move(categories), std::move(instanceCategories));
  }

  if (HdChangeTracker::IsVisibilityDirty(*dirtyBits, id) || primvarsDirty) {
    for (Object *instance : _instances) {
      ApplyObjectSettings(instance);
    }
  }

  if (primvarsDirty) {
    PopulateLightgroup(primDs);
  }

  // Must happen after material ID update, so that attribute decisions can be made
  // based on it (e.g. check whether an attribute is actually needed)
  bool rebuild = false;
  Populate(sceneDelegate, *dirtyBits, rebuild);

  if (_light && _lightNormalize && WorldArea() != _lightArea) {
    SyncLightShader(sceneDelegate->GetRenderIndex(), lock.scene);
  }

  if (_geom->is_modified() || rebuild) {
    _geom->tag_update(lock.scene, rebuild);
  }

  for (Object *instance : _instances) {
    instance->tag_update(lock.scene);
  }

  *dirtyBits = HdChangeTracker::Clean;
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SyncAovPrimvars(const HdRenderIndex &renderIndex)
{
  if (!_geom) {
    return;
  }

  const HdSceneIndexBaseRefPtr sceneIndex = renderIndex.GetTerminalSceneIndex();
  if (!sceneIndex) {
    return;
  }

  /* The light shader copies the material's AOV outputs, which follow the requested AOVs. */
  if (_light) {
    SyncLightShader(renderIndex, (Scene *)_geom->get_owner());
  }

  PopulatePrimvars(sceneIndex->GetPrim(Base::GetId()));

  if (_geom->is_modified()) {
    _geom->tag_update((Scene *)_geom->get_owner(), false);
  }
}

template<typename Base, typename CyclesBase>
bool HdCyclesGeometry<Base, CyclesBase>::NeedsPrimvar(const ustring name,
                                                      const AttributeStandard std) const
{
  Scene *const scene = (Scene *)_geom->get_owner();

  return (std != ATTR_STD_NONE && _geom->need_attribute(scene, std)) ||
         _geom->need_attribute(scene, name) || (_session && _session->AovsNeedPrimvar(name, std));
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::PopulateLightgroup(
    const HdContainerDataSourceHandle &primDs)
{
  _lightgroup = ustring(HdCyclesLightgroup(primDs));

  for (Object *instance : _instances) {
    instance->set_lightgroup(_lightgroup);
  }
}

namespace {

template<typename T> T SocketDefault(const SocketType *socket)
{
  return *static_cast<const T *>(socket->default_value);
}

}  // namespace

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::ApplyObjectSettings(Object *instance) const
{
  const HdCyclesObjectSettings &settings = _objectSettings;
  instance->set_visibility(Base::IsVisible() ? settings.visibility : 0);
  instance->set_use_holdout(
      settings.useHoldout.value_or(SocketDefault<bool>(instance->get_use_holdout_socket())));
  instance->set_is_shadow_catcher(settings.isShadowCatcher.value_or(
      SocketDefault<bool>(instance->get_is_shadow_catcher_socket())));
  instance->set_is_caustics_caster(settings.isCausticsCaster.value_or(
      SocketDefault<bool>(instance->get_is_caustics_caster_socket())));
  instance->set_is_caustics_receiver(settings.isCausticsReceiver.value_or(
      SocketDefault<bool>(instance->get_is_caustics_receiver_socket())));
  instance->set_shadow_terminator_shading_offset(settings.shadowTerminatorShadingOffset.value_or(
      SocketDefault<float>(instance->get_shadow_terminator_shading_offset_socket())));
  instance->set_shadow_terminator_geometry_offset(settings.shadowTerminatorGeometryOffset.value_or(
      SocketDefault<float>(instance->get_shadow_terminator_geometry_offset_socket())));
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::Finalize(HdRenderParam *renderParam)
{
  if (!_geom && _instances.empty()) {
    return;
  }

  const SceneLock lock(renderParam);
  auto *const session = static_cast<HdCyclesSession *>(renderParam);
  const bool keep_nodes = session->keep_nodes;

  session->RemoveGeometryCategories(Base::GetId());
  session->SetGeometryLight(Base::GetId(), false);

  /* Objects go first: removing an object reads its geometry's volume state and used shaders. */
  if (!keep_nodes) {
    lock.scene->delete_nodes(set<Object *>(_instances.begin(), _instances.end()));
  }
  _instances.clear();
  _instances.shrink_to_fit();

  if (!keep_nodes) {
    lock.scene->delete_node(_geom);
  }
  _geom = nullptr;

  if (_lightShader && !keep_nodes) {
    lock.scene->delete_node(_lightShader);
  }
  _lightShader = nullptr;
  _light.reset();
}

template<typename Base, typename CyclesBase>
Shader *HdCyclesGeometry<Base, CyclesBase>::MaterialShader(const HdRenderIndex &renderIndex,
                                                           Scene *scene) const
{
  const auto *const material = static_cast<const HdCyclesMaterial *>(
      renderIndex.GetSprim(HdPrimTypeTokens->material, Base::GetMaterialId()));

  if constexpr (std::is_same_v<CyclesBase, CCL_NS::Volume>) {
    /* Volume::create_volume_mesh builds nothing without a volume shader, so a volume with no
     * material, or one with only a surface, would never draw. Materials are synced before
     * rprims, so has_volume_connected is current for the bound graph. */
    Shader *const volumeShader = material ? material->GetVolumeShader() : nullptr;
    return (volumeShader && volumeShader->has_volume_connected) ? volumeShader :
                                                                  scene->default_volume;
  }
  else {
    Shader *const boundShader = material ? material->GetCyclesShader() : nullptr;
    return boundShader ? boundShader : scene->default_surface;
  }
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::ReadLight(const HdContainerDataSourceHandle &primDs)
{
  const HdContainerDataSourceHandle lightDs = HdLightSchema::GetFromParent(primDs).GetContainer();
  if (!GetTypedValue<bool>(lightDs, HdTokens->isLight, false)) {
    _light.reset();
    _lightNormalize = false;
    return;
  }

  static const TfToken independentToken("independent", TfToken::Immortal);
  static const TfToken noMaterialResponseToken("noMaterialResponse", TfToken::Immortal);

  HdCyclesGeometryLight light;
  light.scale = HdCyclesLightRadiance(lightDs);
  light.colorTemperature = HdCyclesLightColorTemperature(lightDs);
  const TfToken syncMode = GetTypedValue<TfToken>(lightDs, HdTokens->materialSyncMode);
  if (syncMode == independentToken) {
    light.materialSync = HdCyclesGeometryLight::MaterialSync::Independent;
  }
  else if (syncMode == noMaterialResponseToken) {
    light.materialSync = HdCyclesGeometryLight::MaterialSync::NoMaterialResponse;
  }
  _light = light;
  _lightNormalize = GetTypedValue<bool>(lightDs, HdLightTokens->normalize, false);
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SyncLightShader(const HdRenderIndex &renderIndex,
                                                         Scene *scene)
{
  Shader *const materialShader = MaterialShader(renderIndex, scene);
  Shader *shader = materialShader;

  if (_light) {
    HdCyclesGeometryLight light = *_light;
    _lightArea = _lightNormalize ? WorldArea() : 0.0f;
    if (_lightArea > 0.0f) {
      light.scale /= _lightArea;
    }

    auto *const material = static_cast<HdCyclesMaterial *>(
        renderIndex.GetSprim(HdPrimTypeTokens->material, Base::GetMaterialId()));
    constexpr bool volume = std::is_same_v<CyclesBase, CCL_NS::Volume>;
    unique_ptr<ShaderGraph> graph = HdCyclesGeometryLightGraph(
        material,
        renderIndex,
        light,
        volume,
        _session ? _session->GetPrimvarAovs() : std::vector<ustring>());

    if (!_lightShader) {
      _lightShader = scene->create_node<Shader>();
      _lightShader->name = ustring(Base::GetId().GetString());
    }
    for (const SocketType &socket : materialShader->type->inputs) {
      _lightShader->set_value(socket, *materialShader, socket);
    }
    /* Cycles leaves a dim emitter out of light sampling, but a light is meant to be sampled. */
    if (_lightShader->get_emission_sampling_method() == EMISSION_SAMPLING_AUTO) {
      _lightShader->set_emission_sampling_method(EMISSION_SAMPLING_FRONT_BACK);
    }
    _lightShader->set_graph(std::move(graph));
    _lightShader->tag_modified();
    _lightShader->tag_update(scene);
    shader = _lightShader;
  }

  shader->tag_used(scene);

  array<Node *> usedShaders = _geom->get_used_shaders();
  if (usedShaders.empty()) {
    usedShaders.resize(1);
  }
  usedShaders[0] = shader;
  _geom->set_used_shaders(usedShaders);

  if (!_light && _lightShader) {
    scene->delete_node(_lightShader);
    _lightShader = nullptr;
  }
}

template<typename Base, typename CyclesBase>
float HdCyclesGeometry<Base, CyclesBase>::WorldArea() const
{
  if constexpr (std::is_same_v<CyclesBase, CCL_NS::Mesh>) {
    if (_instances.empty()) {
      return 0.0f;
    }
    const Transform tfm = _instances[0]->get_tfm();
    const bool subdivision = _geom->get_subdivision_type() != CyclesBase::SUBDIVISION_NONE;
    const Attribute *const attrP = (subdivision ? _geom->subd_attributes : _geom->attributes)
                                       .find(ATTR_STD_POSITION);
    if (!attrP) {
      return 0.0f;
    }
    const packed_float3 *const points = attrP->template data<packed_float3>();
    const auto triangleArea = [&](const int a, const int b, const int c) {
      const float3 pa = transform_point(&tfm, static_cast<float3>(points[a]));
      const float3 pb = transform_point(&tfm, static_cast<float3>(points[b]));
      const float3 pc = transform_point(&tfm, static_cast<float3>(points[c]));
      return 0.5f * len(cross(pb - pa, pc - pa));
    };

    double area = 0.0;
    if (subdivision) {
      const int *const corners = _geom->get_subd_face_corners().data();
      for (size_t i = 0; i < _geom->get_num_subd_faces(); ++i) {
        const typename CyclesBase::SubdFace face = _geom->get_subd_face(i);
        for (int k = 1; k + 1 < face.num_corners; ++k) {
          area += triangleArea(corners[face.start_corner],
                               corners[face.start_corner + k],
                               corners[face.start_corner + k + 1]);
        }
      }
    }
    else {
      for (size_t i = 0; i < _geom->num_triangles(); ++i) {
        const typename CyclesBase::Triangle triangle = _geom->get_triangle(i);
        area += triangleArea(triangle.v[0], triangle.v[1], triangle.v[2]);
      }
    }
    return static_cast<float>(area);
  }
  else {
    return 0.0f;
  }
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::Initialize(HdRenderParam *renderParam)
{
  if (_geom) {
    return;
  }

  const SceneLock lock(renderParam);

  // Create geometry
  _geom = lock.scene->create_node<CyclesBase>();
  _geom->name = Base::GetId().GetString();

  // Create default instance
  _instances.push_back(lock.scene->create_node<Object>());
  InitializeInstance(0);
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::InitializeInstance(int index)
{
  Object *instance = _instances[index];
  instance->set_geometry(_geom);

  instance->attributes.emplace_back(HdAovTokens->instanceId.GetString(),
                                    _instances.size() == 1 ? -1.0f : static_cast<float>(index));

  instance->set_color(make_float3(0.8f, 0.8f, 0.8f));
  instance->set_lightgroup(_lightgroup);
  ApplyObjectSettings(instance);
  instance->set_random_id(hash_uint2(hash_string(_geom->name.c_str()), index));
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

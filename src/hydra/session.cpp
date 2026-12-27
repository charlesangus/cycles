/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/session.h"
#include "hydra/material.h"
#include "scene/object.h"
#include "scene/pass.h"
#include "scene/shader.h"
// Have to include shader.h before background.h so that 'set_shader' uses the correct 'set'
// overload taking a 'Node *', rather than the one taking a 'bool'
#include "scene/background.h"
#include "scene/film.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "session/session.h"

#include "hydra/natron/HydraDeepBuffer.h"

#include <pxr/imaging/hd/renderBuffer.h>

#include <algorithm>
#include <cstdlib>
#include <utility>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

const std::string kCyclesPrefix = "cycles:";
const std::string kLightgroupPrefix = "cycles:lightgroup:";
const std::string kPrimvarsPrefix = "primvars:";

/* combined, depth, normal and object_id are the standard color, depth, normal and primId AOVs.
 * Of the passes not offered, Hydra syncs no data for motion and material_id, the denoising,
 * sample-count and volume-guiding passes are Cycles' own, and cryptomatte needs a manifest. The
 * film adds the shadow catcher's sample count itself whenever shadow_catcher is requested.
 * shadow_catcher_matte is not offered: the film adds it once the scene has a catcher and then
 * reads it for the color AOV, and a requested one would replace the color AOV with an unwritten
 * pass in a scene without a catcher. */
const std::pair<const char *, PassType> kCyclesPasses[] = {
    {"emission", PASS_EMISSION},
    {"background", PASS_BACKGROUND},
    {"ao", PASS_AO},
    {"diffuse", PASS_DIFFUSE},
    {"diffuse_direct", PASS_DIFFUSE_DIRECT},
    {"diffuse_indirect", PASS_DIFFUSE_INDIRECT},
    {"diffuse_color", PASS_DIFFUSE_COLOR},
    {"glossy", PASS_GLOSSY},
    {"glossy_direct", PASS_GLOSSY_DIRECT},
    {"glossy_indirect", PASS_GLOSSY_INDIRECT},
    {"glossy_color", PASS_GLOSSY_COLOR},
    {"transmission", PASS_TRANSMISSION},
    {"transmission_direct", PASS_TRANSMISSION_DIRECT},
    {"transmission_indirect", PASS_TRANSMISSION_INDIRECT},
    {"transmission_color", PASS_TRANSMISSION_COLOR},
    {"volume", PASS_VOLUME},
    {"volume_direct", PASS_VOLUME_DIRECT},
    {"volume_indirect", PASS_VOLUME_INDIRECT},
    {"position", PASS_POSITION},
    {"roughness", PASS_ROUGHNESS},
    {"uv", PASS_UV},
    {"mist", PASS_MIST},
    {"shadow_catcher", PASS_SHADOW_CATCHER},
};

bool StartsWith(const std::string &name, const std::string &prefix)
{
  return name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0;
}

/* Numbers the combinations of links that objects are in as Cycles light or shadow sets.
 *
 * Set 0 is for the objects that are in every link. It is what Cycles gives an object without
 * linking, and the rays that find the lights behind shadow-linked geometry stop only at blockers
 * in it. Every light has set 0, so a combination for which no set is left goes there as well: its
 * objects are lit by, or shadow, the lights that should leave them out, as without linking. */
class LinkSets {
 public:
  void AddLink(const TfToken &link)
  {
    if (!link.IsEmpty()) {
      _links.emplace(link, int(_links.size()));
    }
  }

  bool HasLinks() const
  {
    return !_links.empty();
  }

  /* The set of an object in both lists of categories, whose value Number() gives. Categories
   * that are no light's link are ignored. */
  const uint *AddObject(const TfTokenVector &categories, const TfTokenVector &instanceCategories)
  {
    std::vector<int> combination;
    for (const TfTokenVector *const tokens : {&categories, &instanceCategories}) {
      for (const TfToken &token : *tokens) {
        const auto link = _links.find(token);
        if (link != _links.end()) {
          combination.push_back(link->second);
        }
      }
    }
    std::sort(combination.begin(), combination.end());
    combination.erase(std::unique(combination.begin(), combination.end()), combination.end());

    if (combination.size() == _links.size()) {
      return &_everyLink;
    }
    return &_sets.try_emplace(std::move(combination), 0u).first->second;
  }

  /* `overflow` is the number of combinations last warned about, 0 when they fit. */
  void Number(const char *kind, size_t &overflow)
  {
    uint next = 1;
    for (auto &set : _sets) {
      set.second = (next < LIGHT_LINK_SET_MAX) ? next++ : 0;
    }

    const size_t count = _sets.size();
    if (count < LIGHT_LINK_SET_MAX) {
      overflow = 0;
    }
    else if (count != overflow) {
      overflow = count;
      TF_WARN(
          "The scene has %zu combinations of %s links and Cycles takes %d: the geometry in the "
          "other %zu is linked to every light",
          count,
          kind,
          LIGHT_LINK_SET_MAX - 1,
          count - (LIGHT_LINK_SET_MAX - 1));
    }
  }

  /* The sets a light with this link includes. */
  uint64_t Membership(const TfToken &link) const
  {
    uint64_t membership = LIGHT_LINK_MASK_ALL;
    if (link.IsEmpty()) {
      return membership;
    }
    const int number = _links.at(link);
    for (const auto &set : _sets) {
      if (set.second != 0 && !std::binary_search(set.first.begin(), set.first.end(), number)) {
        membership &= ~(uint64_t(1) << set.second);
      }
    }
    return membership;
  }

 private:
  std::unordered_map<TfToken, int, TfToken::HashFunctor> _links;
  std::map<std::vector<int>, uint> _sets;
  const uint _everyLink = 0;
};

unique_ptr<ShaderGraph> DefaultSurfaceGraph(const std::vector<ustring> &primvarAovs)
{
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

  ObjectInfoNode *objectNode = graph->create_node<ObjectInfoNode>();

  DiffuseBsdfNode *diffuseNode = graph->create_node<DiffuseBsdfNode>();

  graph->connect(objectNode->output("Color"), diffuseNode->input("Color"));
  graph->connect(diffuseNode->output("BSDF"), graph->output()->input("Surface"));

  HdCyclesCreateAovOutputs(graph.get(), primvarAovs);

  return graph;
}

}  // namespace

HdCyclesAovPass HdCyclesPassForAov(const TfToken &aovName)
{
  HdCyclesAovPass pass;
  const std::string &name = aovName.GetString();

  if (aovName == HdAovTokens->color) {
    pass.type = PASS_COMBINED;
  }
  else if (aovName == HdAovTokens->depth) {
    pass.type = PASS_DEPTH;
  }
  else if (aovName == HdAovTokens->normal) {
    pass.type = PASS_NORMAL;
  }
  else if (aovName == HdAovTokens->primId) {
    pass.type = PASS_OBJECT_ID;
  }
  else if (aovName == HdAovTokens->instanceId) {
    pass.type = PASS_AOV_VALUE;
  }
  else if (StartsWith(name, kLightgroupPrefix)) {
    pass.type = PASS_COMBINED;
    pass.lightgroup = ustring(name.substr(kLightgroupPrefix.size()));
  }
  else if (StartsWith(name, kCyclesPrefix)) {
    const std::string passName = name.substr(kCyclesPrefix.size());
    for (const auto &entry : kCyclesPasses) {
      if (passName == entry.first) {
        pass.type = entry.second;
        break;
      }
    }
  }
  else if (StartsWith(name, kPrimvarsPrefix)) {
    pass.type = PASS_AOV_COLOR;
    pass.primvar = ustring(name.substr(kPrimvarsPrefix.size()));
  }

  if (pass.type != PASS_NONE) {
    pass.channels = Pass::get_info(pass.type, PassMode::DENOISED, false, !pass.lightgroup.empty())
                        .num_components;
  }
  // A primvar renders to Cycles' four-component AOV colour, of which only the colour is filled
  if (!pass.primvar.empty()) {
    pass.channels = 3;
  }

  return pass;
}

const TfTokenVector &HdCyclesAovNames()
{
  static const TfTokenVector names = [] {
    TfTokenVector result = {HdAovTokens->color,
                            HdAovTokens->depth,
                            HdAovTokens->normal,
                            HdAovTokens->primId,
                            HdAovTokens->instanceId};
    for (const auto &entry : kCyclesPasses) {
      result.emplace_back(kCyclesPrefix + entry.first);
    }
    return result;
  }();

  return names;
}

SceneLock::SceneLock(const HdRenderParam *renderParam)
    : scene(static_cast<const HdCyclesSession *>(renderParam)->session->scene.get()),
      sceneLock(scene->mutex)
{
}

SceneLock::~SceneLock() = default;

HdCyclesSession::HdCyclesSession(Session *session_, const bool keep_nodes)
    : session(session_), keep_nodes(keep_nodes), _ownCyclesSession(false)
{
}

HdCyclesSession::HdCyclesSession(const SessionParams &params)
    : session(new Session(params, SceneParams())), keep_nodes(false), _ownCyclesSession(true)
{
  Scene *const scene = session->scene.get();

  // Create background with ambient light
  {
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

    BackgroundNode *bgNode = graph->create_node<BackgroundNode>();
    bgNode->set_color(one_float3());

    graph->connect(bgNode->output("Background"), graph->output()->input("Surface"));

    scene->default_background->set_graph(std::move(graph));
    scene->default_background->tag_update(scene);
  }

  scene->default_surface->set_graph(DefaultSurfaceGraph(_primvarAovs));
  scene->default_surface->tag_update(scene);
}

HdCyclesSession::~HdCyclesSession()
{
  if (_ownCyclesSession) {
    delete session;
  }
}

void HdCyclesSession::UpdateScene()
{
  Scene *const scene = session->scene.get();

  UpdateLightLinking();

  // Update background depending on presence of a background light
  if (scene->light_manager->need_update()) {
    Light *background_light = nullptr;
    ustring background_lightgroup;
    bool have_lights = !_geometryLights.empty();
    for (Object *object : scene->objects) {
      if (!object->get_geometry()->is_light()) {
        continue;
      }

      have_lights = true;

      Light *light = static_cast<Light *>(object->get_geometry());
      if (light->is_background_light()) {
        background_light = light;
        background_lightgroup = object->get_lightgroup();
        break;
      }
    }

    scene->background->set_lightgroup(_backgroundLightgroup.value_or(background_lightgroup));

    if (!background_light) {
      scene->background->set_shader(scene->default_background);
      _defaultBackgroundTransparent = true;

      /* Set background color depending to non-zero value if there are no
       * lights in the scene, to match behavior of other renderers. */
      for (ShaderNode *node : scene->default_background->graph->nodes) {
        if (node->is_a(BackgroundNode::get_node_type())) {
          BackgroundNode *bgNode = static_cast<BackgroundNode *>(node);
          bgNode->set_color((have_lights) ? zero_float3() : make_float3(0.5f));
        }
      }
    }
    else {
      scene->background->set_shader(background_light->get_shader());
      _defaultBackgroundTransparent = false;
    }

    scene->background->set_transparent(
        _backgroundTransparent.value_or(_defaultBackgroundTransparent));
    scene->background->tag_update(scene);
  }
}

void HdCyclesSession::SetLightLinks(const SdfPath &light,
                                    Object *object,
                                    const TfToken &lightLink,
                                    const TfToken &shadowLink)
{
  LightLinks &links = _lightLinks[light];
  if (links.object == object && links.lightLink == lightLink && links.shadowLink == shadowLink) {
    return;
  }

  links = {object, lightLink, shadowLink};
  _lightLinkingChanged = true;
}

void HdCyclesSession::RemoveLightLinks(const SdfPath &light)
{
  if (_lightLinks.erase(light)) {
    _lightLinkingChanged = true;
  }
}

void HdCyclesSession::SetGeometryCategories(const SdfPath &geometry,
                                            const std::vector<Object *> &instances,
                                            TfTokenVector categories,
                                            std::vector<TfTokenVector> instanceCategories)
{
  GeometryCategories &entry = _geometryCategories[geometry];
  if (entry.instances == &instances && entry.numInstances == instances.size() &&
      entry.categories == categories && entry.instanceCategories == instanceCategories)
  {
    return;
  }

  entry = {&instances, instances.size(), std::move(categories), std::move(instanceCategories)};
  _lightLinkingChanged = true;
}

void HdCyclesSession::RemoveGeometryCategories(const SdfPath &geometry)
{
  if (_geometryCategories.erase(geometry)) {
    _lightLinkingChanged = true;
  }
}

void HdCyclesSession::SetGeometryLight(const SdfPath &geometry, const bool isLight)
{
  const bool changed = isLight ? _geometryLights.insert(geometry).second :
                                 (_geometryLights.erase(geometry) != 0);
  if (changed) {
    session->scene->light_manager->tag_update(session->scene.get(),
                                              LightManager::LIGHT_MODIFIED);
  }
}

void HdCyclesSession::UpdateLightLinking()
{
  if (!_lightLinkingChanged) {
    return;
  }
  _lightLinkingChanged = false;

  /* Lights are visited in path order, which makes the sets independent of the order they synced
   * in. */
  LinkSets lightSets;
  LinkSets shadowSets;
  for (const auto &light : _lightLinks) {
    lightSets.AddLink(light.second.lightLink);
    shadowSets.AddLink(light.second.shadowLink);
  }

  const bool haveLinks = lightSets.HasLinks() || shadowSets.HasLinks();
  if (!haveLinks && !_lightLinkingApplied) {
    return;
  }
  _lightLinkingApplied = haveLinks;

  struct ObjectSets {
    Object *object;
    const uint *lightSet;
    const uint *shadowSet;
  };
  std::vector<ObjectSets> objects;

  for (const auto &geometry : _geometryCategories) {
    const GeometryCategories &entry = geometry.second;
    const uint *const lightSet = lightSets.AddObject(entry.categories, {});
    const uint *const shadowSet = shadowSets.AddObject(entry.categories, {});

    for (size_t i = 0; i < entry.instances->size(); ++i) {
      ObjectSets sets = {(*entry.instances)[i], lightSet, shadowSet};
      if (i < entry.instanceCategories.size() && !entry.instanceCategories[i].empty()) {
        sets.lightSet = lightSets.AddObject(entry.categories, entry.instanceCategories[i]);
        sets.shadowSet = shadowSets.AddObject(entry.categories, entry.instanceCategories[i]);
      }
      objects.push_back(sets);
    }
  }

  lightSets.Number("light", _lightLinkOverflow);
  shadowSets.Number("shadow", _shadowLinkOverflow);

  Scene *const scene = session->scene.get();
  bool modified = false;

  for (const ObjectSets &sets : objects) {
    Object *const object = sets.object;
    if (object->get_receiver_light_set() == *sets.lightSet &&
        object->get_blocker_shadow_set() == *sets.shadowSet)
    {
      continue;
    }
    object->set_receiver_light_set(*sets.lightSet);
    object->set_blocker_shadow_set(*sets.shadowSet);
    object->tag_update(scene);
    modified = true;
  }

  for (const auto &light : _lightLinks) {
    Object *const object = light.second.object;
    const uint64_t lightMembership = lightSets.Membership(light.second.lightLink);
    const uint64_t shadowMembership = shadowSets.Membership(light.second.shadowLink);
    if (object->get_light_set_membership() == lightMembership &&
        object->get_shadow_set_membership() == shadowMembership)
    {
      continue;
    }
    object->set_light_set_membership(lightMembership);
    object->set_shadow_set_membership(shadowMembership);
    object->tag_update(scene);
    modified = true;
  }

  if (modified) {
    /* The light tree has a specialized copy for each light set in use. */
    scene->light_manager->tag_update(scene, LightManager::LIGHT_MODIFIED);
  }
}

void HdCyclesSession::SetBackgroundTransparent(const std::optional<bool> transparent)
{
  _backgroundTransparent = transparent;
  session->scene->background->set_transparent(
      _backgroundTransparent.value_or(_defaultBackgroundTransparent));
}

void HdCyclesSession::SetBackgroundLightgroup(const std::optional<ustring> lightgroup)
{
  Scene *const scene = session->scene.get();
  if (lightgroup) {
    scene->background->set_lightgroup(*lightgroup);
  }
  else if (_backgroundLightgroup) {
    // The dome light's group comes back when the light manager next updates
    scene->light_manager->tag_update(scene, LightManager::LIGHT_MODIFIED);
  }
  _backgroundLightgroup = lightgroup;
}

bool HdCyclesSession::SyncAovBindings(const HdRenderPassAovBindingVector &aovBindings)
{
  Scene *const scene = session->scene.get();

  // Delete all existing passes
  const vector<Pass *> &scene_passes = scene->passes;
  scene->delete_nodes(set<Pass *>(scene_passes.begin(), scene_passes.end()));

  // Update passes with requested AOV bindings
  {
    const thread_scoped_lock lock(_aovMutex);
    _aovBindings = aovBindings;
  }

  std::vector<ustring> primvarAovs;
  bool uvPass = false;
  bool deep = false;
  bool deepOpacityOnly = false;
  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    if (aovBinding.aovName == HdCyclesDeepAovToken()) {
      deep = true;
      const auto content = aovBinding.aovSettings.find(TfToken(kHydraDeepAovSettingContent));
      if (content != aovBinding.aovSettings.end()) {
        const VtValue &value = content->second;
        deepOpacityOnly = (value.IsHolding<std::string>() &&
                           value.UncheckedGet<std::string>() == kHydraDeepAovContentOpacity) ||
                          (value.IsHolding<TfToken>() &&
                           value.UncheckedGet<TfToken>().GetString() ==
                               kHydraDeepAovContentOpacity);
      }
      continue;
    }
    const HdCyclesAovPass aovPass = HdCyclesPassForAov(aovBinding.aovName);
    if (aovPass.type == PASS_NONE) {
      TF_WARN("Unknown pass %s", aovBinding.aovName.GetText());
      continue;
    }

    PassType type = aovPass.type;
    if (!aovPass.primvar.empty()) {
      if (std::find(primvarAovs.begin(), primvarAovs.end(), aovPass.primvar) == primvarAovs.end())
      {
        primvarAovs.push_back(aovPass.primvar);
      }
      // A one-channel buffer takes the value AOV, which has no colour to fill
      if (aovBinding.renderBuffer &&
          HdGetComponentCount(aovBinding.renderBuffer->GetFormat()) == 1)
      {
        type = PASS_AOV_VALUE;
      }
    }
    uvPass |= type == PASS_UV;

    Pass *pass = scene->create_node<Pass>();
    pass->set_type(type);
    pass->set_mode(PassMode::DENOISED);
    pass->set_name(ustring(aovBinding.aovName.GetString()));
    pass->set_lightgroup(aovPass.lightgroup);
  }

  scene->film->set_use_deep_output(deep);
  scene->film->set_deep_opacity_only(deep && deepOpacityOnly);
  SetOpacityOnly(deep && deepOpacityOnly);

  const bool changed = primvarAovs != _primvarAovs || uvPass != _uvPass;
  _primvarAovs = std::move(primvarAovs);
  _uvPass = uvPass;

  if (changed && _ownCyclesSession) {
    scene->default_surface->set_graph(DefaultSurfaceGraph(_primvarAovs));
    scene->default_surface->tag_update(scene);
  }

  return changed;
}

void HdCyclesSession::SetOpacityOnly(const bool opacityOnly)
{
  Scene *const scene = session->scene.get();
  Integrator *const integrator = scene->integrator;
  if (!opacityOnly) {
    ReleaseOpacityOnly();
    return;
  }
  if (!_opacityOnlyUserValues) {
    OpacityOnlyUserValues values;
    values.maxBounce = integrator->get_max_bounce();
    values.useDirectLight = integrator->get_use_direct_light();
    values.useDenoise = integrator->get_use_denoise();
    values.useAdaptiveSampling = integrator->get_use_adaptive_sampling();
    _opacityOnlyUserValues = values;
  }
  /* Transparent bounces go on (transparent_max_bounce); no light is gathered, and alpha is not
   * left to the noise of an adaptive sample count or a denoiser. */
  integrator->set_max_bounce(0);
  integrator->set_use_direct_light(false);
  integrator->set_use_denoise(false);
  integrator->set_use_adaptive_sampling(false);
  if (integrator->is_modified()) {
    integrator->tag_update(scene, Integrator::UPDATE_NONE);
  }
}

bool HdCyclesSession::ReleaseOpacityOnly()
{
  if (!_opacityOnlyUserValues) {
    return false;
  }
  Scene *const scene = session->scene.get();
  Integrator *const integrator = scene->integrator;
  integrator->set_max_bounce(_opacityOnlyUserValues->maxBounce);
  integrator->set_use_direct_light(_opacityOnlyUserValues->useDirectLight);
  integrator->set_use_denoise(_opacityOnlyUserValues->useDenoise);
  integrator->set_use_adaptive_sampling(_opacityOnlyUserValues->useAdaptiveSampling);
  _opacityOnlyUserValues.reset();
  if (integrator->is_modified()) {
    integrator->tag_update(scene, Integrator::UPDATE_NONE);
  }
  return true;
}

VtValue HdCyclesSession::GetOpacityOnlyUserValue(const std::string &socketName) const
{
  if (!_opacityOnlyUserValues) {
    return VtValue();
  }
  if (socketName == "max_bounce") {
    return VtValue(_opacityOnlyUserValues->maxBounce);
  }
  if (socketName == "use_direct_light") {
    return VtValue(_opacityOnlyUserValues->useDirectLight);
  }
  if (socketName == "use_denoise") {
    return VtValue(_opacityOnlyUserValues->useDenoise);
  }
  if (socketName == "use_adaptive_sampling") {
    return VtValue(_opacityOnlyUserValues->useAdaptiveSampling);
  }
  return VtValue();
}

bool HdCyclesSession::AovsNeedPrimvar(const ustring name, const AttributeStandard std) const
{
  return (std == ATTR_STD_UV && _uvPass) ||
         std::find(_primvarAovs.begin(), _primvarAovs.end(), name) != _primvarAovs.end();
}

void HdCyclesSession::RemoveAovBinding(HdRenderBuffer *renderBuffer)
{
  const thread_scoped_lock lock(_aovMutex);
  for (HdRenderPassAovBinding &aovBinding : _aovBindings) {
    if (renderBuffer == aovBinding.renderBuffer) {
      aovBinding.renderBuffer = nullptr;
      break;
    }
  }

  if (renderBuffer == _displayAovBinding.renderBuffer) {
    _displayAovBinding.renderBuffer = nullptr;
  }
}

namespace {

/* A read that failed under load, as OpenVDB's may, is tried again this many times before the
 * failure stands; a file that is broken for good is not read again at every sync. */
const int kFieldLoadRetries = 2;

const int kFieldRetryPasses = 3;

}  // namespace

uint64_t HdCyclesSession::BeginFieldLoad(const SdfPath &field)
{
  const thread_scoped_lock lock(_fieldMutex);
  FieldLoad &state = _fieldLoadsByPath[field];
  if (!state.retrying) {
    state.failedLoads = 0;
  }
  state.load = ++_fieldLoads;
  state.loading = true;
  state.retryDue = false;
  state.retrying = false;
  state.retryPasses = 0;
  return state.load;
}

void HdCyclesSession::EndFieldLoad(const SdfPath &field,
                                   const uint64_t load,
                                   const std::string &failure,
                                   const std::string &absence)
{
  const thread_scoped_lock lock(_fieldMutex);
  const auto found = _fieldLoadsByPath.find(field);
  if (found == _fieldLoadsByPath.end() || found->second.load != load) {
    return;
  }
  FieldLoad &state = found->second;
  state.loading = false;
  state.absence = failure.empty() ? absence : std::string();
  if (failure.empty()) {
    if (!state.failure.empty()) {
      _fieldLoadFailuresRecovered.push_back(field.GetString() + ": " + state.failure);
    }
    state.failure.clear();
    state.failedLoads = 0;
    return;
  }
  state.failure = failure;
  ++state.failedLoads;
  state.retryDue = state.failedLoads <= kFieldLoadRetries;
}

void HdCyclesSession::ForgetField(const SdfPath &field)
{
  const thread_scoped_lock lock(_fieldMutex);
  _fieldLoadsByPath.erase(field);
}

std::vector<std::string> HdCyclesSession::GetFieldLoadFailures() const
{
  const thread_scoped_lock lock(_fieldMutex);
  std::vector<std::string> failures;
  for (const auto &entry : _fieldLoadsByPath) {
    if (!entry.second.failure.empty()) {
      failures.push_back(entry.first.GetString() + ": " + entry.second.failure);
    }
  }
  return failures;
}

std::vector<std::string> HdCyclesSession::GetFieldsAbsent() const
{
  const thread_scoped_lock lock(_fieldMutex);
  std::vector<std::string> absent;
  for (const auto &entry : _fieldLoadsByPath) {
    if (!entry.second.absence.empty()) {
      absent.push_back(entry.first.GetString() + ": " + entry.second.absence);
    }
  }
  return absent;
}

bool HdCyclesSession::FieldMissing(const SdfPath &field) const
{
  const thread_scoped_lock lock(_fieldMutex);
  const auto found = _fieldLoadsByPath.find(field);
  return found != _fieldLoadsByPath.end() &&
         (!found->second.failure.empty() || !found->second.absence.empty());
}

std::vector<std::string> HdCyclesSession::GetFieldLoadFailuresRecovered() const
{
  const thread_scoped_lock lock(_fieldMutex);
  return _fieldLoadFailuresRecovered;
}

SdfPathVector HdCyclesSession::TakeFieldRetries()
{
  const thread_scoped_lock lock(_fieldMutex);
  SdfPathVector fields;
  for (auto &entry : _fieldLoadsByPath) {
    if (entry.second.retryDue) {
      entry.second.retryDue = false;
      entry.second.retrying = true;
      entry.second.retryPasses = 0;
      fields.push_back(entry.first);
    }
  }
  return fields;
}

void HdCyclesSession::EndFieldRetries(const SdfPathVector &fields)
{
  const thread_scoped_lock lock(_fieldMutex);
  for (const SdfPath &field : fields) {
    const auto found = _fieldLoadsByPath.find(field);
    if (found != _fieldLoadsByPath.end()) {
      found->second.retrying = false;
    }
  }
}

void HdCyclesSession::CountFieldRetryPass()
{
  const thread_scoped_lock lock(_fieldMutex);
  for (auto &entry : _fieldLoadsByPath) {
    FieldLoad &state = entry.second;
    if (state.retrying && ++state.retryPasses >= kFieldRetryPasses) {
      state.retrying = false;
    }
  }
}

void HdCyclesSession::SetTestFieldLoadFailures(const std::string &spec)
{
  const thread_scoped_lock lock(_fieldMutex);
  _testFieldLoadFailures = spec;
  _testFieldLoadsFailed = 0;
}

bool HdCyclesSession::TestFieldLoadFails(const std::string &gridName)
{
  const thread_scoped_lock lock(_fieldMutex);
  const size_t nameEnd = _testFieldLoadFailures.find(':');
  if (nameEnd == std::string::npos || _testFieldLoadFailures.compare(0, nameEnd, gridName) != 0) {
    return false;
  }
  const int count = std::atoi(_testFieldLoadFailures.c_str() + nameEnd + 1);
  if (_testFieldLoadsFailed >= count) {
    return false;
  }
  ++_testFieldLoadsFailed;
  return true;
}

bool HdCyclesSession::FieldRetryPending() const
{
  const thread_scoped_lock lock(_fieldMutex);
  for (const auto &entry : _fieldLoadsByPath) {
    const FieldLoad &state = entry.second;
    if (state.retryDue || state.retrying || (state.loading && !state.failure.empty())) {
      return true;
    }
  }
  return false;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

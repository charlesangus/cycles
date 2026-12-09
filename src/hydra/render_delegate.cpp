/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/render_delegate.h"
#include "hydra/camera.h"
#include "hydra/curves.h"
#include "hydra/field.h"
#include "hydra/instancer.h"
#include "hydra/light.h"
#include "hydra/material.h"
#include "hydra/mesh.h"
#include "hydra/node_util.h"
#include "hydra/pointcloud.h"
#include "hydra/render_buffer.h"
#include "hydra/render_pass.h"
#include "hydra/session.h"
#include "hydra/volume.h"
#include "scene/integrator.h"
#include "scene/shader.h"
// After shader.h, so that 'set_shader' takes the 'Node *' overload
#include "scene/background.h"
#include "scene/film.h"
#include "scene/scene.h"
#include "session/deep_output_driver.h"
#include "session/session.h"

#include <pxr/base/gf/vec2f.h>
#include <pxr/base/tf/getenv.h>
#include <pxr/base/vt/types.h>
#include <pxr/imaging/hgi/tokens.h>

#include <optional>
#include <string_view>

HDCYCLES_NAMESPACE_OPEN_SCOPE

TF_DEFINE_PUBLIC_TOKENS(HdCyclesRenderSettingsTokens, HD_CYCLES_RENDER_SETTINGS_TOKENS);

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    (cycles)
    (openvdbAsset)
);
// clang-format on

namespace {

const TfTokenVector kSupportedRPrimTypes = {
    HdPrimTypeTokens->basisCurves,
    HdPrimTypeTokens->mesh,
    HdPrimTypeTokens->points,
#ifdef WITH_OPENVDB
    HdPrimTypeTokens->volume,
#endif
};

const TfTokenVector kSupportedSPrimTypes = {
    HdPrimTypeTokens->camera,
    HdPrimTypeTokens->material,
    HdPrimTypeTokens->diskLight,
    HdPrimTypeTokens->distantLight,
    HdPrimTypeTokens->domeLight,
    HdPrimTypeTokens->rectLight,
    HdPrimTypeTokens->sphereLight,
};

const TfTokenVector kSupportedBPrimTypes = {
    HdPrimTypeTokens->renderBuffer,
#ifdef WITH_OPENVDB
    _tokens->openvdbAsset,
#endif
};

SessionParams GetSessionParams(const HdRenderSettingsMap &settings)
{
  SessionParams params;
  params.threads = 0;
  params.background = false;
  params.use_resolution_divider = false;

  HdRenderSettingsMap::const_iterator it;

  // Pull all setting that contribute to device creation first
  it = settings.find(HdCyclesRenderSettingsTokens->threads);
  if (it != settings.end()) {
    params.threads = VtValue::Cast<int>(it->second).GetWithDefault(params.threads);
  }

  // Get the Cycles device from settings or environment, falling back to CPU
  std::string deviceType = Device::string_from_type(DEVICE_CPU);
  it = settings.find(HdCyclesRenderSettingsTokens->device);
  if (it != settings.end()) {
    deviceType = VtValue::Cast<std::string>(it->second).GetWithDefault(deviceType);
  }
  else {
    const std::string deviceTypeEnv = TfGetenv("CYCLES_DEVICE");
    if (!deviceTypeEnv.empty()) {
      deviceType = deviceTypeEnv;
    }
  }

  // Move to all uppercase for Device::type_from_string
  std::transform(deviceType.begin(), deviceType.end(), deviceType.begin(), ::toupper);

  vector<DeviceInfo> devices = Device::available_devices(
      DEVICE_MASK(Device::type_from_string(deviceType.c_str())));
  if (devices.empty()) {
    devices = Device::available_devices(DEVICE_MASK_CPU);
    if (!devices.empty()) {
      params.device = devices.front();
    }
  }
  else {
    params.device = Device::get_multi_device(devices, params.threads, params.background);
  }

  /* Set same device for denoising for now. */
  params.denoise_device = params.device;

  return params;
}

// Scene nodes whose sockets are render settings, keyed "cycles:<node>:<socket>". The camera is
// driven by Hydra, the dicing camera and scene attributes by the scene.
const char *const kSettingsNodes[] = {"integrator", "film", "background"};

Node *GetSettingsNode(Scene *scene, const std::string_view name)
{
  if (name == "integrator") {
    return scene->integrator;
  }
  if (name == "film") {
    return scene->film;
  }
  if (name == "background") {
    return scene->background;
  }
  return nullptr;
}

bool IsSettingSocket(const std::string_view nodeName, const SocketType &socket)
{
  switch (socket.type) {
    case SocketType::UNDEFINED:
    case SocketType::CLOSURE:
    case SocketType::NODE:
    case SocketType::NODE_ARRAY:
      return false;
    default:
      break;
  }
  // Deep output is switched on by binding the cycles:deep AOV, the only way its samples reach the
  // caller, and its opacity-only layout by that AOV's deepContent setting (HdCyclesSession);
  // deep_max_samples, deep_merge_threshold, deep_volume_compression and deep_peel stay settings
  if (nodeName == "film" &&
      (socket.name == "use_deep_output" || socket.name == "deep_opacity_only"))
  {
    return false;
  }
  return true;
}

const SocketType *FindSettingSocket(Scene *scene, const std::string &key, Node **node)
{
  const std::string_view prefix = "cycles:";
  if (key.rfind(prefix, 0) != 0) {
    return nullptr;
  }
  const size_t separator = key.find(':', prefix.size());
  if (separator == std::string::npos) {
    return nullptr;
  }
  const std::string_view nodeName = std::string_view(key).substr(prefix.size(),
                                                                 separator - prefix.size());
  Node *const found = GetSettingsNode(scene, nodeName);
  if (!found) {
    return nullptr;
  }
  const SocketType *socket = found->type->find_input(ustring(key.substr(separator + 1)));
  if (!socket || !IsSettingSocket(nodeName, *socket)) {
    return nullptr;
  }
  *node = found;
  return socket;
}

std::optional<SdfPath> PathFromValue(const VtValue &value)
{
  if (value.IsEmpty()) {
    return SdfPath();
  }
  if (value.IsHolding<SdfPath>()) {
    return value.UncheckedGet<SdfPath>();
  }
  std::string text;
  if (value.IsHolding<std::string>()) {
    text = value.UncheckedGet<std::string>();
  }
  else if (value.IsHolding<TfToken>()) {
    text = value.UncheckedGet<TfToken>().GetString();
  }
  else {
    return std::nullopt;
  }
  if (text.empty()) {
    return SdfPath();
  }
  if (!SdfPath::IsValidPathString(text)) {
    return std::nullopt;
  }
  return SdfPath(text);
}

std::optional<bool> ObjectSpaceFromValue(const VtValue &value)
{
  std::string text;
  if (value.IsHolding<TfToken>()) {
    text = value.UncheckedGet<TfToken>().GetString();
  }
  else if (value.IsHolding<std::string>()) {
    text = value.UncheckedGet<std::string>();
  }
  if (text == "pixel") {
    return false;
  }
  if (text == "object") {
    return true;
  }
  return std::nullopt;
}

}  // namespace

HdCyclesDelegate::HdCyclesDelegate(const HdRenderSettingsMap &settingsMap,
                                   Session *session_,
                                   const bool keep_nodes)
    : HdRenderDelegate()
{
  _renderParam = session_ ? std::make_unique<HdCyclesSession>(session_, keep_nodes) :
                            std::make_unique<HdCyclesSession>(GetSessionParams(settingsMap));

  for (const auto &setting : settingsMap) {
    // Skip over the settings known to be used for initialization only
    if (setting.first == HdCyclesRenderSettingsTokens->device ||
        setting.first == HdCyclesRenderSettingsTokens->threads)
    {
      continue;
    }

    SetRenderSetting(setting.first, setting.second);
  }
}

HdCyclesDelegate::~HdCyclesDelegate() = default;

void HdCyclesDelegate::SetDrivers(const HdDriverVector &drivers)
{
  for (HdDriver *hdDriver : drivers) {
    if (hdDriver->name == HgiTokens->renderDriver && hdDriver->driver.IsHolding<Hgi *>()) {
      _hgi = hdDriver->driver.UncheckedGet<Hgi *>();
      break;
    }
  }
}

bool HdCyclesDelegate::IsDisplaySupported() const
{
#if defined(_WIN32) && defined(WITH_HYDRA_DISPLAY_DRIVER)
  return _hgi && _hgi->GetAPIName() == HgiTokens->OpenGL;
#else
  return false;
#endif
}

const TfTokenVector &HdCyclesDelegate::GetSupportedRprimTypes() const
{
  return kSupportedRPrimTypes;
}

const TfTokenVector &HdCyclesDelegate::GetSupportedSprimTypes() const
{
  return kSupportedSPrimTypes;
}

const TfTokenVector &HdCyclesDelegate::GetSupportedBprimTypes() const
{
  return kSupportedBPrimTypes;
}

HdRenderParam *HdCyclesDelegate::GetRenderParam() const
{
  return _renderParam.get();
}

HdResourceRegistrySharedPtr HdCyclesDelegate::GetResourceRegistry() const
{
  return HdResourceRegistrySharedPtr();
}

bool HdCyclesDelegate::IsPauseSupported() const
{
  return true;
}

bool HdCyclesDelegate::Pause()
{
  _renderParam->session->set_pause(true);
  return true;
}

bool HdCyclesDelegate::Resume()
{
  _renderParam->session->set_pause(false);
  return true;
}

HdRenderPassSharedPtr HdCyclesDelegate::CreateRenderPass(HdRenderIndex *index,
                                                         const HdRprimCollection &collection)
{
  return HdRenderPassSharedPtr(new HdCyclesRenderPass(index, collection, _renderParam.get()));
}

HdInstancer *HdCyclesDelegate::CreateInstancer(HdSceneDelegate *delegate,
                                               const SdfPath &instancerId)
{
  return new HdCyclesInstancer(delegate, instancerId);
}

void HdCyclesDelegate::DestroyInstancer(HdInstancer *instancer)
{
  delete instancer;
}

HdRprim *HdCyclesDelegate::CreateRprim(const TfToken &typeId, const SdfPath &rprimId)
{
  if (typeId == HdPrimTypeTokens->mesh) {
    return new HdCyclesMesh(rprimId);
  }
  if (typeId == HdPrimTypeTokens->basisCurves) {
    return new HdCyclesCurves(rprimId);
  }
  if (typeId == HdPrimTypeTokens->points) {
    return new HdCyclesPoints(rprimId);
  }
#ifdef WITH_OPENVDB
  if (typeId == HdPrimTypeTokens->volume) {
    return new HdCyclesVolume(rprimId);
  }
#endif

  TF_CODING_ERROR("Unknown Rprim type %s", typeId.GetText());
  return nullptr;
}

void HdCyclesDelegate::DestroyRprim(HdRprim *rPrim)
{
  delete rPrim;
}

HdSprim *HdCyclesDelegate::CreateSprim(const TfToken &typeId, const SdfPath &sprimId)
{
  if (typeId == HdPrimTypeTokens->camera) {
    return new HdCyclesCamera(sprimId);
  }
  if (typeId == HdPrimTypeTokens->material) {
    return new HdCyclesMaterial(sprimId);
  }
  if (typeId == HdPrimTypeTokens->diskLight || typeId == HdPrimTypeTokens->distantLight ||
      typeId == HdPrimTypeTokens->domeLight || typeId == HdPrimTypeTokens->rectLight ||
      typeId == HdPrimTypeTokens->sphereLight)
  {
    return new HdCyclesLight(sprimId, typeId);
  }

  TF_CODING_ERROR("Unknown Sprim type %s", typeId.GetText());
  return nullptr;
}

HdSprim *HdCyclesDelegate::CreateFallbackSprim(const TfToken &typeId)
{
  return CreateSprim(typeId, SdfPath::EmptyPath());
}

void HdCyclesDelegate::DestroySprim(HdSprim *sPrim)
{
  delete sPrim;
}

HdBprim *HdCyclesDelegate::CreateBprim(const TfToken &typeId, const SdfPath &bprimId)
{
  if (typeId == HdPrimTypeTokens->renderBuffer) {
    return new HdCyclesRenderBuffer(bprimId);
  }
#ifdef WITH_OPENVDB
  if (typeId == _tokens->openvdbAsset) {
    return new HdCyclesField(bprimId, typeId);
  }
#endif

  TF_CODING_ERROR("Unknown Bprim type %s", typeId.GetText());
  return nullptr;
}

HdBprim *HdCyclesDelegate::CreateFallbackBprim(const TfToken &typeId)
{
  return CreateBprim(typeId, SdfPath::EmptyPath());
}

void HdCyclesDelegate::DestroyBprim(HdBprim *bPrim)
{
  delete bPrim;
}

void HdCyclesDelegate::CommitResources(HdChangeTracker *tracker)
{
  TF_UNUSED(tracker);

  const SceneLock lock(_renderParam.get());

  _renderParam->UpdateScene();
}

TfToken HdCyclesDelegate::GetMaterialBindingPurpose() const
{
  return HdTokens->full;
}

TfTokenVector HdCyclesDelegate::GetMaterialRenderContexts() const
{
  return {_tokens->cycles};
}

VtDictionary HdCyclesDelegate::GetRenderStats() const
{
  const Stats &stats = _renderParam->session->stats;
  const Progress &progress = _renderParam->session->progress;

  double totalTime;
  double renderTime;
  progress.get_time(totalTime, renderTime);
  const double fractionDone = progress.get_progress();

  std::string status;
  std::string substatus;
  progress.get_status(status, substatus);

  const DeepOutputDriver *const deep = _renderParam->session->get_deep_output_driver();
  const uint64_t deepBytes = deep ? deep->get_allocated_bytes() : 0;
  if (!substatus.empty()) {
    status += " | " + substatus;
  }

  const HdCyclesResetRecord record = _renderParam->GetResetRecord();
  const std::vector<std::string> failures = _renderParam->GetFieldLoadFailures();
  const std::vector<std::string> recovered = _renderParam->GetFieldLoadFailuresRecovered();
  const std::vector<std::string> absent = _renderParam->GetFieldsAbsent();

  /* What the last reset rendered, so that a host can tell a converged frame of the scene it asked
   * for from one rendered without what it asked for. */
  return {{"rendererName", VtValue("Cycles")},
          {"rendererVersion", VtValue(GfVec3i(0, 0, 0))},
          {"percentDone", VtValue(floor_to_int(fractionDone * 100))},
          {"fractionDone", VtValue(fractionDone)},
          {"loadClockTime", VtValue(totalTime - renderTime)},
          {"peakMemory", VtValue(stats.mem_peak)},
          {"totalClockTime", VtValue(totalTime)},
          {"totalMemory", VtValue(stats.mem_used)},
          {"renderProgressAnnotation", VtValue(status)},
          {"resetsRequested", VtValue(_renderParam->session->get_reset_requests())},
          {"resetsWritten", VtValue(_renderParam->resetsWritten.load())},
          {"resetsConverged", VtValue(_renderParam->resetsConverged.load())},
          {"renderedReset", VtValue(record.reset)},
          {"motionShutter", VtValue(GfVec2f(record.motionShutterOpen, record.motionShutterClose))},
          {"motionBlur", VtValue(record.motionBlur)},
          {"timeCodesPerSecond", VtValue(record.timeCodesPerSecond)},
          {"volumesWithVelocityField", VtValue(record.volumesWithVelocityField)},
          {"volumesWithMotion", VtValue(record.volumesWithMotion)},
          {"fieldLoadFailures", VtValue(VtStringArray(failures.begin(), failures.end()))},
          {"fieldLoadFailuresRecovered",
           VtValue(VtStringArray(recovered.begin(), recovered.end()))},
          {"fieldLoadRetryPending", VtValue(_renderParam->FieldRetryPending())},
          {"fieldsAbsent", VtValue(VtStringArray(absent.begin(), absent.end()))},
          {"aovNames", VtValue(HdCyclesAovNames())},
          {"deepBytes", VtValue(deepBytes)},
          {"natron:materialRejections", VtValue(_renderParam->GetMaterialRejections())}};
}

HdAovDescriptor HdCyclesDelegate::GetDefaultAovDescriptor(const TfToken &name) const
{
  if (name == HdAovTokens->color) {
    HdFormat colorFormat = HdFormatFloat32Vec4;
    if (IsDisplaySupported()) {
      // Can use Cycles 'DisplayDriver' in OpenGL, but it only supports 'half4' format
      colorFormat = HdFormatFloat16Vec4;
    }

    return HdAovDescriptor(colorFormat, false, VtValue(GfVec4f(0.0f)));
  }
  if (name == HdAovTokens->depth) {
    return HdAovDescriptor(HdFormatFloat32, false, VtValue(1.0f));
  }
  if (name == HdAovTokens->normal) {
    return HdAovDescriptor(HdFormatFloat32Vec3, false, VtValue(GfVec3f(0.0f)));
  }
  if (name == HdAovTokens->primId || name == HdAovTokens->instanceId) {
    return HdAovDescriptor(HdFormatInt32, false, VtValue(-1));
  }
  if (name == HdCyclesDeepAovToken()) {
    return HdAovDescriptor(HdFormatFloat32Vec4, false, VtValue(GfVec4f(0.0f)));
  }

  switch (HdCyclesPassForAov(name).channels) {
    case 1:
      return HdAovDescriptor(HdFormatFloat32, false, VtValue(0.0f));
    case 3:
      return HdAovDescriptor(HdFormatFloat32Vec3, false, VtValue(GfVec3f(0.0f)));
    case 4:
      return HdAovDescriptor(HdFormatFloat32Vec4, false, VtValue(GfVec4f(0.0f)));
    default:
      return HdAovDescriptor();
  }
}

HdRenderSettingDescriptorList HdCyclesDelegate::GetRenderSettingDescriptors() const
{
  Scene *const scene = _renderParam->session->scene.get();

  HdRenderSettingDescriptorList descriptors;

  descriptors.push_back({
      "Time Limit",
      HdCyclesRenderSettingsTokens->timeLimit,
      VtValue(0.0),
  });
  descriptors.push_back({
      "Sample Count",
      HdCyclesRenderSettingsTokens->samples,
      VtValue(1024),
  });
  descriptors.push_back({
      "Sample Offset",
      HdCyclesRenderSettingsTokens->sampleOffset,
      VtValue(0),
  });
  const HdCyclesSubdivisionSettings subdivision;
  descriptors.push_back({
      "Subdivision Surfaces",
      HdCyclesRenderSettingsTokens->subdivisionSurfaces,
      VtValue(subdivision.enabled),
  });
  descriptors.push_back({
      "Dicing Rate",
      HdCyclesRenderSettingsTokens->dicingRate,
      VtValue(subdivision.dicingRate),
  });
  descriptors.push_back({
      "Max Subdivision Level",
      HdCyclesRenderSettingsTokens->maxSubdivisionLevel,
      VtValue(subdivision.maxLevel),
  });
  descriptors.push_back({
      "Adaptive Space",
      HdCyclesRenderSettingsTokens->adaptiveSpace,
      VtValue(TfToken("pixel")),
  });
  descriptors.push_back({
      "Dicing Camera",
      HdCyclesRenderSettingsTokens->dicingCamera,
      VtValue(std::string()),
  });
  descriptors.push_back({
      "Match Light Levels",
      HdCyclesRenderSettingsTokens->matchLightLevels,
      VtValue(true),
  });

  for (const char *nodeName : kSettingsNodes) {
    const Node *const node = GetSettingsNode(scene, nodeName);
    for (const SocketType &socket : node->type->inputs) {
      if (!IsSettingSocket(nodeName, socket)) {
        continue;
      }
      descriptors.push_back(
          {socket.ui_name.string(),
           TfToken(std::string("cycles:") + nodeName + ":" + socket.name.string()),
           GetNodeValue(node, socket)});
    }
  }

  return descriptors;
}

void HdCyclesDelegate::SetRenderSetting(const PXR_NS::TfToken &key, const PXR_NS::VtValue &value)
{
  Scene *const scene = _renderParam->session->scene.get();
  Session *const session = _renderParam->session;

  if (key == HdCyclesRenderSettingsTokens->stageMetersPerUnit) {
    _renderParam->SetStageMetersPerUnit(
        VtValue::Cast<double>(value).GetWithDefault(_renderParam->GetStageMetersPerUnit()));
  }
  else if (key == HdCyclesRenderSettingsTokens->timeLimit) {
    session->set_time_limit(
        VtValue::Cast<double>(value).GetWithDefault(session->params.time_limit));
  }
  else if (key == HdCyclesRenderSettingsTokens->samples) {
    static const int max_samples = Integrator::MAX_SAMPLES;
    int samples = VtValue::Cast<int>(value).GetWithDefault(session->params.samples);
    samples = std::min(std::max(1, samples), max_samples);
    session->set_samples(samples);
  }
  else if (key == HdCyclesRenderSettingsTokens->sampleOffset) {
    session->params.sample_subset_offset = VtValue::Cast<int>(value).GetWithDefault(
        session->params.sample_subset_offset);
    session->params.sample_subset_length = Integrator::MAX_SAMPLES;
    session->params.use_sample_subset = session->params.sample_subset_offset > 0;
    ++_settingsVersion;
  }
  else if (key == HdCyclesRenderSettingsTokens->testFieldLoadFailures) {
    _renderParam->SetTestFieldLoadFailures(
        VtValue::Cast<std::string>(value).GetWithDefault(std::string()));
  }
  else if (key == HdCyclesRenderSettingsTokens->matchLightLevels) {
    const bool match = value.IsEmpty() ? true :
                                         VtValue::Cast<bool>(value).GetWithDefault(
                                             _renderParam->matchLightLevels);
    if (match != _renderParam->matchLightLevels) {
      _renderParam->matchLightLevels = match;
      ++_renderParam->lightLevelsVersion;
      ++_settingsVersion;
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->subdivisionSurfaces ||
           key == HdCyclesRenderSettingsTokens->dicingRate ||
           key == HdCyclesRenderSettingsTokens->maxSubdivisionLevel ||
           key == HdCyclesRenderSettingsTokens->adaptiveSpace ||
           key == HdCyclesRenderSettingsTokens->dicingCamera)
  {
    const HdCyclesSubdivisionSettings defaults;
    HdCyclesSubdivisionSettings subdivision = _renderParam->subdivision;
    if (key == HdCyclesRenderSettingsTokens->subdivisionSurfaces) {
      subdivision.enabled = value.IsEmpty() ?
                                defaults.enabled :
                                VtValue::Cast<bool>(value).GetWithDefault(subdivision.enabled);
    }
    else if (key == HdCyclesRenderSettingsTokens->dicingRate) {
      const float rate = value.IsEmpty() ?
                             defaults.dicingRate :
                             VtValue::Cast<float>(value).GetWithDefault(subdivision.dicingRate);
      if (rate > 0.0f) {
        subdivision.dicingRate = rate;
      }
      else {
        TF_WARN("Ignoring %s of %g: it must be above zero", key.GetText(), rate);
      }
    }
    else if (key == HdCyclesRenderSettingsTokens->maxSubdivisionLevel) {
      subdivision.maxLevel = std::max(
          0,
          value.IsEmpty() ? defaults.maxLevel :
                            VtValue::Cast<int>(value).GetWithDefault(subdivision.maxLevel));
    }
    else if (key == HdCyclesRenderSettingsTokens->adaptiveSpace) {
      if (const std::optional<bool> objectSpace = value.IsEmpty() ? defaults.objectSpace :
                                                                     ObjectSpaceFromValue(value))
      {
        subdivision.objectSpace = *objectSpace;
      }
      else {
        TF_WARN("Ignoring %s: it must be \"pixel\" or \"object\"", key.GetText());
      }
    }
    else if (const std::optional<SdfPath> path = PathFromValue(value)) {
      subdivision.dicingCamera = *path;
    }
    else {
      TF_WARN("Ignoring %s: it must be a camera prim path", key.GetText());
    }
    if (!(subdivision == _renderParam->subdivision)) {
      _renderParam->subdivision = subdivision;
      ++_renderParam->subdivisionVersion;
      ++_settingsVersion;
    }
  }
  else {
    Node *node = nullptr;
    if (const SocketType *socket = FindSettingSocket(scene, key.GetString(), &node)) {
      const SceneLock lock(_renderParam.get());
      // A setting made while Opacity Only overrides the integrator is the user's value, which
      // comes back after it
      const bool opacityOnly = node == scene->integrator && _renderParam->ReleaseOpacityOnly();
      if (node == scene->background && socket->name == "transparent") {
        // An empty value goes back to the default the lights pick
        if (value.IsEmpty()) {
          _renderParam->SetBackgroundTransparent(std::nullopt);
        }
        else {
          SetNodeValue(node, *socket, value);
          _renderParam->SetBackgroundTransparent(scene->background->get_transparent());
        }
      }
      else if (node == scene->integrator && socket->name == "motion_blur") {
        // The render pass sets the socket, as its default follows the camera's shutter
        if (value.IsEmpty()) {
          _renderParam->SetMotionBlur(std::nullopt);
        }
        else {
          _renderParam->SetMotionBlur(
              VtValue::Cast<bool>(value).GetWithDefault(scene->integrator->get_motion_blur()));
        }
      }
      else if (node == scene->background && socket->name == "lightgroup") {
        // An empty value goes back to the dome light's group
        if (value.IsEmpty()) {
          _renderParam->SetBackgroundLightgroup(std::nullopt);
        }
        else {
          SetNodeValue(node, *socket, value);
          _renderParam->SetBackgroundLightgroup(scene->background->get_lightgroup());
        }
      }
      else {
        SetNodeValue(node, *socket, value);
      }
      if (opacityOnly) {
        _renderParam->SetOpacityOnly(true);
      }
      if (node == scene->integrator) {
        scene->integrator->tag_update(scene, Integrator::UPDATE_NONE);
      }
      ++_settingsVersion;
    }
  }
}

VtValue HdCyclesDelegate::GetRenderSetting(const TfToken &key) const
{
  Scene *const scene = _renderParam->session->scene.get();
  Session *const session = _renderParam->session;

  if (key == HdCyclesRenderSettingsTokens->stageMetersPerUnit) {
    return VtValue(_renderParam->GetStageMetersPerUnit());
  }
  if (key == HdCyclesRenderSettingsTokens->device) {
    return VtValue(TfToken(Device::string_from_type(session->params.device.type)));
  }
  if (key == HdCyclesRenderSettingsTokens->threads) {
    return VtValue(session->params.threads);
  }
  if (key == HdCyclesRenderSettingsTokens->timeLimit) {
    return VtValue(session->params.time_limit);
  }
  if (key == HdCyclesRenderSettingsTokens->samples) {
    return VtValue(session->params.samples);
  }
  if (key == HdCyclesRenderSettingsTokens->sampleOffset) {
    return VtValue((session->params.use_sample_subset) ? session->params.sample_subset_offset : 0);
  }
  if (key == HdCyclesRenderSettingsTokens->subdivisionSurfaces) {
    return VtValue(_renderParam->subdivision.enabled);
  }
  if (key == HdCyclesRenderSettingsTokens->dicingRate) {
    return VtValue(_renderParam->subdivision.dicingRate);
  }
  if (key == HdCyclesRenderSettingsTokens->maxSubdivisionLevel) {
    return VtValue(_renderParam->subdivision.maxLevel);
  }
  if (key == HdCyclesRenderSettingsTokens->adaptiveSpace) {
    return VtValue(TfToken(_renderParam->subdivision.objectSpace ? "object" : "pixel"));
  }
  if (key == HdCyclesRenderSettingsTokens->dicingCamera) {
    return VtValue(_renderParam->subdivision.dicingCamera.GetString());
  }
  if (key == HdCyclesRenderSettingsTokens->matchLightLevels) {
    return VtValue(_renderParam->matchLightLevels);
  }

  Node *node = nullptr;
  if (const SocketType *socket = FindSettingSocket(scene, key.GetString(), &node)) {
    if (node == scene->integrator) {
      // The value set, not the one Opacity Only holds the integrator at
      VtValue userValue = _renderParam->GetOpacityOnlyUserValue(socket->name.string());
      if (!userValue.IsEmpty()) {
        return userValue;
      }
    }
    return GetNodeValue(node, *socket);
  }

  return VtValue();
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

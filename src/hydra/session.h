/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "kernel/types.h"
#include "util/param.h"
#include "util/thread.h"

#include <pxr/base/vt/dictionary.h>
#include <pxr/imaging/hd/renderDelegate.h>
#include <pxr/usd/sdf/path.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* The AOV that turns deep output on. Its render buffer holds the flattened deep image, and its
 * GetResource() the per-pixel samples, a Natron::HydraDeepBuffer (natron/HydraDeepBuffer.h), once
 * the render has converged. */
inline const PXR_NS::TfToken &HdCyclesDeepAovToken()
{
  static const PXR_NS::TfToken token("cycles:deep");
  return token;
}

struct SceneLock {
  SceneLock(const PXR_NS::HdRenderParam *renderParam);
  ~SceneLock();

  CCL_NS::Scene *scene;

 private:
  CCL_NS::thread_scoped_lock sceneLock;
};

/* Whether meshes are subdivided by their subdivision scheme, and how finely. A mesh's constant
 * primvars "cycles:dicing_rate" (a multiplier on dicingRate) and "cycles:max_level" override
 * these per mesh. */
struct HdCyclesSubdivisionSettings {
  bool enabled = false;
  float dicingRate = 1.0f;
  int maxLevel = 12;
  bool objectSpace = false;
  /* Empty for the render camera. */
  PXR_NS::SdfPath dicingCamera;

  bool operator==(const HdCyclesSubdivisionSettings &other) const = default;
};

/* The Cycles pass an AOV name renders: a standard Hydra AOV, a `cycles:<pass>` pass, a
 * `cycles:lightgroup:<name>` light group, or a `primvars:<name>` primvar written by every
 * material. type is PASS_NONE for a name the delegate does not render. */
struct HdCyclesAovPass {
  CCL_NS::PassType type = CCL_NS::PASS_NONE;
  CCL_NS::ustring lightgroup;
  CCL_NS::ustring primvar;
  int channels = 0;
};

HdCyclesAovPass HdCyclesPassForAov(const PXR_NS::TfToken &aovName);

/* Every standard and `cycles:<pass>` AOV name the delegate renders, in checklist order. Light
 * groups and primvars are named by the scene, so they are not listed. */
const PXR_NS::TfTokenVector &HdCyclesAovNames();

class HdCyclesSession final : public PXR_NS::HdRenderParam {
 public:
  HdCyclesSession(CCL_NS::Session *session_, const bool keep_nodes);
  HdCyclesSession(const CCL_NS::SessionParams &params);
  ~HdCyclesSession() override;

  void UpdateScene();

  /* An explicit background transparency, which wins over the default UpdateScene() picks from
   * the lights; nullopt goes back to that default. The caller holds the scene lock. */
  void SetBackgroundTransparent(std::optional<bool> transparent);

  /* An explicit background light group, which wins over the dome light's group UpdateScene()
   * picks; nullopt goes back to that group. The caller holds the scene lock. */
  void SetBackgroundLightgroup(std::optional<CCL_NS::ustring> lightgroup);

  double GetStageMetersPerUnit() const
  {
    return _stageMetersPerUnit;
  }

  void SetStageMetersPerUnit(const double stageMetersPerUnit)
  {
    _stageMetersPerUnit = stageMetersPerUnit;
  }

  /* An explicit integrator motion blur setting, which wins over turning it on whenever the
   * camera's shutter is open; nullopt goes back to that default. */
  std::optional<bool> GetMotionBlur() const
  {
    return _motionBlur;
  }

  void SetMotionBlur(std::optional<bool> motionBlur)
  {
    _motionBlur = motionBlur;
  }

  /* The shutter interval, in time codes from the current frame, that geometry is sampled over
   * for motion blur: closed (open == close) when motion blur is off. Set by the render pass
   * between syncs, so rprims syncing in parallel read it unlocked. */
  float GetMotionShutterOpen() const
  {
    return _motionShutterOpen;
  }

  float GetMotionShutterClose() const
  {
    return _motionShutterClose;
  }

  /* Whether the interval changed. */
  bool SetMotionShutter(const float open, const float close)
  {
    if (open == _motionShutterOpen && close == _motionShutterClose) {
      return false;
    }
    _motionShutterOpen = open;
    _motionShutterClose = close;
    return true;
  }

  PXR_NS::HdRenderPassAovBinding GetDisplayAovBinding() const
  {
    const CCL_NS::thread_scoped_lock lock(_aovMutex);
    return _displayAovBinding;
  }

  void SetDisplayAovBinding(const PXR_NS::HdRenderPassAovBinding &aovBinding)
  {
    const CCL_NS::thread_scoped_lock lock(_aovMutex);
    _displayAovBinding = aovBinding;
  }

  PXR_NS::HdRenderPassAovBindingVector GetAovBindings() const
  {
    const CCL_NS::thread_scoped_lock lock(_aovMutex);
    return _aovBindings;
  }

  /* The output driver writes into the bound render buffers on the Cycles session thread while
   * Hydra syncs or finalizes them, so it holds this lock for a whole tile write. Nothing may be
   * called back into this session's AOV accessors while it is held, as the mutex is not
   * recursive. */
  CCL_NS::thread_scoped_lock LockAovBindings() const
  {
    return CCL_NS::thread_scoped_lock(_aovMutex);
  }

  const PXR_NS::HdRenderPassAovBindingVector &GetAovBindingsLocked() const
  {
    return _aovBindings;
  }

  const PXR_NS::HdRenderPassAovBinding &GetDisplayAovBindingLocked() const
  {
    return _displayAovBinding;
  }

  /* Returns whether the primvars geometry exports changed, which needs every material and
   * geometry synced again: Hydra syncs them only when the scene changes. */
  bool SyncAovBindings(const PXR_NS::HdRenderPassAovBindingVector &aovBindings);

  /* An Opacity Only deep output traces camera paths through transparency alone, at a fixed
   * sample count: the integrator's max_bounce, use_direct_light, use_denoise and
   * use_adaptive_sampling are overridden while the bindings ask for it, and the values set before
   * come back when they no longer do. The caller holds the scene lock. */
  void SetOpacityOnly(bool opacityOnly);

  /* Puts back the values Opacity Only overrides, true when it was overriding them; a setting
   * changes between this and SetOpacityOnly(true), which overrides them again. The caller holds
   * the scene lock. */
  bool ReleaseOpacityOnly();

  /* The value set for an integrator socket Opacity Only overrides while it does, else empty. */
  PXR_NS::VtValue GetOpacityOnlyUserValue(const std::string &socketName) const;

  /* The primvars the requested AOVs read. The caller holds the scene lock. */
  const std::vector<CCL_NS::ustring> &GetPrimvarAovs() const
  {
    return _primvarAovs;
  }

  /* Whether geometry exports a primvar for the requested AOVs, though no shader reads it: a
   * primvar AOV's, or the texture coordinates of a uv pass. The caller holds the scene lock. */
  bool AovsNeedPrimvar(CCL_NS::ustring name, CCL_NS::AttributeStandard std) const;

  void RemoveAovBinding(PXR_NS::HdRenderBuffer *renderBuffer);

  /* What the session could not take of a material's network (a node type, parameter, value or
   * connection it does not know), replacing what that material had; none forgets the material.
   * Materials hold the session const: this is a report to the host, not scene state. */
  void SetMaterialRejections(const PXR_NS::SdfPath &material,
                             const std::vector<std::string> &rejections) const
  {
    const CCL_NS::thread_scoped_lock lock(_rejectionsMutex);
    if (rejections.empty()) {
      _materialRejections.erase(material);
    }
    else {
      _materialRejections[material] = rejections;
    }
  }

  /* Each material with rejections, by path, and its rejections as a std::vector<std::string>. */
  PXR_NS::VtDictionary GetMaterialRejections() const
  {
    const CCL_NS::thread_scoped_lock lock(_rejectionsMutex);
    PXR_NS::VtDictionary ret;
    for (const auto &material : _materialRejections) {
      ret[material.first.GetString()] = PXR_NS::VtValue(material.second);
    }
    return ret;
  }

  CCL_NS::Session *session;
  bool keep_nodes;

  /* The latest of the session's resets whose render has reached the render buffers, and the
   * latest whose render finished into them: a render cut short by a reset may still write them,
   * and mark them converged, after the reset was asked for. */
  std::atomic<uint64_t> resetsWritten{0};
  std::atomic<uint64_t> resetsConverged{0};

  /* Set outside Hydra's sync, read by the meshes during it. subdivisionVersion counts the
   * changes that need every subdivided mesh's topology synced again. */
  HdCyclesSubdivisionSettings subdivision;
  unsigned int subdivisionVersion = 0;
  /* Scales the lights to the radiance UsdLux gives them, which Cycles' own units overshoot.
   * lightLevelsVersion counts the changes that need every light's parameters synced again. */
  bool matchLightLevels = true;
  unsigned int lightLevelsVersion = 0;

 private:
  const bool _ownCyclesSession;
  double _stageMetersPerUnit = 0.01;
  mutable CCL_NS::thread_mutex _aovMutex;
  PXR_NS::HdRenderPassAovBindingVector _aovBindings;
  PXR_NS::HdRenderPassAovBinding _displayAovBinding;
  std::vector<CCL_NS::ustring> _primvarAovs;
  bool _uvPass = false;
  std::optional<bool> _backgroundTransparent;
  std::optional<CCL_NS::ustring> _backgroundLightgroup;
  /* The integrator values set before Opacity Only overrode them (SetOpacityOnly). */
  struct OpacityOnlyUserValues {
    int maxBounce = 0;
    bool useDirectLight = true;
    bool useDenoise = false;
    bool useAdaptiveSampling = false;
  };
  std::optional<OpacityOnlyUserValues> _opacityOnlyUserValues;
  bool _defaultBackgroundTransparent = false;
  std::optional<bool> _motionBlur;
  float _motionShutterOpen = 0.0f;
  float _motionShutterClose = 0.0f;
  mutable CCL_NS::thread_mutex _rejectionsMutex;
  mutable std::map<PXR_NS::SdfPath, std::vector<std::string>> _materialRejections;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

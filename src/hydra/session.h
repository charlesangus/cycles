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
#include <set>
#include <string>
#include <unordered_map>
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

/* What the session's latest reset was asked to render, taken as the render pass asked for it. A
 * client that checks a converged frame against its own request reads it from the render stats. */
struct HdCyclesResetRecord {
  uint64_t reset = 0;
  float motionShutterOpen = 0.0f;
  float motionShutterClose = 0.0f;
  bool motionBlur = false;
  /* The rate the volumes carrying velocity scaled it by, or the scene's when none does. */
  double timeCodesPerSecond = 0.0;
  /* Volumes whose velocity field is bound and was not found absent or failed to load: a grid
   * that is not there is reported as such, not as a volume that did not move. */
  int volumesWithVelocityField = 0;
  int volumesWithMotion = 0;
};

class HdCyclesSession final : public PXR_NS::HdRenderParam {
 public:
  HdCyclesSession(CCL_NS::Session *session_, const bool keep_nodes);
  HdCyclesSession(const CCL_NS::SessionParams &params);
  ~HdCyclesSession() override;

  void UpdateScene();

  /* The light linking categories of the prims in the scene, from which UpdateScene() gives every
   * object its light and shadow sets: a set stands for a combination of categories, so it takes
   * all the prims to choose them. The caller holds the scene lock. */

  /* The categories a light illuminates and casts shadows from, empty for all geometry. */
  void SetLightLinks(const PXR_NS::SdfPath &light,
                     CCL_NS::Object *object,
                     const PXR_NS::TfToken &lightLink,
                     const PXR_NS::TfToken &shadowLink);

  void RemoveLightLinks(const PXR_NS::SdfPath &light);

  /* The categories all the instances of a geometry are in, and those each is in besides, empty
   * when there are none. `instances` is read at every update until the geometry is removed. */
  void SetGeometryCategories(const PXR_NS::SdfPath &geometry,
                             const std::vector<CCL_NS::Object *> &instances,
                             PXR_NS::TfTokenVector categories,
                             std::vector<PXR_NS::TfTokenVector> instanceCategories);

  void RemoveGeometryCategories(const PXR_NS::SdfPath &geometry);

  /* Whether a geometry is a mesh or volume light. Such a light is emissive geometry and no light
   * object, yet it keeps UpdateScene() from lighting the scene with the default background as a
   * scene without lights is. The caller holds the scene lock. */
  void SetGeometryLight(const PXR_NS::SdfPath &geometry, bool isLight);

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

  HdCyclesResetRecord GetResetRecord() const
  {
    const CCL_NS::thread_scoped_lock lock(_recordMutex);
    return _resetRecord;
  }

  void SetResetRecord(const HdCyclesResetRecord &record)
  {
    const CCL_NS::thread_scoped_lock lock(_recordMutex);
    _resetRecord = record;
  }

  /* A field's grid is read as it syncs but only known to render once the image manager loaded it
   * on the session thread, so each sync begins a load whose outcome arrives later. Outcomes of a
   * load a later sync replaced are dropped. */
  uint64_t BeginFieldLoad(const PXR_NS::SdfPath &field);

  /* A failure is a read that went wrong; an absence is a file or grid that is not there, which
   * renders the volume without the grid as its data says, and is not read again. Both empty is a
   * grid that loaded. */
  void EndFieldLoad(const PXR_NS::SdfPath &field,
                    uint64_t load,
                    const std::string &failure,
                    const std::string &absence);

  void ForgetField(const PXR_NS::SdfPath &field);

  /* "<field path>: <failure>" for each field whose latest load failed. */
  std::vector<std::string> GetFieldLoadFailures() const;

  /* "<field path>: <absence>" for each field whose latest load found no file or no grid. */
  std::vector<std::string> GetFieldsAbsent() const;

  /* Whether the field's latest load failed or found nothing to read. */
  bool FieldMissing(const PXR_NS::SdfPath &field) const;

  /* "<field path>: <failure>" for each failure a later load of its field recovered from, since
   * the session began. */
  std::vector<std::string> GetFieldLoadFailuresRecovered() const;

  /* The fields due to be read again, which are then no longer due. */
  PXR_NS::SdfPathVector TakeFieldRetries();

  /* Ends the retries of fields taken that nothing could dirty: their failure stands. */
  void EndFieldRetries(const PXR_NS::SdfPathVector &fields);

  /* Called once a render pass. A field taken for a retry syncs at the next pass; one that has not
   * begun a load a few passes on never will, and its failure stands rather than holding back
   * convergence for good. */
  void CountFieldRetryPass();

  /* "<grid name>:<count>" fails the first <count> reads of grids of that name in this session, as
   * a read may fail under load. Set before the fields sync, on the thread that syncs them. */
  void SetTestFieldLoadFailures(const std::string &spec);

  /* Whether the test spec fails this read of a grid of that name. */
  bool TestFieldLoadFails(const std::string &gridName);

  /* Whether a failed field is due to be read again or is being read again: a frame converged
   * before then lacks its grid. */
  bool FieldRetryPending() const;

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
  void UpdateLightLinking();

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

  mutable CCL_NS::thread_mutex _recordMutex;
  HdCyclesResetRecord _resetRecord;

  struct FieldLoad {
    uint64_t load = 0;
    bool loading = false;
    std::string failure;
    std::string absence;
    int failedLoads = 0;
    bool retryDue = false;
    bool retrying = false;
    int retryPasses = 0;
  };
  mutable CCL_NS::thread_mutex _fieldMutex;
  uint64_t _fieldLoads = 0;
  std::map<PXR_NS::SdfPath, FieldLoad> _fieldLoadsByPath;
  std::vector<std::string> _fieldLoadFailuresRecovered;
  std::string _testFieldLoadFailures;
  int _testFieldLoadsFailed = 0;

  struct LightLinks {
    CCL_NS::Object *object = nullptr;
    PXR_NS::TfToken lightLink;
    PXR_NS::TfToken shadowLink;
  };
  struct GeometryCategories {
    const std::vector<CCL_NS::Object *> *instances = nullptr;
    size_t numInstances = 0;
    PXR_NS::TfTokenVector categories;
    std::vector<PXR_NS::TfTokenVector> instanceCategories;
  };
  std::map<PXR_NS::SdfPath, LightLinks> _lightLinks;
  std::unordered_map<PXR_NS::SdfPath, GeometryCategories, PXR_NS::SdfPath::Hash>
      _geometryCategories;
  std::set<PXR_NS::SdfPath> _geometryLights;
  bool _lightLinkingChanged = false;
  /* Whether objects may hold sets other than the defaults. */
  bool _lightLinkingApplied = false;
  /* The number of combinations last warned about, 0 when they fit. */
  size_t _lightLinkOverflow = 0;
  size_t _shadowLinkOverflow = 0;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

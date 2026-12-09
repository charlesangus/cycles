/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/gf/vec2f.h>
#include <pxr/imaging/hd/camera.h>
#include <pxr/imaging/hd/changeTracker.h>
#include <pxr/imaging/hd/renderPass.h>
#include <pxr/usd/sdf/path.h>

#include <array>
#include <atomic>
#include <unordered_map>

HDCYCLES_NAMESPACE_OPEN_SCOPE

struct HdCyclesResetRecord;

class HdCyclesRenderPass final : public PXR_NS::HdRenderPass {
 public:
  HdCyclesRenderPass(PXR_NS::HdRenderIndex *index,
                     const PXR_NS::HdRprimCollection &collection,
                     HdCyclesSession *renderParam);
  ~HdCyclesRenderPass() override;

  bool IsConverged() const override;

 private:
  void ResetConverged();

  /* Rebuilds every material's AOV outputs and exports every geometry's primvars again, which
   * Hydra syncs only when the scene changes, not when the requested AOVs do. */
  void SyncAovOutputs(CCL_NS::Scene *scene);

  void _Execute(const PXR_NS::HdRenderPassStateSharedPtr &renderPassState,
                const PXR_NS::TfTokenVector &renderTags) override;

  void _MarkCollectionDirty() override;

  void _Sync() override;

  /* The frame-relative interval rprims sample motion over: closed without motion blur. */
  PXR_NS::GfVec2f MotionShutter(const PXR_NS::HdCamera *camera) const;
  /* Turns the integrator's motion blur on or off for rendering through the camera, and returns
   * whether it is on. */
  bool SetMotionBlur(CCL_NS::Scene *scene, const PXR_NS::HdCamera *camera) const;
  /* What the reset just asked for renders. The caller holds the scene lock. */
  HdCyclesResetRecord ResetRecord(bool motionBlur) const;

  /* Dirties the rprims _Sync or _Execute found stale, and returns whether there were any. */
  bool ResyncRprims();

  using PixelSizes = std::array<float, 9>;
  void UpdatePixelDicing(CCL_NS::Scene *scene, CCL_NS::Camera *dicingCamera);
  static bool MeasurePixelSizes(CCL_NS::Camera *dicingCamera,
                                const CCL_NS::Mesh &mesh,
                                PixelSizes &sizes);

  HdCyclesSession *_renderParam;
  unsigned int _lastSettingsVersion = 0;
  unsigned int _lastSubdivisionVersion = 0;
  /* A volume reads its velocity only with motion blur on, hence its fields too. */
  static constexpr PXR_NS::HdDirtyBits kSampledBits = PXR_NS::HdChangeTracker::DirtyTransform |
                                                      PXR_NS::HdChangeTracker::DirtyPoints |
                                                      PXR_NS::HdChangeTracker::DirtyVolumeField;
  /* Whether a _Sync has run, so that rprims may have synced under the previous settings. */
  bool _synced = false;
  PXR_NS::HdDirtyBits _resyncBits = PXR_NS::HdChangeTracker::Clean;
  bool _resyncMeshTopology = false;
  /* Whether rprims were dirtied to sync again and have not since been rendered by a reset of
   * their own: the render of before may still finish, and must not count as converged. */
  std::atomic_bool _resyncPending = false;
  unsigned int _lastLightLevelsVersion = 0;
  PXR_NS::SdfPath _warnedDicingCamera;
  PXR_NS::SdfPath _primaryCamera;
  PXR_NS::SdfPath _renderCamera;
  bool _followPrimaryCamera = true;
  /* What pixel-space dicing last saw of the dicing camera: its matrix, view plane, full size,
   * type, field of view and near clip. */
  std::array<float, 21> _lastDicingView = {};
  /* The pixel sizes each mesh diced in pixel space was last diced at. */
  std::unordered_map<const CCL_NS::Mesh *, PixelSizes> _dicedPixelSizes;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

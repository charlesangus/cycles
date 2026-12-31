/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/util.h"
#include "kernel/types.h"
#include "util/param.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/imaging/hd/rprim.h>
#include <pxr/imaging/hd/sceneIndex.h>

PXR_NAMESPACE_OPEN_SCOPE
class HdRenderIndex;
PXR_NAMESPACE_CLOSE_SCOPE

#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Geometry whose exported primvars the requested AOVs decide. */
class HdCyclesPrimvarSync {
 public:
  virtual ~HdCyclesPrimvarSync() = default;

  /* Exports the primvars again from the render index's scene, after the primvars the session's
   * AOVs need changed. The caller holds the scene lock. */
  virtual void SyncAovPrimvars(const PXR_NS::HdRenderIndex &renderIndex) = 0;
};

template<typename Base, typename CyclesBase>
class HdCyclesGeometry : public Base, public HdCyclesPrimvarSync {
 public:
  HdCyclesGeometry(const PXR_NS::SdfPath &rprimId);

  void SyncAovPrimvars(const PXR_NS::HdRenderIndex &renderIndex) override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits,
            const PXR_NS::TfToken &reprToken) override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

 protected:
  void _InitRepr(const PXR_NS::TfToken &reprToken, PXR_NS::HdDirtyBits *dirtyBits) override;

  PXR_NS::HdDirtyBits _PropagateDirtyBits(PXR_NS::HdDirtyBits bits) const override;

  virtual void Populate(PXR_NS::HdSceneDelegate *sceneDelegate,
                        PXR_NS::HdDirtyBits dirtyBits,
                        bool &rebuild) = 0;

  virtual void PopulatePrimvars(const PXR_NS::HdSceneIndexPrim & /*prim*/) {}

  /* Whether a primvar is exported: a shader of the geometry reads it, or a requested AOV does. */
  bool NeedsPrimvar(CCL_NS::ustring name, CCL_NS::AttributeStandard std) const;

  /* The object colour every instance takes: a constant displayColor, else the default grey. */
  void SetDisplayColor(const CCL_NS::float3 &color);

  static CCL_NS::float3 DefaultDisplayColor();

  CyclesBase *_geom = nullptr;
  std::vector<CCL_NS::Object *> _instances;

  /* The shutter interval this sync samples motion over, from the render param. */
  float _shutterOpen = 0.0f;
  float _shutterClose = 0.0f;

 private:
  void Initialize(PXR_NS::HdRenderParam *renderParam);

  void InitializeInstance(const int index);

  void PopulateLightgroup(const PXR_NS::HdContainerDataSourceHandle &primDs);

  void ApplyObjectSettings(CCL_NS::Object *instance) const;

  void ApplyDisplayColor(bool force);

  const HdCyclesSession *_session = nullptr;
  PXR_NS::GfMatrix4d _geomTransform;
  /* The transform at evenly spaced times over the shutter, empty when it does not move. */
  std::vector<PXR_NS::GfMatrix4d> _geomMotion;
  CCL_NS::ustring _lightgroup;
  HdCyclesObjectSettings _objectSettings;
  CCL_NS::float3 _displayColor;
  bool _displayColorChanged = false;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

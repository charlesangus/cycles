/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include "util/types_float3.h"

#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/imaging/hd/sceneIndex.h>

#include <optional>
#include <string>

PXR_NAMESPACE_OPEN_SCOPE
class HdRenderIndex;
PXR_NAMESPACE_CLOSE_SCOPE

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* The colour, intensity and exposure of a light container, multiplied: the radiance UsdLux gives
 * the light before any normalization. */
CCL_NS::float3 HdCyclesLightRadiance(const PXR_NS::HdContainerDataSourceHandle &lightContainer);

/* The colour temperature a light container enables, or none. */
std::optional<float> HdCyclesLightColorTemperature(
    const PXR_NS::HdContainerDataSourceHandle &lightContainer);

/* The light group of a prim: its light input `inputs:cycles:lightgroup`, else its primvar
 * `primvars:cycles:lightgroup`. Empty when it has neither. */
std::string HdCyclesLightgroup(const PXR_NS::HdContainerDataSourceHandle &primDs);

class HdCyclesLight final : public PXR_NS::HdLight {
 public:
  HdCyclesLight(const PXR_NS::SdfPath &sprimId, const PXR_NS::TfToken &lightType);
  ~HdCyclesLight() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits) override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

  /* Applies the session's light levels from the light's prim as it is now. */
  void SyncLevels(PXR_NS::HdRenderIndex *renderIndex, PXR_NS::HdRenderParam *renderParam);

 private:
  void Initialize(PXR_NS::HdRenderParam *renderParam);

  void SyncPrim(const PXR_NS::HdSceneIndexPrim &prim,
                PXR_NS::HdRenderParam *renderParam,
                PXR_NS::HdDirtyBits dirtyBits);

  void PopulateShaderGraph(const PXR_NS::HdContainerDataSourceHandle &lightContainer,
                           bool matchLightLevels);

  CCL_NS::Object *_object = nullptr;
  CCL_NS::Light *_light = nullptr;
  PXR_NS::TfToken _lightType;
  bool _warnedDomeLinks = false;
  /* The dome strength lives in its background shader; the light itself keeps unit strength. */
  CCL_NS::float3 _domeStrength = CCL_NS::make_float3(1.0f);
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

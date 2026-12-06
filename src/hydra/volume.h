/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/geometry.h"

#include <pxr/imaging/hd/volume.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesVolume final : public HdCyclesGeometry<PXR_NS::HdVolume, CCL_NS::Volume> {
 public:
  HdCyclesVolume(const PXR_NS::SdfPath &rprimId);
  ~HdCyclesVolume() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  /* Whether a field binds the volume's velocity, whether or not motion blur reads it. */
  bool HasVelocityField() const
  {
    return _velocityField;
  }

  /* Whether the Cycles volume moves by its velocity. The caller holds the scene lock. */
  bool CarriesMotion() const;

  /* The rate the velocity scale was worked out at, as the volume last synced. */
  double GetVelocityTimeCodesPerSecond() const
  {
    return _velocityTimeCodesPerSecond;
  }

 private:
  void Populate(PXR_NS::HdSceneDelegate *sceneDelegate,
                PXR_NS::HdDirtyBits dirtyBits,
                bool &rebuild) override;

  bool _velocityField = false;
  double _velocityTimeCodesPerSecond = 0.0;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

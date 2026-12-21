/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/vt/array.h>
#include <pxr/imaging/hd/instancer.h>
#include <pxr/imaging/hd/sceneIndex.h>

#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesInstancer final : public PXR_NS::HdInstancer {
 public:
  HdCyclesInstancer(PXR_NS::HdSceneDelegate *delegate, const PXR_NS::SdfPath &instancerId);
  ~HdCyclesInstancer() override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits) override;

  PXR_NS::VtMatrix4dArray ComputeInstanceTransforms(const PXR_NS::SdfPath &prototypeId);

  /* The light linking categories of each instance ComputeInstanceTransforms() returns, in its
   * order: those of the outermost native instance it is in. Empty when none has any, and under an
   * outermost point instancer, whose categories AppendCategories() gives.
   *
   * An instancer inside a prototype has a path no link can name, which "everything except the
   * outer instance" matches, so its own categories would light what the link excludes. */
  std::vector<PXR_NS::TfTokenVector> ComputeInstanceCategories(
      const PXR_NS::SdfPath &prototypeId) const;

  /* Appends the categories all the instances are in: those of the outermost instancer, which has
   * some when it is a point instancer. */
  void AppendCategories(PXR_NS::TfTokenVector &categories) const;

 private:
  HdCyclesInstancer *GetParentInstancer(const PXR_NS::HdSceneIndexPrim &prim) const;

  void SyncPrimvars();

  PXR_NS::VtVec3fArray _translate;
  PXR_NS::VtVec4fArray _rotate;
  PXR_NS::VtVec3fArray _scale;
  PXR_NS::VtMatrix4dArray _instanceTransform;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

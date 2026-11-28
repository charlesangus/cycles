/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/tf/token.h>
#include <pxr/imaging/hd/sceneIndex.h>
#include <pxr/imaging/hd/types.h>

PXR_NAMESPACE_OPEN_SCOPE
class HdRenderIndex;
PXR_NAMESPACE_CLOSE_SCOPE

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Passes its input through, so that MarkRprimsDirty can dirty the rprims of the render index it
 * feeds. Rprims sample their motion over a shutter and dice under subdivision settings that are
 * Cycles' own rather than the scene's, so no scene change resyncs them when those change, and
 * under a scene index the change tracker rejects dirtying rprims directly. */
PXR_NS::HdSceneIndexBaseRefPtr NewResyncSceneIndex(
    const PXR_NS::HdSceneIndexBaseRefPtr &inputSceneIndex);

/* Dirties bits on every rprim of index, or on those of primType only, by a notice from the scene
 * index NewResyncSceneIndex made for it. Never during SyncAll, which Hydra does not let a scene
 * index notice interrupt. */
void MarkRprimsDirty(PXR_NS::HdRenderIndex *index,
                     PXR_NS::HdDirtyBits bits,
                     const PXR_NS::TfToken &primType = PXR_NS::TfToken());

HDCYCLES_NAMESPACE_CLOSE_SCOPE

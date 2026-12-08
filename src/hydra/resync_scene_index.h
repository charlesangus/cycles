/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/tf/token.h>
#include <pxr/imaging/hd/sceneIndex.h>
#include <pxr/imaging/hd/types.h>
#include <pxr/usd/sdf/path.h>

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

/* Dirties bits on every rprim of index, by a notice from the scene index NewResyncSceneIndex made
 * for it. The bits must mean the same to every rprim type, as those of a shutter change do. Never
 * during SyncAll, which Hydra does not let a scene index notice interrupt. */
void MarkRprimsDirty(PXR_NS::HdRenderIndex *index, PXR_NS::HdDirtyBits bits);

/* Dirties the topology of the meshes of index that have a subdivision scheme, the only rprims
 * Cycles' subdivision settings change, the same way and with the same restriction. */
void MarkSubdivisionMeshesDirty(PXR_NS::HdRenderIndex *index);

/* The fields sync again, reading their grids anew, and the volumes bind what they read. Returns
 * the fields it dirtied: none without the resync scene index. */
PXR_NS::SdfPathVector MarkFieldsDirty(PXR_NS::HdRenderIndex *index,
                                      const PXR_NS::SdfPathVector &fields);

HDCYCLES_NAMESPACE_CLOSE_SCOPE

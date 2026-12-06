/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/resync_scene_index.h"

#include <pxr/base/tf/diagnostic.h>
#include <pxr/imaging/hd/changeTracker.h>
#include <pxr/imaging/hd/dirtyBitsTranslator.h>
#include <pxr/imaging/hd/field.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/meshSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/pxOsd/tokens.h>

#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

TF_DECLARE_REF_PTRS(ResyncSceneIndex);

class ResyncSceneIndex final : public HdSingleInputFilteringSceneIndexBase {
 public:
  static ResyncSceneIndexRefPtr New(const HdSceneIndexBaseRefPtr &input)
  {
    return TfCreateRefPtr(new ResyncSceneIndex(input));
  }

  HdSceneIndexPrim GetPrim(const SdfPath &primPath) const override
  {
    return _GetInputSceneIndex()->GetPrim(primPath);
  }

  SdfPathVector GetChildPrimPaths(const SdfPath &primPath) const override
  {
    return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
  }

  void DirtyPrims(const HdSceneIndexObserver::DirtiedPrimEntries &entries)
  {
    _SendPrimsDirtied(entries);
  }

 private:
  ResyncSceneIndex(const HdSceneIndexBaseRefPtr &input)
      : HdSingleInputFilteringSceneIndexBase(input)
  {
    SetDisplayName("HdCycles: resync Cycles rprims");
  }

  void _PrimsAdded(const HdSceneIndexBase & /*sender*/,
                   const HdSceneIndexObserver::AddedPrimEntries &entries) override
  {
    _SendPrimsAdded(entries);
  }

  void _PrimsRemoved(const HdSceneIndexBase & /*sender*/,
                     const HdSceneIndexObserver::RemovedPrimEntries &entries) override
  {
    _SendPrimsRemoved(entries);
  }

  void _PrimsDirtied(const HdSceneIndexBase & /*sender*/,
                     const HdSceneIndexObserver::DirtiedPrimEntries &entries) override
  {
    _SendPrimsDirtied(entries);
  }
};

/* The scene index the plugin appended for Cycles, among those that sceneIndex filters. */
ResyncSceneIndex *FindResyncSceneIndex(const HdSceneIndexBaseRefPtr &sceneIndex)
{
  std::vector<HdSceneIndexBaseRefPtr> pending = {sceneIndex};
  while (!pending.empty()) {
    const HdSceneIndexBaseRefPtr current = pending.back();
    pending.pop_back();
    if (auto *const resync = dynamic_cast<ResyncSceneIndex *>(get_pointer(current))) {
      return resync;
    }
    if (auto *const filtering = dynamic_cast<HdFilteringSceneIndexBase *>(get_pointer(current))) {
      for (const HdSceneIndexBaseRefPtr &input : filtering->GetInputScenes()) {
        pending.push_back(input);
      }
    }
  }
  return nullptr;
}

ResyncSceneIndex *FindResyncSceneIndex(HdRenderIndex *index)
{
  const HdSceneIndexBaseRefPtr terminal = index->GetTerminalSceneIndex();
  if (!terminal) {
    return nullptr;
  }
  ResyncSceneIndex *const resync = FindResyncSceneIndex(terminal);
  TF_VERIFY(resync, "No Cycles resync scene index feeds the render index");
  return resync;
}

/* Matches the mesh sync, which takes a mesh with no scheme as having none. */
bool HasSubdivisionScheme(const HdSceneIndexPrim &prim)
{
  if (prim.primType != HdPrimTypeTokens->mesh) {
    return false;
  }
  const HdTokenDataSourceHandle ds =
      HdMeshSchema::GetFromParent(prim.dataSource).GetSubdivisionScheme();
  return ds && ds->GetTypedValue(0.0f) != PxOsdOpenSubdivTokens->none;
}

}  // namespace

HdSceneIndexBaseRefPtr NewResyncSceneIndex(const HdSceneIndexBaseRefPtr &inputSceneIndex)
{
  return ResyncSceneIndex::New(inputSceneIndex);
}

/* The bits translate to locators that, for the shutter's, depend on no prim type, and the notice
 * translates them back by the type the render index has for each rprim. */
void MarkRprimsDirty(HdRenderIndex *index, const HdDirtyBits bits)
{
  ResyncSceneIndex *const resync = FindResyncSceneIndex(index);
  if (!resync) {
    return;
  }
  HdDataSourceLocatorSet locators;
  HdDirtyBitsTranslator::RprimDirtyBitsToLocatorSet(TfToken(), bits, &locators);
  if (locators.IsEmpty()) {
    return;
  }
  HdSceneIndexObserver::DirtiedPrimEntries entries;
  for (const SdfPath &id : index->GetRprimIds()) {
    entries.emplace_back(id, locators);
  }
  resync->DirtyPrims(entries);
  return dirtied;
}

void MarkSubdivisionMeshesDirty(HdRenderIndex *index)
{
  ResyncSceneIndex *const resync = FindResyncSceneIndex(index);
  if (!resync) {
    return;
  }
  HdDataSourceLocatorSet locators;
  HdDirtyBitsTranslator::RprimDirtyBitsToLocatorSet(
      HdPrimTypeTokens->mesh, HdChangeTracker::DirtyTopology, &locators);
  const HdSceneIndexBaseRefPtr terminal = index->GetTerminalSceneIndex();
  HdSceneIndexObserver::DirtiedPrimEntries entries;
  for (const SdfPath &id : index->GetRprimIds()) {
    if (HasSubdivisionScheme(terminal->GetPrim(id))) {
      entries.emplace_back(id, locators);
    }
  }
  resync->DirtyPrims(entries);
  return dirtied;
}

SdfPathVector MarkFieldsDirty(HdRenderIndex *index, const SdfPathVector &fields)
{
  SdfPathVector dirtied;
  ResyncSceneIndex *const resync = FindResyncSceneIndex(index);
  if (!resync || fields.empty()) {
    return dirtied;
  }
  const HdSceneIndexBaseRefPtr terminal = index->GetTerminalSceneIndex();
  HdSceneIndexObserver::DirtiedPrimEntries entries;
  for (const SdfPath &id : fields) {
    HdDataSourceLocatorSet locators;
    HdDirtyBitsTranslator::BprimDirtyBitsToLocatorSet(
        terminal->GetPrim(id).primType, HdField::DirtyParams, &locators);
    if (!locators.IsEmpty()) {
      entries.emplace_back(id, locators);
      dirtied.push_back(id);
    }
  }
  if (dirtied.empty()) {
    return dirtied;
  }
  HdDataSourceLocatorSet volumeLocators;
  HdDirtyBitsTranslator::RprimDirtyBitsToLocatorSet(
      HdPrimTypeTokens->volume, HdChangeTracker::DirtyVolumeField, &volumeLocators);
  for (const SdfPath &id : index->GetRprimIds()) {
    if (terminal->GetPrim(id).primType == HdPrimTypeTokens->volume) {
      entries.emplace_back(id, volumeLocators);
    }
  }
  resync->DirtyPrims(entries);
  return dirtied;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

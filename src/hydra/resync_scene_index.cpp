/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/resync_scene_index.h"

#include <pxr/base/tf/diagnostic.h>
#include <pxr/imaging/hd/dirtyBitsTranslator.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/renderIndex.h>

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

}  // namespace

HdSceneIndexBaseRefPtr NewResyncSceneIndex(const HdSceneIndexBaseRefPtr &inputSceneIndex)
{
  return ResyncSceneIndex::New(inputSceneIndex);
}

void MarkRprimsDirty(HdRenderIndex *index, const HdDirtyBits bits, const TfToken &primType)
{
  const HdSceneIndexBaseRefPtr terminal = index->GetTerminalSceneIndex();
  if (!terminal) {
    return;
  }
  ResyncSceneIndex *const resync = FindResyncSceneIndex(terminal);
  if (!TF_VERIFY(resync, "No Cycles resync scene index feeds the render index")) {
    return;
  }

  /* The bits mean what they do to the change tracker: the locators they translate to depend on
   * the prim type, and translate back to them as the notice reaches the render index. */
  HdSceneIndexObserver::DirtiedPrimEntries entries;
  for (const SdfPath &id : index->GetRprimIds()) {
    const TfToken type = terminal->GetPrim(id).primType;
    if (type.IsEmpty() || (!primType.IsEmpty() && type != primType)) {
      continue;
    }
    HdDataSourceLocatorSet locators;
    HdDirtyBitsTranslator::RprimDirtyBitsToLocatorSet(type, bits, &locators);
    if (!locators.IsEmpty()) {
      entries.emplace_back(id, locators);
    }
  }
  if (!entries.empty()) {
    resync->DirtyPrims(entries);
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

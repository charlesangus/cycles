/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/dependency_scene_index.h"

#include <pxr/base/tf/staticTokens.h>
#include <pxr/imaging/hd/dependenciesSchema.h>
#include <pxr/imaging/hd/dependencySchema.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/mapContainerDataSource.h>
#include <pxr/imaging/hd/materialBindingSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/volumeFieldBindingSchema.h>
#include <pxr/imaging/hd/volumeFieldSchema.h>

#include <algorithm>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
  (cycles_volumeFieldBindingToDependency)
  (cycles_lightToPrimvars)
  (cycles_lightToDependency)
  (cycles_materialToPrimvars)
  (cycles_materialBindingsToDependency)
  ((cyclesLightPrimvar, "__cyclesLight"))
);
// clang-format on

namespace {

HdDataSourceBaseHandle FieldDependency(const HdDataSourceBaseHandle &pathDs)
{
  static const HdLocatorDataSourceHandle dependedOn =
      HdRetainedTypedSampledDataSource<HdDataSourceLocator>::New(
          HdVolumeFieldSchema::GetDefaultLocator());
  static const HdLocatorDataSourceHandle affected =
      HdRetainedTypedSampledDataSource<HdDataSourceLocator>::New(
          HdVolumeFieldBindingSchema::GetDefaultLocator());

  return HdDependencySchema::Builder()
      .SetDependedOnPrimPath(HdPathDataSource::Cast(pathDs))
      .SetDependedOnDataSourceLocator(dependedOn)
      .SetAffectedDataSourceLocator(affected)
      .Build();
}

/* The forwarding scene index only recomputes a prim's dependencies when its __dependencies are
 * dirtied, so rebinding a volume to other fields has to dirty them. */
HdContainerDataSourceHandle BindingDependency()
{
  static const HdLocatorDataSourceHandle dependedOn =
      HdRetainedTypedSampledDataSource<HdDataSourceLocator>::New(
          HdVolumeFieldBindingSchema::GetDefaultLocator());
  static const HdLocatorDataSourceHandle affected =
      HdRetainedTypedSampledDataSource<HdDataSourceLocator>::New(
          HdDependenciesSchema::GetDefaultLocator());
  static const HdContainerDataSourceHandle dependency = HdRetainedContainerDataSource::New(
      _tokens->cycles_volumeFieldBindingToDependency,
      HdDependencySchema::Builder()
          .SetDependedOnDataSourceLocator(dependedOn)
          .SetAffectedDataSourceLocator(affected)
          .Build());
  return dependency;
}

HdLocatorDataSourceHandle LocatorDataSource(const HdDataSourceLocator &locator)
{
  return HdRetainedTypedSampledDataSource<HdDataSourceLocator>::New(locator);
}

/* Hydra maps no change of the light container to an rprim dirty bit, so a geometry light learns of
 * edits to its light inputs, or to the material it rewrites, through a primvar of its own. Naming
 * a single primvar keeps the points and normals from resyncing with it. */
const HdLocatorDataSourceHandle &LightPrimvarLocator()
{
  static const HdLocatorDataSourceHandle locator = LocatorDataSource(
      HdPrimvarsSchema::GetDefaultLocator().Append(_tokens->cyclesLightPrimvar));
  return locator;
}

HdContainerDataSourceHandle LightDependencies(const HdContainerDataSourceHandle &primDs)
{
  static const HdContainerDataSourceHandle selfDependencies = [] {
    const HdLocatorDataSourceHandle light = LocatorDataSource(HdLightSchema::GetDefaultLocator());
    const HdLocatorDataSourceHandle dependencies = LocatorDataSource(
        HdDependenciesSchema::GetDefaultLocator());
    const HdLocatorDataSourceHandle bindings = LocatorDataSource(
        HdMaterialBindingsSchema::GetDefaultLocator());
    return HdRetainedContainerDataSource::New(
        _tokens->cycles_lightToPrimvars,
        HdDependencySchema::Builder()
            .SetDependedOnDataSourceLocator(light)
            .SetAffectedDataSourceLocator(LightPrimvarLocator())
            .Build(),
        /* Whether the prim is a light decides whether its material is depended on. */
        _tokens->cycles_lightToDependency,
        HdDependencySchema::Builder()
            .SetDependedOnDataSourceLocator(light)
            .SetAffectedDataSourceLocator(dependencies)
            .Build(),
        _tokens->cycles_materialBindingsToDependency,
        HdDependencySchema::Builder()
            .SetDependedOnDataSourceLocator(bindings)
            .SetAffectedDataSourceLocator(dependencies)
            .Build());
  }();

  const HdContainerDataSourceHandle lightDs = HdLightSchema::GetFromParent(primDs).GetContainer();
  const auto isLight = HdBoolDataSource::Cast(lightDs ? lightDs->Get(HdTokens->isLight) : nullptr);
  if (!isLight || !isLight->GetTypedValue(0.0f)) {
    return selfDependencies;
  }

  const HdPathDataSourceHandle materialPath =
      HdMaterialBindingsSchema::GetFromParent(primDs).GetMaterialBinding().GetPath();
  if (!materialPath) {
    return selfDependencies;
  }

  static const HdLocatorDataSourceHandle material = LocatorDataSource(
      HdMaterialSchema::GetDefaultLocator());
  return HdOverlayContainerDataSource::New(
      selfDependencies,
      HdRetainedContainerDataSource::New(_tokens->cycles_materialToPrimvars,
                                         HdDependencySchema::Builder()
                                             .SetDependedOnPrimPath(materialPath)
                                             .SetDependedOnDataSourceLocator(material)
                                             .SetAffectedDataSourceLocator(LightPrimvarLocator())
                                             .Build()));
}

class GeometryPrimDataSource final : public HdContainerDataSource {
 public:
  HD_DECLARE_DATASOURCE(GeometryPrimDataSource);

  TfTokenVector GetNames() override
  {
    TfTokenVector names = _input->GetNames();
    if (std::find(names.begin(), names.end(), HdDependenciesSchema::GetSchemaToken()) ==
        names.end())
    {
      names.push_back(HdDependenciesSchema::GetSchemaToken());
    }
    return names;
  }

  HdDataSourceBaseHandle Get(const TfToken &name) override
  {
    if (name != HdDependenciesSchema::GetSchemaToken()) {
      return _input->Get(name);
    }

    std::vector<HdContainerDataSourceHandle> dependencies = {
        HdDependenciesSchema::GetFromParent(_input).GetContainer(), LightDependencies(_input)};
    if (_volume) {
      dependencies.push_back(HdMapContainerDataSource::New(
          FieldDependency, HdVolumeFieldBindingSchema::GetFromParent(_input).GetContainer()));
      dependencies.push_back(BindingDependency());
    }
    return HdOverlayContainerDataSource::New(dependencies.size(), dependencies.data());
  }

 private:
  GeometryPrimDataSource(const HdContainerDataSourceHandle &input, const bool volume)
      : _input(input), _volume(volume)
  {
  }

  const HdContainerDataSourceHandle _input;
  const bool _volume;
};

TF_DECLARE_REF_PTRS(DependencySceneIndex);

class DependencySceneIndex final : public HdSingleInputFilteringSceneIndexBase {
 public:
  static DependencySceneIndexRefPtr New(const HdSceneIndexBaseRefPtr &input)
  {
    return TfCreateRefPtr(new DependencySceneIndex(input));
  }

  HdSceneIndexPrim GetPrim(const SdfPath &primPath) const override
  {
    HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
    if (prim.dataSource &&
        (prim.primType == HdPrimTypeTokens->volume || prim.primType == HdPrimTypeTokens->mesh))
    {
      prim.dataSource = GeometryPrimDataSource::New(prim.dataSource,
                                                    prim.primType == HdPrimTypeTokens->volume);
    }
    return prim;
  }

  SdfPathVector GetChildPrimPaths(const SdfPath &primPath) const override
  {
    return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
  }

 private:
  DependencySceneIndex(const HdSceneIndexBaseRefPtr &input)
      : HdSingleInputFilteringSceneIndexBase(input)
  {
    SetDisplayName("HdCycles: declare Cycles dependencies");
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

}  // namespace

HdSceneIndexBaseRefPtr NewDependencySceneIndex(const HdSceneIndexBaseRefPtr &inputSceneIndex)
{
  return DependencySceneIndex::New(inputSceneIndex);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/instancer.h"
#include "hydra/util.h"

#include <pxr/base/gf/quatd.h>
#include <pxr/base/gf/quatf.h>
#include <pxr/base/gf/quath.h>
#include <pxr/imaging/hd/categoriesSchema.h>
#include <pxr/imaging/hd/instanceCategoriesSchema.h>
#include <pxr/imaging/hd/instancedBySchema.h>
#include <pxr/imaging/hd/instancerTopologySchema.h>
#include <pxr/imaging/hd/primvarSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/xformSchema.h>

#include <algorithm>

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdCyclesInstancer::HdCyclesInstancer(HdSceneDelegate *delegate, const SdfPath &instancerId)
    : HdInstancer(delegate, instancerId)
{
}

HdCyclesInstancer::~HdCyclesInstancer() = default;

void HdCyclesInstancer::Sync(HdSceneDelegate *sceneDelegate,
                             HdRenderParam * /*renderParam*/,
                             HdDirtyBits *dirtyBits)
{
  _UpdateInstancer(sceneDelegate, dirtyBits);

  if (HdChangeTracker::IsAnyPrimvarDirty(*dirtyBits, GetId())) {
    SyncPrimvars();
  }
}

void HdCyclesInstancer::SyncPrimvars()
{
  HdSceneDelegate *const sceneDelegate = GetDelegate();
  const SdfPath &id = GetId();
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
  HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);

  auto read_array_primvar = [&](const TfToken &name, auto &out) {
    using T = std::remove_reference_t<decltype(out)>;
    if (HdPrimvarSchema pv = primvars.GetPrimvar(name)) {
      if (auto valueDs = pv.GetPrimvarValue()) {
        const VtValue v = valueDs->GetValue(0.0f);
        if (v.IsHolding<T>()) {
          out = v.UncheckedGet<T>();
        }
      }
    }
  };

  read_array_primvar(HdInstancerTokens->instanceTranslations, _translate);
  read_array_primvar(HdInstancerTokens->instanceScales, _scale);
  read_array_primvar(HdInstancerTokens->instanceTransforms, _instanceTransform);

  /* Accept different array types for quaternions. */
  if (HdPrimvarSchema pv = primvars.GetPrimvar(HdInstancerTokens->instanceRotations)) {
    if (auto valueDs = pv.GetPrimvarValue()) {
      const VtValue v = valueDs->GetValue(0.0f);
      if (v.IsHolding<VtVec4fArray>()) {
        _rotate = v.UncheckedGet<VtVec4fArray>();
      }
      else if (v.IsHolding<VtQuatfArray>()) {
        const VtQuatfArray &src = v.UncheckedGet<VtQuatfArray>();
        _rotate.clear();
        _rotate.reserve(src.size());
        for (const GfQuatf &q : src) {
          const GfVec3f &im = q.GetImaginary();
          _rotate.push_back(GfVec4f(q.GetReal(), im[0], im[1], im[2]));
        }
      }
      else if (v.IsHolding<VtQuathArray>()) {
        const VtQuathArray &src = v.UncheckedGet<VtQuathArray>();
        _rotate.clear();
        _rotate.reserve(src.size());
        for (const GfQuath &q : src) {
          const GfVec3h &im = q.GetImaginary();
          _rotate.push_back(GfVec4f(q.GetReal(), im[0], im[1], im[2]));
        }
      }
    }
  }

  sceneDelegate->GetRenderIndex().GetChangeTracker().MarkInstancerClean(id);
}

VtMatrix4dArray HdCyclesInstancer::ComputeInstanceTransforms(const SdfPath &prototypeId)
{
  HdSceneDelegate *const sceneDelegate = GetDelegate();
  const SdfPath &id = GetId();
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);

  HdInstancerTopologySchema topology = HdInstancerTopologySchema::GetFromParent(prim.dataSource);
  const VtIntArray instanceIndices = topology ?
                                         topology.ComputeInstanceIndicesForProto(prototypeId) :
                                         VtIntArray();

  GfMatrix4d instanceTransform(1.0);
  if (auto matrixDs = HdXformSchema::GetFromParent(prim.dataSource).GetMatrix()) {
    instanceTransform = matrixDs->GetTypedValue(0.0f);
  }

  VtMatrix4dArray transforms;
  transforms.reserve(instanceIndices.size());

  /* HdInstancer's order in row vectors: instanceTransforms * scale * rotate * translate * xform */
  for (const int index : instanceIndices) {
    GfMatrix4d transform(1.0);

    if (index < _instanceTransform.size()) {
      transform = _instanceTransform[index];
    }

    if (index < _scale.size()) {
      GfMatrix4d scaleMat(1);
      scaleMat.SetScale(_scale[index]);
      transform *= scaleMat;
    }

    if (index < _rotate.size()) {
      GfMatrix4d rotateMat(1);
      const GfVec4f &quat = _rotate[index];
      rotateMat.SetRotate(GfQuatd(quat[0], quat[1], quat[2], quat[3]));
      transform *= rotateMat;
    }

    if (index < _translate.size()) {
      GfMatrix4d translateMat(1);
      translateMat.SetTranslate(_translate[index]);
      transform *= translateMat;
    }

    transform *= instanceTransform;

    transforms.push_back(transform);
  }

  /* Recurse into the parent instancer. */
  VtMatrix4dArray resultTransforms;

  if (HdCyclesInstancer *const parentInstancer = GetParentInstancer(prim)) {
    /* This level's transform applies first, then each parent instance's. */
    for (const GfMatrix4d &parentTransform : parentInstancer->ComputeInstanceTransforms(id)) {
      for (const GfMatrix4d &localTransform : transforms) {
        resultTransforms.push_back(localTransform * parentTransform);
      }
    }
    return resultTransforms;
  }

  return transforms;
}

HdCyclesInstancer *HdCyclesInstancer::GetParentInstancer(const HdSceneIndexPrim &prim) const
{
  HdInstancedBySchema instancedBy = HdInstancedBySchema::GetFromParent(prim.dataSource);
  SdfPath parentId;
  if (auto pathsDs = instancedBy.GetPaths()) {
    const VtArray<SdfPath> parentPaths = pathsDs->GetTypedValue(0.0f);
    if (!parentPaths.empty()) {
      parentId = parentPaths.front();
    }
  }
  if (parentId.IsEmpty()) {
    parentId = GetParentId();
  }
  if (parentId.IsEmpty()) {
    return nullptr;
  }

  return static_cast<HdCyclesInstancer *>(GetDelegate()->GetRenderIndex().GetInstancer(parentId));
}

std::vector<TfTokenVector> HdCyclesInstancer::ComputeInstanceCategories(
    const SdfPath &prototypeId) const
{
  const HdSceneIndexPrim prim = GetPrim(GetDelegate(), GetId());
  HdCyclesInstancer *const parentInstancer = GetParentInstancer(prim);

  std::vector<TfTokenVector> parentCategories;
  if (parentInstancer) {
    parentCategories = parentInstancer->ComputeInstanceCategories(GetId());
  }

  HdVectorDataSourceHandle categoriesDs;
  if (HdInstanceCategoriesSchema schema = HdInstanceCategoriesSchema::GetFromParent(
          prim.dataSource))
  {
    categoriesDs = schema.GetCategoriesValues();
  }
  if (!categoriesDs && parentCategories.empty()) {
    return {};
  }

  HdInstancerTopologySchema topology = HdInstancerTopologySchema::GetFromParent(prim.dataSource);
  const VtIntArray instanceIndices = topology ?
                                         topology.ComputeInstanceIndicesForProto(prototypeId) :
                                         VtIntArray();

  std::vector<TfTokenVector> categories(instanceIndices.size());
  bool haveCategories = false;
  if (categoriesDs) {
    const size_t numElements = categoriesDs->GetNumElements();
    for (size_t i = 0; i < instanceIndices.size(); ++i) {
      const int index = instanceIndices[i];
      if (index < 0 || size_t(index) >= numElements) {
        continue;
      }
      HdCategoriesSchema schema(
          HdContainerDataSource::Cast(categoriesDs->GetElement(size_t(index))));
      const VtArray<TfToken> names = schema.GetIncludedCategoryNames();
      categories[i].assign(names.begin(), names.end());
      haveCategories |= !names.empty();
    }
  }

  if (parentCategories.empty()) {
    if (!haveCategories) {
      return {};
    }
    if (!parentInstancer) {
      return categories;
    }
    parentCategories.resize(parentInstancer->ComputeInstanceTransforms(GetId()).size());
  }

  std::vector<TfTokenVector> resultCategories;
  resultCategories.reserve(parentCategories.size() * categories.size());
  for (const TfTokenVector &parent : parentCategories) {
    for (const TfTokenVector &local : categories) {
      TfTokenVector &result = resultCategories.emplace_back(local);
      result.insert(result.end(), parent.begin(), parent.end());
    }
  }
  return resultCategories;
}

void HdCyclesInstancer::AppendCategories(TfTokenVector &categories) const
{
  const HdSceneIndexPrim prim = GetPrim(GetDelegate(), GetId());

  const VtArray<TfToken> names =
      HdCategoriesSchema::GetFromParent(prim.dataSource).GetIncludedCategoryNames();
  categories.insert(categories.end(), names.begin(), names.end());

  if (const HdCyclesInstancer *const parentInstancer = GetParentInstancer(prim)) {
    parentInstancer->AppendCategories(categories);
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

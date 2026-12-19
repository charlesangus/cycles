/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/util.h"
#include "scene/attribute.h"
#include "scene/geometry.h"

#include <algorithm>

#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/vt/array.h>
#include <pxr/base/vt/types.h>
#include <pxr/imaging/hd/primvarSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/sceneGlobalsSchema.h>
#include <pxr/imaging/hd/tokens.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdSceneIndexPrim GetPrim(HdSceneDelegate *delegate, const SdfPath &id)
{
  if (!delegate) {
    return {};
  }
  HdSceneIndexBaseRefPtr si = delegate->GetRenderIndex().GetTerminalSceneIndex();
  if (!si) {
    return {};
  }
  return si->GetPrim(id);
}

std::vector<float> MotionSampleTimes(const HdSampledDataSourceHandle &ds,
                                     const float shutterOpen,
                                     const float shutterClose)
{
  std::vector<float> times;
  if (!ds || !(shutterOpen < shutterClose)) {
    return times;
  }
  std::vector<float> contributing;
  if (!ds->GetContributingSampleTimesForInterval(shutterOpen, shutterClose, &contributing) ||
      contributing.empty())
  {
    return times;
  }
  size_t steps = std::max<size_t>(contributing.size(), 3) | 1;
  steps = std::min<size_t>(steps, Geometry::MAX_MOTION_STEPS);
  times.resize(steps);
  for (size_t i = 0; i < steps; ++i) {
    times[i] = shutterOpen + (shutterClose - shutterOpen) * float(i) / float(steps - 1);
  }
  return times;
}

void PopulatePointMotion(Geometry *geom,
                         Attribute *attr_P,
                         const HdPrimvarsSchema &primvars,
                         const size_t numPoints,
                         const float shutterOpen,
                         const float shutterClose)
{
  const HdSampledDataSourceHandle ds =
      primvars ? primvars.GetPrimvar(HdTokens->points).GetPrimvarValue() : nullptr;
  std::vector<VtVec3fArray> samples;
  for (const float time : MotionSampleTimes(ds, shutterOpen, shutterClose)) {
    const VtValue value = ds->GetValue(time);
    if (!value.IsHolding<VtVec3fArray>() || value.UncheckedGet<VtVec3fArray>().size() < numPoints)
    {
      samples.clear();
      break;
    }
    samples.push_back(value.UncheckedGet<VtVec3fArray>());
  }
  const bool moves = std::any_of(samples.begin(), samples.end(), [&](const VtVec3fArray &step) {
    return step != samples.front();
  });

  geom->set_use_motion_blur(moves);
  geom->set_motion_steps(moves ? uint(samples.size()) : 0);
  if (!moves) {
    attr_P->remove_motion();
    return;
  }
  attr_P->add_motion(geom);
  const int numSteps = int(samples.size());
  for (int step = 0; step < numSteps; ++step) {
    std::copy_n(
        reinterpret_cast<const packed_float3 *>(samples[step].data()),
        numPoints,
        attr_P->data_for_write<packed_float3>(attr_P->time_step_to_attr_step(step, numSteps)));
  }
}

double GetTimeCodesPerSecond(HdSceneDelegate *delegate)
{
  if (!delegate) {
    return 24.0;
  }
  return GetTimeCodesPerSecond(delegate->GetRenderIndex());
}

double GetTimeCodesPerSecond(const HdRenderIndex &index)
{
  const double fallback = 24.0;
  HdSceneIndexBaseRefPtr si = index.GetTerminalSceneIndex();
  if (!si) {
    return fallback;
  }
  if (auto ds = HdSceneGlobalsSchema::GetFromSceneIndex(si).GetTimeCodesPerSecond()) {
    const double timeCodesPerSecond = ds->GetTypedValue(0.0f);
    if (timeCodesPerSecond > 0.0) {
      return timeCodesPerSecond;
    }
  }
  return fallback;
}

std::string LightgroupName(const VtValue &value)
{
  if (value.IsHolding<std::string>()) {
    return value.UncheckedGet<std::string>();
  }
  if (value.IsHolding<TfToken>()) {
    return value.UncheckedGet<TfToken>().GetString();
  }
  if (value.IsHolding<VtStringArray>() && value.GetArraySize() == 1) {
    return value.UncheckedGet<VtStringArray>()[0];
  }
  if (value.IsHolding<VtTokenArray>() && value.GetArraySize() == 1) {
    return value.UncheckedGet<VtTokenArray>()[0].GetString();
  }
  return std::string();
}

VtValue ReadPrimvar(const HdPrimvarsSchema &primvars, const TfToken &name)
{
  if (!primvars) {
    return {};
  }
  HdSampledDataSourceHandle ds = primvars.GetPrimvar(name).GetPrimvarValue();
  return ds ? ds->GetValue(0.0f) : VtValue();
}

HdInterpolation ReadPrimvarInterpolation(const HdPrimvarsSchema &primvars, const TfToken &name)
{
  if (!primvars) {
    return HdInterpolationCount;
  }
  HdTokenDataSourceHandle ds = primvars.GetPrimvar(name).GetInterpolation();
  if (!ds) {
    return HdInterpolationCount;
  }
  const TfToken token = ds->GetTypedValue(0.0f);
  if (token == HdPrimvarSchemaTokens->constant) {
    return HdInterpolationConstant;
  }
  if (token == HdPrimvarSchemaTokens->uniform) {
    return HdInterpolationUniform;
  }
  if (token == HdPrimvarSchemaTokens->varying) {
    return HdInterpolationVarying;
  }
  if (token == HdPrimvarSchemaTokens->vertex) {
    return HdInterpolationVertex;
  }
  if (token == HdPrimvarSchemaTokens->faceVarying) {
    return HdInterpolationFaceVarying;
  }
  if (token == HdPrimvarSchemaTokens->instance) {
    return HdInterpolationInstance;
  }
  return HdInterpolationCount;
}

TfToken ReadPrimvarRole(const HdPrimvarsSchema &primvars, const TfToken &name)
{
  if (!primvars) {
    return {};
  }
  HdTokenDataSourceHandle ds = primvars.GetPrimvar(name).GetRole();
  return ds ? ds->GetTypedValue(0.0f) : TfToken();
}

TfTokenVector PrimvarNamesAtInterpolation(const HdPrimvarsSchema &primvars,
                                          HdInterpolation interpolation)
{
  TfTokenVector result;
  if (!primvars) {
    return result;
  }
  for (const TfToken &name : primvars.GetPrimvarNames()) {
    if (ReadPrimvarInterpolation(primvars, name) == interpolation) {
      result.push_back(name);
    }
  }
  return result;
}

std::optional<double> ConstantNumber(const VtValue &value)
{
  if (value.IsHolding<float>()) {
    return value.UncheckedGet<float>();
  }
  if (value.IsHolding<double>()) {
    return value.UncheckedGet<double>();
  }
  if (value.IsHolding<int>()) {
    return value.UncheckedGet<int>();
  }
  if (value.IsHolding<VtFloatArray>() && value.GetArraySize() == 1) {
    return value.UncheckedGet<VtFloatArray>()[0];
  }
  if (value.IsHolding<VtDoubleArray>() && value.GetArraySize() == 1) {
    return value.UncheckedGet<VtDoubleArray>()[0];
  }
  if (value.IsHolding<VtIntArray>() && value.GetArraySize() == 1) {
    return value.UncheckedGet<VtIntArray>()[0];
  }
  return std::nullopt;
}

std::optional<bool> ConstantBool(const VtValue &value)
{
  if (value.IsHolding<bool>()) {
    return value.UncheckedGet<bool>();
  }
  if (value.IsHolding<VtBoolArray>() && value.GetArraySize() == 1) {
    return value.UncheckedGet<VtBoolArray>()[0];
  }
  if (const std::optional<double> number = ConstantNumber(value)) {
    return *number != 0.0;
  }
  return std::nullopt;
}

HdCyclesObjectSettings ReadObjectSettings(const HdPrimvarsSchema &primvars)
{
  struct VisibilityPrimvar {
    TfToken name;
    uint32_t bits;
  };
  static const VisibilityPrimvar visibilityPrimvars[] = {
      {TfToken("cycles:object:visibility:camera", TfToken::Immortal), PATH_RAY_VISIBILITY_CAMERA},
      {TfToken("cycles:object:visibility:shadow", TfToken::Immortal), PATH_RAY_VISIBILITY_SHADOW},
      {TfToken("cycles:object:visibility:diffuse", TfToken::Immortal),
       PATH_RAY_VISIBILITY_DIFFUSE},
      {TfToken("cycles:object:visibility:glossy", TfToken::Immortal), PATH_RAY_VISIBILITY_GLOSSY},
      {TfToken("cycles:object:visibility:transmission", TfToken::Immortal),
       PATH_RAY_VISIBILITY_TRANSMIT},
      {TfToken("cycles:object:visibility:scatter", TfToken::Immortal),
       PATH_RAY_VISIBILITY_VOLUME_SCATTER},
  };
  static const TfToken useHoldout("cycles:object:use_holdout", TfToken::Immortal);
  static const TfToken isShadowCatcher("cycles:object:is_shadow_catcher", TfToken::Immortal);
  static const TfToken isCausticsCaster("cycles:object:is_caustics_caster", TfToken::Immortal);
  static const TfToken isCausticsReceiver("cycles:object:is_caustics_receiver", TfToken::Immortal);
  static const TfToken shadingOffset("cycles:object:shadow_terminator_shading_offset",
                                     TfToken::Immortal);
  static const TfToken geometryOffset("cycles:object:shadow_terminator_geometry_offset",
                                      TfToken::Immortal);
  static const TfToken useMotionBlur("cycles:geometry:use_motion_blur", TfToken::Immortal);

  HdCyclesObjectSettings settings;
  if (!primvars) {
    return settings;
  }

  for (const VisibilityPrimvar &primvar : visibilityPrimvars) {
    if (ConstantBool(ReadPrimvar(primvars, primvar.name)) == false) {
      settings.visibility &= ~primvar.bits;
    }
  }

  settings.useHoldout = ConstantBool(ReadPrimvar(primvars, useHoldout));
  settings.isShadowCatcher = ConstantBool(ReadPrimvar(primvars, isShadowCatcher));
  settings.isCausticsCaster = ConstantBool(ReadPrimvar(primvars, isCausticsCaster));
  settings.isCausticsReceiver = ConstantBool(ReadPrimvar(primvars, isCausticsReceiver));

  if (const std::optional<double> offset = ConstantNumber(ReadPrimvar(primvars, shadingOffset))) {
    settings.shadowTerminatorShadingOffset = static_cast<float>(*offset);
  }
  if (const std::optional<double> offset = ConstantNumber(ReadPrimvar(primvars, geometryOffset))) {
    settings.shadowTerminatorGeometryOffset = static_cast<float>(*offset);
  }

  settings.useMotionBlur = ConstantBool(ReadPrimvar(primvars, useMotionBlur)).value_or(true);
  return settings;
}

void ApplyPrimvars(AttributeSet &attributes,
                   const ustring &name,
                   VtValue value,
                   AttributeElement elem,
                   AttributeStandard std)
{
  /* A constant primvar authored as a scalar arrives unwrapped, and its array size of 0 would
   * leave the attribute unwritten. */
  if (value.IsHolding<float>()) {
    value = VtValue(VtFloatArray(1, value.UncheckedGet<float>()));
  }
  else if (value.IsHolding<GfVec2f>()) {
    value = VtValue(VtVec2fArray(1, value.UncheckedGet<GfVec2f>()));
  }
  else if (value.IsHolding<GfVec3f>()) {
    value = VtValue(VtVec3fArray(1, value.UncheckedGet<GfVec3f>()));
  }
  else if (value.IsHolding<GfVec4f>()) {
    value = VtValue(VtVec4fArray(1, value.UncheckedGet<GfVec4f>()));
  }

  const void *data = HdGetValueData(value);
  size_t size = value.GetArraySize();

  const HdType valueType = HdGetValueTupleType(value).type;

  TypeDesc attrType = CCL_NS::TypeUnknown;
  switch (valueType) {
    case HdTypeFloat:
      attrType = CCL_NS::TypeFloat;
      size *= sizeof(float);
      break;
    case HdTypeFloatVec2:
      attrType = CCL_NS::TypeFloat2;
      size *= sizeof(float2);
      static_assert(sizeof(GfVec2f) == sizeof(float2));
      break;
    case HdTypeFloatVec3: {
      const auto &valueData = value.Get<VtVec3fArray>();

      if (elem & ATTR_ELEMENT_IS_NORMAL) {
        attrType = CCL_NS::TypeNormal;
        size = valueData.size() * sizeof(packed_normal);

        VtArray<packed_normal> valueConverted;
        valueConverted.reserve(valueData.size());
        for (const GfVec3f &vec : valueData) {
          valueConverted.push_back(packed_normal(make_float3(vec[0], vec[1], vec[2])));
        }
        data = valueConverted.data();
        value = std::move(valueConverted);
      }
      else {
        attrType = CCL_NS::TypeVector;
        size = valueData.size() * sizeof(float3);
        // The Cycles "float3" data type is padded to "float4", so need to convert the array
        VtArray<float3> valueConverted;
        valueConverted.reserve(valueData.size());
        for (const GfVec3f &vec : valueData) {
          valueConverted.push_back(make_float3(vec[0], vec[1], vec[2]));
        }
        data = valueConverted.data();
        value = std::move(valueConverted);
      }
      break;
    }
    case HdTypeFloatVec4:
      attrType = CCL_NS::TypeFloat4;
      size *= sizeof(float4);
      static_assert(sizeof(GfVec4f) == sizeof(float4));
      break;
    default:
      TF_WARN("Unsupported attribute type %d", static_cast<int>(valueType));
      return;
  }

  Attribute *const attr = attributes.add(name, attrType, elem);
  attr->std = std;

  assert(size == attr->data_sizeof() * attr->size);
  std::memcpy(attr->data_for_write(), data, size);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

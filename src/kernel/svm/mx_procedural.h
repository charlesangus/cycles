/* SPDX-FileCopyrightText: 2026 Natron contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/svm/mx_noise.h"
#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"

CCL_NAMESPACE_BEGIN

/* MaterialX noise2d/3d, fractal2d/3d and cellnoise2d/3d. Mirrors the genglsl implementations in
 * MaterialX 1.39.5 (libraries/stdlib/genglsl/mx_noise*.glsl, mx_fractal*.glsl,
 * mx_cellnoise*.glsl). The result is a float4 whose first output_type channels are used: float
 * is x, vector2 is xy, vector3 (and color3) is xyz and vector4 (and color4) is xyzw. */

ccl_device_noinline void svm_node_mx_noise(ccl_private float *ccl_restrict stack,
                                           const ccl_global SVMNodeMxNoise &ccl_restrict node)
{
  const float3 coord = stack_load(stack, node.coord);
  const float3 amp3 = stack_load(stack, node.amplitude);
  const float amp_w = stack_load(stack, node.amplitude_w);
  const float4 amplitude = make_float4(amp3.x, amp3.y, amp3.z, amp_w);
  const bool is_3d = (node.dimensions == 3);
  const float2 p2 = make_float2(coord.x, coord.y);
  const float3 p3 = coord;

  float4 result = make_float4(0.0f, 0.0f, 0.0f, 0.0f);

  if (node.function == NODE_MX_FUNC_CELLNOISE) {
    result.x = is_3d ? mx_cell_noise_float(p3) : mx_cell_noise_float(p2);
  }
  else if (node.function == NODE_MX_FUNC_NOISE) {
    const float pivot = stack_load(stack, node.pivot);
    switch (node.output_type) {
      case NODE_MX_OUT_FLOAT: {
        const float value = is_3d ? mx_perlin_noise_float(p3) : mx_perlin_noise_float(p2);
        result.x = value * amplitude.x + pivot;
        break;
      }
      case NODE_MX_OUT_VECTOR2: {
        const float3 value = is_3d ? mx_perlin_noise_vec3(p3) : mx_perlin_noise_vec3(p2);
        result.x = value.x * amplitude.x + pivot;
        result.y = value.y * amplitude.y + pivot;
        break;
      }
      case NODE_MX_OUT_VECTOR3: {
        const float3 value = is_3d ? mx_perlin_noise_vec3(p3) : mx_perlin_noise_vec3(p2);
        result.x = value.x * amplitude.x + pivot;
        result.y = value.y * amplitude.y + pivot;
        result.z = value.z * amplitude.z + pivot;
        break;
      }
      case NODE_MX_OUT_VECTOR4: {
        const float3 xyz = is_3d ? mx_perlin_noise_vec3(p3) : mx_perlin_noise_vec3(p2);
        const float w = is_3d ? mx_perlin_noise_float(p3 + make_float3(19.0f, 73.0f, 29.0f)) :
                                mx_perlin_noise_float(p2 + make_float2(19.0f, 73.0f));
        result.x = xyz.x * amplitude.x + pivot;
        result.y = xyz.y * amplitude.y + pivot;
        result.z = xyz.z * amplitude.z + pivot;
        result.w = w * amplitude.w + pivot;
        break;
      }
    }
  }
  else {
    const int octaves = stack_load(stack, node.octaves);
    const float lacunarity = stack_load(stack, node.lacunarity);
    const float diminish = stack_load(stack, node.diminish);
    switch (node.output_type) {
      case NODE_MX_OUT_FLOAT: {
        const float value = is_3d ? mx_fractal3d_noise_float(p3, octaves, lacunarity, diminish) :
                                    mx_fractal2d_noise_float(p2, octaves, lacunarity, diminish);
        result.x = value * amplitude.x;
        break;
      }
      case NODE_MX_OUT_VECTOR2: {
        const float2 value = is_3d ? mx_fractal3d_noise_vec2(p3, octaves, lacunarity, diminish) :
                                     mx_fractal2d_noise_vec2(p2, octaves, lacunarity, diminish);
        result.x = value.x * amplitude.x;
        result.y = value.y * amplitude.y;
        break;
      }
      case NODE_MX_OUT_VECTOR3: {
        const float3 value = is_3d ? mx_fractal3d_noise_vec3(p3, octaves, lacunarity, diminish) :
                                     mx_fractal2d_noise_vec3(p2, octaves, lacunarity, diminish);
        result.x = value.x * amplitude.x;
        result.y = value.y * amplitude.y;
        result.z = value.z * amplitude.z;
        break;
      }
      case NODE_MX_OUT_VECTOR4: {
        const float4 value = is_3d ? mx_fractal3d_noise_vec4(p3, octaves, lacunarity, diminish) :
                                     mx_fractal2d_noise_vec4(p2, octaves, lacunarity, diminish);
        result.x = value.x * amplitude.x;
        result.y = value.y * amplitude.y;
        result.z = value.z * amplitude.z;
        result.w = value.w * amplitude.w;
        break;
      }
    }
  }

  if (stack_valid(node.value_offset)) {
    stack_store_float(stack, node.value_offset, result.x);
  }
  if (stack_valid(node.vector_offset)) {
    stack_store_float3(stack, node.vector_offset, make_float3(result.x, result.y, result.z));
  }
  if (stack_valid(node.w_offset)) {
    stack_store_float(stack, node.w_offset, result.w);
  }
}

/* MaterialX worleynoise2d/3d: genglsl mx_worleynoise*.glsl, which call mx_worley_noise_* with the
 * Euclidean metric (0). Output types are float, vector2 and vector3. */

ccl_device_noinline void svm_node_mx_worley(ccl_private float *ccl_restrict stack,
                                            const ccl_global SVMNodeMxWorley &ccl_restrict node)
{
  const float3 coord = stack_load(stack, node.coord);
  const float jitter = stack_load(stack, node.jitter);
  const int style = int(node.style);
  const bool is_3d = (node.dimensions == 3);
  const float2 p2 = make_float2(coord.x, coord.y);
  const float3 p3 = coord;

  float3 result = make_float3(0.0f, 0.0f, 0.0f);
  switch (node.output_type) {
    case NODE_MX_OUT_VECTOR2: {
      const float2 value = is_3d ? mx_worley_noise_vec2(p3, jitter, style, 0) :
                                   mx_worley_noise_vec2(p2, jitter, style, 0);
      result = make_float3(value.x, value.y, 0.0f);
      break;
    }
    case NODE_MX_OUT_VECTOR3:
    case NODE_MX_OUT_VECTOR4: {
      result = is_3d ? mx_worley_noise_vec3(p3, jitter, style, 0) :
                       mx_worley_noise_vec3(p2, jitter, style, 0);
      break;
    }
    case NODE_MX_OUT_FLOAT:
    default: {
      const float value = is_3d ? mx_worley_noise_float(p3, jitter, style, 0) :
                                  mx_worley_noise_float(p2, jitter, style, 0);
      result.x = value;
      break;
    }
  }

  if (stack_valid(node.value_offset)) {
    stack_store_float(stack, node.value_offset, result.x);
  }
  if (stack_valid(node.vector_offset)) {
    stack_store_float3(stack, node.vector_offset, result);
  }
}

/* MaterialX unifiednoise2d/3d: the NG_unifiednoise2d_float and NG_unifiednoise3d_float nodegraphs
 * of stdlib_ng.mtlx evaluated as one node, keeping the graph's operation order. The noise type
 * switch is MaterialX's: below 1 is perlin, then cell, worley and fractal, and anything above 3
 * yields 0. The gamma stage of the range node is the identity (gamma 1) and is omitted. */

ccl_device_inline float mx_unified_range(const float value,
                                         const float outmin,
                                         const float outmax,
                                         const bool do_clamp)
{
  const float remapped = outmin + (value - 0.0f) * (outmax - outmin) / (1.0f - 0.0f);
  return do_clamp ? fminf(fmaxf(remapped, outmin), outmax) : remapped;
}

ccl_device_noinline void svm_node_mx_unified(ccl_private float *ccl_restrict stack,
                                             const ccl_global SVMNodeMxUnified &ccl_restrict node)
{
  const float3 coord = stack_load(stack, node.coord);
  const float3 freq = stack_load(stack, node.freq);
  const float3 offset = stack_load(stack, node.offset);
  const float jitter = stack_load(stack, node.jitter);
  const float outmin = stack_load(stack, node.outmin);
  const float outmax = stack_load(stack, node.outmax);
  const int octaves = stack_load(stack, node.octaves);
  const float lacunarity = stack_load(stack, node.lacunarity);
  const float diminish = stack_load(stack, node.diminish);
  const int style = int(node.style);
  const int noise_type = int(node.noise_type);

  const float jitter_mult = (jitter - 1.0f) * 90000.0f;
  const float rotation_radians = jitter_mult * (M_PI_F / 180.0f);
  const float sa = sinf(rotation_radians);
  const float ca = cosf(rotation_radians);

  float value = 0.0f;
  if (node.dimensions == 3) {
    const float3 p = make_float3(coord.x * freq.x, coord.y * freq.y, coord.z * freq.z) +
                     make_float3(offset.x, offset.y, offset.z);
    /* rotate3d around the axis (0.1, 1, 0). */
    const float oc = 1.0f - ca;
    const float3 axis = normalize(make_float3(0.1f, 1.0f, 0.0f));
    const float3 pr = p * ca + cross(p, axis) * sa + axis * dot(axis, p) * oc;

    if (noise_type < 1) {
      value = mx_perlin_noise_float(pr) * 0.5f + 0.5f;
    }
    else if (noise_type < 2) {
      value = mx_cell_noise_float(pr);
    }
    else if (noise_type < 3) {
      value = mx_worley_noise_float(p, jitter, style, 0);
    }
    else if (noise_type < 4) {
      value = mx_fractal3d_noise_float(pr, octaves, lacunarity, diminish) * 1.0f;
    }
  }
  else {
    const float2 p = make_float2(coord.x * freq.x, coord.y * freq.y) +
                     make_float2(offset.x, offset.y);
    /* rotate2d. */
    const float2 pr = make_float2(ca * p.x + sa * p.y, -sa * p.x + ca * p.y);

    if (noise_type < 1) {
      value = mx_perlin_noise_float(pr) * 0.5f + 0.5f;
    }
    else if (noise_type < 2) {
      value = mx_cell_noise_float(pr);
    }
    else if (noise_type < 3) {
      value = mx_worley_noise_float(p, jitter, style, 0);
    }
    else if (noise_type < 4) {
      /* The 2D graph feeds fractal3d with (x, y, jitter_mult) of the unrotated coordinate. */
      value = mx_fractal3d_noise_float(
                  make_float3(p.x, p.y, jitter_mult), octaves, lacunarity, diminish) *
              1.0f;
    }
  }

  value = mx_unified_range(value, outmin, outmax, node.clamp_output != 0);

  if (stack_valid(node.value_offset)) {
    stack_store_float(stack, node.value_offset, value);
  }
}

CCL_NAMESPACE_END

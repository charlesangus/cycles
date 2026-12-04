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

  if (node.function == NODE_MX_CELLNOISE) {
    result.x = is_3d ? mx_cell_noise_float(p3) : mx_cell_noise_float(p2);
  }
  else if (node.function == NODE_MX_NOISE) {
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

CCL_NAMESPACE_END

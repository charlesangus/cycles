/* SPDX-FileCopyrightText: 2026 Natron contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/svm/image.h"
#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"

CCL_NAMESPACE_BEGIN

/* MaterialX hextiledimage and hextilednormalmap. Mirrors the genglsl implementations in
 * MaterialX 1.39.5 (libraries/stdlib/genglsl/mx_hextiledimage.glsl, mx_hextilednormalmap.glsl,
 * lib/mx_hextile.glsl, lib/mx_geometry.glsl), which follow Morten S. Mikkelsen, Practical
 * Real-Time Hex-Tiling, JCGT vol. 11, no. 2, 77-94, 2022. The three image lookups go through
 * svm_image_texture, the path ImageTextureNode uses. The screen space derivatives that the
 * shader takes with dFdx/dFdy are the derivatives carried by the texture coordinate on the SVM
 * stack (zero when the coordinate has none). */

struct MxHextileData {
  float2 coords[3];
  float3 weights;
  float3 rotations;
  float2 ddx[3];
  float2 ddy[3];
};

ccl_device_inline float mx_hextile_fract(const float x)
{
  return x - floorf(x);
}

ccl_device_inline float mx_hextile_mix(const float x, const float y, const float a)
{
  return x * (1.0f - a) + y * a;
}

/* mx_matrix_mul(v, m) with m = mat2(c, -s, s, c). */
ccl_device_inline float2 mx_hextile_rotate(const float2 v, const float c, const float s)
{
  return make_float2(v.x * c + v.y * (-s), v.x * s + v.y * c);
}

/* https://www.shadertoy.com/view/4djSRW */
ccl_device_inline float2 mx_hextile_hash(const float2 p)
{
  float3 p3 = make_float3(mx_hextile_fract(p.x * 0.1031f),
                          mx_hextile_fract(p.y * 0.1030f),
                          mx_hextile_fract(p.x * 0.0973f));
  const float d = p3.x * (p3.y + 33.33f) + p3.y * (p3.z + 33.33f) + p3.z * (p3.x + 33.33f);
  p3 = make_float3(p3.x + d, p3.y + d, p3.z + d);
  return make_float2(mx_hextile_fract((p3.x + p3.y) * p3.z),
                     mx_hextile_fract((p3.x + p3.z) * p3.y));
}

/* Christophe Schlick, "Fast Alternatives to Perlin's Bias and Gain Functions", Graphics Gems IV,
 * 1994, pages 401-403. */
ccl_device_inline float mx_schlick_gain(const float x, const float r)
{
  const float rr = fminf(fmaxf(r, 0.001f), 0.999f);
  const float a = (1.0f / rr - 2.0f) * (1.0f - 2.0f * x);
  return (x < 0.5f) ? x / (a + 1.0f) : (a - x) / (a - 1.0f);
}

ccl_device_inline float3 mx_hextile_compute_blend_weights(const float3 luminance_weights,
                                                          const float3 tile_weights,
                                                          const float falloff)
{
  float3 w = make_float3(luminance_weights.x * powf(tile_weights.x, 7.0f),
                         luminance_weights.y * powf(tile_weights.y, 7.0f),
                         luminance_weights.z * powf(tile_weights.z, 7.0f));
  float sum = w.x + w.y + w.z;
  w = make_float3(w.x / sum, w.y / sum, w.z / sum);

  if (falloff != 0.5f) {
    w.x = mx_schlick_gain(w.x, falloff);
    w.y = mx_schlick_gain(w.y, falloff);
    w.z = mx_schlick_gain(w.z, falloff);
    sum = w.x + w.y + w.z;
    w = make_float3(w.x / sum, w.y / sum, w.z / sum);
  }
  return w;
}

ccl_device void mx_hextile_coord(const float2 coord,
                                 const float2 coord_ddx,
                                 const float2 coord_ddy,
                                 const float rotation,
                                 const float2 rotation_range,
                                 const float scale,
                                 const float2 scale_range,
                                 const float offset,
                                 const float2 offset_range,
                                 ccl_private MxHextileData &data)
{
  const float sqrt3_2 = sqrtf(3.0f) * 2.0f;

  /* Scale coord to maintain the original fit. */
  const float2 st = make_float2(coord.x * sqrt3_2, coord.y * sqrt3_2);

  /* Skew input space into simplex triangle grid: mat2(1, 0, -0.57735027, 1.15470054). */
  const float2 st_skewed = make_float2(st.x + (-0.57735027f) * st.y, 1.15470054f * st.y);

  /* Barycentric weights. */
  const float2 st_frac = make_float2(mx_hextile_fract(st_skewed.x),
                                     mx_hextile_fract(st_skewed.y));
  const float temp_x = st_frac.x;
  const float temp_y = st_frac.y;
  const float temp_z = 1.0f - temp_x - temp_y;

  const float s = (-temp_z < 0.0f) ? 0.0f : 1.0f; /* step(0.0, -temp.z) */
  const float s2 = 2.0f * s - 1.0f;

  const float w1 = -temp_z * s2;
  const float w2 = s - temp_y * s2;
  const float w3 = s - temp_x * s2;

  /* Vertex IDs. */
  const int base_x = int(floorf(st_skewed.x));
  const int base_y = int(floorf(st_skewed.y));
  const int si = int(s);
  const int id1[2] = {base_x + si, base_y + si};
  const int id2[2] = {base_x + si, base_y + (1 - si)};
  const int id3[2] = {base_x + (1 - si), base_y + si};

  /* Tile centers: mat2(1, 0, 0.5, 1 / 1.15470054) * (id / sqrt3_2). */
  const float inv_y = 1.0f / 1.15470054f;
  const float2 ctr[3] = {
      make_float2((float(id1[0]) / sqrt3_2) + 0.5f * (float(id1[1]) / sqrt3_2),
                  inv_y * (float(id1[1]) / sqrt3_2)),
      make_float2((float(id2[0]) / sqrt3_2) + 0.5f * (float(id2[1]) / sqrt3_2),
                  inv_y * (float(id2[1]) / sqrt3_2)),
      make_float2((float(id3[0]) / sqrt3_2) + 0.5f * (float(id3[1]) / sqrt3_2),
                  inv_y * (float(id3[1]) / sqrt3_2)),
  };

  /* Hashes, offset to avoid some zeros. */
  const float seed_offset = 0.12345f;
  const float2 rand1 = mx_hextile_hash(make_float2(float(id1[0]) + seed_offset,
                                                   float(id1[1]) + seed_offset));
  const float2 rand2 = mx_hextile_hash(make_float2(float(id2[0]) + seed_offset,
                                                   float(id2[1]) + seed_offset));
  const float2 rand3 = mx_hextile_hash(make_float2(float(id3[0]) + seed_offset,
                                                   float(id3[1]) + seed_offset));
  const float2 rands[3] = {rand1, rand2, rand3};

  /* Randomized rotation, scale and offset. */
  const float2 rr = make_float2(rotation_range.x * (M_PI_F / 180.0f),
                                rotation_range.y * (M_PI_F / 180.0f));

  const float rotations[3] = {mx_hextile_mix(rr.x, rr.y, rand1.x * rotation),
                              mx_hextile_mix(rr.x, rr.y, rand2.x * rotation),
                              mx_hextile_mix(rr.x, rr.y, rand3.x * rotation)};

  data.weights = make_float3(w1, w2, w3);
  data.rotations = make_float3(rotations[0], rotations[1], rotations[2]);

  for (int i = 0; i < 3; i++) {
    const float sin_r = sinf(rotations[i]);
    const float cos_r = cosf(rotations[i]);

    const float scale_i = mx_hextile_mix(
        1.0f, mx_hextile_mix(scale_range.x, scale_range.y, rands[i].y), scale);

    const float2 offset_i = make_float2(
        mx_hextile_mix(offset_range.x, offset_range.y, rands[i].x * offset),
        mx_hextile_mix(offset_range.x, offset_range.y, rands[i].y * offset));

    const float2 rotated = mx_hextile_rotate(
        make_float2(coord.x - ctr[i].x, coord.y - ctr[i].y), cos_r, sin_r);
    data.coords[i] = make_float2((rotated.x / scale_i) + ctr[i].x + offset_i.x,
                                 (rotated.y / scale_i) + ctr[i].y + offset_i.y);

    const float2 rdx = mx_hextile_rotate(coord_ddx, cos_r, sin_r);
    const float2 rdy = mx_hextile_rotate(coord_ddy, cos_r, sin_r);
    data.ddx[i] = make_float2(rdx.x / scale_i, rdx.y / scale_i);
    data.ddy[i] = make_float2(rdy.x / scale_i, rdy.y / scale_i);
  }
}

/* mx_matrix_mul(mx_axis_rotation_matrix(a, r), v) from lib/mx_geometry.glsl. */
ccl_device_inline float3 mx_axis_rotate(const float3 a, const float r, const float3 v)
{
  const float s = sinf(r);
  const float c = cosf(r);
  const float omc = 1.0f - c;
  const float3 row0 = make_float3(
      a.x * a.x * omc + c, a.y * a.x * omc + a.z * s, a.z * a.x * omc - a.y * s);
  const float3 row1 = make_float3(
      a.x * a.y * omc - a.z * s, a.y * a.y * omc + c, a.z * a.y * omc + a.x * s);
  const float3 row2 = make_float3(
      a.x * a.z * omc + a.y * s, a.y * a.z * omc - a.x * s, a.z * a.z * omc + c);
  return make_float3(dot(row0, v), dot(row1, v), dot(row2, v));
}

ccl_device_inline float3 mx_normals_to_gradient(const float3 N, const float3 Np)
{
  const float d = dot(N, Np);
  const float denom = fmaxf(1.192092896e-07f, fabsf(d));
  return make_float3(
      (d * N.x - Np.x) / denom, (d * N.y - Np.y) / denom, (d * N.z - Np.z) / denom);
}

ccl_device_inline float3 mx_gradient_blend_3_normals(const float3 N,
                                                     const float3 N1,
                                                     const float N1_weight,
                                                     const float3 N2,
                                                     const float N2_weight,
                                                     const float3 N3,
                                                     const float N3_weight)
{
  const float w1 = fminf(fmaxf(N1_weight, 0.0f), 1.0f);
  const float w2 = fminf(fmaxf(N2_weight, 0.0f), 1.0f);
  const float w3 = fminf(fmaxf(N3_weight, 0.0f), 1.0f);

  const float3 g1 = mx_normals_to_gradient(N, N1);
  const float3 g2 = mx_normals_to_gradient(N, N2);
  const float3 g3 = mx_normals_to_gradient(N, N3);

  const float3 gg = g1 * w1 + g2 * w2 + g3 * w3;
  return normalize(N - gg);
}

ccl_device_inline float2 mx_hextile_uv_val(const float3 co)
{
  return make_float2(co.x, co.y);
}

ccl_device_inline float2 mx_hextile_uv_val(const dual3 co)
{
  return make_float2(co.val.x, co.val.y);
}

ccl_device_inline float2 mx_hextile_uv_dx(const float3 /*co*/)
{
  return make_float2(0.0f, 0.0f);
}

ccl_device_inline float2 mx_hextile_uv_dx(const dual3 co)
{
  return make_float2(co.dx.x, co.dx.y);
}

ccl_device_inline float2 mx_hextile_uv_dy(const float3 /*co*/)
{
  return make_float2(0.0f, 0.0f);
}

ccl_device_inline float2 mx_hextile_uv_dy(const dual3 co)
{
  return make_float2(co.dy.x, co.dy.y);
}

template<class Float3Type>
ccl_device_noinline void svm_node_mx_hextile(KernelGlobals kg,
                                             ccl_private ShaderData *sd,
                                             ccl_private float *ccl_restrict stack,
                                             const ccl_global SVMNodeMxHextile &ccl_restrict node)
{
  const bool is_normal_map = (node.is_normal_map != 0);

  if (!node.has_image && !is_normal_map) {
    if (stack_valid(node.out_offset)) {
      stack_store_float3(
          stack, node.out_offset, make_float3(node.default_x, node.default_y, node.default_z));
    }
    if (stack_valid(node.alpha_offset)) {
      stack_store_float(stack, node.alpha_offset, node.default_w);
    }
    return;
  }

  const Float3Type co = stack_load<Float3Type>(stack, node.coord);
  const float rotation = stack_load(stack, node.rotation);
  const float scale = stack_load(stack, node.scale);
  const float offset = stack_load(stack, node.offset);
  const float falloff = stack_load(stack, node.falloff);

  /* mx_transform_uv(tex_coord, tiling, vec2(0.0)): uv * tiling + 0. */
  const float2 tiling = make_float2(node.tiling_x, node.tiling_y);
  const float2 uv = mx_hextile_uv_val(co);
  const float2 uv_dx = mx_hextile_uv_dx(co);
  const float2 uv_dy = mx_hextile_uv_dy(co);
  const float2 coord = make_float2(uv.x * tiling.x + 0.0f, uv.y * tiling.y + 0.0f);
  const float2 coord_ddx = make_float2(uv_dx.x * tiling.x, uv_dx.y * tiling.y);
  const float2 coord_ddy = make_float2(uv_dy.x * tiling.x, uv_dy.y * tiling.y);

  MxHextileData tile;
  mx_hextile_coord(coord,
                   coord_ddx,
                   coord_ddy,
                   rotation,
                   make_float2(node.rotation_min, node.rotation_max),
                   scale,
                   make_float2(node.scale_min, node.scale_max),
                   offset,
                   make_float2(node.offset_min, node.offset_max),
                   tile);

  /* Without an image every normal map tap reads the encoded default, which is then decoded in
   * each tile's rotated tangent frame like a sampled texel. */
  float4 c[3];
  for (int i = 0; i < 3; i++) {
    c[i] = node.has_image ? svm_image_texture(kg,
                                              sd,
                                              node.id,
                                              dual2(tile.coords[i], tile.ddx[i], tile.ddy[i]),
                                              node.image_flags) :
                            make_float4(node.default_x, node.default_y, node.default_z, 1.0f);
  }

  if (!is_normal_map) {
    const float falloff_contrast = stack_load(stack, node.falloff_contrast);
    const float3 luma = make_float3(node.luma_x, node.luma_y, node.luma_z);

    /* Luminance as weights. */
    float3 cw = make_float3(c[0].x * luma.x + c[0].y * luma.y + c[0].z * luma.z,
                            c[1].x * luma.x + c[1].y * luma.y + c[1].z * luma.z,
                            c[2].x * luma.x + c[2].y * luma.y + c[2].z * luma.z);
    cw = make_float3(mx_hextile_mix(1.0f, cw.x, falloff_contrast),
                     mx_hextile_mix(1.0f, cw.y, falloff_contrast),
                     mx_hextile_mix(1.0f, cw.z, falloff_contrast));

    const float3 w = mx_hextile_compute_blend_weights(cw, tile.weights, falloff);
    const float3 aw = mx_hextile_compute_blend_weights(
        make_float3(1.0f, 1.0f, 1.0f), tile.weights, falloff);

    if (stack_valid(node.out_offset)) {
      stack_store_float3(stack,
                         node.out_offset,
                         make_float3(w.x * c[0].x + w.y * c[1].x + w.z * c[2].x,
                                     w.x * c[0].y + w.y * c[1].y + w.z * c[2].y,
                                     w.x * c[0].z + w.y * c[1].z + w.z * c[2].z));
    }
    if (stack_valid(node.alpha_offset)) {
      stack_store_float(
          stack, node.alpha_offset, aw.x * c[0].w + aw.y * c[1].w + aw.z * c[2].w);
    }
    return;
  }

  /* Normal map. */
  const float strength = stack_load(stack, node.strength);
  const float3 N = stack_load(stack, node.normal);
  const float3 T = stack_load(stack, node.tangent);
  const float3 B = node.has_bitangent ? stack_load(stack, node.bitangent) : cross(N, T);

  float3 nm[3];
  for (int i = 0; i < 3; i++) {
    float3 v = make_float3(c[i].x, c[i].y, c[i].z);
    v.y = node.flip_g ? 1.0f - v.y : v.y;
    nm[i] = make_float3(2.0f * v.x - 1.0f, 2.0f * v.y - 1.0f, 2.0f * v.z - 1.0f);
  }

  const float rot[3] = {tile.rotations.x, tile.rotations.y, tile.rotations.z};
  float3 Nn[3];
  for (int i = 0; i < 3; i++) {
    const float3 Ti = mx_axis_rotate(N, -rot[i], T) * strength;
    const float3 Bi = mx_axis_rotate(N, -rot[i], B) * strength;
    Nn[i] = normalize(Ti * nm[i].x + Bi * nm[i].y + N * nm[i].z);
  }

  const float3 w = mx_hextile_compute_blend_weights(
      make_float3(1.0f, 1.0f, 1.0f), tile.weights, falloff);

  if (stack_valid(node.out_offset)) {
    stack_store_float3(stack,
                       node.out_offset,
                       mx_gradient_blend_3_normals(N, Nn[0], w.x, Nn[1], w.y, Nn[2], w.z));
  }
}

CCL_NAMESPACE_END

/* SPDX-FileCopyrightText: 2009-2010 Sony Pictures Imageworks Inc., et al.
 * SPDX-FileCopyrightText: MaterialX Contributors
 * SPDX-FileCopyrightText: 2026 Natron contributors
 *
 * SPDX-License-Identifier: Apache-2.0 AND BSD-3-Clause
 *
 * Port of the MaterialX noise library into Cycles' device-portable kernel style.
 *
 * Source: MaterialX 1.39.5, libraries/stdlib/genglsl/lib/mx_noise.glsl (Apache-2.0, MaterialX
 * Contributors). That file is a GLSL conversion of the noise functions in Open Shading Language,
 * src/include/OSL/oslnoise.h (BSD-3-Clause, notice reproduced below). The float arithmetic,
 * constants, operation order and uint hashing follow the GLSL source exactly so results match
 * MaterialX's own generators; only the C++/Cycles type spelling differs. This port is
 * distributed as part of Natron under GPLv3-or-later, which both licences permit.
 *
 * Original OSL copyright notice:
 * ------------------------------------------------------------------------
 * Copyright (c) 2009-2010 Sony Pictures Imageworks Inc., et al.
 * All Rights Reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 * * Redistributions of source code must retain the above copyright
 *   notice, this list of conditions and the following disclaimer.
 * * Redistributions in binary form must reproduce the above copyright
 *   notice, this list of conditions and the following disclaimer in the
 *   documentation and/or other materials provided with the distribution.
 * * Neither the name of Sony Pictures Imageworks nor the names of its
 *   contributors may be used to endorse or promote products derived from
 *   this software without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 * ------------------------------------------------------------------------ */

#pragma once

#include "util/math.h"
#include "util/types.h"

CCL_NAMESPACE_BEGIN

/* Integer helpers. */

ccl_device_inline int mx_floor(const float x)
{
  return (int)floorf(x);
}

/* Return mx_floor as well as the fractional remainder. */
ccl_device_inline float mx_floorfrac(const float x, ccl_private int *i)
{
  *i = mx_floor(x);
  return x - (float)(*i);
}

ccl_device_inline float mx_select(const bool b, const float t, const float f)
{
  return b ? t : f;
}

ccl_device_inline float mx_negate_if(const float val, const bool b)
{
  return b ? -val : val;
}

/* Interpolation. */

ccl_device_inline float mx_bilerp(const float v0,
                                  const float v1,
                                  const float v2,
                                  const float v3,
                                  const float s,
                                  const float t)
{
  const float s1 = 1.0f - s;
  return (1.0f - t) * (v0 * s1 + v1 * s) + t * (v2 * s1 + v3 * s);
}

ccl_device_inline float3 mx_bilerp(const float3 v0,
                                   const float3 v1,
                                   const float3 v2,
                                   const float3 v3,
                                   const float s,
                                   const float t)
{
  const float s1 = 1.0f - s;
  return (1.0f - t) * (v0 * s1 + v1 * s) + t * (v2 * s1 + v3 * s);
}

ccl_device_inline float mx_trilerp(const float v0,
                                   const float v1,
                                   const float v2,
                                   const float v3,
                                   const float v4,
                                   const float v5,
                                   const float v6,
                                   const float v7,
                                   const float s,
                                   const float t,
                                   const float r)
{
  const float s1 = 1.0f - s;
  const float t1 = 1.0f - t;
  const float r1 = 1.0f - r;
  return (r1 * (t1 * (v0 * s1 + v1 * s) + t * (v2 * s1 + v3 * s)) +
          r * (t1 * (v4 * s1 + v5 * s) + t * (v6 * s1 + v7 * s)));
}

ccl_device_inline float3 mx_trilerp(const float3 v0,
                                    const float3 v1,
                                    const float3 v2,
                                    const float3 v3,
                                    const float3 v4,
                                    const float3 v5,
                                    const float3 v6,
                                    const float3 v7,
                                    const float s,
                                    const float t,
                                    const float r)
{
  const float s1 = 1.0f - s;
  const float t1 = 1.0f - t;
  const float r1 = 1.0f - r;
  return (r1 * (t1 * (v0 * s1 + v1 * s) + t * (v2 * s1 + v3 * s)) +
          r * (t1 * (v4 * s1 + v5 * s) + t * (v6 * s1 + v7 * s)));
}

ccl_device_inline float mx_fade(const float t)
{
  return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

/* Gradients. The gradient vector is not normalized, the scale is applied by the perlin
 * functions via mx_gradient_scale2d/3d. */

ccl_device_inline float mx_gradient_float(const uint hash, const float x, const float y)
{
  /* 8 possible directions (+-1,+-2) and (+-2,+-1). */
  const uint h = hash & 7u;
  const float u = mx_select(h < 4u, x, y);
  const float v = 2.0f * mx_select(h < 4u, y, x);
  return mx_negate_if(u, bool(h & 1u)) + mx_negate_if(v, bool(h & 2u));
}

ccl_device_inline float mx_gradient_float(const uint hash,
                                          const float x,
                                          const float y,
                                          const float z)
{
  /* Vectors pointing to the edges of the cube. */
  const uint h = hash & 15u;
  const float u = mx_select(h < 8u, x, y);
  const float v = mx_select(h < 4u, y, mx_select((h == 12u) || (h == 14u), x, z));
  return mx_negate_if(u, bool(h & 1u)) + mx_negate_if(v, bool(h & 2u));
}

/* The vec3 variants take the packed hash from mx_hash_vec3 (one 8 bit hash per channel). */

ccl_device_inline float3 mx_gradient_vec3(const uint packed, const float x, const float y)
{
  return make_float3(mx_gradient_float(packed & 0xFFu, x, y),
                     mx_gradient_float((packed >> 8) & 0xFFu, x, y),
                     mx_gradient_float((packed >> 16) & 0xFFu, x, y));
}

ccl_device_inline float3 mx_gradient_vec3(const uint packed,
                                          const float x,
                                          const float y,
                                          const float z)
{
  return make_float3(mx_gradient_float(packed & 0xFFu, x, y, z),
                     mx_gradient_float((packed >> 8) & 0xFFu, x, y, z),
                     mx_gradient_float((packed >> 16) & 0xFFu, x, y, z));
}

/* Scaling factors to normalize the result of the gradients above, experimentally calculated. */
ccl_device_inline float mx_gradient_scale2d(const float v)
{
  return 0.6616f * v;
}
ccl_device_inline float mx_gradient_scale3d(const float v)
{
  return 0.9820f * v;
}
ccl_device_inline float3 mx_gradient_scale2d(const float3 v)
{
  return 0.6616f * v;
}
ccl_device_inline float3 mx_gradient_scale3d(const float3 v)
{
  return 0.9820f * v;
}

/* Hashing (Bob Jenkins lookup3). */

/* Bitwise circular rotation left by k bits (for 32 bit unsigned integers). */
ccl_device_inline uint mx_rotl32(const uint x, const int k)
{
  return (x << k) | (x >> (32 - k));
}

ccl_device_inline void mx_bjmix(ccl_private uint &a, ccl_private uint &b, ccl_private uint &c)
{
  a -= c;
  a ^= mx_rotl32(c, 4);
  c += b;
  b -= a;
  b ^= mx_rotl32(a, 6);
  a += c;
  c -= b;
  c ^= mx_rotl32(b, 8);
  b += a;
  a -= c;
  a ^= mx_rotl32(c, 16);
  c += b;
  b -= a;
  b ^= mx_rotl32(a, 19);
  a += c;
  c -= b;
  c ^= mx_rotl32(b, 4);
  b += a;
}

/* Mix up and combine the bits of a, b, and c (doesn't change them, but returns a hash of those
 * three original values). */
ccl_device_inline uint mx_bjfinal(uint a, uint b, uint c)
{
  c ^= b;
  c -= mx_rotl32(b, 14);
  a ^= c;
  a -= mx_rotl32(c, 11);
  b ^= a;
  b -= mx_rotl32(a, 25);
  c ^= b;
  c -= mx_rotl32(b, 16);
  a ^= c;
  a -= mx_rotl32(c, 4);
  b ^= a;
  b -= mx_rotl32(a, 14);
  c ^= b;
  c -= mx_rotl32(b, 24);
  return c;
}

/* Convert a 32 bit integer into a floating point number in [0,1]. */
ccl_device_inline float mx_bits_to_01(const uint bits)
{
  return (float)(bits) / (float)(uint(0xffffffffu));
}

ccl_device_inline uint mx_hash_int(const int x)
{
  const uint len = 1u;
  const uint seed = uint(0xdeadbeefu) + (len << 2u) + 13u;
  return mx_bjfinal(seed + uint(x), seed, seed);
}

ccl_device_inline uint mx_hash_int(const int x, const int y)
{
  const uint len = 2u;
  uint a, b, c;
  a = b = c = uint(0xdeadbeefu) + (len << 2u) + 13u;
  a += uint(x);
  b += uint(y);
  return mx_bjfinal(a, b, c);
}

ccl_device_inline uint mx_hash_int(const int x, const int y, const int z)
{
  const uint len = 3u;
  uint a, b, c;
  a = b = c = uint(0xdeadbeefu) + (len << 2u) + 13u;
  a += uint(x);
  b += uint(y);
  c += uint(z);
  return mx_bjfinal(a, b, c);
}

ccl_device_inline uint mx_hash_int(const int x, const int y, const int z, const int xx)
{
  const uint len = 4u;
  uint a, b, c;
  a = b = c = uint(0xdeadbeefu) + (len << 2u) + 13u;
  a += uint(x);
  b += uint(y);
  c += uint(z);
  mx_bjmix(a, b, c);
  a += uint(xx);
  return mx_bjfinal(a, b, c);
}

ccl_device_inline uint mx_hash_int(
    const int x, const int y, const int z, const int xx, const int yy)
{
  const uint len = 5u;
  uint a, b, c;
  a = b = c = uint(0xdeadbeefu) + (len << 2u) + 13u;
  a += uint(x);
  b += uint(y);
  c += uint(z);
  mx_bjmix(a, b, c);
  a += uint(xx);
  b += uint(yy);
  return mx_bjfinal(a, b, c);
}

/* Three 8 bit hashes packed into one uint (x in bits 0-7, y in 8-15, z in 16-23): only the
 * low order bits need to be random. Unpacked by mx_gradient_vec3. */
ccl_device_inline uint mx_hash_vec3(const int x, const int y)
{
  const uint h = mx_hash_int(x, y);
  return ((h) & 0xFFu) | (((h >> 8) & 0xFFu) << 8) | (((h >> 16) & 0xFFu) << 16);
}

ccl_device_inline uint mx_hash_vec3(const int x, const int y, const int z)
{
  const uint h = mx_hash_int(x, y, z);
  return ((h) & 0xFFu) | (((h >> 8) & 0xFFu) << 8) | (((h >> 16) & 0xFFu) << 16);
}

/* Perlin noise. */

ccl_device float mx_perlin_noise_float(const float2 p)
{
  int X, Y;
  const float fx = mx_floorfrac(p.x, &X);
  const float fy = mx_floorfrac(p.y, &Y);
  const float u = mx_fade(fx);
  const float v = mx_fade(fy);
  const float result = mx_bilerp(mx_gradient_float(mx_hash_int(X, Y), fx, fy),
                                 mx_gradient_float(mx_hash_int(X + 1, Y), fx - 1.0f, fy),
                                 mx_gradient_float(mx_hash_int(X, Y + 1), fx, fy - 1.0f),
                                 mx_gradient_float(mx_hash_int(X + 1, Y + 1), fx - 1.0f, fy - 1.0f),
                                 u,
                                 v);
  return mx_gradient_scale2d(result);
}

ccl_device float mx_perlin_noise_float(const float3 p)
{
  int X, Y, Z;
  const float fx = mx_floorfrac(p.x, &X);
  const float fy = mx_floorfrac(p.y, &Y);
  const float fz = mx_floorfrac(p.z, &Z);
  const float u = mx_fade(fx);
  const float v = mx_fade(fy);
  const float w = mx_fade(fz);
  const float result = mx_trilerp(
      mx_gradient_float(mx_hash_int(X, Y, Z), fx, fy, fz),
      mx_gradient_float(mx_hash_int(X + 1, Y, Z), fx - 1.0f, fy, fz),
      mx_gradient_float(mx_hash_int(X, Y + 1, Z), fx, fy - 1.0f, fz),
      mx_gradient_float(mx_hash_int(X + 1, Y + 1, Z), fx - 1.0f, fy - 1.0f, fz),
      mx_gradient_float(mx_hash_int(X, Y, Z + 1), fx, fy, fz - 1.0f),
      mx_gradient_float(mx_hash_int(X + 1, Y, Z + 1), fx - 1.0f, fy, fz - 1.0f),
      mx_gradient_float(mx_hash_int(X, Y + 1, Z + 1), fx, fy - 1.0f, fz - 1.0f),
      mx_gradient_float(mx_hash_int(X + 1, Y + 1, Z + 1), fx - 1.0f, fy - 1.0f, fz - 1.0f),
      u,
      v,
      w);
  return mx_gradient_scale3d(result);
}

ccl_device float3 mx_perlin_noise_vec3(const float2 p)
{
  int X, Y;
  const float fx = mx_floorfrac(p.x, &X);
  const float fy = mx_floorfrac(p.y, &Y);
  const float u = mx_fade(fx);
  const float v = mx_fade(fy);
  const float3 result = mx_bilerp(mx_gradient_vec3(mx_hash_vec3(X, Y), fx, fy),
                                  mx_gradient_vec3(mx_hash_vec3(X + 1, Y), fx - 1.0f, fy),
                                  mx_gradient_vec3(mx_hash_vec3(X, Y + 1), fx, fy - 1.0f),
                                  mx_gradient_vec3(mx_hash_vec3(X + 1, Y + 1), fx - 1.0f, fy - 1.0f),
                                  u,
                                  v);
  return mx_gradient_scale2d(result);
}

ccl_device float3 mx_perlin_noise_vec3(const float3 p)
{
  int X, Y, Z;
  const float fx = mx_floorfrac(p.x, &X);
  const float fy = mx_floorfrac(p.y, &Y);
  const float fz = mx_floorfrac(p.z, &Z);
  const float u = mx_fade(fx);
  const float v = mx_fade(fy);
  const float w = mx_fade(fz);
  const float3 result = mx_trilerp(
      mx_gradient_vec3(mx_hash_vec3(X, Y, Z), fx, fy, fz),
      mx_gradient_vec3(mx_hash_vec3(X + 1, Y, Z), fx - 1.0f, fy, fz),
      mx_gradient_vec3(mx_hash_vec3(X, Y + 1, Z), fx, fy - 1.0f, fz),
      mx_gradient_vec3(mx_hash_vec3(X + 1, Y + 1, Z), fx - 1.0f, fy - 1.0f, fz),
      mx_gradient_vec3(mx_hash_vec3(X, Y, Z + 1), fx, fy, fz - 1.0f),
      mx_gradient_vec3(mx_hash_vec3(X + 1, Y, Z + 1), fx - 1.0f, fy, fz - 1.0f),
      mx_gradient_vec3(mx_hash_vec3(X, Y + 1, Z + 1), fx, fy - 1.0f, fz - 1.0f),
      mx_gradient_vec3(mx_hash_vec3(X + 1, Y + 1, Z + 1), fx - 1.0f, fy - 1.0f, fz - 1.0f),
      u,
      v,
      w);
  return mx_gradient_scale3d(result);
}

/* Cell noise. */

ccl_device float mx_cell_noise_float(const float p)
{
  const int ix = mx_floor(p);
  return mx_bits_to_01(mx_hash_int(ix));
}

ccl_device float mx_cell_noise_float(const float2 p)
{
  const int ix = mx_floor(p.x);
  const int iy = mx_floor(p.y);
  return mx_bits_to_01(mx_hash_int(ix, iy));
}

ccl_device float mx_cell_noise_float(const float3 p)
{
  const int ix = mx_floor(p.x);
  const int iy = mx_floor(p.y);
  const int iz = mx_floor(p.z);
  return mx_bits_to_01(mx_hash_int(ix, iy, iz));
}

ccl_device float mx_cell_noise_float(const float4 p)
{
  const int ix = mx_floor(p.x);
  const int iy = mx_floor(p.y);
  const int iz = mx_floor(p.z);
  const int iw = mx_floor(p.w);
  return mx_bits_to_01(mx_hash_int(ix, iy, iz, iw));
}

ccl_device float3 mx_cell_noise_vec3(const float p)
{
  const int ix = mx_floor(p);
  return make_float3(mx_bits_to_01(mx_hash_int(ix, 0)),
                     mx_bits_to_01(mx_hash_int(ix, 1)),
                     mx_bits_to_01(mx_hash_int(ix, 2)));
}

ccl_device float3 mx_cell_noise_vec3(const float2 p)
{
  const int ix = mx_floor(p.x);
  const int iy = mx_floor(p.y);
  return make_float3(mx_bits_to_01(mx_hash_int(ix, iy, 0)),
                     mx_bits_to_01(mx_hash_int(ix, iy, 1)),
                     mx_bits_to_01(mx_hash_int(ix, iy, 2)));
}

ccl_device float3 mx_cell_noise_vec3(const float3 p)
{
  const int ix = mx_floor(p.x);
  const int iy = mx_floor(p.y);
  const int iz = mx_floor(p.z);
  uint a, b, c;
  a = b = c = uint(0xdeadbeefu) + (4u << 2u) + 13u;
  a += uint(ix);
  b += uint(iy);
  c += uint(iz);
  mx_bjmix(a, b, c);
  return make_float3(mx_bits_to_01(mx_bjfinal(a, b, c)),
                     mx_bits_to_01(mx_bjfinal(a + 1u, b, c)),
                     mx_bits_to_01(mx_bjfinal(a + 2u, b, c)));
}

ccl_device float3 mx_cell_noise_vec3(const float4 p)
{
  const int ix = mx_floor(p.x);
  const int iy = mx_floor(p.y);
  const int iz = mx_floor(p.z);
  const int iw = mx_floor(p.w);
  uint a, b, c;
  a = b = c = uint(0xdeadbeefu) + (5u << 2u) + 13u;
  a += uint(ix);
  b += uint(iy);
  c += uint(iz);
  mx_bjmix(a, b, c);
  a += uint(iw);
  return make_float3(mx_bits_to_01(mx_bjfinal(a, b, c)),
                     mx_bits_to_01(mx_bjfinal(a, b + 1u, c)),
                     mx_bits_to_01(mx_bjfinal(a, b + 2u, c)));
}

/* Fractal sums. */

ccl_device float mx_fractal2d_noise_float(float2 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  float result = 0.0f;
  float amplitude = 1.0f;
  for (int i = 0; i < octaves; ++i) {
    result += amplitude * mx_perlin_noise_float(p);
    amplitude *= diminish;
    p *= lacunarity;
  }
  return result;
}

ccl_device float3 mx_fractal2d_noise_vec3(float2 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  float3 result = zero_float3();
  float amplitude = 1.0f;
  for (int i = 0; i < octaves; ++i) {
    result += amplitude * mx_perlin_noise_vec3(p);
    amplitude *= diminish;
    p *= lacunarity;
  }
  return result;
}

ccl_device float2 mx_fractal2d_noise_vec2(const float2 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  return make_float2(
      mx_fractal2d_noise_float(p, octaves, lacunarity, diminish),
      mx_fractal2d_noise_float(p + make_float2(19.0f, 193.0f), octaves, lacunarity, diminish));
}

ccl_device float4 mx_fractal2d_noise_vec4(const float2 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  const float3 c = mx_fractal2d_noise_vec3(p, octaves, lacunarity, diminish);
  const float f = mx_fractal2d_noise_float(
      p + make_float2(19.0f, 193.0f), octaves, lacunarity, diminish);
  return make_float4(c.x, c.y, c.z, f);
}

ccl_device float mx_fractal3d_noise_float(float3 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  float result = 0.0f;
  float amplitude = 1.0f;
  for (int i = 0; i < octaves; ++i) {
    result += amplitude * mx_perlin_noise_float(p);
    amplitude *= diminish;
    p *= lacunarity;
  }
  return result;
}

ccl_device float3 mx_fractal3d_noise_vec3(float3 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  float3 result = zero_float3();
  float amplitude = 1.0f;
  for (int i = 0; i < octaves; ++i) {
    result += amplitude * mx_perlin_noise_vec3(p);
    amplitude *= diminish;
    p *= lacunarity;
  }
  return result;
}

ccl_device float2 mx_fractal3d_noise_vec2(const float3 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  return make_float2(
      mx_fractal3d_noise_float(p, octaves, lacunarity, diminish),
      mx_fractal3d_noise_float(
          p + make_float3(19.0f, 193.0f, 17.0f), octaves, lacunarity, diminish));
}

ccl_device float4 mx_fractal3d_noise_vec4(const float3 p,
                                          const int octaves,
                                          const float lacunarity,
                                          const float diminish)
{
  const float3 c = mx_fractal3d_noise_vec3(p, octaves, lacunarity, diminish);
  const float f = mx_fractal3d_noise_float(
      p + make_float3(19.0f, 193.0f, 17.0f), octaves, lacunarity, diminish);
  return make_float4(c.x, c.y, c.z, f);
}

/* Worley noise. Metric: 0 = Euclidean, 1 = distance squared, 2 = Manhattan, 3 = Chebyshev.
 * Style: 0 = distance, 1 = cell id (cell noise at the nearest feature point). */

ccl_device float2 mx_worley_cell_position(
    const int x, const int y, const int xoff, const int yoff, const float jitter)
{
  const float3 tmp = mx_cell_noise_vec3(make_float2((float)(x + xoff), (float)(y + yoff)));
  float2 off = make_float2(tmp.x, tmp.y);

  off = off - make_float2(0.5f, 0.5f);
  off = off * jitter;
  off = off + make_float2(0.5f, 0.5f);

  return make_float2((float)x, (float)y) + off;
}

ccl_device float3 mx_worley_cell_position(const int x,
                                          const int y,
                                          const int z,
                                          const int xoff,
                                          const int yoff,
                                          const int zoff,
                                          const float jitter)
{
  float3 off = mx_cell_noise_vec3(make_float3((float)(x + xoff), (float)(y + yoff), (float)(z + zoff)));

  off -= make_float3(0.5f, 0.5f, 0.5f);
  off *= jitter;
  off += make_float3(0.5f, 0.5f, 0.5f);

  return make_float3((float)x, (float)y, (float)z) + off;
}

ccl_device float mx_worley_distance(const float2 p,
                                    const int x,
                                    const int y,
                                    const int xoff,
                                    const int yoff,
                                    const float jitter,
                                    const int metric)
{
  const float2 cellpos = mx_worley_cell_position(x, y, xoff, yoff, jitter);
  const float2 diff = cellpos - p;
  if (metric == 2) {
    return fabsf(diff.x) + fabsf(diff.y); /* Manhattan distance. */
  }
  if (metric == 3) {
    return fmaxf(fabsf(diff.x), fabsf(diff.y)); /* Chebyshev distance. */
  }
  /* Either Euclidean or Distance^2. */
  return dot(diff, diff);
}

ccl_device float mx_worley_distance(const float3 p,
                                    const int x,
                                    const int y,
                                    const int z,
                                    const int xoff,
                                    const int yoff,
                                    const int zoff,
                                    const float jitter,
                                    const int metric)
{
  const float3 cellpos = mx_worley_cell_position(x, y, z, xoff, yoff, zoff, jitter);
  const float3 diff = cellpos - p;
  if (metric == 2) {
    return fabsf(diff.x) + fabsf(diff.y) + fabsf(diff.z); /* Manhattan distance. */
  }
  if (metric == 3) {
    return fmaxf(fmaxf(fabsf(diff.x), fabsf(diff.y)), fabsf(diff.z)); /* Chebyshev distance. */
  }
  /* Either Euclidean or Distance^2. */
  return dot(diff, diff);
}

ccl_device float mx_worley_noise_float(const float2 p,
                                       const float jitter,
                                       const int style,
                                       const int metric)
{
  int X, Y;
  const float2 localpos = make_float2(mx_floorfrac(p.x, &X), mx_floorfrac(p.y, &Y));
  float sqdist = 1e6f;
  float2 minpos = make_float2(0.0f, 0.0f);
  for (int x = -1; x <= 1; ++x) {
    for (int y = -1; y <= 1; ++y) {
      const float dist = mx_worley_distance(localpos, x, y, X, Y, jitter, metric);
      const float2 cellpos = mx_worley_cell_position(x, y, X, Y, jitter) - localpos;
      if (dist < sqdist) {
        sqdist = dist;
        minpos = cellpos;
      }
    }
  }
  if (style == 1) {
    return mx_cell_noise_float(minpos + p);
  }
  if (metric == 0) {
    sqdist = sqrtf(sqdist);
  }
  return sqdist;
}

ccl_device float2 mx_worley_noise_vec2(const float2 p,
                                       const float jitter,
                                       const int style,
                                       const int metric)
{
  int X, Y;
  const float2 localpos = make_float2(mx_floorfrac(p.x, &X), mx_floorfrac(p.y, &Y));
  float2 sqdist = make_float2(1e6f, 1e6f);
  float2 minpos = make_float2(0.0f, 0.0f);
  for (int x = -1; x <= 1; ++x) {
    for (int y = -1; y <= 1; ++y) {
      const float dist = mx_worley_distance(localpos, x, y, X, Y, jitter, metric);
      const float2 cellpos = mx_worley_cell_position(x, y, X, Y, jitter) - localpos;
      if (dist < sqdist.x) {
        sqdist.y = sqdist.x;
        sqdist.x = dist;
        minpos = cellpos;
      }
      else if (dist < sqdist.y) {
        sqdist.y = dist;
      }
    }
  }
  if (style == 1) {
    const float3 tmp = mx_cell_noise_vec3(minpos + p);
    return make_float2(tmp.x, tmp.y);
  }
  if (metric == 0) {
    sqdist = make_float2(sqrtf(sqdist.x), sqrtf(sqdist.y));
  }
  return sqdist;
}

ccl_device float3 mx_worley_noise_vec3(const float2 p,
                                       const float jitter,
                                       const int style,
                                       const int metric)
{
  int X, Y;
  const float2 localpos = make_float2(mx_floorfrac(p.x, &X), mx_floorfrac(p.y, &Y));
  float3 sqdist = make_float3(1e6f, 1e6f, 1e6f);
  float2 minpos = make_float2(0.0f, 0.0f);
  for (int x = -1; x <= 1; ++x) {
    for (int y = -1; y <= 1; ++y) {
      const float dist = mx_worley_distance(localpos, x, y, X, Y, jitter, metric);
      const float2 cellpos = mx_worley_cell_position(x, y, X, Y, jitter) - localpos;
      if (dist < sqdist.x) {
        sqdist.z = sqdist.y;
        sqdist.y = sqdist.x;
        sqdist.x = dist;
        minpos = cellpos;
      }
      else if (dist < sqdist.y) {
        sqdist.z = sqdist.y;
        sqdist.y = dist;
      }
      else if (dist < sqdist.z) {
        sqdist.z = dist;
      }
    }
  }
  if (style == 1) {
    return mx_cell_noise_vec3(minpos + p);
  }
  if (metric == 0) {
    sqdist = make_float3(sqrtf(sqdist.x), sqrtf(sqdist.y), sqrtf(sqdist.z));
  }
  return sqdist;
}

ccl_device float mx_worley_noise_float(const float3 p,
                                       const float jitter,
                                       const int style,
                                       const int metric)
{
  int X, Y, Z;
  const float3 localpos = make_float3(
      mx_floorfrac(p.x, &X), mx_floorfrac(p.y, &Y), mx_floorfrac(p.z, &Z));
  float sqdist = 1e6f;
  float3 minpos = make_float3(0.0f, 0.0f, 0.0f);
  for (int x = -1; x <= 1; ++x) {
    for (int y = -1; y <= 1; ++y) {
      for (int z = -1; z <= 1; ++z) {
        const float dist = mx_worley_distance(localpos, x, y, z, X, Y, Z, jitter, metric);
        const float3 cellpos = mx_worley_cell_position(x, y, z, X, Y, Z, jitter) - localpos;
        if (dist < sqdist) {
          sqdist = dist;
          minpos = cellpos;
        }
      }
    }
  }
  if (style == 1) {
    return mx_cell_noise_float(minpos + p);
  }
  if (metric == 0) {
    sqdist = sqrtf(sqdist);
  }
  return sqdist;
}

ccl_device float2 mx_worley_noise_vec2(const float3 p,
                                       const float jitter,
                                       const int style,
                                       const int metric)
{
  int X, Y, Z;
  const float3 localpos = make_float3(
      mx_floorfrac(p.x, &X), mx_floorfrac(p.y, &Y), mx_floorfrac(p.z, &Z));
  float2 sqdist = make_float2(1e6f, 1e6f);
  float3 minpos = make_float3(0.0f, 0.0f, 0.0f);
  for (int x = -1; x <= 1; ++x) {
    for (int y = -1; y <= 1; ++y) {
      for (int z = -1; z <= 1; ++z) {
        const float dist = mx_worley_distance(localpos, x, y, z, X, Y, Z, jitter, metric);
        const float3 cellpos = mx_worley_cell_position(x, y, z, X, Y, Z, jitter) - localpos;
        if (dist < sqdist.x) {
          sqdist.y = sqdist.x;
          sqdist.x = dist;
          minpos = cellpos;
        }
        else if (dist < sqdist.y) {
          sqdist.y = dist;
        }
      }
    }
  }
  if (style == 1) {
    const float3 tmp = mx_cell_noise_vec3(minpos + p);
    return make_float2(tmp.x, tmp.y);
  }
  if (metric == 0) {
    sqdist = make_float2(sqrtf(sqdist.x), sqrtf(sqdist.y));
  }
  return sqdist;
}

ccl_device float3 mx_worley_noise_vec3(const float3 p,
                                       const float jitter,
                                       const int style,
                                       const int metric)
{
  int X, Y, Z;
  const float3 localpos = make_float3(
      mx_floorfrac(p.x, &X), mx_floorfrac(p.y, &Y), mx_floorfrac(p.z, &Z));
  float3 sqdist = make_float3(1e6f, 1e6f, 1e6f);
  float3 minpos = make_float3(0.0f, 0.0f, 0.0f);
  for (int x = -1; x <= 1; ++x) {
    for (int y = -1; y <= 1; ++y) {
      for (int z = -1; z <= 1; ++z) {
        const float dist = mx_worley_distance(localpos, x, y, z, X, Y, Z, jitter, metric);
        const float3 cellpos = mx_worley_cell_position(x, y, z, X, Y, Z, jitter) - localpos;
        if (dist < sqdist.x) {
          sqdist.z = sqdist.y;
          sqdist.y = sqdist.x;
          sqdist.x = dist;
          minpos = cellpos;
        }
        else if (dist < sqdist.y) {
          sqdist.z = sqdist.y;
          sqdist.y = dist;
        }
        else if (dist < sqdist.z) {
          sqdist.z = dist;
        }
      }
    }
  }
  if (style == 1) {
    return mx_cell_noise_vec3(minpos + p);
  }
  if (metric == 0) {
    sqdist = make_float3(sqrtf(sqdist.x), sqrtf(sqdist.y), sqrtf(sqdist.z));
  }
  return sqdist;
}

CCL_NAMESPACE_END

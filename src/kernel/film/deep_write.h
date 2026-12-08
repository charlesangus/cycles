/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/film/write.h"
#include "util/atomic.h"

#ifndef __KERNEL_GPU__
#  include <atomic>
#endif

CCL_NAMESPACE_BEGIN

/* -------------------------------------------------------------------- */
/** \name Deep Sample Writing
 *
 * Functions for writing deep samples during path tracing.
 *
 * Every camera path writes a sample where its camera ray meets a surface or volume (bounce 0,
 * including the surfaces behind transparent ones). The path remembers that sample (its slot,
 * path / shadow_path deep_slot), and every light contribution it adds to the combined pass is
 * also added to the sample's RGB: each deep sample carries the light of the paths that hit it,
 * not the pixel's mixed colour. `stop` sums the deep weight of the paths that ended there, and the
 * output driver turns stop / light per depth into deep alpha and colour (DeepOutputDriver).
 *
 * A path stops with its deep weight (path deep_weight, 1 from the camera). Past each surface it
 * goes on through transparently and each volume segment it crosses, it carries on with
 * deep_transmitted, its throughput's share as the colour pass's alpha follows it, and the surface
 * or segment keeps the rest, a volume's shared out among its samples by their opacity. So the
 * stops of each path add up to one minus the throughput it carries out, which is the colour pass's
 * alpha, whether a volume is crossed or scattered in.
 *
 * An estimator can raise a path's throughput (a volume's Russian roulette, chromatic null
 * scattering, a closure evaluated in the transparent direction), which would take a negative
 * stop. deep_weight is instead the lowest deep_transmitted the path has had: it never rises, so
 * no stop is negative, and the path owes deep_transmitted - deep_weight back. It pays that off by
 * stopping less at its next surfaces and segments, and a path that reaches a transparent
 * background still owing gives it back from its last sample.
 * \{ */

#ifdef __DEEP_OUTPUT__

#  define DEEP_SLOT_NONE 0xFFFFFFFFu

/* A sample is a slot of kernel_data.film.deep_stride floats (DeepRenderBuffers): depth, back
 * depth, the paths that ended there (see above) and the path samples merged in; the full layout
 * adds the light and the kernel object hit (OBJECT_NONE for the background), the opacity layout
 * stops after the counts. The host reads them in DeepRenderBuffers::get_pixel_samples. */
#  define DEEP_SLOT_Z 0
#  define DEEP_SLOT_Z_BACK 1
#  define DEEP_SLOT_STOP 2
#  define DEEP_SLOT_COUNT 3
#  define DEEP_SLOT_R 4
#  define DEEP_SLOT_G 5
#  define DEEP_SLOT_B 6
#  define DEEP_SLOT_OBJECT 7
#  define DEEP_SLOT_FULL_STRIDE 8

/* Makes a newly claimed sample's fields visible before its depth, which publishes it to the other
 * paths of the pixel (they skip slots whose depth is still 0). */
#  if defined(__KERNEL_CUDA__) || defined(__KERNEL_HIP__)
#    define deep_publish_fence() __threadfence()
#  elif !defined(__KERNEL_GPU__)
#    define deep_publish_fence() std::atomic_thread_fence(std::memory_order_release)
#  else
#    define deep_publish_fence() ((void)0)
#  endif

/* Same depth for the merge: surfaces whose fronts are within the merge threshold, and volume
 * segments that overlap by more than half of the shorter one. A volume is split into pieces
 * (shade_volume.h) finer than the threshold at full detail, so fronts alone would merge one path's
 * touching pieces into a sample twice as opaque with a gap behind it. Samples of different objects
 * stay apart so each keeps its own id. */
ccl_device_inline bool deep_same_depth(const float z,
                                       const float z_back,
                                       const bool volume,
                                       const float sz,
                                       const float sz_back,
                                       const float threshold)
{
  const bool svolume = sz_back > sz + 1e-6f;
  if (volume != svolume) {
    return false;
  }
  if (!volume) {
    return fabsf(z - sz) < threshold;
  }
  return fminf(z_back, sz_back) - fmaxf(z, sz) > 0.5f * fminf(z_back - z, sz_back - sz);
}

/**
 * Add a camera path's hit to the pixel's deep samples and return the float offset of the slot it
 * went to (DEEP_SLOT_NONE only when there is no buffer).
 *
 * Paths at the same depth (deep_merge_threshold) share one sample: its light, stops and path count
 * add up as they are traced, so a pixel needs a slot per surface (or volume segment) it sees, not
 * per path sample. A new depth claims a slot; when the pixel's slots are full the path joins the
 * nearest depth instead of being lost. Slots are zeroed before the render (DeepRenderBuffers),
 * every field but the depths is accumulated atomically, and a claimed slot is published by writing
 * its front depth last (> 0: depths start at the near clip).
 *
 * \param object: The kernel object hit (OBJECT_NONE for none).
 * \param stop: The path's deep weight ending here (a volume sample's share of it).
 * \param z: Front depth (distance from camera)
 * \param z_back: Back depth (same as z for surfaces, different for volumes)
 */
ccl_device_inline uint32_t
film_write_deep_sample_transparent(KernelGlobals kg,
                                   const uint32_t pixel_index,
                                   ccl_global float *ccl_restrict deep_samples,
                                   ccl_global uint32_t *ccl_restrict sample_counts,
                                   const int object,
                                   const float z,
                                   const float z_back,
                                   const float stop = 1.0f)
{
  /* Bounds check: ensure pixel index is within allocated buffer. */
  const uint32_t num_pixels = kernel_data.film.deep_width * kernel_data.film.deep_height;
  const uint32_t max_samples = kernel_data.film.deep_max_samples;
  if (pixel_index >= num_pixels || max_samples == 0 || !(z > 0.0f)) {
    return DEEP_SLOT_NONE;
  }
  const uint32_t stride = (uint32_t)kernel_data.film.deep_stride;
  const bool full = stride >= DEEP_SLOT_FULL_STRIDE;
  const uint64_t base = (uint64_t)pixel_index * max_samples;
  if ((base + max_samples) * stride > (uint64_t)DEEP_SLOT_NONE) {
    return DEEP_SLOT_NONE;
  }

  const bool volume = z_back > z + 1e-6f;
  const float threshold = kernel_data.film.deep_merge_threshold;
  const float id = __uint_as_float((uint)object);
  uint32_t slot = DEEP_SLOT_NONE;

  /* A sample at this depth already? (The opacity layout has no ids to keep apart.) */
  const uint32_t n = min(sample_counts[pixel_index], max_samples);
  for (uint32_t i = 0; i < n; i++) {
    const ccl_global float *s = deep_samples + (base + i) * stride;
    const float sz = s[DEEP_SLOT_Z];
    if (sz > 0.0f && (!full || __float_as_uint(s[DEEP_SLOT_OBJECT]) == (uint)object) &&
        deep_same_depth(z, z_back, volume, sz, s[DEEP_SLOT_Z_BACK], threshold))
    {
      slot = (uint32_t)((base + i) * stride);
      break;
    }
  }

  if (slot == DEEP_SLOT_NONE) {
    const uint32_t idx = atomic_fetch_and_add_uint32(&sample_counts[pixel_index], 1);
    if (idx < max_samples) {
      /* A new depth (another path of the pixel may claim the same one at the same time: the
       * output driver merges such pairs). */
      slot = (uint32_t)((base + idx) * stride);
      deep_samples[slot + DEEP_SLOT_Z_BACK] = z_back;
      if (full) {
        deep_samples[slot + DEEP_SLOT_OBJECT] = id;
      }
      deep_publish_fence();
      deep_samples[slot + DEEP_SLOT_Z] = z;
    }
    else {
      /* Full: join the nearest published depth, volumes preferring volumes and then each object
       * its own samples, so a slot's id only covers another object's paths when that object has
       * no slot left (a slot has no room to count each object's stops). */
      atomic_fetch_and_add_uint32(&sample_counts[pixel_index], (uint32_t)-1);
      int best_rank = 4;
      float best = FLT_MAX;
      for (uint32_t i = 0; i < max_samples; i++) {
        const ccl_global float *s = deep_samples + (base + i) * stride;
        const float sz = s[DEEP_SLOT_Z];
        if (!(sz > 0.0f)) {
          continue;
        }
        const bool svolume = s[DEEP_SLOT_Z_BACK] > sz + 1e-6f;
        const bool sobject = !full || __float_as_uint(s[DEEP_SLOT_OBJECT]) == (uint)object;
        const int rank = (svolume != volume ? 2 : 0) + (sobject ? 0 : 1);
        const float d = fabsf(sz - z);
        if (rank < best_rank || (rank == best_rank && d < best)) {
          best_rank = rank;
          best = d;
          slot = (uint32_t)((base + i) * stride);
        }
      }
      if (slot == DEEP_SLOT_NONE) {
        return DEEP_SLOT_NONE;
      }
    }
  }

  /* RGB gathers the path's light as it is traced (film_deep_add_light). */
  atomic_add_and_fetch_float(&deep_samples[slot + DEEP_SLOT_STOP], stop);
  atomic_add_and_fetch_float(&deep_samples[slot + DEEP_SLOT_COUNT], 1.0f);
  return slot;
}

/**
 * Write the deep sample of the opaque background.
 */
ccl_device_inline uint32_t film_write_deep_sample(KernelGlobals kg,
                                                  const uint32_t pixel_index,
                                                  ccl_global float *ccl_restrict deep_samples,
                                                  ccl_global uint32_t *ccl_restrict sample_counts,
                                                  const float z,
                                                  const float z_back,
                                                  const float stop = 1.0f)
{
  return film_write_deep_sample_transparent(
      kg, pixel_index, deep_samples, sample_counts, OBJECT_NONE, z, z_back, stop);
}

/**
 * Write a volumetric deep sample: z to z_back is the segment, `stop` the path's weight times its
 * opacity, and its colour the light scattered or emitted in it.
 *
 * \param z_entry: Depth where ray enters the volume.
 * \param z_exit: Depth where ray exits the volume.
 */
ccl_device_inline uint32_t
film_write_deep_sample_volume(KernelGlobals kg,
                              const uint32_t pixel_index,
                              ccl_global float *ccl_restrict deep_samples,
                              ccl_global uint32_t *ccl_restrict sample_counts,
                              const int object,
                              const float stop,
                              const float z_entry,
                              const float z_exit)
{
  return film_write_deep_sample_transparent(
      kg, pixel_index, deep_samples, sample_counts, object, z_entry, z_exit, stop);
}

/* Count a camera path of the pixel. The output driver resolves the samples' stops against the
 * paths through the pixel (DeepOutputDriver::populate_pixel_samples), including those that leave
 * no sample. The path counts follow the pixels' slot counts in the counts buffer. */
ccl_device_inline void film_deep_count_path(KernelGlobals kg, const uint32_t pixel_index)
{
  if (!kernel_data.film.use_deep_output) {
    return;
  }
  ccl_global uint32_t *sample_counts = (ccl_global uint32_t *)
                                           kernel_data.film.deep_sample_counts_ptr;
  const uint32_t num_pixels = kernel_data.film.deep_width * kernel_data.film.deep_height;
  if (!sample_counts || pixel_index >= num_pixels) {
    return;
  }
  atomic_fetch_and_add_uint32(&sample_counts[num_pixels + pixel_index], 1);
}

/* Add a light contribution of a path to its deep sample. */
ccl_device_inline void film_deep_add_light(KernelGlobals kg,
                                           const uint32_t slot,
                                           const Spectrum contribution)
{
  if (slot == DEEP_SLOT_NONE || !kernel_data.film.use_deep_output ||
      kernel_data.film.deep_stride < DEEP_SLOT_FULL_STRIDE)
  {
    return;
  }
  ccl_global float *deep_samples = (ccl_global float *)kernel_data.film.deep_samples_ptr;
  if (!deep_samples) {
    return;
  }
  const float3 rgb = spectrum_to_rgb(contribution);
  atomic_add_and_fetch_float(&deep_samples[slot + DEEP_SLOT_R], rgb.x);
  atomic_add_and_fetch_float(&deep_samples[slot + DEEP_SLOT_G], rgb.y);
  atomic_add_and_fetch_float(&deep_samples[slot + DEEP_SLOT_B], rgb.z);
}

/* The sample's stop gives back `weight` of the path's deep weight. */
ccl_device_inline void film_deep_pass_through(KernelGlobals kg,
                                              const uint32_t slot,
                                              const float weight)
{
  if (slot == DEEP_SLOT_NONE || !kernel_data.film.use_deep_output) {
    return;
  }
  ccl_global float *deep_samples = (ccl_global float *)kernel_data.film.deep_samples_ptr;
  if (deep_samples) {
    atomic_add_and_fetch_float(&deep_samples[slot + DEEP_SLOT_STOP], -weight);
  }
}

/* The camera path carries on past a surface or volume segment with deep_transmitted
 * `continued`: it stops there with what of its deep weight that leaves. */
ccl_device_inline float film_deep_stop(ConstIntegratorState state, const float continued)
{
  const float weight = INTEGRATOR_STATE(state, path, deep_weight);
  return weight - fminf(weight, continued);
}

ccl_device_inline void film_deep_continue(IntegratorState state, const float continued)
{
  INTEGRATOR_STATE_WRITE(state, path, deep_weight) = fminf(
      INTEGRATOR_STATE(state, path, deep_weight), continued);
  INTEGRATOR_STATE_WRITE(state, path, deep_transmitted) = continued;
}

/* The camera path reached a transparent background, where the colour pass counts
 * deep_transmitted as let through: it gives back what it stopped beyond that. */
ccl_device_inline void film_deep_reach_transparent_background(KernelGlobals kg,
                                                              ConstIntegratorState state)
{
  if (!kernel_data.film.use_deep_output || INTEGRATOR_STATE(state, path, bounce) != 0) {
    return;
  }
  const float owed = INTEGRATOR_STATE(state, path, deep_transmitted) -
                     INTEGRATOR_STATE(state, path, deep_weight);
  if (owed > 0.0f) {
    film_deep_pass_through(kg, INTEGRATOR_STATE(state, path, deep_slot), owed);
  }
}

/** \} */

#endif /* __DEEP_OUTPUT__ */

CCL_NAMESPACE_END

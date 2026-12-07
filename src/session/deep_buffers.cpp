/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "session/deep_buffers.h"

#include "device/device.h"
#include "util/algorithm.h"
#include "util/log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <utility>

CCL_NAMESPACE_BEGIN

namespace {
constexpr float deep_volume_depth_epsilon = 1e-6f;
}  // namespace

/* -------------------------------------------------------------------- */
/** \name Deep Render Buffers Implementation
 * \{ */

DeepRenderBuffers::DeepRenderBuffers(Device *device)
    : sample_counts_(device, "deep_sample_counts", MEM_READ_WRITE),
      sample_data_(device, "deep_sample_data", MEM_READ_WRITE),
      device_(device)
{
}

DeepRenderBuffers::~DeepRenderBuffers()
{
  sample_counts_.free();
  sample_data_.free();
}

bool DeepRenderBuffers::reset(int new_width, int new_height, int new_max_samples, int new_stride)
{
  width_ = new_width;
  height_ = new_height;
  max_samples_per_pixel_ = new_max_samples;
  stride_ = new_stride;

  const size_t num_pixels = static_cast<size_t>(width_) * height_;
  const size_t max_total_samples = num_pixels * max_samples_per_pixel_;

  /* Every pixel gets max_samples_per_pixel slots: the kernel claims them without a host pass. */
  bool allocated = true;
  try {
    sample_counts_.alloc(num_pixels * 2);
    sample_data_.alloc(max_total_samples * stride_);
    zero();
  }
  catch (const std::bad_alloc &) {
    allocated = false;
  }
  allocated = allocated && sample_counts_.device_pointer != 0 && sample_data_.device_pointer != 0;
  if (!allocated) {
    sample_counts_.free();
    sample_data_.free();
    width_ = 0;
    height_ = 0;
    d_sample_counts_ = 0;
    d_sample_data_ = 0;
    return false;
  }

  d_sample_counts_ = sample_counts_.device_pointer;
  d_sample_data_ = sample_data_.device_pointer;

  LOG_DEBUG << "Deep buffers allocated: " << width_ << "x" << height_ << " with max "
            << max_samples_per_pixel_ << " samples/pixel of " << stride_ << " floats ("
            << (max_total_samples * stride_ * sizeof(float)) / (1024 * 1024) << " MB)";
  return true;
}

void DeepRenderBuffers::zero()
{
  sample_counts_.zero_to_device();
  sample_data_.zero_to_device();
}

bool DeepRenderBuffers::copy_from_device()
{
  if (!is_allocated()) {
    return false;
  }

  sample_counts_.copy_from_device();
  sample_data_.copy_from_device();

  return true;
}

void DeepRenderBuffers::copy_to_device()
{
  if (!is_allocated()) {
    return;
  }

  sample_counts_.copy_to_device();
  sample_data_.copy_to_device();

  /* Cache device pointers for kernel access. */
  d_sample_counts_ = sample_counts_.device_pointer;
  d_sample_data_ = sample_data_.device_pointer;
}

void DeepRenderBuffers::get_pixel_samples(const size_t pixel_index,
                                          vector<DeepSampleData> &out_samples) const
{
  out_samples.clear();
  if (!is_allocated() || pixel_index >= static_cast<size_t>(width_) * height_) {
    return;
  }

  /* A pixel whose slots are full may count one claim too many for a moment (deep_write.h). */
  const uint32_t num_samples = std::min(sample_counts_.data()[pixel_index],
                                        uint32_t(max_samples_per_pixel_));
  const float *slot = sample_data_.data() + pixel_index * max_samples_per_pixel_ * stride_;
  out_samples.resize(num_samples);
  for (uint32_t i = 0; i < num_samples; i++, slot += stride_) {
    DeepSampleData &out = out_samples[i];
    out.z = slot[0];
    out.z_back = slot[1];
    out.stop = slot[2];
    out.count = slot[3];
    if (stride_ >= DEEP_STRIDE_FULL) {
      out.r = slot[4];
      out.g = slot[5];
      out.b = slot[6];
      memcpy(&out.object, slot + 7, sizeof(out.object));
    }
  }
}

uint32_t DeepRenderBuffers::get_pixel_path_count(const size_t pixel_index) const
{
  const size_t num_pixels = static_cast<size_t>(width_) * height_;
  if (!is_allocated() || pixel_index >= num_pixels) {
    return 0;
  }
  return sample_counts_.data()[num_pixels + pixel_index];
}

void DeepRenderBuffers::sort_and_merge(vector<DeepSampleData> &samples) const
{
  std::sort(samples.begin(), samples.end());
  if (samples.size() <= 1) {
    return;
  }

  /* The stops of each object in the merged sample being built, so the object with the most stops
   * over all the samples merged in gives its id, not the last one to outweigh the running total.
   */
  vector<std::pair<uint32_t, float>> object_stops;
  size_t w = 0;
  for (size_t r = 0; r < samples.size(); r++) {
    const DeepSampleData cur = samples[r];
    if (w > 0) {
      DeepSampleData &prev = samples[w - 1];
      const bool prev_volume = prev.z_back > prev.z + deep_volume_depth_epsilon;
      const bool cur_volume = cur.z_back > cur.z + deep_volume_depth_epsilon;
      /* As the kernel merges (deep_same_depth in kernel/film/deep_write.h). */
      const bool close = std::abs(cur.z - prev.z) < depth_merge_threshold_ ||
                         (prev_volume && std::min(prev.z_back, cur.z_back) - cur.z >
                                             0.5f * std::min(prev.z_back - prev.z,
                                                             cur.z_back - cur.z));
      if (prev_volume == cur_volume && close) {
        bool found = false;
        for (std::pair<uint32_t, float> &entry : object_stops) {
          if (entry.first == cur.object) {
            entry.second += cur.stop;
            found = true;
            break;
          }
        }
        if (!found) {
          object_stops.emplace_back(cur.object, cur.stop);
        }
        /* Ties keep the front-most object. */
        float best_stop = object_stops[0].second;
        prev.object = object_stops[0].first;
        for (const std::pair<uint32_t, float> &entry : object_stops) {
          if (entry.second > best_stop) {
            best_stop = entry.second;
            prev.object = entry.first;
          }
        }
        prev.r += cur.r;
        prev.g += cur.g;
        prev.b += cur.b;
        prev.stop += cur.stop;
        prev.count += cur.count;
        prev.z_back = prev_volume ? std::max(prev.z_back, cur.z_back) : prev.z;
        continue;
      }
    }
    object_stops.clear();
    object_stops.emplace_back(cur.object, cur.stop);
    samples[w++] = cur;
  }
  samples.resize(w);
}

/** \} */

CCL_NAMESPACE_END

/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "device/device.h"
#include "util/types.h"
#include "util/vector.h"

CCL_NAMESPACE_BEGIN

/* -------------------------------------------------------------------- */
/** \name Deep Sample Data Structure
 *
 * A deep sample as the host reads it from the kernel's slots (kernel/film/deep_write.h): its
 * depths, coverage, light and object.
 * \{ */

/* The floats of a kernel slot: the opacity layout ends after count, the full layout after object
 * (DEEP_SLOT_* in kernel/film/deep_write.h). */
enum DeepSlotStride { DEEP_STRIDE_OPACITY = 4, DEEP_STRIDE_FULL = 8 };

struct DeepSampleData {
  /* Front depth (ray hit distance from camera). */
  float z = 0.0f;
  /* Back depth (for volumetric samples, equals z for surfaces). */
  float z_back = 0.0f;
  /* Paths that ended at this sample, and how many path samples it holds (kernel/film/deep_write.h:
   * RGB is the light those paths gathered). */
  float stop = 0.0f;
  float count = 0.0f;
  float r = 0.0f, g = 0.0f, b = 0.0f;
  /* The kernel object the paths hit (~0 for none, and in the opacity layout). */
  uint32_t object = ~0u;

  /* Compare by depth for sorting. */
  bool operator<(const DeepSampleData &other) const
  {
    return z < other.z;
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deep Render Buffers
 *
 * Manages per-pixel deep sample storage during rendering.
 * Uses a fixed maximum samples per pixel with atomic counting, each sample a slot of `stride`
 * floats.
 * \{ */

class DeepRenderBuffers {
 public:
  explicit DeepRenderBuffers(Device *device);
  ~DeepRenderBuffers();

  /* Reset buffers for new render. False, with nothing allocated, when the host or the device has
   * no room for them. */
  bool reset(int width, int height, int max_samples, int stride);

  /* Clear all sample data. */
  void zero();

  /* Copy data from device to host for output. */
  bool copy_from_device();

  /* Copy configuration to device before render. */
  void copy_to_device();

  /* The samples of a pixel (host-side, after copy_from_device), in slot order. */
  void get_pixel_samples(size_t pixel_index, vector<DeepSampleData> &out_samples) const;

  /* The camera paths traced through a pixel (host-side, after copy_from_device). */
  uint32_t get_pixel_path_count(size_t pixel_index) const;

  /* Sorts samples front to back and merges those within the depth merge threshold, and volume
   * segments overlapping by more than half of the shorter one: their light, stops and counts add
   * up, and the object with more stops gives the merged sample its id. */
  void sort_and_merge(vector<DeepSampleData> &samples) const;

  int get_width() const
  {
    return width_;
  }

  int get_height() const
  {
    return height_;
  }

  int get_max_samples_per_pixel() const
  {
    return max_samples_per_pixel_;
  }

  int get_stride() const
  {
    return stride_;
  }

  void set_depth_merge_threshold(const float threshold)
  {
    depth_merge_threshold_ = threshold;
  }

  const device_vector<uint32_t> &get_sample_counts() const
  {
    return sample_counts_;
  }

  uint32_t *get_sample_counts_data()
  {
    return sample_counts_.data();
  }

  /* The slots as the kernel lays them out: max_samples_per_pixel * stride floats a pixel. */
  const device_vector<float> &get_slot_data() const
  {
    return sample_data_;
  }

  float *get_slot_data_data()
  {
    return sample_data_.data();
  }

  device_ptr get_sample_counts_device_ptr() const
  {
    return d_sample_counts_;
  }

  device_ptr get_sample_data_device_ptr() const
  {
    return d_sample_data_;
  }

 private:
  Device *device_;

  /* Buffer parameters. */
  int width_ = 0;
  int height_ = 0;

  /* Configuration from scene settings. */
  int max_samples_per_pixel_ = 16;
  int stride_ = DEEP_STRIDE_FULL;
  float depth_merge_threshold_ = 0.01f;

  /* Per-pixel counts, atomic during render: width * height slots claimed, then width * height
   * camera paths traced (kernel/film/deep_write.h). */
  device_vector<uint32_t> sample_counts_;

  /* Slots: width * height * max_samples_per_pixel of stride floats each, organized as
   * pixel[0].samples[0..n], pixel[1].samples[0..n], ... */
  device_vector<float> sample_data_;

  /* Device pointer for kernel access. */
  device_ptr d_sample_counts_ = 0;
  device_ptr d_sample_data_ = 0;

  /* Check if buffers are allocated. */
  bool is_allocated() const
  {
    return width_ > 0 && height_ > 0;
  }
};

/** \} */

CCL_NAMESPACE_END

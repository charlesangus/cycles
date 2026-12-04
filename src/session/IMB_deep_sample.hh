/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup imbuf
 */

#pragma once

#include <cstdint>

namespace blender {

/* Sample data for deep EXR output. */
struct DeepSample {
  float r, g, b, a;
  float z;      /* Front depth. */
  float z_back; /* Back depth. */
  /* The kernel object that covers most of the sample (~0 for none). */
  uint32_t object = ~0u;
};

}  // namespace blender

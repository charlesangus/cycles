/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/output_driver.h"
#include "hydra/render_buffer.h"
#include "hydra/session.h"
#include "session/deep_output_driver.h"
#include "session/session.h"

/* Natron reads the resource as this exact type, so the header is Natron's, unchanged. */
#include "hydra/natron/HydraDeepBuffer.h"

#include <algorithm>
#include <cstdint>
#include <memory>

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdCyclesOutputDriver::HdCyclesOutputDriver(HdCyclesSession *renderParam)
    : _renderParam(renderParam)
{
}

namespace {

void updateAovBuffers(const HdCyclesSession *renderParam, const OutputDriver::Tile &tile)
{
  const HdRenderPassAovBinding &displayAovBinding = renderParam->GetDisplayAovBindingLocked();

  std::vector<float> pixels;

  for (const HdRenderPassAovBinding &aovBinding : renderParam->GetAovBindingsLocked()) {
    if (aovBinding.aovName == HdCyclesDeepAovToken()) {
      continue;  // Written once, from the deep samples, when the render finishes
    }
    if (auto *const renderBuffer = static_cast<HdCyclesRenderBuffer *>(aovBinding.renderBuffer)) {
      if (aovBinding == displayAovBinding && renderBuffer->IsResourceUsed()) {
        continue;  // Display AOV binding is already updated by Cycles display driver
      }

      const HdFormat format = renderBuffer->GetFormat();
      if (format == HdFormatInvalid) {
        continue;  // Skip invalid AOV bindings
      }

      const size_t channels = HdGetComponentCount(format);
      // Avoid extra copy by mapping render buffer directly when dimensions/format match the tile
      if (tile.offset.x == 0 && tile.offset.y == 0 && tile.size.x == renderBuffer->GetWidth() &&
          tile.size.y == renderBuffer->GetHeight() &&
          (format >= HdFormatFloat32 && format <= HdFormatFloat32Vec4))
      {
        float *const data = static_cast<float *>(renderBuffer->Map());
        // Hydra may have reallocated the buffer since the check above; mapping freezes its size
        if (data && tile.size.x == renderBuffer->GetWidth() &&
            tile.size.y == renderBuffer->GetHeight() && renderBuffer->GetFormat() == format)
        {
          TF_VERIFY(tile.get_pass_pixels(aovBinding.aovName.GetString(), channels, data));
        }
        renderBuffer->Unmap();
      }
      else {
        pixels.resize(channels * tile.size.x * tile.size.y);
        if (tile.get_pass_pixels(aovBinding.aovName.GetString(), channels, pixels.data())) {
          const bool isId = aovBinding.aovName == HdAovTokens->primId ||
                            aovBinding.aovName == HdAovTokens->instanceId;
          renderBuffer->Map();
          renderBuffer->WritePixels(pixels.data(),
                                    GfVec2i(tile.offset.x, tile.offset.y),
                                    GfVec2i(tile.size.x, tile.size.y),
                                    channels,
                                    isId);
          renderBuffer->Unmap();
        }
        else {
          TF_RUNTIME_ERROR("Could not find pass for AOV '%s'", aovBinding.aovName.GetText());
        }
      }
    }
  }
}

HdCyclesRenderBuffer *deepRenderBuffer(const HdCyclesSession *renderParam)
{
  for (const HdRenderPassAovBinding &aovBinding : renderParam->GetAovBindingsLocked()) {
    if (aovBinding.aovName == HdCyclesDeepAovToken()) {
      return static_cast<HdCyclesRenderBuffer *>(aovBinding.renderBuffer);
    }
  }
  return nullptr;
}

/* Hands the finished render's deep samples to the cycles:deep render buffer: the samples as its
 * resource, and their front-to-back composite as its pixels. Only a whole-image tile is handled,
 * as the deep buffers cover the full frame. */
void updateDeepBuffer(const HdCyclesSession *renderParam, const OutputDriver::Tile &tile)
{
  HdCyclesRenderBuffer *const renderBuffer = deepRenderBuffer(renderParam);
  DeepOutputDriver *const deep = renderParam->session->get_deep_output_driver();
  if (!renderBuffer || !deep || !deep->is_enabled()) {
    return;
  }
  const int width = deep->get_width();
  const int height = deep->get_height();
  if (tile.offset.x != 0 || tile.offset.y != 0 || tile.size.x != width || tile.size.y != height) {
    TF_RUNTIME_ERROR("Deep output needs a whole-image tile (%dx%d at %d,%d for a %dx%d image)",
                     tile.size.x,
                     tile.size.y,
                     tile.offset.x,
                     tile.offset.y,
                     width,
                     height);
    return;
  }

  /* A string resource tells the host why there are no samples. */
  if (!deep->get_failure().empty()) {
    renderBuffer->SetResource(
        VtValue("Cycles could not render deep samples: " + deep->get_failure()));
    return;
  }

  const size_t numPixels = size_t(width) * size_t(height);
  std::vector<float> beauty(numPixels * 4);
  if (tile.get_pass_pixels(HdAovTokens->color.GetString(), 4, beauty.data())) {
    deep->set_beauty_buffer(beauty.data(), width, height);
  }
  const std::unique_ptr<std::vector<std::vector<blender::DeepSample>>> samples(
      deep->get_processed_deep_data());
  if (!samples || samples->size() != numPixels) {
    renderBuffer->SetResource(VtValue(std::string("Cycles produced no deep samples")));
    return;
  }

  /* Channels in the order Natron's own delegates give them: Z, ZBack, A, then the colour. */
  enum { kZ, kZBack, kA, kR, kG, kB, kChannels };
  auto handed = std::make_shared<Natron::HydraDeepSamples>();
  handed->sampleCounts.resize(numPixels);
  handed->offsets.resize(numPixels);
  uint64_t total = 0;
  for (size_t p = 0; p < numPixels; ++p) {
    handed->offsets[p] = total;
    handed->sampleCounts[p] = uint32_t((*samples)[p].size());
    total += handed->sampleCounts[p];
  }
  handed->channels.assign(kChannels, std::vector<float>(total));
  std::vector<float> flat(numPixels * 4, 0.0f);
  for (size_t p = 0; p < numPixels; ++p) {
    float *const out = flat.data() + p * 4;
    uint64_t i = handed->offsets[p];
    for (const blender::DeepSample &s : (*samples)[p]) {
      handed->channels[kZ][i] = s.z;
      handed->channels[kZBack][i] = s.z_back;
      handed->channels[kA][i] = s.a;
      handed->channels[kR][i] = s.r;
      handed->channels[kG][i] = s.g;
      handed->channels[kB][i] = s.b;
      ++i;
      const float t = 1.0f - out[3];
      out[0] += t * s.r;
      out[1] += t * s.g;
      out[2] += t * s.b;
      out[3] += t * s.a;
    }
  }

  Natron::HydraDeepBuffer result;
  result.width = uint32_t(width);
  result.height = uint32_t(height);
  result.channelNames = {"Z", "ZBack", "A", "R", "G", "B"};
  result.samples = std::move(handed);

  /* Map() gives nothing while a resource is set, so the flat pixels go in first. */
  renderBuffer->SetResource(VtValue());
  if (renderBuffer->GetFormat() == HdFormatFloat32Vec4) {
    auto *const data = static_cast<float *>(renderBuffer->Map());
    if (data && renderBuffer->GetWidth() == unsigned(width) &&
        renderBuffer->GetHeight() == unsigned(height) &&
        renderBuffer->GetFormat() == HdFormatFloat32Vec4)
    {
      std::copy(flat.begin(), flat.end(), data);
    }
    renderBuffer->Unmap();
  }
  renderBuffer->SetResource(VtValue(std::move(result)));
}

}  // namespace

void HdCyclesOutputDriver::write_render_tile(const Tile &tile)
{
  const thread_scoped_lock lock = _renderParam->LockAovBindings();

  updateAovBuffers(_renderParam, tile);
  updateDeepBuffer(_renderParam, tile);
  const uint64_t rendering = _renderParam->session->get_reset_rendering();
  _renderParam->resetsWritten = rendering;
  _renderParam->resetsConverged = rendering;

  // A render a reset cut short leaves its buffers unconverged: the render of that reset is to come
  if (rendering != _renderParam->session->get_reset_requests()) {
    return;
  }

  // Update convergence state of all render buffers
  for (const HdRenderPassAovBinding &aovBinding : _renderParam->GetAovBindingsLocked()) {
    if (auto *const renderBuffer = static_cast<HdCyclesRenderBuffer *>(aovBinding.renderBuffer)) {
      renderBuffer->SetConverged(true);
    }
  }
}

bool HdCyclesOutputDriver::update_render_tile(const Tile &tile)
{
  const thread_scoped_lock lock = _renderParam->LockAovBindings();

  updateAovBuffers(_renderParam, tile);
  _renderParam->resetsWritten = _renderParam->session->get_reset_rendering();

  return true;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

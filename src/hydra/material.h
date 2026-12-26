/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "util/param.h"
#include "util/types_float3.h"
#include "util/unique_ptr.h"

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <pxr/imaging/hd/material.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>

PXR_NAMESPACE_OPEN_SCOPE
class HdRenderIndex;
PXR_NAMESPACE_CLOSE_SCOPE

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Adds the AOV outputs every surface graph has: the instanceId AOV, and one per primvar AOV
 * that writes the primvar under the name `primvars:<name>`. */
void HdCyclesCreateAovOutputs(CCL_NS::ShaderGraph *graph,
                              const std::vector<CCL_NS::ustring> &primvarAovs);

/* What a LightAPI mesh or volume makes of the emission of its material. */
struct HdCyclesGeometryLight {
  enum class MaterialSync { GlowTintsLight, Independent, NoMaterialResponse };

  /* The radiance multiplier of the light's inputs, normalization included. */
  CCL_NS::float3 scale = CCL_NS::make_float3(1.0f, 1.0f, 1.0f);
  std::optional<float> colorTemperature;
  MaterialSync materialSync = MaterialSync::GlowTintsLight;
};

class HdCyclesMaterial;

/* The shader graph of a geometry light: the surface of material, or its volume output when volume
 * is set, with its emission rewritten for light. A null material, or one with no network, stands
 * for Cycles' default surface or volume. */
CCL_NS::unique_ptr<CCL_NS::ShaderGraph> HdCyclesGeometryLightGraph(
    HdCyclesMaterial *material,
    const PXR_NS::HdRenderIndex &renderIndex,
    const HdCyclesGeometryLight &light,
    bool volume,
    const std::vector<CCL_NS::ustring> &primvarAovs);

class HdCyclesMaterial final : public PXR_NS::HdMaterial {
 public:
  HdCyclesMaterial(const PXR_NS::SdfPath &sprimId);
  ~HdCyclesMaterial() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits) override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

  CCL_NS::Shader *GetCyclesShader() const
  {
    return _shader;
  }

  /* The shader for Volume prims: the volume output of the material's graph without a surface or
   * displacement, or null when the graph has never had a volume. */
  CCL_NS::Shader *GetVolumeShader() const
  {
    return _volumeShader;
  }

  /* Rebuilds the shader graph from the render index's scene, after the primvar AOVs the session
   * renders changed. The caller holds the scene lock. */
  void SyncAovOutputs(const PXR_NS::HdRenderIndex &renderIndex, CCL_NS::Scene *scene);

  /* A graph built afresh from the material's network in the render index's scene, or null when
   * there is none. The material's shaders and what it reports to the session are left as they
   * are. */
  CCL_NS::unique_ptr<CCL_NS::ShaderGraph> BuildGraph(const PXR_NS::HdRenderIndex &renderIndex);

 private:
  struct NodeDesc {
    CCL_NS::ShaderNode *node;
    const class UsdToCyclesMapping *mapping;
    /* UsdUVTexture applies rgba * scale + bias to what it samples, which image_texture lacks. */
    float scale[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float bias[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    /* UsdPreviewSurface turns opacity into a cutout when this is above zero. */
    float opacityThreshold = 0.0f;
    /* UsdPreviewSurface's opacity is transmission through a dielectric of its ior rather than
     * alpha: opacityMode transparent, no threshold, an ior that bends light, and an opacity
     * below one or connected. */
    bool opacityRefracts = false;
  };

  void Initialize(PXR_NS::HdRenderParam *renderParam);

  /* Returns true when a change needs the shader graph rebuilt rather than a socket update. */
  bool UpdateParameters(NodeDesc &nodeDesc,
                        PXR_NS::HdMaterialNodeParameterContainerSchema params,
                        const PXR_NS::SdfPath &nodePath,
                        bool opacityConnected);

  bool UpdateParameters(PXR_NS::HdMaterialNetworkSchema network);

  void UpdateConnections(NodeDesc &nodeDesc,
                         PXR_NS::HdMaterialNodeSchema nodeSchema,
                         const PXR_NS::SdfPath &nodePath,
                         CCL_NS::ShaderGraph *shaderGraph);

  CCL_NS::unique_ptr<CCL_NS::ShaderGraph> BuildShaderGraph(
      PXR_NS::HdMaterialNetworkSchema network);
  void PopulateShaderGraph(PXR_NS::HdMaterialNetworkSchema network, CCL_NS::Scene *scene);
  void UpdateVolumeShader(CCL_NS::ShaderGraph *graph, CCL_NS::Scene *scene);
  void PopulateFallbackShaderGraph(bool rebuild = false);

  std::vector<CCL_NS::ustring> PrimvarAovs() const;

  /* Warns with message and keeps it in into, one of the rejection lists below. */
  void Reject(std::vector<std::string> &into, const std::string &message);

  /* Every rejection of the network as last synced, for the session. */
  std::vector<std::string> Rejections() const;
  void ClearRejections();

  void SyncShaderSettings(PXR_NS::HdMaterialNetworkSchema network);

  const HdCyclesSession *_session = nullptr;
  CCL_NS::Shader *_shader = nullptr;
  CCL_NS::Shader *_volumeShader = nullptr;
  std::unordered_map<PXR_NS::SdfPath, NodeDesc, PXR_NS::SdfPath::Hash> _nodes;
  /* Nodes of the network that were not made, each true when its rejection says why and false for
   * one skipped silently. A connection or terminal reading from one is left out without a
   * rejection of its own. */
  std::unordered_map<PXR_NS::SdfPath, bool, PXR_NS::SdfPath::Hash> _unmadeNodes;

  /* What the session could not take of the network as last synced. The graph's (nodes,
   * connections, terminals) change only when the graph is rebuilt, so a parameter edit updates
   * the parameters' in place and keeps them. */
  std::vector<std::string> _graphRejections;
  std::vector<std::string> _parameterRejections;
  std::vector<std::string> _settingRejections;
  /* Set while BuildGraph repeats a build whose rejections were already warned about. */
  bool _quietRejections = false;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE

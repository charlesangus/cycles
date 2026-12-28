/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/material.h"
#include "hydra/node_util.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <unordered_set>

#include <pxr/base/gf/vec4f.h>
#include <pxr/imaging/hd/material.h>
#include <pxr/imaging/hd/materialConnectionSchema.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Normalize a material network node name to a full SdfPath. The schema may
 * provide a full path, a bare identifier, or a relative path (cycles/Diffuse1, for a
 * shader in a scope under the material). A relative name goes under the absolute root,
 * not under the material: the path is only a lookup key, built the same way for nodes,
 * connections and terminals. */
static SdfPath MaterialNodeNameToSdfPath(const TfToken &nodeName)
{
  const std::string &s = nodeName.GetString();
  if (s.empty() || !SdfPath::IsValidPathString(s)) {
    return SdfPath::EmptyPath();
  }
  const SdfPath path(s);
  return path.IsAbsolutePath() ? path : SdfPath::AbsoluteRootPath().AppendPath(path);
}

static bool HasParameters(const HdMaterialNodeSchema &nodeSchema)
{
  const HdMaterialNodeParameterContainerSchema params = nodeSchema.GetParameters();
  return params && !params.GetNames().empty();
}

/* The nodes a connection or a terminal of the network reads from. */
static std::unordered_set<SdfPath, SdfPath::Hash> UpstreamNodes(
    const HdMaterialNetworkSchema &network)
{
  std::unordered_set<SdfPath, SdfPath::Hash> upstream;
  const auto add = [&upstream](HdMaterialConnectionSchema connection) {
    if (const HdTokenDataSourceHandle path = connection.GetUpstreamNodePath()) {
      upstream.insert(MaterialNodeNameToSdfPath(path->GetTypedValue(0.0f)));
    }
  };
  HdMaterialNodeContainerSchema nodes = network.GetNodes();
  for (const TfToken &nodeName : nodes.GetNames()) {
    HdMaterialConnectionVectorContainerSchema inputs = nodes.Get(nodeName).GetInputConnections();
    for (const TfToken &input : inputs.GetNames()) {
      HdMaterialConnectionVectorSchema connections = inputs.Get(input);
      for (size_t i = 0; i < connections.GetNumElements(); i++) {
        add(connections.GetElement(i));
      }
    }
  }
  HdMaterialConnectionContainerSchema terminals = network.GetTerminals();
  for (const TfToken &terminalName : terminals.GetNames()) {
    add(terminals.Get(terminalName));
  }
  return upstream;
}

/* A network node's name as the host knows it: the last element of its path. */
static std::string NodeName(const SdfPath &nodePath)
{
  return nodePath.IsEmpty() ? std::string("<none>") : nodePath.GetName();
}

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(CyclesMaterialTokens,
    (cycles)
    ((cyclesSurface, "cycles:surface"))
    ((cyclesDisplacement, "cycles:displacement"))
    ((cyclesVolume, "cycles:volume"))
    (UsdPreviewSurface)
    (UsdUVTexture)
    (UsdPrimvarReader_float)
    (UsdPrimvarReader_float2)
    (UsdPrimvarReader_float3)
    (UsdPrimvarReader_float4)
    (UsdPrimvarReader_int)
    (UsdTransform2d)
    (a)
    (rgb)
    (r)
    (g)
    (b)
    (result)
    (st)
    (wrapS)
    (wrapT)
    (scale)
    (bias)
    (opacity)
    (opacityThreshold)
    (opacityMode)
    (presence)
    (ior)
    (periodic)
);
// clang-format on

/* Simple class to handle remapping of USDPreviewSurface nodes and parameters to Cycles
 * equivalents. */
class UsdToCyclesMapping {
  using ParamMap = std::unordered_map<TfToken, ustring, TfToken::HashFunctor>;
  using IgnoredSet = std::unordered_set<TfToken, TfToken::HashFunctor>;

 public:
  UsdToCyclesMapping(const char *nodeType, ParamMap paramMap, IgnoredSet ignored = {})
      : _nodeType(nodeType), _paramMap(std::move(paramMap)), _ignored(std::move(ignored))
  {
  }

  /* Inputs with no Cycles counterpart, dropped without a warning. */
  bool isIgnored(const TfToken &name) const
  {
    return _ignored.count(name) != 0;
  }

  ustring nodeType() const
  {
    return _nodeType;
  }

  virtual std::string parameterName(const TfToken &name,
                                    const ShaderInput *inputConnection,
                                    VtValue * /*value*/ = nullptr) const
  {
    /* UsdNode.name -> Node.input. These all follow a simple pattern that we can just
     * remap based on the name or 'Node.input' type. */
    if (inputConnection) {
      if (name == CyclesMaterialTokens->a) {
        return "alpha";
      }
      if (name == CyclesMaterialTokens->rgb) {
        return "color";
      }
      /* TODO: Is there a better mapping than 'color'? */
      if (name == CyclesMaterialTokens->r || name == CyclesMaterialTokens->g ||
          name == CyclesMaterialTokens->b)
      {
        return "color";
      }

      if (name == CyclesMaterialTokens->result) {
        switch (inputConnection->socket_type.type) {
          /* The attribute node's alpha is 1 for any attribute without a fourth component, so a
           * scalar primvar reaches a float input only through its factor. */
          case SocketType::BOOLEAN:
          case SocketType::FLOAT:
          case SocketType::INT:
          case SocketType::UINT:
            return "fac";
          case SocketType::COLOR:
          case SocketType::VECTOR:
          case SocketType::POINT:
          case SocketType::NORMAL:
          default:
            return "color";
        }
      }
    }

    /* Simple mapping case */
    const auto it = _paramMap.find(name);
    return it != _paramMap.end() ? it->second.string() : name.GetString();
  }

 private:
  const ustring _nodeType;
  ParamMap _paramMap;
  IgnoredSet _ignored;
};

class UsdToCyclesTexture : public UsdToCyclesMapping {
 public:
  using UsdToCyclesMapping::UsdToCyclesMapping;

  std::string parameterName(const TfToken &name,
                            const ShaderInput *inputConnection,
                            VtValue *value) const override
  {
    if (value) {
      /* Remap UsdUVTexture.wrapS and UsdUVTexture.wrapT to cycles_image_texture.extension. */
      if (name == CyclesMaterialTokens->wrapS || name == CyclesMaterialTokens->wrapT) {
        const std::string valueString = VtValue::Cast<std::string>(*value).Get<std::string>();

        /* A value of 'repeat' in USD is equivalent to 'periodic' in Cycles. */
        if (valueString == "repeat") {
          *value = VtValue(CyclesMaterialTokens->periodic);
        }

        return "extension";
      }
    }

    return UsdToCyclesMapping::parameterName(name, inputConnection, value);
  }
};

namespace {

bool IsIdentityScaleBias(const float *scale, const float *bias, const int first, const int count)
{
  for (int i = first; i < first + count; i++) {
    if (scale[i] != 1.0f || bias[i] != 0.0f) {
      return false;
    }
  }
  return true;
}

/* Insert `output * scale + bias` after a texture output; float outputs are the alpha channel. */
ShaderOutput *ApplyScaleBias(ShaderGraph *graph,
                             ShaderOutput *output,
                             const float *scale,
                             const float *bias)
{
  if (output->socket_type.type == SocketType::FLOAT) {
    if (IsIdentityScaleBias(scale, bias, 3, 1)) {
      return output;
    }
    MathNode *node = graph->create_node<MathNode>();
    node->set_math_type(NODE_MATH_MULTIPLY_ADD);
    node->set_value2(scale[3]);
    node->set_value3(bias[3]);
    graph->connect(output, node->input("Value1"));
    return node->output("Value");
  }

  if (IsIdentityScaleBias(scale, bias, 0, 3)) {
    return output;
  }
  VectorMathNode *node = graph->create_node<VectorMathNode>();
  node->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
  node->set_vector2(make_float3(scale[0], scale[1], scale[2]));
  node->set_vector3(make_float3(bias[0], bias[1], bias[2]));
  graph->connect(output, node->input("Vector1"));
  return node->output("Vector");
}

class UsdToCycles {
  const UsdToCyclesMapping UsdPreviewSurface = {
      "principled_bsdf",
      {
          {TfToken("diffuseColor"), ustring("base_color")},
          {TfToken("emissiveColor"), ustring("emission_color")},
          {TfToken("clearcoat"), ustring("coat_weight")},
          {TfToken("clearcoatColor"), ustring("coat_tint")},
          {TfToken("clearcoatRoughness"), ustring("coat_roughness")},
          {TfToken("opacity"), ustring("alpha")},
      },
      /* Principled has no F0 input to drive a specular workflow with, a path tracer computes
       * occlusion itself, and a displacement input would need tessellation to displace. */
      {TfToken("useSpecularWorkflow"),
       TfToken("specularColor"),
       TfToken("occlusion"),
       TfToken("displacement")}};
  const UsdToCyclesTexture UsdUVTexture = {
      "image_texture",
      {
          {CyclesMaterialTokens->st, ustring("vector")},
          {CyclesMaterialTokens->wrapS, ustring("extension")},
          {CyclesMaterialTokens->wrapT, ustring("extension")},
          {TfToken("file"), ustring("filename")},
          {TfToken("sourceColorSpace"), ustring("colorspace")},
      },
      {TfToken("fallback")}};
  const UsdToCyclesMapping UsdPrimvarReader = {
      "attribute", {{TfToken("varname"), ustring("attribute")}}, {TfToken("fallback")}};

 public:
  const UsdToCyclesMapping *findUsd(const TfToken &usdNodeType)
  {
    if (usdNodeType == CyclesMaterialTokens->UsdPreviewSurface) {
      return &UsdPreviewSurface;
    }
    if (usdNodeType == CyclesMaterialTokens->UsdUVTexture) {
      return &UsdUVTexture;
    }
    if (usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float2 ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float3 ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float4 ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_int)
    {
      return &UsdPrimvarReader;
    }

    return nullptr;
  }
  const UsdToCyclesMapping *findCycles(const ustring & /*cyclesNodeType*/)
  {
    return nullptr;
  }
};
TfStaticData<UsdToCycles> sUsdToCyles;

}  // namespace

namespace {

/* Prefer cycles network if it exists, otherwise use universal network. */
HdMaterialNetworkSchema MaterialNetwork(const HdContainerDataSourceHandle &primDs)
{
  const HdMaterialSchema matSchema = HdMaterialSchema::GetFromParent(primDs);
  HdMaterialNetworkSchema network = matSchema.GetMaterialNetwork(CyclesMaterialTokens->cycles);
  if (!network) {
    network = matSchema.GetMaterialNetwork();
  }
  return network;
}

bool IsConnected(HdMaterialNodeSchema nodeSchema, const TfToken &input)
{
  return nodeSchema.GetInputConnections().Get(input).GetNumElements() > 0;
}

void ShareInput(ShaderGraph *graph, ShaderInput *from, ShaderInput *to)
{
  if (from->link) {
    graph->connect(from->link, to);
  }
}

void MoveLink(ShaderGraph *graph, ShaderInput *from, ShaderInput *to)
{
  if (from->link) {
    graph->connect(from->link, to);
    graph->disconnect(from);
  }
}

/* Moves the emission of a Principled BSDF to an Emission node of its own, which the caller adds to
 * the surface. */
EmissionNode *SplitEmission(ShaderGraph *graph, PrincipledBsdfNode *surface)
{
  EmissionNode *emission = graph->create_node<EmissionNode>();
  emission->set_color(surface->get_emission_color());
  emission->set_strength(surface->get_emission_strength());
  MoveLink(graph, surface->input("Emission Color"), emission->input("Color"));
  MoveLink(graph, surface->input("Emission Strength"), emission->input("Strength"));
  surface->set_emission_strength(0.0f);
  return emission;
}

/* The Principled BSDF tints its transmission by its base colour, which UsdPreviewSurface keeps for
 * the diffuse lobe alone: through a black glass nothing would be seen. So the surface becomes its
 * opaque layer, mixed by its transmission weight with clear glass of the same ior, roughness and
 * normal, plus its emission, which opacity does not scale. Metallic and coat live only in the
 * opaque layer, so below opacity 1 they fade with it, where the Principled BSDF alone would keep
 * them over its transmission. */
ShaderOutput *RefractingPreviewSurface(ShaderGraph *graph, PrincipledBsdfNode *surface)
{
  GlassBsdfNode *glass = graph->create_node<GlassBsdfNode>();
  glass->set_color(one_float3());
  glass->set_distribution(surface->get_distribution());
  glass->set_roughness(surface->get_roughness());
  glass->set_IOR(surface->get_ior());
  ShareInput(graph, surface->input("Roughness"), glass->input("Roughness"));
  ShareInput(graph, surface->input("IOR"), glass->input("IOR"));
  ShareInput(graph, surface->input("Normal"), glass->input("Normal"));

  MixClosureNode *mix = graph->create_node<MixClosureNode>();
  mix->set_fac(surface->get_transmission_weight());
  MoveLink(graph, surface->input("Transmission Weight"), mix->input("Fac"));
  surface->set_transmission_weight(0.0f);
  graph->connect(surface->output("BSDF"), mix->input("Closure1"));
  graph->connect(glass->output("BSDF"), mix->input("Closure2"));

  EmissionNode *emission = SplitEmission(graph, surface);

  AddClosureNode *add = graph->create_node<AddClosureNode>();
  graph->connect(mix->output("Closure"), add->input("Closure1"));
  graph->connect(emission->output("Emission"), add->input("Closure2"));
  return add->output("Closure");
}

/* The volume output of graph alone. Without the Surface link the shader has no surface, which
 * makes Cycles skip the volume bounds for camera rays. */
unique_ptr<ShaderGraph> VolumeOnlyGraph(ShaderGraph *graph)
{
  ShaderInput *const volume = graph->output()->input("Volume");
  unique_ptr<ShaderGraph> volumeGraph = make_unique<ShaderGraph>();
  if (volume->link) {
    ShaderNodeSet dependencies;
    ShaderNodeMap nodeMap;
    graph->find_dependencies(dependencies, volume);
    volumeGraph->copy_nodes(dependencies, nodeMap);
    volumeGraph->connect(nodeMap[volume->link->parent]->output(volume->link->name()),
                         volumeGraph->output()->input("Volume"));
  }
  return volumeGraph;
}

/* The Shader's own settings a material's config holds, keyed "cycles:<socket>". */
const char *const kShaderSettings[] = {"emission_sampling_method",
                                       "use_transparent_shadow",
                                       "use_bump_map_correction",
                                       "volume_sampling_method",
                                       "volume_interpolation_method",
                                       "volume_step_rate",
                                       "displacement_method",
                                       "pass_id"};

void SetDefaultValue(Node *node, const SocketType &socket)
{
  switch (socket.type) {
    case SocketType::BOOLEAN:
      node->set(socket, *static_cast<const bool *>(socket.default_value));
      break;
    case SocketType::FLOAT:
      node->set(socket, *static_cast<const float *>(socket.default_value));
      break;
    case SocketType::INT:
    case SocketType::ENUM:
      node->set(socket, *static_cast<const int *>(socket.default_value));
      break;
    default:
      break;
  }
}

}  // namespace

HdCyclesMaterial::HdCyclesMaterial(const SdfPath &sprimId) : HdMaterial(sprimId) {}

void HdCyclesMaterial::Reject(std::vector<std::string> &into, const std::string &message)
{
  if (!_quietRejections) {
    TF_WARN("%s: %s", GetId().GetText(), message.c_str());
  }
  into.push_back(message);
}

void HdCyclesMaterial::ClearRejections()
{
  _graphRejections.clear();
  _parameterRejections.clear();
  _settingRejections.clear();
}

std::vector<std::string> HdCyclesMaterial::Rejections() const
{
  std::vector<std::string> rejections = _graphRejections;
  rejections.insert(rejections.end(), _parameterRejections.begin(), _parameterRejections.end());
  rejections.insert(rejections.end(), _settingRejections.begin(), _settingRejections.end());
  return rejections;
}

/* A setting the config leaves out goes back to its default, so that removing it from the
 * material undoes it. */
void HdCyclesMaterial::SyncShaderSettings(HdMaterialNetworkSchema network)
{
  static const std::string prefix = "cycles:";
  const HdContainerDataSourceHandle config = network.GetConfig().GetContainer();
  std::unordered_set<std::string> authored;

  _settingRejections.clear();
  if (config) {
    for (const TfToken &key : config->GetNames()) {
      const std::string &text = key.GetString();
      if (text.compare(0, prefix.size(), prefix) != 0) {
        continue;
      }
      const std::string name = text.substr(prefix.size());
      const bool known = std::find(std::begin(kShaderSettings), std::end(kShaderSettings), name) !=
                         std::end(kShaderSettings);
      const SocketType *socket = known ? _shader->type->find_input(ustring(name)) : nullptr;
      const HdSampledDataSourceHandle value = HdSampledDataSource::Cast(config->Get(key));
      if (!socket || !value) {
        Reject(_settingRejections, "the material has no setting '" + name + "'");
        continue;
      }
      const VtValue sampled = value->GetValue(0.0f);
      if (socket->type == SocketType::ENUM && sampled.IsHolding<TfToken>() &&
          !socket->enum_values->exists(ustring(sampled.UncheckedGet<TfToken>().GetString())))
      {
        Reject(_settingRejections,
               "the material setting '" + name + "' has no value '" +
                   sampled.UncheckedGet<TfToken>().GetString() + "'");
        continue;
      }
      SetNodeValue(_shader, *socket, sampled);
      if (_volumeShader) {
        SetNodeValue(_volumeShader, *socket, sampled);
      }
      authored.insert(name);
    }
  }
  for (const char *name : kShaderSettings) {
    const SocketType *socket = _shader->type->find_input(ustring(name));
    if (socket && !authored.count(name)) {
      SetDefaultValue(_shader, *socket);
      if (_volumeShader) {
        SetDefaultValue(_volumeShader, *socket);
      }
    }
  }
  if (_volumeShader) {
    _volumeShader->tag_modified();
  }
}

HdCyclesMaterial::~HdCyclesMaterial() = default;

HdDirtyBits HdCyclesMaterial::GetInitialDirtyBitsMask() const
{
  return DirtyBits::DirtyResource | DirtyBits::DirtyParams;
}

void HdCyclesMaterial::Sync(HdSceneDelegate *sceneDelegate,
                            HdRenderParam *renderParam,
                            HdDirtyBits *dirtyBits)
{
  if (*dirtyBits == DirtyBits::Clean) {
    return;
  }

  Initialize(renderParam);

  const SceneLock lock(renderParam);

  const bool dirtyParams = (*dirtyBits & DirtyBits::DirtyParams);
  const bool dirtyResource = (*dirtyBits & DirtyBits::DirtyResource);

  const SdfPath &id = GetId();

  if (dirtyResource || dirtyParams) {
    const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
    const HdContainerDataSourceHandle &primDs = prim.dataSource;

    const HdMaterialNetworkSchema network = MaterialNetwork(primDs);

    if (network) {
      if (!_nodes.empty() && !dirtyResource) {
        _parameterRejections.clear();
        /* The volume shader holds a copy of the graph, so it is rebuilt on any change. */
        if (UpdateParameters(network) || _volumeShader) {
          PopulateShaderGraph(network, lock.scene);
        }
        _shader->tag_modified();
      }
      else {
        PopulateShaderGraph(network, lock.scene);
        _shader->tag_modified();
      }
      SyncShaderSettings(network);
    }
    else {
      TF_RUNTIME_ERROR("Could not get a material network for %s.", id.GetText());
      ClearRejections();
      PopulateFallbackShaderGraph();
    }
    _session->SetMaterialRejections(id, Rejections());
  }

  if (_shader->is_modified()) {
    _shader->tag_update(lock.scene);
  }
  if (_volumeShader && _volumeShader->is_modified()) {
    _volumeShader->tag_update(lock.scene);
  }

  *dirtyBits = DirtyBits::Clean;
}

bool HdCyclesMaterial::UpdateParameters(NodeDesc &nodeDesc,
                                        HdMaterialNodeParameterContainerSchema params,
                                        const SdfPath &nodePath,
                                        const bool opacityConnected)
{
  bool rebuild = false;
  const bool isTexture = nodeDesc.mapping && nodeDesc.mapping->nodeType() == "image_texture";
  const bool isSurface = nodeDesc.mapping && nodeDesc.mapping->nodeType() == "principled_bsdf";

  /* Read first: opacity may be visited before the threshold that decides how it is applied. */
  if (isSurface) {
    float threshold = 0.0f;
    if (auto thresholdDs = params.Get(CyclesMaterialTokens->opacityThreshold).GetValue()) {
      VtValue v = VtValue::Cast<float>(thresholdDs->GetValue(0.0f));
      if (v.IsHolding<float>()) {
        threshold = v.UncheckedGet<float>();
      }
    }
    rebuild |= nodeDesc.opacityThreshold != threshold;
    nodeDesc.opacityThreshold = threshold;

    bool presence = false;
    if (auto modeDs = params.Get(CyclesMaterialTokens->opacityMode).GetValue()) {
      const VtValue v = modeDs->GetValue(0.0f);
      presence = v.IsHolding<TfToken>() &&
                 v.UncheckedGet<TfToken>() == CyclesMaterialTokens->presence;
    }
    float ior = 1.5f;
    if (auto iorDs = params.Get(CyclesMaterialTokens->ior).GetValue()) {
      VtValue v = VtValue::Cast<float>(iorDs->GetValue(0.0f));
      if (v.IsHolding<float>()) {
        ior = v.UncheckedGet<float>();
      }
    }
    float opacity = 1.0f;
    if (auto opacityDs = params.Get(CyclesMaterialTokens->opacity).GetValue()) {
      VtValue v = VtValue::Cast<float>(opacityDs->GetValue(0.0f));
      if (v.IsHolding<float>()) {
        opacity = v.UncheckedGet<float>();
      }
    }
    /* An ior of 1 bends nothing, and Cycles' transmission would still darken the shadow behind. */
    const bool refracts = threshold <= 0.0f && !presence && fabsf(ior - 1.0f) >= 1e-4f &&
                          (opacityConnected || opacity < 1.0f);
    rebuild |= nodeDesc.opacityRefracts != refracts;
    nodeDesc.opacityRefracts = refracts;
    /* The glass, mix and emission nodes that carry these parameters are rebuilt with the graph,
     * not kept, so an in-place update would miss them. */
    rebuild |= refracts;
  }

  for (const TfToken &paramName : params.GetNames()) {
    auto valueDs = params.Get(paramName).GetValue();
    if (!valueDs) {
      continue;
    }
    VtValue value = valueDs->GetValue(0.0f);

    if (isSurface && (paramName == CyclesMaterialTokens->opacityThreshold ||
                      paramName == CyclesMaterialTokens->opacityMode))
    {
      continue;
    }

    const bool opacityToTransmission = isSurface && nodeDesc.opacityRefracts &&
                                       paramName == CyclesMaterialTokens->opacity;
    if (opacityToTransmission) {
      value = VtValue::Cast<float>(value);
      if (value.IsHolding<float>()) {
        value = VtValue(1.0f - saturatef(value.UncheckedGet<float>()));
      }
    }

    /* A cutout is fully opaque where opacity reaches the threshold, and absent elsewhere. */
    if (isSurface && paramName == CyclesMaterialTokens->opacity &&
        nodeDesc.opacityThreshold > 0.0f)
    {
      value = VtValue::Cast<float>(value);
      if (value.IsHolding<float>()) {
        value = VtValue(value.UncheckedGet<float>() >= nodeDesc.opacityThreshold ? 1.0f : 0.0f);
      }
    }

    if (isTexture &&
        (paramName == CyclesMaterialTokens->scale || paramName == CyclesMaterialTokens->bias))
    {
      value = VtValue::Cast<GfVec4f>(value);
      if (value.IsHolding<GfVec4f>()) {
        float *dst = paramName == CyclesMaterialTokens->scale ? nodeDesc.scale : nodeDesc.bias;
        const GfVec4f &v = value.UncheckedGet<GfVec4f>();
        for (int i = 0; i < 4; i++) {
          rebuild |= dst[i] != v[i];
          dst[i] = v[i];
        }
      }
      continue;
    }

    /* See if the parameter name is in USDPreviewSurface terms, and needs to be converted .*/
    const UsdToCyclesMapping *inputMapping = nodeDesc.mapping;
    std::string inputName = opacityToTransmission ?
                                "transmission_weight" :
                            inputMapping ?
                                inputMapping->parameterName(paramName, nullptr, &value) :
                                paramName.GetString();
    /* A USD property name cannot hold '.', so a socket inside a struct (tex_mapping.scale)
     * arrives namespaced with ':'. */
    if (!inputMapping) {
      std::replace(inputName.begin(), inputName.end(), ':', '.');
    }

    /* Find the input to write the parameter value to. */
    const SocketType *input = nullptr;
    for (const SocketType &socket : nodeDesc.node->type->inputs) {
      if (string_iequals(socket.name.string(), inputName) || socket.ui_name == inputName) {
        input = &socket;
        break;
      }
    }

    if (!input) {
      if (inputMapping && inputMapping->isIgnored(paramName)) {
        continue;
      }
      Reject(_parameterRejections,
             "node '" + NodeName(nodePath) + "' (" + nodeDesc.node->type->name.string() +
                 ") has no parameter '" + paramName.GetString() + "'");
      continue;
    }

    if (input->type == SocketType::ENUM &&
        (value.IsHolding<TfToken>() || value.IsHolding<std::string>()))
    {
      const std::string name = value.IsHolding<TfToken>() ?
                                   value.UncheckedGet<TfToken>().GetString() :
                                   value.UncheckedGet<std::string>();
      if (!input->enum_values || !input->enum_values->exists(ustring(name))) {
        Reject(_parameterRejections,
               "parameter '" + paramName.GetString() + "' of node '" + NodeName(nodePath) +
                   "' has no value '" + name + "'");
        continue;
      }
    }

    SetNodeValue(nodeDesc.node, *input, value);
  }

  return rebuild;
}

bool HdCyclesMaterial::UpdateParameters(HdMaterialNetworkSchema network)
{
  bool rebuild = false;
  HdMaterialNodeContainerSchema nodes = network.GetNodes();
  for (const TfToken &nodeName : nodes.GetNames()) {
    const SdfPath nodePath = MaterialNodeNameToSdfPath(nodeName);

    HdMaterialNodeSchema nodeSchema = nodes.Get(nodeName);
    const auto nodeIt = _nodes.find(nodePath);
    if (nodeIt == _nodes.end()) {
      const auto unmade = _unmadeNodes.find(nodePath);
      if (unmade == _unmadeNodes.end()) {
        TF_RUNTIME_ERROR("Could not update parameters on missing node '%s'", nodePath.GetText());
      }
      else if (!unmade->second && HasParameters(nodeSchema)) {
        /* A node skipped silently for having nothing is now reported. */
        rebuild = true;
      }
      continue;
    }

    rebuild |= UpdateParameters(nodeIt->second,
                                nodeSchema.GetParameters(),
                                nodePath,
                                IsConnected(nodeSchema, CyclesMaterialTokens->opacity));
  }

  return rebuild;
}

void HdCyclesMaterial::UpdateConnections(NodeDesc &nodeDesc,
                                         HdMaterialNodeSchema nodeSchema,
                                         const SdfPath &nodePath,
                                         ShaderGraph *shaderGraph)
{
  HdMaterialConnectionVectorContainerSchema conns = nodeSchema.GetInputConnections();
  for (const TfToken &dstSocketName : conns.GetNames()) {
    HdMaterialConnectionVectorSchema connVec = conns.Get(dstSocketName);
    const size_t count = connVec.GetNumElements();
    if (count == 0) {
      continue;
    }

    const UsdToCyclesMapping *inputMapping = nodeDesc.mapping;
    const bool opacityToTransmission = nodeDesc.opacityRefracts &&
                                       dstSocketName == CyclesMaterialTokens->opacity;
    const std::string inputName = opacityToTransmission ?
                                      "transmission_weight" :
                                  inputMapping ?
                                      inputMapping->parameterName(dstSocketName, nullptr) :
                                      dstSocketName.GetString();

    /* Find the input to connect to on the passed in node. */
    ShaderInput *input = nullptr;
    for (ShaderInput *in : nodeDesc.node->inputs) {
      if (string_iequals(in->socket_type.name.string(), inputName)) {
        input = in;
        break;
      }
    }

    if (!input) {
      if (inputMapping && inputMapping->isIgnored(dstSocketName)) {
        continue;
      }
      Reject(_graphRejections,
             "node '" + NodeName(nodePath) + "' (" + nodeDesc.node->type->name.string() +
                 ") has no input '" + dstSocketName.GetString() + "' to connect");
      continue;
    }

    /* USD allows N connections per input (MaterialX <switch>, <combine>, struct
     * inputs etc). Cycles inputs are single-connection, and the right lowering
     * depends on the node type, so just take the first and warn. */
    if (count > 1) {
      Reject(_graphRejections,
             "input '" + dstSocketName.GetString() + "' of node '" + NodeName(nodePath) +
                 "' takes one connection: the first is kept");
    }

    HdMaterialConnectionSchema connSchema = connVec.GetElement(0);
    const SdfPath upstreamNodePath =
        connSchema.GetUpstreamNodePath() ?
            MaterialNodeNameToSdfPath(connSchema.GetUpstreamNodePath()->GetTypedValue(0.0f)) :
            SdfPath();
    const TfToken upstreamOutputName = connSchema.GetUpstreamNodeOutputName() ?
                                           connSchema.GetUpstreamNodeOutputName()->GetTypedValue(
                                               0.0f) :
                                           TfToken();

    const auto srcNodeIt = _nodes.find(upstreamNodePath);
    if (srcNodeIt == _nodes.end()) {
      if (_unmadeNodes.count(upstreamNodePath)) {
        continue;
      }
      Reject(_graphRejections,
             "node '" + NodeName(upstreamNodePath) + "', connected to input '" +
                 dstSocketName.GetString() + "' of node '" + NodeName(nodePath) +
                 "', was not made");
      continue;
    }

    const UsdToCyclesMapping *outputMapping = srcNodeIt->second.mapping;
    const std::string outputName = outputMapping ?
                                       outputMapping->parameterName(upstreamOutputName, input) :
                                       upstreamOutputName.GetString();

    ShaderOutput *output = nullptr;
    for (ShaderOutput *out : srcNodeIt->second.node->outputs) {
      if (string_iequals(out->socket_type.name.string(), outputName)) {
        output = out;
        break;
      }
    }

    if (!output) {
      Reject(_graphRejections,
             "node '" + NodeName(upstreamNodePath) + "' (" +
                 srcNodeIt->second.node->type->name.string() + ") has no output '" +
                 upstreamOutputName.GetString() + "' to connect to input '" +
                 dstSocketName.GetString() + "' of node '" + NodeName(nodePath) + "'");
      continue;
    }

    ShaderOutput *source = output;
    float scale[4];
    float bias[4];
    std::copy(std::begin(srcNodeIt->second.scale), std::end(srcNodeIt->second.scale), scale);
    std::copy(std::begin(srcNodeIt->second.bias), std::end(srcNodeIt->second.bias), bias);

    /* UsdPreviewSurface.normal is a tangent-space vector in -1..1, while Cycles' normal map node
     * decodes a 0..1 colour itself. */
    const bool isNormalMap = outputMapping && outputMapping->nodeType() == "image_texture" &&
                             input->socket_type.type == SocketType::NORMAL &&
                             output->socket_type.type != SocketType::FLOAT;
    if (isNormalMap) {
      for (int i = 0; i < 3; i++) {
        scale[i] *= 0.5f;
        bias[i] = bias[i] * 0.5f + 0.5f;
      }
    }

    if (outputMapping && outputMapping->nodeType() == "image_texture") {
      source = ApplyScaleBias(shaderGraph, source, scale, bias);
    }

    if (isNormalMap) {
      NormalMapNode *normalMap = shaderGraph->create_node<NormalMapNode>();
      shaderGraph->connect(source, normalMap->input("Color"));
      source = normalMap->output("Normal");
    }

    if (nodeDesc.opacityThreshold > 0.0f && input->socket_type.name == ustring("alpha")) {
      /* The largest float below the threshold, so that a greater-than test keeps opacity equal to
       * it. */
      MathNode *cutout = shaderGraph->create_node<MathNode>();
      cutout->set_math_type(NODE_MATH_GREATER_THAN);
      cutout->set_value2(std::nextafter(nodeDesc.opacityThreshold, 0.0f));
      shaderGraph->connect(source, cutout->input("Value1"));
      source = cutout->output("Value");
    }

    if (opacityToTransmission) {
      MathNode *transmission = shaderGraph->create_node<MathNode>();
      transmission->set_math_type(NODE_MATH_SUBTRACT);
      transmission->set_value1(1.0f);
      transmission->set_use_clamp(true);
      shaderGraph->connect(source, transmission->input("Value2"));
      source = transmission->output("Value");
    }

    shaderGraph->connect(source, input);
  }
}

void HdCyclesCreateAovOutputs(ShaderGraph *graph, const std::vector<ustring> &primvarAovs)
{
  const ustring instanceId(HdAovTokens->instanceId.GetString());

  OutputAOVNode *aovNode = graph->create_node<OutputAOVNode>();
  aovNode->set_name(instanceId);

  AttributeNode *instanceIdNode = graph->create_node<AttributeNode>();
  instanceIdNode->set_attribute(instanceId);

  graph->connect(instanceIdNode->output("Fac"), aovNode->input("Value"));

  for (const ustring &primvar : primvarAovs) {
    OutputAOVNode *primvarAov = graph->create_node<OutputAOVNode>();
    primvarAov->set_name(ustring("primvars:" + primvar.string()));

    AttributeNode *attribute = graph->create_node<AttributeNode>();
    attribute->set_attribute(primvar);

    // Both are connected: the pass the session made for the AOV decides which one is written
    graph->connect(attribute->output("Color"), primvarAov->input("Color"));
    graph->connect(attribute->output("Fac"), primvarAov->input("Value"));
  }
}

std::vector<ustring> HdCyclesMaterial::PrimvarAovs() const
{
  return _session ? _session->GetPrimvarAovs() : std::vector<ustring>();
}

void HdCyclesMaterial::PopulateShaderGraph(HdMaterialNetworkSchema network, Scene *scene)
{
  _nodes.clear();
  _unmadeNodes.clear();
  _graphRejections.clear();
  _parameterRejections.clear();

  unique_ptr<ShaderGraph> graph = BuildShaderGraph(network);

  UpdateVolumeShader(graph.get(), scene);

  _shader->set_graph(std::move(graph));
}

unique_ptr<ShaderGraph> HdCyclesMaterial::BuildShaderGraph(HdMaterialNetworkSchema network)
{
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

  HdMaterialNodeContainerSchema nodes = network.GetNodes();
  const std::unordered_set<SdfPath, SdfPath::Hash> readFrom = UpstreamNodes(network);

  /* Iterate all the nodes first and build a complete but unconnected graph with parameters set. */
  for (const TfToken &nodeName : nodes.GetNames()) {
    HdMaterialNodeSchema nodeSchema = nodes.Get(nodeName);
    const SdfPath nodePath = MaterialNodeNameToSdfPath(nodeName);
    if (nodePath.IsEmpty()) {
      Reject(_graphRejections, "node '" + nodeName.GetString() + "' has a name that is no path");
      continue;
    }

    NodeDesc nodeDesc = {};

    const auto nodeIt = _nodes.find(nodePath);
    /* Create new node only if it does not exist yet. */
    if (nodeIt != _nodes.end()) {
      nodeDesc = nodeIt->second;
    }
    else {
      /* E.g. cycles_principled_bsdf or UsdPreviewSurface. */
      const TfToken nodeTypeIdToken = nodeSchema.GetNodeIdentifier() ?
                                          nodeSchema.GetNodeIdentifier()->GetTypedValue(0.0f) :
                                          TfToken();
      const std::string &nodeTypeId = nodeTypeIdToken.GetString();

      if (nodeTypeId.empty()) {
        /* A scene index filter that deletes a node can leave its name behind with no data, once
         * it has taken away every connection and terminal reading from it. A typeless node that
         * something still reads from, or that holds parameters, was authored without a type. */
        const bool reported = HasParameters(nodeSchema) || readFrom.count(nodePath);
        if (reported) {
          Reject(_graphRejections, "node '" + NodeName(nodePath) + "' has no shader type");
        }
        _unmadeNodes.emplace(nodePath, reported);
        continue;
      }

      ustring cyclesType(nodeTypeId);
      if (nodeTypeId.starts_with("cycles_") || nodeTypeId.starts_with("cycles:")) {
        /* Native Cycles note embedded in USDShade. */
        cyclesType = nodeTypeId.substr(strlen("cycles_"));
        nodeDesc.mapping = sUsdToCyles->findCycles(cyclesType);
      }
      else {
        /* Check if any remapping is needed (e.g. for USDPreviewSurface to Cycles nodes). */
        nodeDesc.mapping = sUsdToCyles->findUsd(nodeTypeIdToken);
        if (nodeDesc.mapping) {
          cyclesType = nodeDesc.mapping->nodeType();
        }
      }

      /* If it's a native Cycles' node-type, just do the lookup now. */
      if (const NodeType *nodeType = NodeType::find(cyclesType)) {
        nodeDesc.node = graph->create_node(nodeType);
        if (nodeDesc.mapping && cyclesType == "principled_bsdf") {
          /* Cycles emits white at strength 0; UsdPreviewSurface emits its emissiveColor, black
           * unless authored. */
          PrincipledBsdfNode *surface = static_cast<PrincipledBsdfNode *>(nodeDesc.node);
          surface->set_emission_color(zero_float3());
          surface->set_emission_strength(1.0f);
        }
        _nodes.emplace(nodePath, nodeDesc);
      }
      else {
        Reject(_graphRejections,
               "node '" + NodeName(nodePath) + "' is of a type Cycles does not have, '" +
                   nodeTypeId + "'");
        _unmadeNodes.emplace(nodePath, true);
        continue;
      }
    }

    UpdateParameters(_nodes.at(nodePath),
                     nodeSchema.GetParameters(),
                     nodePath,
                     IsConnected(nodeSchema, CyclesMaterialTokens->opacity));
  }

  /* Now that all nodes have been constructed, iterate the network again and build up any
   * connections between nodes. */
  for (const TfToken &nodeName : nodes.GetNames()) {
    const SdfPath nodePath = MaterialNodeNameToSdfPath(nodeName);

    const auto nodeIt = _nodes.find(nodePath);
    if (nodeIt == _nodes.end()) {
      if (_unmadeNodes.count(nodePath)) {
        continue;
      }
      TF_RUNTIME_ERROR("Could not find node '%s' to connect", nodePath.GetText());
      continue;
    }

    UpdateConnections(nodeIt->second, nodes.Get(nodeName), nodePath, graph.get());
  }

  /* Finally connect the terminals to the graph output (Surface, Volume, Displacement). */
  HdMaterialConnectionContainerSchema terminals = network.GetTerminals();
  for (const TfToken &terminalName : terminals.GetNames()) {
    HdMaterialConnectionSchema termSchema = terminals.Get(terminalName);
    const SdfPath upstreamNodePath =
        termSchema.GetUpstreamNodePath() ?
            MaterialNodeNameToSdfPath(termSchema.GetUpstreamNodePath()->GetTypedValue(0.0f)) :
            SdfPath();
    const TfToken upstreamOutputName = termSchema.GetUpstreamNodeOutputName() ?
                                           termSchema.GetUpstreamNodeOutputName()->GetTypedValue(
                                               0.0f) :
                                           TfToken();

    const auto nodeIt = _nodes.find(upstreamNodePath);
    if (nodeIt == _nodes.end()) {
      if (_unmadeNodes.count(upstreamNodePath)) {
        continue;
      }
      Reject(_graphRejections,
             "node '" + NodeName(upstreamNodePath) + "', connected to the " +
                 terminalName.GetString() + " terminal, was not made");
      continue;
    }

    ShaderNode *const node = nodeIt->second.node;

    const char *inputName = nullptr;
    const char *outputName = nullptr;
    if (terminalName == HdMaterialTerminalTokens->surface ||
        terminalName == CyclesMaterialTokens->cyclesSurface)
    {
      inputName = "Surface";
      /* Find default output name based on the node if none is provided. */
      if (node->type->name == "add_closure" || node->type->name == "mix_closure") {
        outputName = "Closure";
      }
      else if (node->type->name == "emission") {
        outputName = "Emission";
      }
      else {
        outputName = "BSDF";
      }
    }
    else if (terminalName == HdMaterialTerminalTokens->displacement ||
             terminalName == CyclesMaterialTokens->cyclesDisplacement)
    {
      inputName = outputName = "Displacement";
    }
    else if (terminalName == HdMaterialTerminalTokens->volume ||
             terminalName == CyclesMaterialTokens->cyclesVolume)
    {
      inputName = outputName = "Volume";
    }

    /* For native Cycles nodes we use the upstream output name as is, for
     * mapping from e.g. UsdPreviewSurface we need to use the default output
     * name that is known to exist. */
    if (!upstreamOutputName.IsEmpty() && nodeIt->second.mapping == nullptr) {
      outputName = upstreamOutputName.GetText();
    }

    ShaderInput *const input = inputName ? graph->output()->input(inputName) : nullptr;
    if (!input) {
      Reject(_graphRejections, "the material has no terminal '" + terminalName.GetString() + "'");
      continue;
    }

    /* A native node's output is named after its socket, as its inputs are; a mapped node's
     * after the socket's UI name. */
    ShaderOutput *output = nullptr;
    for (ShaderOutput *out : node->outputs) {
      if (outputName && (out->name() == outputName ||
                         string_iequals(out->socket_type.name.string(), outputName)))
      {
        output = out;
        break;
      }
    }
    if (!output) {
      Reject(_graphRejections,
             "node '" + NodeName(upstreamNodePath) + "' (" + node->type->name.string() +
                 ") has no output '" + (outputName ? outputName : "") + "' for the " +
                 terminalName.GetString() + " terminal");
      continue;
    }

    if (nodeIt->second.opacityRefracts && input == graph->output()->input("Surface") &&
        node->type->name == "principled_bsdf")
    {
      output = RefractingPreviewSurface(graph.get(), static_cast<PrincipledBsdfNode *>(node));
    }

    graph->connect(output, input);
  }

  HdCyclesCreateAovOutputs(graph.get(), PrimvarAovs());

  return graph;
}

unique_ptr<ShaderGraph> HdCyclesMaterial::BuildGraph(const HdRenderIndex &renderIndex)
{
  const HdSceneIndexBaseRefPtr sceneIndex = renderIndex.GetTerminalSceneIndex();
  if (!sceneIndex) {
    return nullptr;
  }

  const HdMaterialNetworkSchema network = MaterialNetwork(sceneIndex->GetPrim(GetId()).dataSource);
  if (!network) {
    return nullptr;
  }

  /* The build fills the node map and rejections of the material's own graph, whose in-place
   * parameter updates still need them. */
  auto nodes = std::move(_nodes);
  auto unmadeNodes = std::move(_unmadeNodes);
  auto graphRejections = std::move(_graphRejections);
  auto parameterRejections = std::move(_parameterRejections);
  _nodes.clear();
  _unmadeNodes.clear();
  _graphRejections.clear();
  _parameterRejections.clear();
  _quietRejections = true;

  unique_ptr<ShaderGraph> graph = BuildShaderGraph(network);

  _quietRejections = false;
  _nodes = std::move(nodes);
  _unmadeNodes = std::move(unmadeNodes);
  _graphRejections = std::move(graphRejections);
  _parameterRejections = std::move(parameterRejections);
  return graph;
}

void HdCyclesMaterial::UpdateVolumeShader(ShaderGraph *graph, Scene *scene)
{
  ShaderInput *const volume = graph->output()->input("Volume");
  if (!volume->link && !_volumeShader) {
    return;
  }

  /* A Volume prim only uses the volume output of its material. */
  unique_ptr<ShaderGraph> volumeGraph = VolumeOnlyGraph(graph);

  if (!_volumeShader) {
    _volumeShader = scene->create_node<Shader>();
  }
  _volumeShader->set_graph(std::move(volumeGraph));
  _volumeShader->tag_modified();
}

void HdCyclesMaterial::PopulateFallbackShaderGraph(const bool rebuild)
{
  if (!rebuild && _shader->graph && _nodes.empty()) {
    return;
  }

  _nodes.clear();

  /* Scene code dereferences the graph of every shader, starting with Shader::tag_update, so a
   * material with no network Cycles can read still needs one. This one looks like the default
   * surface, so its meshes render as if they had no material. */
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

  ObjectInfoNode *objectNode = graph->create_node<ObjectInfoNode>();
  DiffuseBsdfNode *diffuseNode = graph->create_node<DiffuseBsdfNode>();

  graph->connect(objectNode->output("Color"), diffuseNode->input("Color"));
  graph->connect(diffuseNode->output("BSDF"), graph->output()->input("Surface"));

  HdCyclesCreateAovOutputs(graph.get(), PrimvarAovs());

  /* A stale volume graph must not survive the fallback; an empty one has no volume, so Volume
   * prims use the default volume shader. */
  if (_volumeShader) {
    _volumeShader->set_graph(make_unique<ShaderGraph>());
    _volumeShader->tag_modified();
  }

  _shader->set_graph(std::move(graph));
  _shader->tag_modified();
}

void HdCyclesMaterial::SyncAovOutputs(const HdRenderIndex &renderIndex, Scene *scene)
{
  if (!_shader) {
    return;
  }

  const HdSceneIndexBaseRefPtr sceneIndex = renderIndex.GetTerminalSceneIndex();
  if (!sceneIndex) {
    return;
  }

  const HdMaterialNetworkSchema network = MaterialNetwork(sceneIndex->GetPrim(GetId()).dataSource);
  if (network) {
    PopulateShaderGraph(network, scene);
    SyncShaderSettings(network);
    _shader->tag_modified();
    _session->SetMaterialRejections(GetId(), Rejections());
  }
  else {
    ClearRejections();
    _session->SetMaterialRejections(GetId(), {});
    PopulateFallbackShaderGraph(true);
  }

  _shader->tag_update(scene);
  if (_volumeShader && _volumeShader->is_modified()) {
    _volumeShader->tag_update(scene);
  }
}

void HdCyclesMaterial::Finalize(HdRenderParam *renderParam)
{
  if (!_shader) {
    return;
  }

  const SceneLock lock(renderParam);
  const bool keep_nodes = static_cast<const HdCyclesSession *>(renderParam)->keep_nodes;
  static_cast<const HdCyclesSession *>(renderParam)->SetMaterialRejections(GetId(), {});

  _nodes.clear();
  _unmadeNodes.clear();
  ClearRejections();

  if (!keep_nodes) {
    lock.scene->delete_node(_shader);
    if (_volumeShader) {
      lock.scene->delete_node(_volumeShader);
    }
  }
  _shader = nullptr;
  _volumeShader = nullptr;
}

void HdCyclesMaterial::Initialize(HdRenderParam *renderParam)
{
  _session = static_cast<const HdCyclesSession *>(renderParam);

  if (_shader) {
    return;
  }

  const SceneLock lock(renderParam);

  _shader = lock.scene->create_node<Shader>();
}

namespace {

/* Multiplies what drives a float input by factor, or by constant when factor is null. */
void MultiplyFloat(ShaderGraph *graph, ShaderInput *input, float constant, ShaderOutput *factor)
{
  ShaderNode *const node = input->parent;
  if (!factor && !input->link) {
    node->set(input->socket_type, node->get_float(input->socket_type) * constant);
    return;
  }

  MathNode *math = graph->create_node<MathNode>();
  math->set_math_type(NODE_MATH_MULTIPLY);
  math->set_value1(node->get_float(input->socket_type));
  math->set_value2(constant);
  MoveLink(graph, input, math->input("Value1"));
  if (factor) {
    graph->connect(factor, math->input("Value2"));
  }
  graph->connect(math->output("Value"), input);
}

/* Multiplies what drives a colour input by factor, or by constant when factor is null. */
void MultiplyColor(ShaderGraph *graph, ShaderInput *input, float3 constant, ShaderOutput *factor)
{
  ShaderNode *const node = input->parent;
  if (!factor && !input->link) {
    node->set(input->socket_type, node->get_float3(input->socket_type) * constant);
    return;
  }

  VectorMathNode *math = graph->create_node<VectorMathNode>();
  math->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
  math->set_vector1(node->get_float3(input->socket_type));
  math->set_vector2(constant);
  MoveLink(graph, input, math->input("Vector1"));
  if (factor) {
    graph->connect(factor, math->input("Vector2"));
  }
  graph->connect(math->output("Vector"), input);
}

class GeometryLightRewrite {
 public:
  GeometryLightRewrite(ShaderGraph *graph, const HdCyclesGeometryLight &light, const bool volume)
      : _graph(graph),
        _light(light),
        _terminal(graph->output()->input(volume ? "Volume" : "Surface"))
  {
    /* The constant magnitude goes to the emission strength, which Cycles reads to decide whether
     * the light is worth sampling; a tint of at most one carries the colour. */
    _magnitude = reduce_max(light.scale);
    _tint = _magnitude > 0.0f ? light.scale / _magnitude : zero_float3();
    if (light.colorTemperature) {
      BlackbodyNode *blackbody = graph->create_node<BlackbodyNode>();
      blackbody->set_temperature(*light.colorTemperature);
      VectorMathNode *tint = graph->create_node<VectorMathNode>();
      tint->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
      tint->set_vector2(_tint);
      graph->connect(blackbody->output("Color"), tint->input("Vector1"));
      _tintOutput = tint->output("Vector");
    }
  }

  void Rewrite()
  {
    /* UsdLux: under noMaterialResponse the geometry is a plain light, so nothing of its
     * material may reflect, refract, scatter or absorb. */
    if (_light.materialSync == HdCyclesGeometryLight::MaterialSync::NoMaterialResponse) {
      for (const char *closure : {"Surface", "Volume"}) {
        ShaderInput *const input = _graph->output()->input(closure);
        if (input->link) {
          _graph->disconnect(input);
        }
      }
      AddLightEmission();
      return;
    }

    std::vector<EmissionNode *> emissions;
    std::vector<PrincipledVolumeNode *> volumes;
    std::vector<PrincipledBsdfNode *> surfaces;
    if (_terminal->link) {
      ShaderNodeSet dependencies;
      _graph->find_dependencies(dependencies, _terminal);
      for (ShaderNode *node : dependencies) {
        if (node->type == EmissionNode::get_node_type()) {
          emissions.push_back(static_cast<EmissionNode *>(node));
        }
        else if (node->type == PrincipledVolumeNode::get_node_type()) {
          volumes.push_back(static_cast<PrincipledVolumeNode *>(node));
        }
        else if (node->type == PrincipledBsdfNode::get_node_type()) {
          surfaces.push_back(static_cast<PrincipledBsdfNode *>(node));
        }
      }
    }

    /* The emission of a Principled BSDF is not a closure of its own, so it is split off where
     * a closure mix can reach it. Coat and alpha no longer dim it. */
    for (PrincipledBsdfNode *surface : surfaces) {
      ShaderInput *const strength = surface->input("Emission Strength");
      ShaderInput *const color = surface->input("Emission Color");
      if ((!strength->link && surface->get_emission_strength() == 0.0f) ||
          (!color->link && is_zero(surface->get_emission_color())))
      {
        continue;
      }
      EmissionNode *emission = SplitEmission(_graph, surface);
      AddClosureNode *add = _graph->create_node<AddClosureNode>();
      _graph->relink(surface->output("BSDF"), add->output("Closure"));
      _graph->connect(surface->output("BSDF"), add->input("Closure1"));
      _graph->connect(emission->output("Emission"), add->input("Closure2"));
      emissions.push_back(emission);
    }

    for (EmissionNode *emission : emissions) {
      RewriteEmission(emission);
    }
    for (PrincipledVolumeNode *volume : volumes) {
      RewriteVolume(volume);
    }

    if (_light.materialSync != HdCyclesGeometryLight::MaterialSync::GlowTintsLight) {
      AddLightEmission();
    }
  }

 private:
  ShaderOutput *IsCameraRay()
  {
    if (!_isCameraRay) {
      _isCameraRay = _graph->create_node<LightPathNode>()->output("Is Camera Ray");
    }
    return _isCameraRay;
  }

  /* A closure that is first for rays other than camera rays, second for camera rays. Either
   * may be null for no closure. */
  ShaderOutput *ByRay(ShaderOutput *other, ShaderOutput *camera)
  {
    MixClosureNode *mix = _graph->create_node<MixClosureNode>();
    _graph->connect(IsCameraRay(), mix->input("Fac"));
    if (other) {
      _graph->connect(other, mix->input("Closure1"));
    }
    if (camera) {
      _graph->connect(camera, mix->input("Closure2"));
    }
    return mix->output("Closure");
  }

  void RewriteEmission(EmissionNode *emission)
  {
    ShaderOutput *const output = emission->output("Emission");
    switch (_light.materialSync) {
      case HdCyclesGeometryLight::MaterialSync::GlowTintsLight: {
        EmissionNode *lit = _graph->create_node<EmissionNode>();
        lit->set_color(emission->get_color());
        lit->set_strength(emission->get_strength());
        ShareInput(_graph, emission->input("Color"), lit->input("Color"));
        ShareInput(_graph, emission->input("Strength"), lit->input("Strength"));
        MultiplyColor(_graph, lit->input("Color"), _tint, _tintOutput);
        MultiplyFloat(_graph, lit->input("Strength"), _magnitude, nullptr);

        MixClosureNode *mix = _graph->create_node<MixClosureNode>();
        _graph->relink(output, mix->output("Closure"));
        _graph->connect(IsCameraRay(), mix->input("Fac"));
        _graph->connect(lit->output("Emission"), mix->input("Closure1"));
        _graph->connect(output, mix->input("Closure2"));
        break;
      }
      case HdCyclesGeometryLight::MaterialSync::Independent: {
        MixClosureNode *mix = _graph->create_node<MixClosureNode>();
        _graph->relink(output, mix->output("Closure"));
        _graph->connect(IsCameraRay(), mix->input("Fac"));
        _graph->connect(output, mix->input("Closure2"));
        break;
      }
      case HdCyclesGeometryLight::MaterialSync::NoMaterialResponse:
        break;
    }
  }

  void RewriteVolume(PrincipledVolumeNode *volume)
  {
    ShaderInput *const strengths[] = {volume->input("Emission Strength"),
                                      volume->input("Blackbody Intensity")};
    ShaderInput *const colors[] = {volume->input("Emission Color"),
                                   volume->input("Blackbody Tint")};
    switch (_light.materialSync) {
      case HdCyclesGeometryLight::MaterialSync::GlowTintsLight: {
        MixFloatNode *strength = _graph->create_node<MixFloatNode>();
        strength->set_a(_magnitude);
        strength->set_b(1.0f);
        strength->set_use_clamp(false);
        _graph->connect(IsCameraRay(), strength->input("Factor"));

        MixColorNode *color = _graph->create_node<MixColorNode>();
        color->set_blend_type(NODE_MIX_BLEND);
        color->set_a(_tint);
        color->set_b(one_float3());
        if (_tintOutput) {
          _graph->connect(_tintOutput, color->input("A"));
        }
        _graph->connect(IsCameraRay(), color->input("Factor"));

        for (ShaderInput *input : strengths) {
          MultiplyFloat(_graph, input, 1.0f, strength->output("Result"));
        }
        for (ShaderInput *input : colors) {
          MultiplyColor(_graph, input, one_float3(), color->output("Result"));
        }
        break;
      }
      case HdCyclesGeometryLight::MaterialSync::Independent:
        for (ShaderInput *input : strengths) {
          MultiplyFloat(_graph, input, 1.0f, IsCameraRay());
        }
        break;
      case HdCyclesGeometryLight::MaterialSync::NoMaterialResponse:
        break;
    }
  }

  /* The emission the light's inputs give on their own, which camera rays see only when the
   * material does not respond. */
  void AddLightEmission()
  {
    EmissionNode *light = _graph->create_node<EmissionNode>();
    light->set_color(_tint);
    light->set_strength(_magnitude);
    if (_tintOutput) {
      _graph->connect(_tintOutput, light->input("Color"));
    }

    ShaderOutput *closure = light->output("Emission");
    if (_light.materialSync == HdCyclesGeometryLight::MaterialSync::Independent) {
      closure = ByRay(closure, nullptr);
    }

    if (ShaderOutput *const material = _terminal->link) {
      AddClosureNode *add = _graph->create_node<AddClosureNode>();
      _graph->disconnect(_terminal);
      _graph->connect(material, add->input("Closure1"));
      _graph->connect(closure, add->input("Closure2"));
      closure = add->output("Closure");
    }
    _graph->connect(closure, _terminal);
  }

  ShaderGraph *const _graph;
  const HdCyclesGeometryLight &_light;
  ShaderInput *const _terminal;
  float _magnitude = 0.0f;
  float3 _tint = zero_float3();
  ShaderOutput *_tintOutput = nullptr;
  ShaderOutput *_isCameraRay = nullptr;
};

}  // namespace

unique_ptr<ShaderGraph> HdCyclesGeometryLightGraph(HdCyclesMaterial *material,
                                                   const HdRenderIndex &renderIndex,
                                                   const HdCyclesGeometryLight &light,
                                                   const bool volume,
                                                   const std::vector<ustring> &primvarAovs)
{
  unique_ptr<ShaderGraph> graph = material ? material->BuildGraph(renderIndex) : nullptr;
  if (graph && volume) {
    graph = VolumeOnlyGraph(graph.get());
    if (!graph->output()->input("Volume")->link) {
      graph = nullptr;
    }
  }

  if (!graph) {
    graph = make_unique<ShaderGraph>();
    if (volume) {
      PrincipledVolumeNode *principled = graph->create_node<PrincipledVolumeNode>();
      graph->connect(principled->output("Volume"), graph->output()->input("Volume"));
    }
    else {
      PrincipledBsdfNode *principled = graph->create_node<PrincipledBsdfNode>();
      graph->connect(principled->output("BSDF"), graph->output()->input("Surface"));
      HdCyclesCreateAovOutputs(graph.get(), primvarAovs);
    }
  }

  GeometryLightRewrite(graph.get(), light, volume).Rewrite();
  return graph;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE

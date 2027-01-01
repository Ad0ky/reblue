/**
 * @file    gpu/pipeline/pipeline_cache.cpp
 * @brief   Cache of plume::RenderPipeline keyed by HashPipelineState. Every PSO
 *          binds Video::MainPipelineLayout() so one setGraphicsPipelineLayout
 *          covers every draw plus the copy/resolve helpers.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "gpu/pipeline/pipeline_cache.h"
#include "gpu/hidden_draws.h"

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#include <xxhash.h>

#include "core/profiling.h"
#include "gpu/device.h"
#include "gpu/occlusion.h"
#include "gpu/shaders/shader_cache.h"

#if defined(PLUME_DEKO3D)
#include <rex/cvar.h>

#include <plume_deko3d.h>

#include "core/logging.h"
#include "core/app_root.h"
#include "core/threading.h"
#include "gpu/backend.h"

REXCVAR_DEFINE_BOOL(bd_deko3d_fold_ps_switches, true, "Switch",
                    "deko3d: the pixel shaders with the draw's on/off switches "
                    "(which maps, lights and effects a surface has) decided in "
                    "advance instead of tested for every pixel: less code and "
                    "fewer registers. One shader for each combination in use, "
                    "made on a background thread and kept in the shader cache; "
                    "the ordinary one draws until then. Read at start.");
REXCVAR_DEFINE_BOOL(bd_deko3d_fold_vs_switches, true, "Switch",
                    "deko3d: the same for the vertex shaders. Read at start.");
#endif

namespace bd::gpu {

// Size tripwire next to the raw-byte hash: forces a deliberate review on any
// PipelineState field add/remove/reorder. Replace the literal if the struct
// legitimately changes (and update the CSV schema + regenerate the PSO cache).
static_assert(sizeof(PipelineState) == 156,
              "PipelineState size changed: update kCSVHeader/CsvRow + "
              "tools/shader_cache/pso_cache_to_header.py and regenerate "
              "cache/pipeline_state_cache.h.");

void SanitizePipelineState(PipelineState &state) {
  // No color render target -> the output merger color path is inactive, so
  // renderTargetCount is 0. A PSO that enables blend (or a color write mask)
  // against slot 0 while its RTV format is UNKNOWN is rejected by
  // CreateGraphicsPipelineState (mirrors the depth rule below). Depth-only
  // passes (shadow, z-prepass) reach here with the guest's blend register
  // shadow still set, so neutralize it and the depth-only PSO is valid.
  if (state.renderTargetFormat == plume::RenderFormat::UNKNOWN) {
    state.alphaBlendEnable = false;
    state.colorWriteEnable = 0;
  }

  if (!state.alphaBlendEnable) {
    state.srcBlend = plume::RenderBlend::ONE;
    state.destBlend = plume::RenderBlend::ZERO;
    state.blendOp = plume::RenderBlendOperation::ADD;
    state.srcBlendAlpha = plume::RenderBlend::ONE;
    state.destBlendAlpha = plume::RenderBlend::ZERO;
    state.blendOpAlpha = plume::RenderBlendOperation::ADD;
  } else {
    // X360 accepts *_COLOR factors in the alpha channel, but D3D12 rejects them
    // (#114, scalar alpha unit). .a of a *_COLOR factor is the same value,
    // so remapping to the alpha equivalent is identical.
    auto remap_alpha = [](plume::RenderBlend b) {
      switch (b) {
      case plume::RenderBlend::SRC_COLOR:
        return plume::RenderBlend::SRC_ALPHA;
      case plume::RenderBlend::INV_SRC_COLOR:
        return plume::RenderBlend::INV_SRC_ALPHA;
      case plume::RenderBlend::DEST_COLOR:
        return plume::RenderBlend::DEST_ALPHA;
      case plume::RenderBlend::INV_DEST_COLOR:
        return plume::RenderBlend::INV_DEST_ALPHA;
      default:
        return b;
      }
    };
    state.srcBlendAlpha = remap_alpha(state.srcBlendAlpha);
    state.destBlendAlpha = remap_alpha(state.destBlendAlpha);
  }

  // No depth stencil target -> depth unit cannot run, and leaving it enabled
  // trips #680. Disabling is correct: reads of an absent buffer are undefined.
  if (state.depthStencilFormat == plume::RenderFormat::UNKNOWN) {
    state.zEnable = false;
    state.stencilEnable = false;
  }

  if (state.depthStencilFormat == plume::RenderFormat::D32_FLOAT_S8_UINT) {
    state.depthStencilFormat = Video::DepthStencilFormat();
  }
  if (state.renderTargetFormat == plume::RenderFormat::R16G16B16A16_FLOAT) {
    state.renderTargetFormat = Video::SceneColorFormat();
  }

  if (!plume::RenderFormatIsStencil(state.depthStencilFormat)) {
    state.stencilEnable = false;
  }

  if (!state.zEnable) {
    state.zWriteEnable = false;
    state.zFunc = plume::RenderComparisonFunction::ALWAYS;
    state.depthBias = 0;
    state.slopeScaledDepthBias = 0.0f;
  }

  if (!state.stencilEnable) {
    state.stencilTwoSided = false;
    state.stencilFunc = plume::RenderComparisonFunction::ALWAYS;
    state.stencilFail = plume::RenderStencilOp::KEEP;
    state.stencilZFail = plume::RenderStencilOp::KEEP;
    state.stencilPass = plume::RenderStencilOp::KEEP;
    state.stencilFuncCCW = plume::RenderComparisonFunction::ALWAYS;
    state.stencilFailCCW = plume::RenderStencilOp::KEEP;
    state.stencilZFailCCW = plume::RenderStencilOp::KEEP;
    state.stencilPassCCW = plume::RenderStencilOp::KEEP;
    state.stencilMask = 0xFFu;
    state.stencilWriteMask = 0xFFu;
    state.stencilRef = 0;
  } else if (!state.stencilTwoSided) {
    // Two-sided off: back face fields are dead, so mirror front into back.
    state.stencilFuncCCW = state.stencilFunc;
    state.stencilFailCCW = state.stencilFail;
    state.stencilZFailCCW = state.stencilZFail;
    state.stencilPassCCW = state.stencilPass;
  }
}

u64 HashPipelineState(const PipelineState &state) {
  return XXH3_64bits(&state, sizeof(state));
}

} // namespace bd::gpu

namespace bd::gpu {

namespace {

std::mutex g_mutex;
std::unordered_map<u64, std::unique_ptr<plume::RenderPipeline>> g_pipelines;

constexpr u64 kFoldPs = 1ull << 63; // the low word's 32 bits count
constexpr u64 kFoldVs = 1ull << 62; // the other word's (shifted, 30 bits)

std::unique_ptr<plume::RenderPipeline> Build(const PipelineState &state,
                                             u64 switches = 0) {
  auto *device = Video::HostDevice();
  if (!device)
    return nullptr;
  auto *layout = Video::MainPipelineLayout();
  if (!layout)
    return nullptr;
  if (!state.vertexShader || !state.vertexDeclaration)
    return nullptr;

  auto *vs = GetOrLinkShader(state.vertexShader, state.specConstants);
  if (!vs)
    return nullptr;
  // Sun occlusion count draw swaps the guest PS for the counter PS, whose
  // [earlydepthstencil] tallies depth-passing pixels into the root UAV.
  plume::RenderShader *ps = nullptr;
  if (state.occlusionCounting) {
    ps = Occlusion::CountPS();
    if (!ps)
      return nullptr;
  } else {
    ps = state.pixelShader
             ? GetOrLinkShader(state.pixelShader, state.specConstants)
             : nullptr;
    if (state.pixelShader && !ps)
      return nullptr;
  }

  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = layout;
  desc.vertexShader = vs;
  desc.pixelShader = ps;

  desc.depthFunction = state.zFunc;
  desc.depthEnabled = state.zEnable;
  desc.depthWriteEnabled = state.zWriteEnable;
  desc.depthBias = state.depthBias;
  desc.slopeScaledDepthBias = state.slopeScaledDepthBias;
  desc.depthClipEnabled = true;
  // dynamicDepthBiasEnabled stays false: no engine source feeds depthBias, so
  // dynamic would push 0 every draw and break shadow-cast offset.

  desc.stencilEnabled = state.stencilEnable;
  desc.stencilReadMask = state.stencilMask;
  desc.stencilWriteMask = state.stencilWriteMask;
  desc.stencilReference = state.stencilRef;
  desc.stencilFrontFace.compareFunction = state.stencilFunc;
  desc.stencilFrontFace.failOp = state.stencilFail;
  desc.stencilFrontFace.depthFailOp = state.stencilZFail;
  desc.stencilFrontFace.passOp = state.stencilPass;
  // Plume reads both faces unconditionally, so mirror front into back when
  // two-sided is off.
  if (state.stencilTwoSided) {
    desc.stencilBackFace.compareFunction = state.stencilFuncCCW;
    desc.stencilBackFace.failOp = state.stencilFailCCW;
    desc.stencilBackFace.depthFailOp = state.stencilZFailCCW;
    desc.stencilBackFace.passOp = state.stencilPassCCW;
  } else {
    desc.stencilBackFace = desc.stencilFrontFace;
  }

  desc.primitiveTopology = state.primitiveTopology;
  desc.cullMode = state.cullMode;
  desc.fillMode = state.fillMode;
  desc.frontFace = state.frontFace;

  desc.renderTargetFormat[0] = state.renderTargetFormat;
  desc.renderTargetCount =
      state.renderTargetFormat != plume::RenderFormat::UNKNOWN ? 1u : 0u;
  desc.renderTargetBlend[0].blendEnabled = state.alphaBlendEnable;
  desc.renderTargetBlend[0].srcBlend = state.srcBlend;
  desc.renderTargetBlend[0].dstBlend = state.destBlend;
  desc.renderTargetBlend[0].blendOp = state.blendOp;
  desc.renderTargetBlend[0].srcBlendAlpha = state.srcBlendAlpha;
  desc.renderTargetBlend[0].dstBlendAlpha = state.destBlendAlpha;
  desc.renderTargetBlend[0].blendOpAlpha = state.blendOpAlpha;
  u8 writeMask = state.colorWriteEnable;
  if (state.pixelShader && state.pixelShader->shaderCacheEntry &&
      state.pixelShader->shaderCacheEntry->hash == 0xD94FD5175EEE4951ull) {
    writeMask &= ~0x8;
  }
  desc.renderTargetBlend[0].renderTargetWriteMask = writeMask;

  desc.depthTargetFormat = state.depthStencilFormat;
  desc.multisampling.sampleCount = state.sampleCount;
  desc.alphaToCoverageEnabled = state.enableAlphaToCoverage;

  desc.inputElements = state.vertexDeclaration->inputElements.get();
  desc.inputElementsCount = state.vertexDeclaration->inputElementCount;

  // One input slot per unique slotIndex. Under instancing, slots 0 and 15 stay
  // PER_VERTEX.
  plume::RenderInputSlot inputSlots[16]{};
  u32 inputSlotIndices[16]{};
  u32 inputSlotCount = 0;
  for (u32 i = 0; i < desc.inputElementsCount; ++i) {
    const auto &elem = desc.inputElements[i];
    if (elem.slotIndex >= 16)
      continue;
    auto &idx = inputSlotIndices[elem.slotIndex];
    if (idx == 0) {
      idx = ++inputSlotCount;
    }
    auto &slot = inputSlots[idx - 1];
    slot.index = elem.slotIndex;
    slot.stride = state.vertexStrides[elem.slotIndex];
    slot.classification =
        (state.instancing && elem.slotIndex != 0 && elem.slotIndex != 15)
            ? plume::RenderInputSlotClassification::PER_INSTANCE_DATA
            : plume::RenderInputSlotClassification::PER_VERTEX_DATA;
  }
  desc.inputSlots = inputSlots;
  desc.inputSlotsCount = inputSlotCount;

#if defined(REBLUE_D3D12)
  // Spec constants are baked by the DXC linker in GetOrLinkShader, not the PSO.
  desc.specConstants = nullptr;
  desc.specConstantsCount = 0;

  return CreateHostGraphicsPipeline(device, desc, "pipeline");
#else
  // SPIR-V keeps g_SpecConstants as Vulkan specialization constant id 0
  // as the recompiler emits it, so supply the masked value per pipeline. The
  // PSO key already hashes state.specConstants, so distinct values get
  // distinct pipelines.
  u32 specMask = 0;
  if (state.vertexShader && state.vertexShader->shaderCacheEntry) {
    specMask |= state.vertexShader->shaderCacheEntry->specConstantsMask;
  }
  if (state.pixelShader && state.pixelShader->shaderCacheEntry) {
    specMask |= state.pixelShader->shaderCacheEntry->specConstantsMask;
  }
  const u32 specValue = state.specConstants & specMask;
  plume::RenderSpecConstant specConstants[10];
  u32 specCount = 0;
  if (specValue != 0)
    specConstants[specCount++] = plume::RenderSpecConstant(0, specValue);
#if defined(PLUME_DEKO3D)
  // The vertex declaration's masks, which the shared constants give every
  // draw of this pipeline (constant_buffers.cpp), for deko3d to write into
  // the vertex shader as literals (Deko3DOptions::foldVsMasks, ids 920-926;
  // shaders without those reads are unchanged).
  {
    const GuestVertexDeclaration &d = *state.vertexDeclaration;
    const u32 masks[7] = {d.swappedTexcoords, d.swappedNormals,
                          d.swappedBinormals, d.swappedTangents,
                          d.swappedBlendWeights, d.swappedPositions,
                          d.sintTexcoords};
    for (u32 i = 0; i < 7; ++i)
      specConstants[specCount++] = plume::RenderSpecConstant(920 + i, masks[i]);
  }
  // The draw's switches, for the shaders that test them (Deko3DSwitchMask).
  if (switches & kFoldVs)
    specConstants[specCount++] =
        plume::RenderSpecConstant(930, u32(switches >> 32) & 0x3FFFFFFFu);
  if (switches & kFoldPs)
    specConstants[specCount++] = plume::RenderSpecConstant(931, u32(switches));
#endif
  desc.specConstants = specCount ? specConstants : nullptr;
  desc.specConstantsCount = specCount;

  return CreateHostGraphicsPipeline(device, desc, "pipeline");
#endif
}

} // namespace

plume::RenderPipeline *GetOrCreatePipeline(const PipelineState &state,
                                           bool *out_created) {
  BD_CPU_ZONE("GetOrCreatePipeline");
  if (out_created)
    *out_created = false;
  const u64 key = HashPipelineState(state);
  {
    std::lock_guard lock(g_mutex);
    auto it = g_pipelines.find(key);
    if (it != g_pipelines.end())
      return it->second.get();
  }
  if (out_created)
    *out_created = true;
  auto p = Build(state);
  if (!p)
    return nullptr;
  std::lock_guard lock(g_mutex);
  // try_emplace handles a concurrent build of the same key (lock was dropped).
  auto [it, inserted] = g_pipelines.try_emplace(key, std::move(p));
  return it->second.get();
}

#if defined(PLUME_DEKO3D)
namespace {

struct Folded {
  std::unique_ptr<plume::RenderPipeline> pipeline;
  bool done = false; // with no pipeline: it could not be made
};
struct FoldJob {
  PipelineState state;
  u64 switches;
  u64 key;
};
// Combinations beyond this are drawn with the ordinary pipelines.
constexpr size_t kMostFolded = 2048;

std::mutex g_foldMutex;
std::unordered_map<u64, Folded> g_folded;
std::deque<FoldJob> g_foldJobs;
// Made pipelines whose test shader is still to be made (hidden_draws.h), after
// every fold.
std::deque<plume::RenderPipeline *> g_testJobs;
size_t g_foldMade = 0, g_foldFailed = 0;
u64 g_foldHits = 0, g_foldWaits = 0; // render thread
// Never destroyed: its thread waits on it when the process ends.
std::condition_variable &FoldWake() {
  static auto *cv = new std::condition_variable;
  return *cv;
}

// logs/shader_switches.txt: the pixel shaders and words made in this run, for
// tools/switch/deko3d/known_switches.txt. The fold thread's.
void NoteSwitches(const FoldJob &job) {
  if (!(job.switches & kFoldPs) || !job.state.pixelShader ||
      !job.state.pixelShader->shaderCacheEntry)
    return;
  static std::set<std::pair<u64, u32>> seen;
  static std::FILE *file = std::fopen(
      (bd::AppRootFolder() / "logs" / "shader_switches.txt").string().c_str(),
      "w");
  const u64 hash = job.state.pixelShader->shaderCacheEntry->hash;
  const u32 word = u32(job.switches);
  if (!file || !seen.emplace(hash, word).second)
    return;
  std::fprintf(file, "%016llX %08x\n", static_cast<unsigned long long>(hash),
               word);
  std::fflush(file);
}

void FoldWorker() {
  DemoteThreadToBackground();
  // Below everything else on the compiler's core, and out of the way of the
  // shaders something waits for.
  plume::Deko3DCompileInBackground();
  for (;;) {
    FoldJob job;
    plume::RenderPipeline *test = nullptr;
    {
      std::unique_lock lock(g_foldMutex);
      FoldWake().wait(
          lock, [] { return !g_foldJobs.empty() || !g_testJobs.empty(); });
      if (g_foldJobs.empty()) {
        test = g_testJobs.front();
        g_testJobs.pop_front();
      }
    }
    if (test) {
      plume::Deko3DPrepareTest(test);
      continue;
    }
    {
      std::lock_guard lock(g_foldMutex);
      job = g_foldJobs.front();
      g_foldJobs.pop_front();
    }
    std::unique_ptr<plume::RenderPipeline> made;
    try {
      made = Build(job.state, job.switches);
    } catch (const std::exception &e) {
      BD_ERROR("folded pipeline: {}", e.what());
    }
    if (made)
      NoteSwitches(job);
    std::lock_guard lock(g_foldMutex);
    (made ? g_foldMade : g_foldFailed)++;
    Folded &f = g_folded[job.key];
    f.pipeline = std::move(made);
    f.done = true;
    if (f.pipeline && hidden_draws::Wants(job.state))
      g_testJobs.push_back(f.pipeline.get()); // kept for good
  }
}

u32 SwitchMask(GuestShader *shader, u32 spec) {
  if (!shader)
    return 0;
  if (!shader->switchMaskKnown) {
    const auto *host = GetOrLinkShader(shader, spec);
    if (!host)
      return 0; // asked again with the next draw
    shader->switchMask = plume::Deko3DSwitchMask(host);
    shader->switchMaskKnown = true;
  }
  return shader->switchMask;
}

} // namespace

u64 FoldedSwitches(const PipelineState &state, u32 vsBool, u32 psBool) {
  static const bool ps_on =
      UsingDeko3D() && REXCVAR_GET(bd_deko3d_fold_ps_switches);
  static const bool vs_on =
      UsingDeko3D() && REXCVAR_GET(bd_deko3d_fold_vs_switches);
  u64 out = 0;
  if (state.occlusionCounting)
    return 0;
  if (ps_on)
    if (const u32 mask = SwitchMask(state.pixelShader, state.specConstants))
      out |= kFoldPs | (psBool & mask);
  if (vs_on)
    // Two bits of the word are used for the marks: a shader that tests those
    // two is left alone.
    if (const u32 mask = SwitchMask(state.vertexShader, state.specConstants);
        mask && (mask >> 30) == 0)
      out |= kFoldVs | u64(vsBool & mask) << 32;
  return out;
}

plume::RenderPipeline *GetPipelineFor(const PipelineState &state, u64 switches,
                                      bool *out_created) {
  if (!switches || state.occlusionCounting)
    return GetOrCreatePipeline(state, out_created);
  struct {
    PipelineState state;
    u64 switches;
  } whole;
  static_assert(sizeof(PipelineState) == 156);
  std::memset(static_cast<void *>(&whole), 0, sizeof(whole));
  whole.state = state;
  whole.switches = switches;
  const u64 key = XXH3_64bits(&whole, sizeof(whole));
  bool queue = false;
  {
    std::lock_guard lock(g_foldMutex);
    const auto it = g_folded.find(key);
    if (it != g_folded.end()) {
      if (it->second.pipeline) {
        ++g_foldHits;
        if (out_created)
          *out_created = false;
        return it->second.pipeline.get();
      }
    } else if (g_folded.size() < kMostFolded) {
      g_folded.emplace(key, Folded{});
      queue = true;
    }
    ++g_foldWaits;
  }
  // First the ordinary one: its shaders come before the folded ones in the
  // compiler's queue.
  auto *plain = GetOrCreatePipeline(state, out_created);
  if (queue) {
    static std::once_flag once;
    std::call_once(once, [] { bd::DetachThread(std::thread(FoldWorker)); });
    {
      std::lock_guard lock(g_foldMutex);
      g_foldJobs.push_back(FoldJob{state, switches, key});
    }
    FoldWake().notify_one();
  }
  return plain;
}

FoldStats TakeFoldStats() {
  std::lock_guard lock(g_foldMutex);
  FoldStats out{g_foldHits, g_foldWaits, g_foldMade, g_foldFailed,
                g_foldJobs.size()};
  g_foldHits = g_foldWaits = 0;
  return out;
}
#else
u64 FoldedSwitches(const PipelineState &, u32, u32) { return 0; }
plume::RenderPipeline *GetPipelineFor(const PipelineState &state, u64,
                                      bool *out_created) {
  return GetOrCreatePipeline(state, out_created);
}
FoldStats TakeFoldStats() { return {}; }
#endif

size_t PipelineCacheSize() {
  std::lock_guard lock(g_mutex);
  return g_pipelines.size();
}

} // namespace bd::gpu

// SPDX-License-Identifier: GPL-3.0-only
// Layer 2 Arduino runtime adapter.
//
// LlmRuntime owns everything board-specific: PSRAM checks, SD mount, model
// discovery, the generation loop and statistics. It contains no transformer
// arithmetic; all of that lives in Layer 1 under src/core.
//
// Layer 3 (an agent or companion application) includes only this header. The
// engine types are hidden behind a PIMPL, so LlmRuntime.h does not pull in
// llm.h, model_lib.h or moe.h.

#pragma once

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>

#include "LlmBackend.h"
#include "rt_errors.h"

struct LlmRuntimeImpl;

class LlmRuntime {
 public:
  enum State {
    UNINIT = 0,
    READY = 1,
    MODEL = 2,
    MOE = 3,
  };

  struct Config {
    // nullptr = search the default candidates under /sdcard/models.
    const char *modelPath = nullptr;
    // nullptr = no sidecar; bindMoe() may still be called with an explicit path.
    const char *moePath = nullptr;
    // Router selection applied when a sidecar is bound. 1 is the published
    // default; the maximum is the sidecar's expert count.
    int topK = 1;        // 1..experts
    int accessMode = 1;  // 1 (arena) or 2 (direct PSRAM)
    // Expert source and hot-set policy, applied at bindMoe(). The default is
    // the v0.3.0 resident sidecar with no hot set. Source 1 (streamed) needs a
    // version 3 sidecar; policy 1 LRU, 2 order-aware, 3 static. capacityBytes
    // 0 means two expert blocks. The hot set is bounded PSRAM and only applies
    // to the streamed source.
    int moeSource = 0;          // 0 resident, 1 streamed
    int moePolicy = 0;          // 0 disabled, 1 LRU, 2 order-aware, 3 static
    uint32_t moeCacheBytes = 0; // streamed hot-set capacity, 0 = two blocks
    uint32_t moeStaticMask = 0; // policy 3: bit e pins expert e
    // Requested context length. 0 = the model's own ctx. A value up to the
    // model's seq is accepted; below 16 is refused because the loader's
    // sanity fingerprint needs that many positions. The KV caches, rotary
    // table and attention scratch are sized to this value, so a short context
    // costs less memory and the planner reports the smaller requirement.
    int contextLength = 0;
    // Board setup.
    bool mountSd = true;
    bool requirePsram = true;
    bool verbose = true;
    // Attention-worker affinity: -1 = the core the caller is not on (default),
    // -2 = the caller's core, 0 or 1 = pin. Applied at loadModel().
    int workerCore = -1;
    int sdCmd = 38;
    int sdClk = 39;
    int sdD0 = 40;
    int sdFreqKhz = 40000;  // SDMMC_FREQ_HIGHSPEED
    // Memory plan inputs. `stackFloor` is the minimum free stack the calling
    // task must keep; the default is the 2,236 B measured in the Stage 1
    // stress run. Override it only from a repeated measurement on your board.
    uint32_t stackFloor = 2236;
    uint32_t reserveInternal = 0;  // optional headroom after the load
    uint32_t reservePsram = 0;
  };

  // The v0.4.0 memory plan, computed before any working-set allocation. The
  // planner models the runtime's own allocation list, so the figures are not
  // tensor sums: they include the retained blob, the fp32 and int8 KV caches,
  // the worker stack, alignment and the sidecar.
  struct MemoryRequirements {
    enum Status {
      SUPPORTED = 0,
      INSUFFICIENT_INTERNAL,
      INSUFFICIENT_PSRAM,
      FRAGMENTATION_RISK,
      INSUFFICIENT_SWITCH_MEMORY,
    };
    Status status = SUPPORTED;
    int error = RT_OK;  // matching RT_ERR_* code
    bool ok() const { return status == SUPPORTED; }
    const char *statusName() const;

    // Bytes each phase needs, split by tier.
    uint32_t internalLoad = 0, psramLoad = 0;
    uint32_t internalDecode = 0, psramDecode = 0;
    // The conservative switch peak: both working sets and both blobs.
    uint32_t switchInternal = 0, switchPsram = 0;
    // Largest single allocation each tier has to place.
    uint32_t largestInternal = 0, largestPsram = 0;
    // The snapshot the plan was compared with.
    uint32_t internalFree = 0, psramFree = 0;
    // Stack is reported separately from the heap and never added to it.
    uint32_t stackHeadroom = 0, stackFloor = 0;
    bool stackOk = true;
    // The largest allocation that did not fit, or empty when supported.
    char failedItem[40] = {0};
    // Stage 4C breakdown. `kvPsram` is the two fp32 caches, the int8 copies
    // and their scales; `kvInternal` is the dequant and scratch. The MoE terms
    // separate the sidecar mapping from the streamed hot set. In DISABLED mode
    // the single block is a staging buffer, and `moeStagingPsram` reports it as
    // a subset of `moeCachePsram`, not as an extra allocation.
    uint32_t kvPsram = 0;
    uint32_t kvInternal = 0;
    uint32_t moeSidecarPsram = 0;
    uint32_t moeCachePsram = 0;
    uint32_t moeStagingPsram = 0;
    uint32_t moeCacheSlots = 0;
  };

  using RuntimeConfig = Config;

  struct Stats {
    uint32_t loadUs = 0;
    uint32_t ttftUs = 0;
    uint32_t genUs = 0;
    uint32_t promptTokens = 0;
    uint32_t genTokens = 0;
    uint32_t psramFree = 0;
    uint32_t psramLargest = 0;
    uint32_t internalFree = 0;
    uint32_t internalLargest = 0;
    // True when the configured context, not maxTokens, ended generation.
    bool contextLimited = false;
    // Leading prompt tokens whose KV state was reused from the previous call.
    uint32_t prefixReused = 0;
    float tokensPerSecond = 0.0f;
  };

  // Exact bytes held by the KV manager for the loaded model, split the way
  // docs/KV-CACHE.md describes them. Zero when no model is loaded.
  struct KvBytes {
    size_t fp32 = 0;      // K and V, fp32
    size_t int8Cache = 0; // int8 K/V copies and their scales
    size_t hot = 0;       // fp32 hot window
    size_t rope = 0;      // rotary table
    size_t scratch = 0;   // scores, folded weights and staging
    size_t total() const {
      return fp32 + int8Cache + hot + rope + scratch;
    }
  };

  // Expert-cache counters for the bound sidecar. A request is one expert
  // selected for one layer call, so a top-k call makes k requests. These are
  // measurements, not a replacement policy; v0.4.0 adds the policy.
  struct MoeStats {
    int topK = 0;
    int experts = 0;
    int enabledLayers = 0;
    uint32_t expertRequests = 0;
    uint32_t hits = 0;
    uint32_t misses = 0;
    float hitRate = 0.0f;
    uint32_t evictions = 0;
    uint32_t occupancy = 0;
    uint32_t peakOccupancy = 0;
    uint32_t expertFetches = 0;
    uint64_t expertFetchBytes = 0;
    uint64_t expertFetchUs = 0;
    // v0.4.0 Stage 4B. In RESIDENT mode source and policy are 0 and the cache
    // counters stay 0. In STREAMED mode cacheHits and cacheMisses count whole
    // expert-block requests, and expertFetches is the storage-read count.
    int source = 0;
    int policy = 0;
    uint32_t cacheSlots = 0;
    uint32_t cacheCapacityBytes = 0;
    uint32_t cacheHits = 0;
    uint32_t cacheMisses = 0;
    uint32_t cacheEvictions = 0;
    uint32_t cacheOccupancy = 0;
    uint32_t cachePeakOccupancy = 0;
    uint64_t cacheBytesRead = 0;
    uint64_t cacheReadUs = 0;
    uint32_t cacheIoErrors = 0;
  };

  struct GenerateOptions {
    int maxTokens = 0;       // required, clamped to ctx - prompt
    bool greedy = true;      // the only reproducible mode in this skeleton
    float temperature = 1.0f;  // reserved; non-greedy returns RT_ERR_UNSUPPORTED
    int topP = 0;              // reserved
    uint32_t seed = 1;         // reserved
    // v0.6.0 serving. Polled before each prompt forward and before each
    // generated token, so the overshoot is at most one forward pass. A non-null
    // flag that becomes true stops the call with RT_ERR_CANCELLED. The caller
    // owns the flag and may set it from another task.
    const volatile bool *cancelFlag = nullptr;
    // Whole-call wall-clock budget, prefill included. 0 means no timeout. On
    // expiry the call stops with RT_ERR_TIMEOUT at the same checkpoints.
    uint32_t timeoutMs = 0;
  };

  // What inspectModel()/findModel() report. Deliberately flat: Layer 3 should
  // not include the manifest headers to ask whether a model will load.
  struct ModelInfo {
    char id[33] = {0};
    char name[49] = {0};
    char path[128] = {0};
    char moePath[128] = {0};
    char licenseWeights[49] = {0};
    bool manifest = false;   // false = legacy model, no manifest on disk
    bool hasMoe = false;
    bool verified = false;   // the whole-container hash was checked
    // The container header's shape is inside this build's envelope. When
    // false, unsupportedReason names the rule; the file may still be
    // structurally valid. Check this before loadModelById().
    bool supported = false;
    char unsupportedReason[96] = {0};
    uint32_t bytes = 0;
    uint32_t features = 0;
    // Header byte totals. requiredMemory() uses these instead of reopening the
    // container; they are valid for legacy models too.
    uint32_t tokBytes = 0;
    uint32_t weightsBytes = 0;  // quantised bytes plus scales
    uint32_t normBytes = 0;
    int maxTokenLength = 0;
    // Sidecar declaration, when the manifest carries one.
    uint32_t moeBytes = 0;
    uint32_t moeExperts = 0;
    // Sidecar geometry from the MOE1 header, so the planner can size a
    // streamed mapping and hot set without reopening the file.
    uint32_t moeHeaderBytes = 0;
    uint32_t moeRouterBytes = 0;
    uint32_t moeExpertBytes = 0;
    int moeTopKMin = 0;
    int moeTopKMax = 0;
    // Geometry from the container header, so these are set for legacy models
    // that have no manifest.
    int dim = 0, hidden = 0, layers = 0, heads = 0, kvHeads = 0;
    int vocab = 0, seq = 0, ctx = 0;
  };

  // Return false from the callback to stop early. `piece` is NUL-terminated
  // and valid only for the duration of the call.
  using TokenCallback = bool (*)(void *user, int token, const char *piece);

  LlmRuntime();
  ~LlmRuntime();
  LlmRuntime(const LlmRuntime &) = delete;
  LlmRuntime &operator=(const LlmRuntime &) = delete;

  // Idempotent. Checks PSRAM and mounts the card; a missing card is not fatal
  // here, but loadModel() will fail with a clear error.
  bool begin(const Config &cfg);

  // Convenience overload for the default configuration. Equivalent to
  // begin(Config()): require PSRAM, mount SD, search the default model paths,
  // top-k 1, the model's own context and automatic worker affinity.
  bool begin() {
    Config cfg;
    return begin(cfg);
  }

  // Load an .m8 model. nullptr uses Config::modelPath or the default search.
  bool loadModel(const char *path = nullptr);

  // Inspect a model and its manifest without loading it. `verifyHash` reads
  // and hashes the whole container (and sidecar); leave it false on the boot
  // path. The current model is untouched on every path.
  bool inspectModel(const char *path, ModelInfo *out, bool verifyHash = false);

  // Compute the memory plan for `model` against the live heap snapshot and,
  // when a model is loaded, the switch peak next to it. Pure measurement: it
  // allocates nothing and changes nothing. `loadModel()` runs the same check
  // before it allocates and refuses with RT_ERR_PLAN_* on a failure.
  MemoryRequirements requiredMemory(const ModelInfo &model,
                                    const RuntimeConfig &config) const;

  // Find a manifest id under `dir` and inspect the matching model.
  bool findModel(const char *dir, const char *id, ModelInfo *out);

  // Inspect by id, then load the container and bind the sidecar it declares.
  // A model that fails inspection never replaces the running one.
  bool loadModelById(const char *dir, const char *id);

  // Stage and bind an MOE1 sidecar. nullptr uses Config::moePath. Requires a
  // loaded model. On failure the model stays usable: dense when the sidecar
  // could not be bound, or at the current policy when only Config::topK or
  // Config::accessMode was out of range.
  bool bindMoe(const char *path = nullptr);

  // Stage and bind an MOE1 sidecar from a named flash partition instead of a
  // file. `mapped` maps the image read-only and copies blocks from the
  // mapping; otherwise each block is read with the partition driver. Both
  // forms stream, so the policy and capacity from Config apply. Every block is
  // staged into the PSRAM hot set, so mapping alignment does not affect the
  // kernels. The label is stored so a failed model switch can restore it.
  bool bindMoePartition(const char *label, bool mapped);

  // Rebind the sidecar with a new source, policy and capacity without
  // reloading the model or remounting storage. The old sidecar is freed first,
  // so a failed rebind leaves the model dense and usable. This is the control
  // the Stage 4D policy comparison uses.
  bool rebindMoe(int source, int policy, uint32_t capacityBytes = 0,
                 uint32_t staticMask = 0, const char *path = nullptr);

  // Router controls; require a bound sidecar. setTopK accepts 1..expertCount.
  bool setTopK(int k);
  bool setAccess(int mode);
  int expertCount() const;

  // Change the streamed hot-set policy without rebinding. Requires a streamed
  // sidecar; a resident sidecar returns RT_ERR_UNSUPPORTED. capacityBytes 0
  // means two expert blocks. The hot set is resized and invalidated, and the
  // retained prefix is dropped because the fetch path changed.
  bool setMoeCache(int policy, uint32_t capacityBytes = 0,
                   uint32_t staticMask = 0);

  // Per-layer enablement; requires a bound sidecar. A disabled layer runs the
  // dense int8 FFN from the backbone model.
  bool setLayerEnabled(int layer, bool on);
  bool layerEnabled(int layer) const;

  // Copy the expert-cache counters. Returns false when no sidecar is bound.
  bool moeStats(MoeStats *out) const;

  // Attention-worker affinity: 0, 1, -1 (auto: the caller's opposite core) or
  // -2 (the caller's core). Safe between generate() calls; the worker is
  // recreated on the next pass. Benchmark before overriding the default.
  bool setWorkerCore(int core);
  // The configured policy (-1, -2, 0 or 1), not the core the worker resolved
  // to. The resolved core is logged when the worker starts.
  int workerCore() const;

  // Returns the number of tokens generated, or a negative code.
  int generate(const char *prompt, const GenerateOptions &opt,
               TokenCallback cb = nullptr, void *user = nullptr);
  // Convenience overload for greedy generation with only a token limit.
  int generate(const char *prompt, int maxTokens,
               TokenCallback cb = nullptr, void *user = nullptr) {
    GenerateOptions opt;
    opt.maxTokens = maxTokens;
    return generate(prompt, opt, cb, user);
  }
  // Starts a sequence, reusing the longest verified prefix from the previous
  // call, then prefills the rest. Returns RT_ERR_CTX when the prompt does not
  // fit the configured context. stats().prefixReused reports the saving.
  int generateTokens(const int *ids, int count, const GenerateOptions &opt,
                     TokenCallback cb = nullptr, void *user = nullptr);
  // Convenience overload for greedy token generation with only a token limit.
  int generateTokens(const int *ids, int count, int maxTokens,
                     TokenCallback cb = nullptr, void *user = nullptr) {
    GenerateOptions opt;
    opt.maxTokens = maxTokens;
    return generateTokens(ids, count, opt, cb, user);
  }

  // Clear the active sequence: KV cache, MoE cache and the retained prefix.
  // Safe between generate() calls and after a failed generate(). Does not
  // unload the model.
  bool resetContext();

  const Stats &stats() const;
  // Exact KV bytes for the loaded model, or a zero struct when none is loaded.
  KvBytes kvBytes() const;
  State state() const;
  // Effective context of the loaded model, or 0 when none is loaded. This is
  // Config::contextLength when it was set, otherwise the model's own ctx.
  int contextLength() const;
  // What this runtime can do with the model it currently holds. Additive: the
  // v0.5.0 calls keep their behaviour. Serving bits (cancel, timeout, queue)
  // stay clear until the serving layer ships, so an application can feature-
  // detect instead of assuming.
  llm::Capabilities capabilities() const;
  int lastError() const;
  const char *lastErrorString() const;

  // The int8 dot-product backend this build selected. Compile-time constant;
  // also printed by begin() so every serial capture records it.
  static const char *dotS8Backend();

  // Frees the model and unmounts the card if this object mounted it.
  void end();

#ifdef RT_TEST_ATTN
  // Validation-build only. The attention worker busy-waits for `headUs`
  // before its first head, which forces the bounded-timeout fallback on a
  // real board. The release build compiles these methods and the delay loops
  // out; production code must not call them.
  bool setWorkerDelaysForTest(int startUs, int headUs);
  int workerTimeoutsForTest() const;
  bool workerReadyForTest() const;
#endif

 private:
  LlmRuntimeImpl *impl_;
};

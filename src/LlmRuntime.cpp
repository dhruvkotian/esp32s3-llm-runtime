// SPDX-License-Identifier: GPL-3.0-only
// Layer 2 Arduino runtime adapter. See LlmRuntime.h.

#include "LlmRuntime.h"

#include <math.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

#include "rt_core.h"
#include "rt_manifest.h"
#include "rt_plan.h"
#include "rt_serve.h"

#include "core/bench_cfg.h"
#include "core/tokenizer.h"

// The public status enum mirrors rt_plan_status_t. Keep the cast in
// buildPlan() honest.
static_assert((int)LlmRuntime::MemoryRequirements::SUPPORTED ==
                  (int)RT_PLAN_SUPPORTED, "plan status drift");
static_assert((int)LlmRuntime::MemoryRequirements::INSUFFICIENT_INTERNAL ==
                  (int)RT_PLAN_INSUFFICIENT_INTERNAL, "plan status drift");
static_assert((int)LlmRuntime::MemoryRequirements::INSUFFICIENT_PSRAM ==
                  (int)RT_PLAN_INSUFFICIENT_PSRAM, "plan status drift");
static_assert((int)LlmRuntime::MemoryRequirements::FRAGMENTATION_RISK ==
                  (int)RT_PLAN_FRAGMENTATION_RISK, "plan status drift");
static_assert((int)LlmRuntime::MemoryRequirements::INSUFFICIENT_SWITCH_MEMORY ==
                  (int)RT_PLAN_INSUFFICIENT_SWITCH_MEMORY, "plan status drift");

// The serving contract must not translate feature bits; a manifest and a
// capability report are compared directly.
static_assert((uint32_t)llm::kFeatureMoe == (uint32_t)RT_FEAT_MOE,
              "feature drift");
static_assert((uint32_t)llm::kFeatureTop1 == (uint32_t)RT_FEAT_TOP1,
              "feature drift");
static_assert((uint32_t)llm::kFeatureTop2 == (uint32_t)RT_FEAT_TOP2,
              "feature drift");
static_assert((uint32_t)llm::kFeatureStreaming == (uint32_t)RT_FEAT_STREAMING,
              "feature drift");
static_assert((uint32_t)llm::kFeaturePrefixKv == (uint32_t)RT_FEAT_PREFIX_KV,
              "feature drift");

struct LlmRuntimeImpl {
  rt_core_t core;
  LlmRuntime::Config cfg;
  LlmRuntime::Stats stats;
  LlmRuntime::State state = LlmRuntime::UNINIT;
  int lastError = RT_OK;
  char errBuf[160] = {0};
  bool sdMounted = false;
  sdmmc_card_t *card = nullptr;
  char modelPath[96] = {0};
  // The plan the live model was loaded with. The switch check adds its
  // working set back to the free bytes, because the runtime frees it before
  // it commits a candidate. bindMoe() recomputes the plan so a bound sidecar
  // is included.
  bool haveActivePlan = false;
  rt_plan_t activePlan;
  LlmRuntime::ModelInfo activeInfo;
  // Sidecar size on storage for the bound sidecar, so setMoeCache() can
  // re-plan even when the manifest did not declare the sidecar.
  uint32_t activeMoeBytes = 0;
  // Reused encoding workspace. A generation must not allocate per call; the
  // buffer is grown only when a later model has a larger context.
  int *encIds = nullptr;
  int encCap = 0;
};

static const char *kModelCandidates[] = {
    "/sdcard/models/default.m8",
    "/sdcard/models/stories260k-q8.m8",
    "/sdcard/stories260k-q8.m8",
};

static const char *rtErrorString(int rc) {
  switch (rc) {
    case RT_ERR_NOT_READY: return "not ready";
    case RT_ERR_ARG: return "invalid argument";
    case RT_ERR_UNSUPPORTED: return "unsupported in this build";
    case RT_ERR_NO_MODEL: return "no model loaded";
    case RT_ERR_NO_PSRAM: return "PSRAM not detected";
    case RT_ERR_NO_MEMORY: return "out of memory";
    case RT_ERR_CORRUPT: return "corrupt model";
    case RT_ERR_RUNTIME_TOO_OLD: return "needs a newer runtime";
    case RT_ERR_MANIFEST: return "bad or missing manifest";
    case RT_ERR_INTEGRITY: return "integrity check failed";
    case RT_ERR_NOTFOUND: return "no model with that id";
    case RT_ERR_ROLLBACK: return "rollback failed";
    case RT_ERR_PLAN_INTERNAL: return "insufficient internal SRAM";
    case RT_ERR_PLAN_PSRAM: return "insufficient PSRAM";
    case RT_ERR_PLAN_FRAGMENTED: return "no contiguous block";
    case RT_ERR_PLAN_SWITCH: return "switch peak does not fit";
    case RT_ERR_CTX: return "context exhausted";
    case RT_ERR_CANCELLED: return "cancelled";
    case RT_ERR_TIMEOUT: return "timeout";
    default: return "unknown error";
  }
}

// The runtime, model and MoE error spaces overlap below -100, so the domain
// is chosen by the caller, not by inspecting the code or the stage string.
static void setErrorDomain(LlmRuntimeImpl *impl, int rc, const char *stage,
                           bool moeDomain) {
  if (!impl) {
    return;
  }
  impl->lastError = rc;
  if (rc == RT_OK) {
    impl->errBuf[0] = '\0';
    return;
  }
  const char *msg;
  if (rc <= -100) {
    msg = rtErrorString(rc);
  } else if (moeDomain) {
    msg = moe_strerror(rc);
  } else {
    msg = model_strerror(rc);
  }
  snprintf(impl->errBuf, sizeof(impl->errBuf), "%s: %s (%d)",
           stage ? stage : "runtime", msg, rc);
  if (impl->cfg.verbose) {
    Serial.printf("[LlmRuntime] %s\n", impl->errBuf);
  }
}

static void setError(LlmRuntimeImpl *impl, int rc, const char *stage) {
  setErrorDomain(impl, rc, stage, false);
}

// Binding returns the engine's own MoE codes, which do not share the model
// code space. Only those paths select the MoE table.
static void setMoeError(LlmRuntimeImpl *impl, int rc, const char *stage) {
  setErrorDomain(impl, rc, stage, true);
}

static void clearError(LlmRuntimeImpl *impl) {
  if (!impl) {
    return;
  }
  impl->lastError = RT_OK;
  impl->errBuf[0] = '\0';
}

const char *LlmRuntime::MemoryRequirements::statusName() const {
  switch (status) {
    case SUPPORTED: return "SUPPORTED";
    case INSUFFICIENT_INTERNAL: return "INSUFFICIENT_INTERNAL";
    case INSUFFICIENT_PSRAM: return "INSUFFICIENT_PSRAM";
    case FRAGMENTATION_RISK: return "FRAGMENTATION_RISK";
    case INSUFFICIENT_SWITCH_MEMORY: return "INSUFFICIENT_SWITCH_MEMORY";
    default: return "UNKNOWN";
  }
}

static int planErrorCode(const rt_plan_t &plan, const rt_mem_snapshot_t &snap) {
  switch (plan.status) {
    case RT_PLAN_SUPPORTED:
      return RT_OK;
    case RT_PLAN_INSUFFICIENT_INTERNAL:
      return RT_ERR_PLAN_INTERNAL;
    case RT_PLAN_INSUFFICIENT_PSRAM:
      // Distinguish "there is no PSRAM" from "there is not enough".
      return snap.psram.total ? RT_ERR_PLAN_PSRAM : RT_ERR_NO_PSRAM;
    case RT_PLAN_FRAGMENTATION_RISK:
      return RT_ERR_PLAN_FRAGMENTED;
    case RT_PLAN_INSUFFICIENT_SWITCH_MEMORY:
      return RT_ERR_PLAN_SWITCH;
    default:
      return RT_ERR_NO_MEMORY;
  }
}

// Build the plan for `mi` against the live heap. `useActive` adds the model
// that is already loaded, because a switch has to hold both. The function is
// pure: rt_plan_compute() allocates nothing and touches no file.
static int buildPlan(const LlmRuntimeImpl *impl, const LlmRuntime::ModelInfo &mi,
                     const LlmRuntime::Config &cfg, uint32_t moeBytes,
                     bool useActive, rt_plan_t *plan,
                     LlmRuntime::MemoryRequirements *out) {
  rt_plan_model_t m;
  memset(&m, 0, sizeof(m));
  m.dim = mi.dim;
  m.hidden = mi.hidden;
  m.layers = mi.layers;
  m.heads = mi.heads;
  m.kv_heads = mi.kvHeads;
  m.vocab = mi.vocab;
  m.seq = mi.seq;
  m.ctx = mi.ctx;
  m.container_bytes = mi.bytes;
  m.tok_bytes = mi.tokBytes;
  m.weights_bytes = mi.weightsBytes;
  m.norm_bytes = mi.normBytes;
  m.max_token_length = mi.maxTokenLength;
  if (moeBytes > 0) {
    m.moe = true;
    m.moe_bytes = moeBytes;
    m.moe_experts = mi.moeExperts;
    m.moe_layers = 0;
    m.moe_header_bytes = mi.moeHeaderBytes;
    m.moe_router_bytes = mi.moeRouterBytes;
    m.moe_expert_bytes = mi.moeExpertBytes;
  }

  rt_mem_snapshot_t snap;
  if (rt_mem_snapshot(&snap) != 0) {
    memset(&snap, 0, sizeof(snap));
  }

  rt_plan_config_t c;
  memset(&c, 0, sizeof(c));
  c.kv_int8 = KV_INT8 != 0;
  c.dual_core = DUAL_CORE != 0;
  c.dma_prefetch = DMA_PREFETCH != 0;
  c.hot_pos = HOT_POS;
  c.worker_stack = 4096;  // llm.c starts the attention worker with 4096 B
  c.alloc_align = 4;
  c.alloc_header = 0;
  c.mem = snap;
  c.stack_floor = cfg.stackFloor;
  c.reserve_internal = cfg.reserveInternal;
  c.reserve_psram = cfg.reservePsram;
  c.moe_source = cfg.moeSource;
  c.moe_policy = cfg.moePolicy;
  c.moe_cache_bytes = cfg.moeCacheBytes;
  // rt_core_load() drops the old working set before it commits the candidate
  // and keeps the old blob for rollback. The planner models that path.
  c.require_both_resident = false;
  if (useActive && impl && impl->haveActivePlan) {
    c.active.loaded = true;
    c.active.working_internal = impl->activePlan.working_internal;
    c.active.working_psram = impl->activePlan.working_psram;
    c.active.blob_bytes = impl->activeInfo.bytes;
  }

  if (rt_plan_compute(&m, &c, plan, nullptr, 0) != 0) {
    return -1;
  }

  if (out) {
    memset(out, 0, sizeof(*out));
    out->status = (LlmRuntime::MemoryRequirements::Status)plan->status;
    out->error = planErrorCode(*plan, snap);
    out->internalLoad = plan->phase_internal[RT_PHASE_I_LOAD];
    out->psramLoad = plan->phase_psram[RT_PHASE_I_LOAD];
    out->internalDecode = plan->phase_internal[RT_PHASE_I_DECODE];
    out->psramDecode = plan->phase_psram[RT_PHASE_I_DECODE];
    out->switchInternal = plan->switch_internal;
    out->switchPsram = plan->switch_psram;
    out->largestInternal = plan->largest_internal;
    out->largestPsram = plan->largest_psram;
    out->internalFree = snap.internal.free;
    out->psramFree = snap.psram.free;
    out->stackHeadroom = plan->stack_headroom;
    out->stackFloor = plan->stack_floor;
    out->stackOk = plan->stack_ok;
    snprintf(out->failedItem, sizeof(out->failedItem), "%s",
             plan->failed_name ? plan->failed_name : "");
    out->kvPsram = plan->kv_psram;
    out->kvInternal = plan->kv_internal;
    out->moeSidecarPsram = plan->moe_sidecar_psram;
    out->moeCachePsram = plan->moe_cache_psram;
    out->moeStagingPsram = plan->moe_staging_psram;
    out->moeCacheSlots = plan->moe_cache_slots;
  }
  return 0;
}

// Refresh the active plan after the MoE source or hot set changes. `moeBytes`
// is the sidecar size on storage; the planner uses the manifest geometry for
// the streamed mapping and hot set. A failure leaves the previous plan in
// place, which is conservative because the previous plan already fit.
static void setPlanError(LlmRuntimeImpl *impl,
                         const LlmRuntime::MemoryRequirements &r);

// Recompute the active plan with a sidecar included. Returns false and leaves
// the previous plan untouched when the combination does not fit, so callers
// can refuse the bind instead of publishing a plan that was never checked.
static bool replanMoe(LlmRuntimeImpl *impl, uint32_t moeBytes) {
  if (!impl || !impl->haveActivePlan || moeBytes == 0) {
    return true;
  }
  rt_plan_t withMoe;
  LlmRuntime::MemoryRequirements r;
  memset(&r, 0, sizeof(r));
  if (buildPlan(impl, impl->activeInfo, impl->cfg, moeBytes, false, &withMoe,
                &r) != 0) {
    setError(impl, RT_ERR_ARG, "moe plan: invalid geometry");
    return false;
  }
  if (!r.ok()) {
    setPlanError(impl, r);
    return false;
  }
  impl->activePlan = withMoe;
  return true;
}

static void setPlanError(LlmRuntimeImpl *impl,
                         const LlmRuntime::MemoryRequirements &r) {
  if (!impl) {
    return;
  }
  impl->lastError = r.error;
  snprintf(impl->errBuf, sizeof(impl->errBuf),
           "memory plan: %s at %s; needs int=%u psram=%u, free int=%u "
           "psram=%u (%d)",
           r.statusName(), r.failedItem[0] ? r.failedItem : "unknown",
           (unsigned)r.internalLoad, (unsigned)r.psramLoad,
           (unsigned)r.internalFree, (unsigned)r.psramFree, r.error);
  if (impl->cfg.verbose) {
    Serial.printf("[LlmRuntime] %s\n", impl->errBuf);
  }
}

static void refreshMem(LlmRuntimeImpl *impl) {
  multi_heap_info_t in, sp;
  heap_caps_get_info(&in, MALLOC_CAP_INTERNAL);
  heap_caps_get_info(&sp, MALLOC_CAP_SPIRAM);
  impl->stats.internalFree = in.total_free_bytes;
  impl->stats.internalLargest = in.largest_free_block;
  impl->stats.psramFree = sp.total_free_bytes;
  impl->stats.psramLargest = sp.largest_free_block;
}

static bool mountSd(LlmRuntimeImpl *impl) {
  struct stat st;
  if (stat("/sdcard", &st) == 0) {
    // Already mounted, by the sketch or a previous instance. Do not unmount it
    // in end(); we do not own it.
    return true;
  }

  esp_vfs_fat_sdmmc_mount_config_t mc = {};
  mc.format_if_mount_failed = false;
  mc.max_files = 5;
  mc.allocation_unit_size = 16 * 1024;

  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = impl->cfg.sdFreqKhz;

  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.width = 1;
  slot.clk = (gpio_num_t)impl->cfg.sdClk;
  slot.cmd = (gpio_num_t)impl->cfg.sdCmd;
  slot.d0 = (gpio_num_t)impl->cfg.sdD0;
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  int64_t t0 = esp_timer_get_time();
  esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mc,
                                          &impl->card);
  int64_t dt = esp_timer_get_time() - t0;
  if (err == ESP_ERR_INVALID_STATE) {
    // Mounted between our stat() and this call; not ours to unmount.
    impl->card = nullptr;
    return true;
  }
  if (err != ESP_OK) {
    if (impl->cfg.verbose) {
      Serial.printf("[LlmRuntime] SD mount failed: %s (%lld us)\n",
                    esp_err_to_name(err), (long long)dt);
    }
    impl->card = nullptr;
    return false;
  }
  impl->sdMounted = true;
  if (impl->cfg.verbose) {
    Serial.printf("[LlmRuntime] SD mounted in %lld us\n", (long long)dt);
    sdmmc_card_print_info(stdout, impl->card);
  }
  return true;
}

// Copy a path into the fixed-size field. Truncating would silently open a
// different file, so an overlong path is refused instead.
static const char *setModelPath(LlmRuntimeImpl *impl, const char *path) {
  size_t n = strlen(path);
  if (n >= sizeof(impl->modelPath)) {
    setError(impl, RT_ERR_ARG, "model path too long");
    return nullptr;
  }
  memcpy(impl->modelPath, path, n + 1);
  return impl->modelPath;
}

static const char *resolveModel(LlmRuntimeImpl *impl, const char *path) {
  if (path && *path) {
    return setModelPath(impl, path);
  }
  if (impl->cfg.modelPath && *impl->cfg.modelPath) {
    return setModelPath(impl, impl->cfg.modelPath);
  }
  for (size_t i = 0; i < sizeof(kModelCandidates) / sizeof(kModelCandidates[0]);
       i++) {
    struct stat st;
    if (stat(kModelCandidates[i], &st) == 0 && st.st_size > 0) {
      return setModelPath(impl, kModelCandidates[i]);
    }
  }
  return nullptr;
}

LlmRuntime::LlmRuntime() : impl_(nullptr) {}

LlmRuntime::~LlmRuntime() {
  end();
  delete impl_;
  impl_ = nullptr;
}

bool LlmRuntime::begin(const Config &cfg) {
  if (impl_ && impl_->state != UNINIT) {
    return true;
  }
  if (!impl_) {
    impl_ = new (std::nothrow) LlmRuntimeImpl();
    if (!impl_) {
      return false;
    }
  }
  impl_->cfg = cfg;
  impl_->stats = Stats();
  impl_->modelPath[0] = '\0';
  if (cfg.topK < 1) {
    setError(impl_, RT_ERR_ARG, "begin: topK");
    return false;
  }
  if (cfg.accessMode != 1 && cfg.accessMode != 2) {
    setError(impl_, RT_ERR_ARG, "begin: accessMode");
    return false;
  }
  if (cfg.moeSource != 0 && cfg.moeSource != 1) {
    setError(impl_, RT_ERR_ARG, "begin: moeSource");
    return false;
  }
  if (cfg.moePolicy < 0 || cfg.moePolicy > 3) {
    setError(impl_, RT_ERR_ARG, "begin: moePolicy");
    return false;
  }
  if (cfg.moeSource == 0 && cfg.moePolicy != 0) {
    setError(impl_, RT_ERR_ARG, "begin: resident source has no hot set");
    return false;
  }
  if (cfg.requirePsram && esp_psram_get_size() == 0) {
    setError(impl_, RT_ERR_NO_PSRAM, "begin");
    return false;
  }

  rt_core_init(&impl_->core);
  clearError(impl_);

  if (cfg.mountSd && !mountSd(impl_)) {
    // Not fatal: the runtime can start and report the problem.
    if (cfg.verbose) {
      Serial.println("[LlmRuntime] no SD card; loadModel() will fail");
    }
  }

  refreshMem(impl_);
  impl_->state = READY;
  if (cfg.verbose) {
    Serial.printf("[LlmRuntime] dot_s8 backend: %s\n", dotS8Backend());
    Serial.printf("[LlmRuntime] ready: psram=%u free=%u largest=%u, "
                  "internal free=%u largest=%u\n",
                  (unsigned)esp_psram_get_size(),
                  (unsigned)impl_->stats.psramFree,
                  (unsigned)impl_->stats.psramLargest,
                  (unsigned)impl_->stats.internalFree,
                  (unsigned)impl_->stats.internalLargest);
  }
  return true;
}

// Resolve Config::contextLength against the model. 0 means the model's own
// ctx, clamped to seq the same way the loader clamps it. A requested value
// must be at least RT_CTX_MIN (the sanity fingerprint needs that many
// positions) and no larger than the model's declared sequence.
static int effectiveContext(const LlmRuntime::ModelInfo &m, int requested,
                            int *out) {
  if (requested == 0) {
    *out = (m.ctx > 0 && m.ctx < m.seq) ? m.ctx : m.seq;
    return RT_OK;
  }
  if (requested < RT_CTX_MIN || requested > m.seq) {
    return RT_ERR_ARG;
  }
  *out = requested;
  return RT_OK;
}

LlmRuntime::MemoryRequirements LlmRuntime::requiredMemory(
    const ModelInfo &model, const RuntimeConfig &config) const {
  MemoryRequirements r;
  ModelInfo m = model;
  int eff = 0;
  if (effectiveContext(m, config.contextLength, &eff) != RT_OK) {
    r.status = MemoryRequirements::INSUFFICIENT_INTERNAL;
    r.error = RT_ERR_ARG;
    snprintf(r.failedItem, sizeof(r.failedItem), "%s",
             "contextLength outside the model's range");
    return r;
  }
  m.ctx = eff;
  rt_plan_t plan;
  uint32_t moeBytes = m.hasMoe ? m.moeBytes : 0;
  if (buildPlan(impl_, m, config, moeBytes, impl_ != nullptr, &plan, &r) != 0) {
    r.status = MemoryRequirements::INSUFFICIENT_INTERNAL;
    r.error = RT_ERR_ARG;
    snprintf(r.failedItem, sizeof(r.failedItem), "%s", "invalid model geometry");
  }
  return r;
}

bool LlmRuntime::loadModel(const char *path) {
  if (!impl_) {
    return false;
  }
  if (impl_->state == UNINIT) {
    setError(impl_, RT_ERR_NOT_READY, "loadModel");
    return false;
  }
  clearError(impl_);
  const char *p = resolveModel(impl_, path);
  if (!p) {
    // resolveModel() sets a specific error for an overlong path. Only report
    // the generic "no path" when it found nothing at all.
    if (impl_->lastError == RT_OK) {
      setError(impl_, RT_ERR_ARG, "loadModel: no model path");
    }
    return false;
  }

  // Inspect first. It reads the header, tokenizer and manifest and frees its
  // scratch, so a bad or unsupported model is refused before the working set
  // is allocated and before the live model is touched.
  ModelInfo mi;
  if (!inspectModel(p, &mi, false)) {
    return false;
  }
  if (!mi.supported) {
    impl_->lastError = RT_ERR_UNSUPPORTED;
    snprintf(impl_->errBuf, sizeof(impl_->errBuf),
             "unsupported shape: %s (%d)",
             mi.unsupportedReason[0] ? mi.unsupportedReason : "outside envelope",
             RT_ERR_UNSUPPORTED);
    if (impl_->cfg.verbose) {
      Serial.printf("[LlmRuntime] %s\n", impl_->errBuf);
    }
    return false;
  }

  // Pre-allocation memory plan. A refusal here leaves the running model
  // exactly as it was; nothing has been staged or freed.
  int eff = 0;
  if (effectiveContext(mi, impl_->cfg.contextLength, &eff) != RT_OK) {
    setError(impl_, RT_ERR_ARG, "loadModel: contextLength outside the model");
    return false;
  }
  mi.ctx = eff;
  rt_plan_t plan;
  MemoryRequirements req;
  if (buildPlan(impl_, mi, impl_->cfg, 0, true, &plan, &req) != 0) {
    setError(impl_, RT_ERR_ARG, "loadModel: invalid geometry");
    return false;
  }
  if (!req.ok()) {
    setPlanError(impl_, req);
    return false;
  }

  int64_t t0 = esp_timer_get_time();
  int rc = rt_core_load_ctx(&impl_->core, p, eff);
  impl_->stats.loadUs = (uint32_t)(esp_timer_get_time() - t0);
  if (rc != RT_OK) {
    // rt_core_load stages and validates before replacing anything, so a bad
    // path leaves the old model loaded. Only a commit failure empties it.
    impl_->state = impl_->core.model_loaded
                       ? (impl_->core.moe_bound ? MOE : MODEL)
                       : READY;
    if (!impl_->core.model_loaded) {
      impl_->haveActivePlan = false;
    }
    setError(impl_, rc, "model");
    return false;
  }

  impl_->activePlan = plan;
  impl_->activeInfo = mi;
  impl_->haveActivePlan = true;
  impl_->state = MODEL;
  clearError(impl_);
  if (rt_core_set_worker_core(&impl_->core, impl_->cfg.workerCore) != RT_OK) {
    // Not fatal: AUTO is already in force, but say so rather than ignoring it.
    if (impl_->cfg.verbose) {
      Serial.printf("[LlmRuntime] workerCore %d rejected; using auto\n",
                    impl_->cfg.workerCore);
    }
  }
  refreshMem(impl_);
  if (impl_->cfg.verbose) {
    Serial.printf("[LlmRuntime] loaded %s in %u us: dim=%d hidden=%d "
                  "layers=%d heads=%d kv=%d vocab=%d ctx=%d\n",
                  p, (unsigned)impl_->stats.loadUs, impl_->core.llm.dim,
                  impl_->core.llm.hidden_dim, impl_->core.llm.n_layers,
                  impl_->core.llm.n_heads, impl_->core.llm.n_kv_heads,
                  impl_->core.llm.vocab_size, impl_->core.llm.ctx);
    Serial.printf("[LlmRuntime] psram free=%u largest=%u, internal free=%u "
                  "largest=%u\n",
                  (unsigned)impl_->stats.psramFree,
                  (unsigned)impl_->stats.psramLargest,
                  (unsigned)impl_->stats.internalFree,
                  (unsigned)impl_->stats.internalLargest);
  }
  return true;
}

static void copyInfo(const rt_model_info_t &src, LlmRuntime::ModelInfo *out) {
  snprintf(out->id, sizeof(out->id), "%s", src.manifest.id);
  snprintf(out->name, sizeof(out->name), "%s", src.manifest.name);
  snprintf(out->path, sizeof(out->path), "%s", src.model_path);
  snprintf(out->moePath, sizeof(out->moePath), "%s", src.moe_path);
  snprintf(out->licenseWeights, sizeof(out->licenseWeights), "%s",
           src.manifest.license_weights);
  out->manifest = src.manifest_present;
  out->hasMoe = src.manifest.has_moe;
  out->verified = src.hash_checked;
  out->supported = src.shape_supported;
  snprintf(out->unsupportedReason, sizeof(out->unsupportedReason), "%s",
           src.shape_reason);
  out->bytes = src.manifest_present ? src.manifest.container_bytes
                                    : src.probed_bytes;
  out->features = src.manifest.features;
  out->tokBytes = src.probed_tok_bytes;
  out->weightsBytes = src.probed_q_bytes + src.probed_scale_bytes;
  out->normBytes = src.probed_norm_bytes;
  out->maxTokenLength = src.probed_max_token_length;
  out->moeBytes = src.manifest.moe_bytes;
  out->moeExperts = src.manifest.moe_experts;
  out->moeHeaderBytes = src.manifest.moe_header_bytes;
  out->moeRouterBytes = src.manifest.moe_router_bytes;
  out->moeExpertBytes = src.manifest.moe_expert_bytes;
  out->moeTopKMin = (int)src.manifest.moe_top_k_min;
  out->moeTopKMax = (int)src.manifest.moe_top_k_max;
  out->dim = src.shape.dim;
  out->hidden = src.shape.hidden;
  out->layers = src.shape.layers;
  out->heads = src.shape.heads;
  out->kvHeads = src.shape.kv_heads;
  out->vocab = src.shape.vocab;
  out->seq = src.shape.seq;
  out->ctx = src.shape.ctx;
}

bool LlmRuntime::inspectModel(const char *path, ModelInfo *out,
                              bool verifyHash) {
  if (!impl_ || !path || !out) {
    if (impl_) {
      setError(impl_, RT_ERR_ARG, "inspectModel");
    }
    return false;
  }
  rt_model_info_t info;
  unsigned flags = verifyHash ? RT_INSPECT_HASH : RT_INSPECT_DEFAULT;
  int rc = rt_model_inspect(path, flags, &info);
  if (rc != RT_OK) {
    setError(impl_, rc, "inspect");
    return false;
  }
  copyInfo(info, out);
  clearError(impl_);
  return true;
}

bool LlmRuntime::findModel(const char *dir, const char *id, ModelInfo *out) {
  if (!impl_ || !dir || !id || !out) {
    if (impl_) {
      setError(impl_, RT_ERR_ARG, "findModel");
    }
    return false;
  }
  rt_model_info_t info;
  int rc = rt_model_find(dir, id, &info);
  if (rc != RT_OK) {
    setError(impl_, rc, "find");
    return false;
  }
  copyInfo(info, out);
  clearError(impl_);
  return true;
}

bool LlmRuntime::loadModelById(const char *dir, const char *id) {
  if (!impl_ || !dir || !id) {
    if (impl_) {
      setError(impl_, RT_ERR_ARG, "loadModelById");
    }
    return false;
  }
  if (impl_->state == UNINIT) {
    setError(impl_, RT_ERR_NOT_READY, "loadModelById");
    return false;
  }
  ModelInfo info;
  if (!findModel(dir, id, &info)) {
    return false;
  }
  if (!loadModel(info.path)) {
    return false;
  }
  if (info.hasMoe && !bindMoe(info.moePath)) {
    // The dense model is loaded and usable; the sidecar is what failed.
    return false;
  }
  return true;
}

bool LlmRuntime::bindMoe(const char *path) {
  if (!impl_ || (impl_->state != MODEL && impl_->state != MOE)) {
    setError(impl_, RT_ERR_NOT_READY, "bindMoe");
    return false;
  }
  const char *p = (path && *path) ? path : impl_->cfg.moePath;
  if (!p || !*p) {
    setError(impl_, RT_ERR_ARG, "bindMoe: no sidecar path");
    return false;
  }

  struct stat sb;
  uint32_t moeBytes = 0;
  if (stat(p, &sb) == 0 && (uint64_t)sb.st_size > 0) {
    if ((uint64_t)sb.st_size > UINT32_MAX) {
      setError(impl_, RT_ERR_ARG, "bindMoe: sidecar too large");
      return false;
    }
    moeBytes = (uint32_t)sb.st_size;
  }
  if (moeBytes == 0) {
    setError(impl_, RT_ERR_ARG, "bindMoe: sidecar not readable");
    return false;
  }
  // Validate the complete resident set before the live sidecar is touched, so
  // an impossible bind cannot leave the runtime in a half-changed state.
  rt_plan_t withMoe;
  if (impl_->haveActivePlan) {
    LlmRuntime::MemoryRequirements r;
    memset(&r, 0, sizeof(r));
    if (buildPlan(impl_, impl_->activeInfo, impl_->cfg, moeBytes, false,
                  &withMoe, &r) != 0) {
      setError(impl_, RT_ERR_ARG, "bindMoe: invalid sidecar geometry");
      return false;
    }
    if (!r.ok()) {
      setPlanError(impl_, r);
      return false;
    }
  }

  rt_moe_config_t mc;
  mc.source = impl_->cfg.moeSource;
  mc.policy = impl_->cfg.moePolicy;
  mc.capacity_bytes = impl_->cfg.moeCacheBytes;
  mc.static_mask = impl_->cfg.moeStaticMask;
  int rc = rt_core_bind_moe_ex(&impl_->core, p, &mc);
  if (rc != RT_OK) {
    // A failed bind leaves no sidecar; the model stays usable. The previous
    // plan is kept, which is conservative because it already fit.
    impl_->state = impl_->core.moe_bound ? MOE : MODEL;
    if (!impl_->core.moe_bound) {
      impl_->activeMoeBytes = 0;
    }
    setMoeError(impl_, rc, "moe");
    return false;
  }

  rc = rt_core_set_top_k(&impl_->core, impl_->cfg.topK);
  if (rc == RT_OK) {
    rc = rt_core_set_access(&impl_->core, impl_->cfg.accessMode);
  }
  if (rc != RT_OK) {
    // The sidecar is bound but the requested policy is invalid. Make the call
    // all-or-nothing rather than publish a model whose configured policy was
    // silently replaced.
    setMoeError(impl_, rc, "moe");
    rt_core_unbind_moe(&impl_->core);
    impl_->activeMoeBytes = 0;
    impl_->state = MODEL;
    return false;
  }
  rt_core_reset_cache(&impl_->core);

  // The sidecar is now part of the resident set. Publish the plan that was
  // checked before the bind; if the live plan disagrees, roll the sidecar back
  // rather than report success against a plan that was never validated.
  impl_->activeMoeBytes = moeBytes;
  if (impl_->haveActivePlan) {
    rt_plan_t plan;
    LlmRuntime::MemoryRequirements r;
    memset(&r, 0, sizeof(r));
    if (buildPlan(impl_, impl_->activeInfo, impl_->cfg, moeBytes, false,
                  &plan, &r) != 0 || !r.ok()) {
      rt_core_unbind_moe(&impl_->core);
      impl_->activeMoeBytes = 0;
      impl_->state = MODEL;
      if (r.error != RT_OK) {
        setPlanError(impl_, r);
      } else {
        setError(impl_, RT_ERR_ARG, "bindMoe: invalid sidecar geometry");
      }
      return false;
    }
    impl_->activePlan = plan;
  } else if (!replanMoe(impl_, moeBytes)) {
    rt_core_unbind_moe(&impl_->core);
    impl_->activeMoeBytes = 0;
    impl_->state = MODEL;
    return false;
  }

  impl_->state = MOE;
  clearError(impl_);
  refreshMem(impl_);
  if (impl_->cfg.verbose) {
    Serial.printf("[LlmRuntime] MoE bound: topK=%d access=%d source=%d "
                  "policy=%d cache=%u B\n",
                  rt_core_top_k(&impl_->core),
                  rt_core_access(&impl_->core),
                  rt_core_moe_source(&impl_->core),
                  rt_core_moe_policy(&impl_->core),
                  (unsigned)rt_core_moe_cache_capacity(&impl_->core));
  }
  return true;
}

bool LlmRuntime::bindMoePartition(const char *label, bool mapped) {
  if (!impl_ || (impl_->state != MODEL && impl_->state != MOE)) {
    setError(impl_, RT_ERR_NOT_READY, "bindMoePartition");
    return false;
  }
  if (!label || !*label) {
    setError(impl_, RT_ERR_ARG, "bindMoePartition: no label");
    return false;
  }

  rt_moe_config_t mc;
  // A partition image is fetched in blocks, so the source is always streamed.
  mc.source = 1;
  mc.policy = impl_->cfg.moePolicy;
  mc.capacity_bytes = impl_->cfg.moeCacheBytes;
  mc.static_mask = impl_->cfg.moeStaticMask;
  int rc = rt_core_bind_moe_partition_ex(&impl_->core, label, &mc, mapped);
  if (rc != RT_OK) {
    impl_->state = impl_->core.moe_bound ? MOE : MODEL;
    if (!impl_->core.moe_bound) {
      impl_->activeMoeBytes = 0;
    }
    setMoeError(impl_, rc, "moe");
    return false;
  }

  rc = rt_core_set_top_k(&impl_->core, impl_->cfg.topK);
  if (rc == RT_OK) {
    rc = rt_core_set_access(&impl_->core, impl_->cfg.accessMode);
  }
  if (rc != RT_OK) {
    // The sidecar is bound but the requested access mode is not usable for
    // this mapping. Drop it so a false return leaves the dense model, not a
    // half-configured sidecar.
    setMoeError(impl_, rc, "moe");
    rt_core_unbind_moe(&impl_->core);
    impl_->activeMoeBytes = 0;
    impl_->state = MODEL;
    return false;
  }
  rt_core_reset_cache(&impl_->core);

  uint32_t moeBytes = (uint32_t)moe_sidecar_bytes(&impl_->core.llm);
  impl_->activeMoeBytes = moeBytes;
  if (!replanMoe(impl_, moeBytes)) {
    // The changed resident set is not viable. Drop the new sidecar and keep
    // the dense model, which the previous plan described.
    rt_core_unbind_moe(&impl_->core);
    impl_->activeMoeBytes = 0;
    impl_->state = MODEL;
    return false;
  }

  impl_->state = MOE;
  clearError(impl_);
  refreshMem(impl_);
  if (impl_->cfg.verbose) {
    Serial.printf("[LlmRuntime] MoE bound: part=%s mapped=%d topK=%d "
                  "access=%d policy=%d cache=%u B\n",
                  label, mapped ? 1 : 0, rt_core_top_k(&impl_->core),
                  rt_core_access(&impl_->core),
                  rt_core_moe_policy(&impl_->core),
                  (unsigned)rt_core_moe_cache_capacity(&impl_->core));
  }
  return true;
}

bool LlmRuntime::rebindMoe(int source, int policy, uint32_t capacityBytes,
                           uint32_t staticMask, const char *path) {
  if (!impl_ || (impl_->state != MODEL && impl_->state != MOE)) {
    setError(impl_, RT_ERR_NOT_READY, "rebindMoe");
    return false;
  }
  if (source != 0 && source != 1) {
    setError(impl_, RT_ERR_ARG, "rebindMoe: source");
    return false;
  }
  if (policy < 0 || policy > 3) {
    setError(impl_, RT_ERR_ARG, "rebindMoe: policy");
    return false;
  }
  if (source == 0 && policy != 0) {
    setError(impl_, RT_ERR_ARG, "rebindMoe: resident source has no hot set");
    return false;
  }
  impl_->cfg.moeSource = source;
  impl_->cfg.moePolicy = policy;
  impl_->cfg.moeCacheBytes = capacityBytes;
  impl_->cfg.moeStaticMask = staticMask;
  return bindMoe(path);
}

bool LlmRuntime::setMoeCache(int policy, uint32_t capacityBytes,
                             uint32_t staticMask) {
  if (!impl_ || impl_->state != MOE) {
    setError(impl_, RT_ERR_NOT_READY, "setMoeCache");
    return false;
  }
  int rc = rt_core_set_moe_cache(&impl_->core, policy, capacityBytes,
                                 staticMask);
  if (rc != RT_OK) {
    setError(impl_, rc, "setMoeCache");
    return false;
  }
  const int oldPolicy = impl_->cfg.moePolicy;
  const uint32_t oldBytes = impl_->cfg.moeCacheBytes;
  const uint32_t oldMask = impl_->cfg.moeStaticMask;
  impl_->cfg.moePolicy = policy;
  impl_->cfg.moeCacheBytes = capacityBytes;
  impl_->cfg.moeStaticMask = staticMask;
  if (!replanMoe(impl_, impl_->activeMoeBytes)) {
    // Restore the previous cache policy so the engine matches the plan that is
    // still published. A failed restore is reported by the caller's error.
    if (rt_core_set_moe_cache(&impl_->core, oldPolicy, oldBytes, oldMask) ==
        RT_OK) {
      impl_->cfg.moePolicy = oldPolicy;
      impl_->cfg.moeCacheBytes = oldBytes;
      impl_->cfg.moeStaticMask = oldMask;
    }
    return false;
  }
  clearError(impl_);
  return true;
}

bool LlmRuntime::setTopK(int k) {
  if (!impl_ || impl_->state != MOE) {
    setError(impl_, RT_ERR_NOT_READY, "setTopK");
    return false;
  }
  int rc = rt_core_set_top_k(&impl_->core, k);
  if (rc != RT_OK) {
    setError(impl_, rc, "setTopK");
    return false;
  }
  rt_core_reset_cache(&impl_->core);
  impl_->cfg.topK = k;
  clearError(impl_);
  return true;
}

bool LlmRuntime::setAccess(int mode) {
  if (!impl_ || impl_->state != MOE) {
    setError(impl_, RT_ERR_NOT_READY, "setAccess");
    return false;
  }
  int rc = rt_core_set_access(&impl_->core, mode);
  if (rc != RT_OK) {
    setError(impl_, rc, "setAccess");
    return false;
  }
  rt_core_reset_cache(&impl_->core);
  impl_->cfg.accessMode = mode;
  clearError(impl_);
  return true;
}

int LlmRuntime::expertCount() const {
  return impl_ ? rt_core_expert_count(&impl_->core) : 0;
}

bool LlmRuntime::setLayerEnabled(int layer, bool on) {
  if (!impl_ || impl_->state != MOE) {
    setError(impl_, RT_ERR_NOT_READY, "setLayerEnabled");
    return false;
  }
  int rc = rt_core_set_layer_enabled(&impl_->core, layer, on);
  if (rc != RT_OK) {
    setError(impl_, rc, "setLayerEnabled");
    return false;
  }
  rt_core_reset_cache(&impl_->core);
  clearError(impl_);
  return true;
}

bool LlmRuntime::layerEnabled(int layer) const {
  return impl_ && impl_->state == MOE &&
         rt_core_layer_enabled(&impl_->core, layer);
}

bool LlmRuntime::moeStats(MoeStats *out) const {
  if (!out) {
    return false;
  }
  *out = MoeStats();
  if (!impl_ || impl_->state != MOE) {
    return false;
  }
  moe_stats_t s;
  moe_get_stats(&impl_->core.llm, &s);
  out->topK = s.top_k;
  out->experts = s.experts;
  out->enabledLayers = (int)s.enabled_layers;
  out->expertRequests = s.expert_requests;
  out->hits = s.hits;
  out->misses = s.misses;
  out->hitRate = s.hit_rate;
  out->evictions = s.evictions;
  out->occupancy = s.occupancy;
  out->peakOccupancy = s.peak_occupancy;
  out->expertFetches = s.expert_fetches;
  out->expertFetchBytes = s.expert_fetch_bytes;
  out->expertFetchUs = s.expert_fetch_us;
  out->source = s.source;
  out->policy = s.policy;
  out->cacheSlots = s.cache_slots;
  out->cacheCapacityBytes = s.cache_capacity_bytes;
  out->cacheHits = s.cache_hits;
  out->cacheMisses = s.cache_misses;
  out->cacheEvictions = s.cache_evictions;
  out->cacheOccupancy = s.cache_occupancy;
  out->cachePeakOccupancy = s.cache_peak_occupancy;
  out->cacheBytesRead = s.cache_bytes_read;
  out->cacheReadUs = s.cache_read_us;
  out->cacheIoErrors = s.cache_io_errors;
  return true;
}

bool LlmRuntime::setWorkerCore(int core) {
  if (!impl_ || impl_->state < MODEL) {
    setError(impl_, RT_ERR_NO_MODEL, "setWorkerCore");
    return false;
  }
  int rc = rt_core_set_worker_core(&impl_->core, core);
  if (rc != RT_OK) {
    setError(impl_, rc, "setWorkerCore");
    return false;
  }
  impl_->cfg.workerCore = core;
  clearError(impl_);
  return true;
}

int LlmRuntime::workerCore() const {
  return impl_ ? rt_core_worker_core(&impl_->core) : -1;
}

int LlmRuntime::generate(const char *prompt, const GenerateOptions &opt,
                         TokenCallback cb, void *user) {
  if (!impl_ || (impl_->state != MODEL && impl_->state != MOE)) {
    setError(impl_, RT_ERR_NOT_READY, "generate");
    return RT_ERR_NOT_READY;
  }
  if (!prompt) {
    setError(impl_, RT_ERR_ARG, "generate: null prompt");
    return RT_ERR_ARG;
  }

  const int cap = impl_->core.llm.ctx;
  if (cap <= 0) {
    setError(impl_, RT_ERR_NOT_READY, "generate: no context");
    return RT_ERR_NOT_READY;
  }
  if (impl_->encCap < cap) {
    int *grown = (int *)realloc(impl_->encIds, sizeof(int) * (size_t)cap);
    if (!grown) {
      setError(impl_, RT_ERR_NO_MEMORY, "generate: no memory for prompt ids");
      return RT_ERR_NO_MEMORY;
    }
    impl_->encIds = grown;
    impl_->encCap = cap;
  }
  int *ids = impl_->encIds;
  int n = rt_core_encode_ex(&impl_->core, prompt, 1, ids, cap,
                            opt.cancelFlag);
  if (n == TOK_ERR_CANCELLED) {
    setError(impl_, RT_ERR_CANCELLED, "generate: cancelled in tokenizer");
    return RT_ERR_CANCELLED;
  }
  if (n == TOK_ERR_CAPACITY) {
    setError(impl_, RT_ERR_CTX, "generate: prompt fills the context");
    return RT_ERR_CTX;
  }
  if (n <= 0) {
    setError(impl_, RT_ERR_ARG, "generate: tokenizer produced no tokens");
    return RT_ERR_ARG;
  }
  return generateTokens(ids, n, opt, cb, user);
}

int LlmRuntime::generateTokens(const int *ids, int count,
                               const GenerateOptions &opt, TokenCallback cb,
                               void *user) {
  if (!impl_ || (impl_->state != MODEL && impl_->state != MOE)) {
    setError(impl_, RT_ERR_NOT_READY, "generateTokens");
    return RT_ERR_NOT_READY;
  }
  if (!ids || count <= 0) {
    setError(impl_, RT_ERR_ARG, "generateTokens: bad prompt ids");
    return RT_ERR_ARG;
  }
  if (!opt.greedy) {
    setError(impl_, RT_ERR_UNSUPPORTED, "generateTokens: sampling");
    return RT_ERR_UNSUPPORTED;
  }
  if (opt.maxTokens <= 0) {
    setError(impl_, RT_ERR_ARG, "generateTokens: maxTokens must be > 0");
    return RT_ERR_ARG;
  }

  // A new call starts a new sequence, but the leading tokens may already be
  // in the cache from the previous call. begin_prompt() compares exact token
  // ids and the model, tokenizer and cache identity, then truncates to the
  // longest valid prefix. It returns 0 when nothing can be reused.
  const int ctx = impl_->core.llm.ctx;
  if (count >= ctx) {
    setError(impl_, RT_ERR_CTX, "generateTokens: prompt fills the context");
    return RT_ERR_CTX;
  }
  int start = rt_core_begin_prompt(&impl_->core, ids, count);
  if (start < 0) {
    setError(impl_, start, "generateTokens: begin prompt");
    return start;
  }
  int maxTok = opt.maxTokens;
  bool limited = false;
  if (maxTok > ctx - count) {
    maxTok = ctx - count;
    limited = true;
  }

  int64_t t0 = esp_timer_get_time();
  float *lg = impl_->core.llm.logits;
  int stopRc = RT_OK;
  int prefilled = start;
  for (int i = start; i < count; i++) {
    stopRc = rt_serve_stop(esp_timer_get_time(), t0, opt.timeoutMs,
                           opt.cancelFlag);
    if (stopRc != RT_OK) {
      break;
    }
    int frc = rt_core_forward(&impl_->core, ids[i], i, lg);
    if (frc != 0) {
      // A failed prefill leaves a partially written position. Nothing about
      // this cache can be reused, so invalidate the whole sequence before
      // reporting the failure.
      rt_core_reset_cache(&impl_->core);
      setError(impl_, RT_ERR_NOT_READY, "generateTokens: prompt forward");
      return RT_ERR_NOT_READY;
    }
    prefilled++;
  }
  const bool prefillDone = (stopRc == RT_OK);
  if (prefillDone) {
    rt_core_end_prompt(&impl_->core, ids, count);
  }
  int64_t ttft = esp_timer_get_time() - t0;

  int pos = count;
  int prev = ids[count - 1];
  int produced = 0;
  while (stopRc == RT_OK && produced < maxTok) {
    stopRc = rt_serve_stop(esp_timer_get_time(), t0, opt.timeoutMs,
                           opt.cancelFlag);
    if (stopRc != RT_OK) {
      break;
    }
    int tok = rt_core_argmax(lg, impl_->core.llm.vocab_size);
    if (tok < 0) {
      break;
    }
    char piece[64];
    int n = rt_core_decode(&impl_->core, prev, tok, piece, sizeof(piece));
    if (n < 0) {
      piece[0] = '\0';
    }
    produced++;
    if (cb && !cb(user, tok, piece)) {
      break;
    }
    // Do not advance the cache for the final token. The extra forward used to
    // run even when generation stopped here, costing a full pass and leaving
    // the cache one position ahead of the emitted sequence.
    if (produced >= maxTok) {
      break;
    }
    if (pos >= ctx) {
      break;
    }
    int frc = rt_core_forward(&impl_->core, tok, pos, lg);
    if (frc != 0) {
      // Stale logits must never be sampled. Invalidate the sequence and stop
      // with an explicit error.
      rt_core_reset_cache(&impl_->core);
      setError(impl_, RT_ERR_NOT_READY, "generateTokens: decode forward");
      return RT_ERR_NOT_READY;
    }
    pos++;
    prev = tok;
  }

  int64_t total = esp_timer_get_time() - t0;
  int64_t genUs = prefillDone ? total - ttft : 0;
  impl_->stats.promptTokens = (uint32_t)prefilled;
  impl_->stats.genTokens = (uint32_t)produced;
  impl_->stats.ttftUs = prefillDone ? (uint32_t)ttft : 0;
  impl_->stats.genUs = genUs > 0 ? (uint32_t)genUs : 0;
  impl_->stats.contextLimited = limited && produced == maxTok;
  impl_->stats.prefixReused = (uint32_t)start;
  impl_->stats.tokensPerSecond =
      genUs > 0 ? (float)((double)produced * 1e6 / (double)genUs) : 0.0f;

  if (stopRc != RT_OK) {
    // A cancelled or timed-out request leaves a defined context: the KV cache
    // and the retained prefix are cleared, the model stays loaded. The next
    // call starts clean rather than resuming a half-written sequence.
    rt_core_reset_cache(&impl_->core);
    setError(impl_, stopRc,
             stopRc == RT_ERR_CANCELLED ? "generateTokens: cancelled"
                                        : "generateTokens: timeout");
    return stopRc;
  }

  clearError(impl_);
  return produced;
}

bool LlmRuntime::resetContext() {
  if (!impl_ || (impl_->state != MODEL && impl_->state != MOE)) {
    setError(impl_, RT_ERR_NOT_READY, "resetContext");
    return false;
  }
  rt_core_reset_cache(&impl_->core);
  clearError(impl_);
  return true;
}

const LlmRuntime::Stats &LlmRuntime::stats() const {
  static const Stats zero = {};
  return impl_ ? impl_->stats : zero;
}

LlmRuntime::State LlmRuntime::state() const {
  return impl_ ? impl_->state : UNINIT;
}

LlmRuntime::KvBytes LlmRuntime::kvBytes() const {
  KvBytes b;
  if (!impl_ || !impl_->core.model_loaded) {
    return b;
  }
  const kv_cache_t *kv = &impl_->core.llm.kv;
  b.fp32 = kv_cache_fp32_bytes(kv);
  b.int8Cache = kv_cache_int8_bytes(kv);
  b.hot = kv_cache_hot_bytes(kv);
  b.rope = kv_cache_rope_bytes(kv);
  b.scratch = kv_cache_scratch_bytes(kv);
  return b;
}

int LlmRuntime::contextLength() const {
  if (!impl_ || !impl_->core.model_loaded) {
    return 0;
  }
  return impl_->core.llm.ctx;
}

llm::Capabilities LlmRuntime::capabilities() const {
  llm::Capabilities caps;
  if (!impl_) {
    return caps;
  }
  // The runtime always streams through TokenCallback and always retains a
  // prompt prefix. Cancellation, timeouts and queueing are the serving layer's
  // job and are reported only once they exist.
  caps.features = llm::kFeatureStreaming | llm::kFeaturePrefixKv;
  if (!impl_->core.model_loaded) {
    return caps;
  }
  caps.maxContext = impl_->core.llm.ctx;
  // A single generation is bounded by the context; the prompt shares it.
  caps.maxTokens = impl_->core.llm.ctx;
  if (impl_->core.moe_bound) {
    const int experts = rt_core_expert_count(&impl_->core);
    caps.features |= llm::kFeatureMoe | llm::kFeatureTop1;
    if (experts >= 2) {
      caps.features |= llm::kFeatureTop2;
    }
  }
  return caps;
}

int LlmRuntime::lastError() const {
  return impl_ ? impl_->lastError : RT_ERR_NOT_READY;
}

const char *LlmRuntime::lastErrorString() const {
  return impl_ ? impl_->errBuf : "runtime not initialised";
}

const char *LlmRuntime::dotS8Backend() { return rt_core_dot_s8_backend(); }

#ifdef RT_TEST_ATTN
extern "C" int llm_test_dc_start_delay_us;
extern "C" int llm_test_dc_head_delay_us;

bool LlmRuntime::setWorkerDelaysForTest(int startUs, int headUs) {
  if (!impl_) {
    return false;
  }
  llm_test_dc_start_delay_us = startUs;
  llm_test_dc_head_delay_us = headUs;
  return true;
}

int LlmRuntime::workerTimeoutsForTest() const {
  return impl_ ? (int)impl_->core.llm.dc_timeouts : -1;
}

bool LlmRuntime::workerReadyForTest() const {
  return impl_ && impl_->core.llm.dc_ready;
}
#endif

void LlmRuntime::end() {
  if (!impl_) {
    return;
  }
  rt_core_free(&impl_->core);
  if (impl_->sdMounted && impl_->card) {
    esp_vfs_fat_sdcard_unmount("/sdcard", impl_->card);
    impl_->sdMounted = false;
    impl_->card = nullptr;
  }
  impl_->state = UNINIT;
  impl_->stats = Stats();
  free(impl_->encIds);
  impl_->encIds = nullptr;
  impl_->encCap = 0;
  impl_->modelPath[0] = '\0';
  impl_->haveActivePlan = false;
  impl_->activeMoeBytes = 0;
  clearError(impl_);
  refreshMem(impl_);
}

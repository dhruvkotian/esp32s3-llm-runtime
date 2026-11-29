// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bench_cfg.h"
#include "llm.h"

// Synthetic MoE prototype: FFN-only experts layered onto a loaded int8 model.
//
// A sidecar file supplies N alternative FFN parameter sets. The backbone
// (embedding, attention, norms) stays the one in the active .m8 model. At each
// layer the router picks an expert, and the matching w1/w2/w3 row range is
// copied from a PSRAM-resident sidecar into the existing internal-SRAM int8
// arena. Arena shapes never change.
//
// This is a mechanism and cost experiment, not a trained MoE. Experts are
// extracted from packed .m8 models and the router is deterministic synthetic
// data, so quality and routing claims are explicitly out of scope.
//
// Wire format (little-endian, 4 KiB header, mirrors the .m8 conventions):
//
//   0    magic "MOE1"          136  name[32]
//   4    u16 version           168  build[32]
//   6    u16 header_bytes
//   8    u32 file_bytes
//   12   u32 payload_bytes
//   16   u32 flags (bit0 router is f32, bit1 synthetic)
//   20   u32 header_crc32 (over the header with this field zero)
//   24   u8  payload_sha256[32]
//   56   u16 dim
//   58   u16 hidden
//   60   u16 layers
//   62   u16 experts
//   64   u8  row_align
//   65   u8[3] reserved
//   68   u32 model_sanity_crc  (sanity fingerprint of expert 0's source model)
//   72   u32 router_off        (payload-relative)
//   76   u32 router_bytes
//   80   u32 expert_bytes      (size of one expert block)
//   84   u32 expert_off        (payload-relative, expert e at off + e*bytes)
//   88   u32 w1_q_off;  92 w1_q_bytes
//   96   u32 w1_s_off; 100 w1_s_bytes
//   104  u32 w2_q_off; 108 w2_q_bytes
//   112  u32 w2_s_off; 116 w2_s_bytes
//   120  u32 w3_q_off; 124 w3_q_bytes
//   128  u32 w3_s_off; 132 w3_s_bytes
//   256  u32 layer_mask       (version 2 and later; bit l = layer l uses MoE)
//   260  u32 expert_crc[E]    (version 3 only; CRC-32 of each expert block)
//
// Router weights are float32 [layer][expert][dim]. Expert blocks contain whole
// tensors in the same row-major, 16-byte-strided int8 form as the .m8 arena, so
// a per-layer update is a memcpy of each tensor's row range.
//
// Version 1 means every layer uses MoE and has no mask. Version 2 adds the
// layer mask; a zero mask is a valid all-dense control and bits at or above
// `layers` are rejected. Version 3 adds a per-expert CRC-32 table at offset
// 260. The table is inside the header, so the existing header CRC protects it.
// A version 3 sidecar is the only one that may be read in STREAMED mode: the
// whole-payload SHA-256 cannot be checked without reading every block, so a
// streamed fetch verifies the per-expert CRC instead. Versions 1 and 2 remain
// resident-only and byte-identical. The full contract is in docs/MOE.md.

#define MOE_MAGIC        "MOE1"
#define MOE_VERSION      1       // baseline, still fully supported
#define MOE_VERSION_MAX  3
#define MOE_HEADER_BYTES 4096
#define MOE_OFF_LAYER_MASK 256
#define MOE_OFF_EXPERT_CRC 260
#define MOE_MAX_EXPERTS  8
// Matches the envelope's 32-layer maximum and the width of llm_t.moe_layer_mask.
#define MOE_MAX_LAYERS   32
#define MOE_MAX_BYTES    (4 * 1024 * 1024)

// A sidecar image stored in a raw partition starts with a 16-byte prefix: a
// little-endian length followed by 12 reserved bytes. The prefix keeps the
// image and its 16-byte expert blocks aligned. The loader still stages each
// block into the PSRAM hot set, so the prefix is padding rather than a
// correctness requirement today; it leaves room for a future zero-copy path.
#define MOE_PART_PREFIX 16

// How the selected expert's weights reach the matrix kernels.
//
//   1  Mode A (control): copy this layer's w1/w2/w3 rows from the PSRAM
//      sidecar into the internal-SRAM arena, then compute from the arena.
//      A repeated selection of the same expert in the same layer skips the
//      copy because the rows are still resident.
//   2  Mode B: leave the expert weights in PSRAM and retarget the arena
//      qmat_t q/scale pointers at the expert block for the duration of this
//      layer's FFN. The block layout is byte-identical to the arena row
//      layout, so the validated kernels run unchanged. No copy occurs; the
//      pointers are restored in moe_unbind().
//
// Both modes keep the same sidecar format, router and kernels. The switch is
// compile-time so an A/B comparison never mixes implementations in one image.
#ifndef MOE_ACCESS_MODE
#define MOE_ACCESS_MODE 1
#endif
#if MOE_ACCESS_MODE != 1 && MOE_ACCESS_MODE != 2
#error "MOE_ACCESS_MODE must be 1 (arena copy) or 2 (direct PSRAM)"
#endif

typedef enum {
    MOE_OK = 0,
    MOE_ERR_IO = -1,
    MOE_ERR_SIZE = -2,
    MOE_ERR_MAGIC = -3,
    MOE_ERR_VERSION = -4,
    MOE_ERR_HEADER_CRC = -5,
    MOE_ERR_SHA = -6,
    MOE_ERR_SHAPE = -7,
    MOE_ERR_NOMEM = -8,
    MOE_ERR_UNBOUND = -9,
    MOE_ERR_UNSUPPORTED = -10,
    MOE_ERR_CACHE = -11,
} moe_err_t;

// Where an expert block comes from. RESIDENT keeps the whole sidecar in PSRAM
// and is the published default. STREAMED reads the header and router at bind,
// then fetches whole expert blocks from the same file or partition on demand.
// STREAMED requires sidecar version 3 so every fetch has its own CRC.
typedef enum {
    MOE_SOURCE_RESIDENT = 0,
    MOE_SOURCE_STREAMED = 1,
} moe_source_t;

// Replacement policy for the bounded PSRAM hot set. The policy has no effect
// in RESIDENT mode; the default there is DISABLED and matches v0.3.0.
//   DISABLED: no reuse across experts. One staging block is kept so every
//     streamed read can be covered by the per-block CRC.
//   LRU: evict the least recently used block.
//   ORDER_AWARE: like LRU, but a block selected for the current layer call and
//     the previous call's top expert are kept when a victim can be chosen.
//   STATIC: experts whose bit is set in `static_mask` are pinned; the rest use
//     LRU. If every slot is pinned, the policy falls back to LRU.
typedef enum {
    MOE_POLICY_DISABLED = 0,
    MOE_POLICY_LRU = 1,
    MOE_POLICY_ORDER_AWARE = 2,
    MOE_POLICY_STATIC = 3,
} moe_policy_t;

#define MOE_MAX_CACHE_SLOTS 8

typedef struct {
    int source;             // moe_source_t
    int policy;             // moe_policy_t
    uint32_t capacity_bytes;  // 0 = two blocks, clamped to the expert count
    uint32_t static_mask;     // policy STATIC only, bit e pins expert e
} moe_config_t;

#define MOE_CONFIG_DEFAULT { MOE_SOURCE_RESIDENT, MOE_POLICY_DISABLED, 0, 0 }

typedef struct {
    uint8_t *blob;          // resident: whole file; streamed: header and router
    size_t blob_bytes;      // bytes mapped by blob
    size_t file_bytes;      // total bytes in the file or partition payload
    char path[64];
    char name[32];
    char build[32];
    uint16_t version;       // 1, 2 or 3
    uint16_t dim, hidden, layers, experts;
    uint32_t layer_mask;    // resolved: bits for the layers that use MoE
    uint32_t model_sanity_crc;
    uint32_t router_off, router_bytes;
    const uint8_t *router;  // float32 router table, inside blob or a read buffer
    uint32_t expert_off, expert_bytes;
    uint32_t w1q_off, w1q_bytes, w1s_off, w1s_bytes;
    uint32_t w2q_off, w2q_bytes, w2s_off, w2s_bytes;
    uint32_t w3q_off, w3q_bytes, w3s_off, w3s_bytes;
    bool streamed;          // no whole-file copy is owned
    int fd;                 // open file for streamed reads, -1 otherwise
    bool from_partition;    // streamed reads use rt_partition_read()
    bool mapped;            // streamed reads copy from a read-only mapping
    const uint8_t *map;     // sidecar image start inside the mapping
    size_t map_bytes;       // bytes mapped for the sidecar image
    void *map_handle;       // platform handle for rt_partition_unmap()
    char partition[16];
} moe_stage_t;

typedef struct {
    uint32_t route_calls;       // hook invocations (layers x forwards)
    uint32_t copies;            // per-layer arena refills (mode A only)
    uint32_t copy_bytes;        // bytes moved by those refills
    uint64_t copy_us;           // wall time inside the refills
    uint32_t route_count[MOE_MAX_EXPERTS];
    uint32_t layer_count[MOE_MAX_LAYERS][MOE_MAX_EXPERTS];
    uint32_t switches;          // consecutive route calls that changed expert
    uint32_t repeats;           // consecutive route calls that kept the expert
    uint32_t direct_calls;      // mode B: pointer retargets to an expert block
    uint64_t direct_bytes;      // mode B: expert FFN weight bytes addressed
    uint64_t direct_us;         // mode B: wall time inside the retargets
    uint64_t ffn_us[MOE_MAX_LAYERS];   // hook -> FFN completion, per layer
    uint32_t ffn_calls[MOE_MAX_LAYERS];
    int last_expert[MOE_MAX_LAYERS];
    int experts;
    int layers;
    int mode;
    // Top-k routing. A "request" is one expert selected for one layer call, so
    // a top-k call makes k requests. A request is a hit when the resident
    // expert already answers it, and a miss when a transfer or retarget is
    // needed. This is the cache view; `pairs` stays a per-layer-call count.
    int top_k;
    uint32_t expert_requests;   // selected experts, summed over layer calls
    uint32_t hits;              // requests served by the resident expert
    uint32_t misses;            // requests that needed a fetch
    uint32_t pairs;             // layer calls with k >= 2
    uint32_t retargets;         // mode B pointer retargets
    uint32_t evictions;         // resident slot replaced by a different expert
    uint32_t occupancy;         // resident slots currently valid
    uint32_t peak_occupancy;    // high-water mark of occupancy
    int last_pair[MOE_MAX_LAYERS][2];
    float last_gates[MOE_MAX_LAYERS][2];
    int last_resident[MOE_MAX_LAYERS];  // resident before execution
    int last_order[MOE_MAX_LAYERS];     // 0 = e1 first, 1 = e2 first, 2 = other
    uint32_t last_refills[MOE_MAX_LAYERS];
    uint32_t last_retargets[MOE_MAX_LAYERS];
    // v0.3.0 additions.
    uint32_t k_hist[MOE_MAX_EXPERTS + 1];  // layer calls per selected k
    int last_k[MOE_MAX_LAYERS];            // selected count on the last call
    uint32_t enabled_layers;               // bits set in llm_t.moe_layer_mask
    bool layer_enabled[MOE_MAX_LAYERS];    // per-layer mask, resolved
    // v0.4.0 Stage 4B bounded hot set. These counters are meaningful in
    // STREAMED mode; RESIDENT mode reports source 0 and zero cache activity.
    int source;                 // moe_source_t
    int policy;                 // moe_policy_t
    uint32_t cache_slots;       // whole expert blocks the arena can hold
    uint32_t cache_capacity_bytes;
    uint32_t cache_hits;        // requests served by a resident block
    uint32_t cache_misses;      // storage reads
    uint32_t cache_evictions;   // valid blocks replaced by a different expert
    uint32_t cache_occupancy;   // valid blocks now
    uint32_t cache_peak_occupancy;
    uint64_t cache_bytes_read;  // bytes fetched from storage
    uint64_t cache_read_us;     // wall time inside those reads
    uint32_t cache_io_errors;   // short reads, CRC mismatches, missing blocks
    // Derived fields, recomputed by moe_get_stats(). Not counters.
    float hit_rate;             // hits / expert_requests, 0 when none
    uint32_t expert_fetches;    // storage reads (streamed) or copies/retargets
    uint64_t expert_fetch_bytes;
    uint64_t expert_fetch_us;
} moe_stats_t;

// One record per layer per forward token. Written during the timed pass and
// dumped afterwards, so printing never sits inside a measured window.
#define MOE_TRACE_MAX 4096
typedef struct {
    uint16_t prompt;
    uint16_t token;
    uint8_t layer;
    int8_t e1;
    int8_t e2;                  // -1 for top-1
    float g1;
    float g2;                   // 0 for top-1
    int8_t resident_before;     // arena slot (A) or pointer target (B)
    int8_t resident_after;
    uint8_t order;              // 0 = e1 first, 1 = e2 first, 2 = top-1
    uint8_t refills;            // 0/1/2 (mode A)
    uint8_t retargets;          // 0/1/2 (mode B)
    uint8_t top_k;
    uint8_t access;             // 1 = A, 2 = B
    // v0.3.0: the full selection, not only the first two. top_k, e1/e2 and
    // g1/g2 remain the first two entries so older readers still work.
    uint8_t k;
    int8_t ek[MOE_MAX_EXPERTS];
    float gk[MOE_MAX_EXPERTS];
    uint32_t bytes_copied;
    uint32_t psram_bytes;
    uint32_t copy_us;
    uint32_t compute_us;
    uint32_t ffn_us;
    float router[MOE_MAX_EXPERTS];
} moe_trace_rec_t;

// Load and validate a sidecar from FATFS into PSRAM. `streamed` keeps only the
// header and router and leaves the file open for block reads; it requires
// version 3. The resident form is the published default and is unchanged.
int moe_stage_file_ex(const char *path, moe_stage_t *st, bool streamed);
int moe_stage_file(const char *path, moe_stage_t *st);

// Load a length-prefixed sidecar image from a flash data partition. The
// streamed form reads the header and router only and fetches blocks later.
int moe_stage_partition_ex(const char *label, moe_stage_t *st, bool streamed);
int moe_stage_partition(const char *label, moe_stage_t *st);

// Map the prefixed sidecar image read-only and fetch blocks from the mapping.
// The mapping must outlive the bound context. Mode B needs a 16-byte-aligned
// block pointer; use mode A when it is not aligned.
int moe_stage_partition_map(const char *label, moe_stage_t *st);

// Write a staged sidecar to FATFS. Used by the test provisioning path.
int moe_stage_save(const moe_stage_t *st, const char *path);

void moe_stage_free(moe_stage_t *st);

// Attach a validated sidecar to a live int8 model and install the per-layer
// hook. Consumes *st on success and on failure. Returns MOE_ERR_SHAPE if the
// sidecar geometry or arena layout does not match the model.
//
// moe_bind_ex() also selects the source and hot-set policy. The default,
// moe_bind(), is RESIDENT with DISABLED and keeps the v0.3.0 path exactly.
// A STREAMED bind with a version 1 or 2 sidecar returns MOE_ERR_UNSUPPORTED.
int moe_bind_ex(llm_t *m, moe_stage_t *st, const moe_config_t *cfg);
int moe_bind(llm_t *m, moe_stage_t *st);

// Change the streamed hot-set policy without rebinding. The arena is resized
// and invalidated. Returns MOE_ERR_UNSUPPORTED in RESIDENT mode, MOE_ERR_CACHE
// when the requested capacity is smaller than one expert block, and
// MOE_ERR_NOMEM when the new arena cannot be allocated.
int moe_set_cache_policy(llm_t *m, int policy, uint32_t capacity_bytes,
                         uint32_t static_mask);
int moe_get_source(const llm_t *m);
int moe_get_policy(const llm_t *m);
uint32_t moe_cache_capacity(const llm_t *m);
// Bytes in the bound sidecar image. Used to plan a partition-backed source,
// which has no file to stat.
size_t moe_sidecar_bytes(const llm_t *m);

// Remove the hook and free the sidecar and its state.
void moe_unbind(llm_t *m);

// Bytes of the private MoE context. The memory planner accounts for this
// allocation without including the definition of moe_ctx_t.
size_t moe_ctx_size(void);

// expert = -1 uses the router dot product; 0..E-1 pins one expert and disables
// round-robin. moe_set_round_robin() alternates per layer on every call, which
// is the worst case for copy traffic.
void moe_force_expert(llm_t *m, int expert);
void moe_set_round_robin(llm_t *m, bool on);

// Runtime experiment controls. The compile-time MOE_ACCESS_MODE remains the
// published default; these only change the current bound context, so one image
// can run any top-k, both access modes and any per-layer mask.
//   moe_set_top_k: 1..experts (selected-logit softmax combination)
//   moe_set_access: 1 (arena copy) or 2 (direct PSRAM)
int moe_set_top_k(llm_t *m, int k);
void moe_set_access(llm_t *m, int mode);
int moe_get_top_k(const llm_t *m);
int moe_get_access(const llm_t *m);
int moe_expert_count(const llm_t *m);

// Per-layer enablement. A layer with the bit clear runs the dense int8 FFN
// from the backbone model: no router call, no expert transfer, no MoE stats.
// moe_bind() sets the mask the sidecar declares (all layers for version 1).
// Returns MOE_OK, or MOE_ERR_SHAPE for a layer outside the bound sidecar.
int moe_set_layer_enabled(llm_t *m, int layer, bool on);
bool moe_get_layer_enabled(const llm_t *m, int layer);
int moe_enabled_layer_count(const llm_t *m);

// Trace tagging and retrieval. moe_set_token() labels every layer record
// produced by the next forward pass; the four-way harness calls it before each
// token. Records beyond MOE_TRACE_MAX are dropped (the count saturates).
void moe_set_token(llm_t *m, int prompt, int token);
void moe_trace_reset(llm_t *m);
uint32_t moe_trace_count(const llm_t *m);
int moe_trace_get(const llm_t *m, uint32_t i, moe_trace_rec_t *out);

// Drop the resident expert state so the next forward starts cold.
void moe_cache_reset(llm_t *m);

void moe_get_stats(const llm_t *m, moe_stats_t *out);
void moe_reset_stats(llm_t *m);
const char *moe_strerror(int rc);

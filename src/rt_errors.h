// SPDX-License-Identifier: GPL-3.0-only
// Public runtime error codes.
//
// Shared by the Layer 1 facade (rt_core.h) and the Layer 2 adapter
// (LlmRuntime.h) so an application can name a code without including engine
// headers. Values are stable and below the engine's own negative range.

#pragma once

enum {
    RT_OK = 0,
    RT_ERR_NOT_READY = -100,
    RT_ERR_ARG = -101,
    RT_ERR_UNSUPPORTED = -102,
    RT_ERR_NO_PSRAM = -103,
    RT_ERR_NO_MODEL = -104,
    RT_ERR_NO_MEMORY = -105,

    // The model is structurally invalid: bad magic, header CRC, tensor
    // layout or tokenizer range. Retrying will not help.
    RT_ERR_CORRUPT = -106,
    // The manifest asks for a runtime newer than this one.
    RT_ERR_RUNTIME_TOO_OLD = -107,
    // The manifest is missing, malformed, or not schema v1.
    RT_ERR_MANIFEST = -108,
    // A declared SHA-256 does not match the bytes on disk.
    RT_ERR_INTEGRITY = -109,
    // No model in the directory carries the requested manifest id.
    RT_ERR_NOTFOUND = -110,
    // A failed switch could not restore the previous model. The context is
    // empty; this is the only outcome that loses the running model.
    RT_ERR_ROLLBACK = -111,

    // Pre-allocation memory plan refusals. The working set was not allocated
    // and any previously loaded model is still usable. The message names the
    // largest allocation that did not fit.
    RT_ERR_PLAN_INTERNAL = -112,   // internal SRAM cannot hold the model
    RT_ERR_PLAN_PSRAM = -113,      // PSRAM cannot hold the model
    RT_ERR_PLAN_FRAGMENTED = -114, // total free is enough, no block is large
    RT_ERR_PLAN_SWITCH = -115,     // the switch peak does not fit

    // The prompt or the requested generation does not fit in the configured
    // context. Nothing was written; reduce the prompt or raise
    // Config::contextLength (up to the model's seq).
    RT_ERR_CTX = -116,

    // v0.6.0 serving. The caller's cancel flag was set. The KV cache and the
    // retained prefix were cleared; the model stays loaded and usable.
    RT_ERR_CANCELLED = -117,
    // v0.6.0 serving. The request's timeoutMs expired. Same context state as
    // RT_ERR_CANCELLED.
    RT_ERR_TIMEOUT = -118,
};

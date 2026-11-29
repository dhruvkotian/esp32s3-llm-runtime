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
};

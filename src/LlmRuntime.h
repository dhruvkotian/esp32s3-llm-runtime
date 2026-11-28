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
    // Router selection applied when a sidecar is bound.
    int topK = 1;        // 1 (published) or 2
    int accessMode = 1;  // 1 (arena) or 2 (direct PSRAM)
    // Board setup.
    bool mountSd = true;
    bool requirePsram = true;
    bool verbose = true;
    int sdCmd = 38;
    int sdClk = 39;
    int sdD0 = 40;
    int sdFreqKhz = 40000;  // SDMMC_FREQ_HIGHSPEED
  };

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
    float tokensPerSecond = 0.0f;
  };

  struct GenerateOptions {
    int maxTokens = 0;       // required, clamped to ctx - prompt
    bool greedy = true;      // the only reproducible mode in this skeleton
    float temperature = 1.0f;  // reserved; non-greedy returns RT_ERR_UNSUPPORTED
    int topP = 0;              // reserved
    uint32_t seed = 1;         // reserved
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

  // Load an .m8 model. nullptr uses Config::modelPath or the default search.
  bool loadModel(const char *path = nullptr);

  // Stage and bind an MOE1 sidecar. nullptr uses Config::moePath. Requires a
  // loaded model; on failure the model stays usable (dense).
  bool bindMoe(const char *path = nullptr);

  // Router controls; require a bound sidecar.
  bool setTopK(int k);
  bool setAccess(int mode);

  // Returns the number of tokens generated, or a negative code.
  int generate(const char *prompt, const GenerateOptions &opt,
               TokenCallback cb = nullptr, void *user = nullptr);
  int generateTokens(const int *ids, int count, const GenerateOptions &opt,
                     TokenCallback cb = nullptr, void *user = nullptr);

  const Stats &stats() const;
  State state() const;
  int lastError() const;
  const char *lastErrorString() const;

  // Frees the model and unmounts the card if this object mounted it.
  void end();

 private:
  LlmRuntimeImpl *impl_;
};

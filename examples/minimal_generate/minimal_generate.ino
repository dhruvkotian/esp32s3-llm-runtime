// SPDX-License-Identifier: GPL-3.0-only
// Minimal generation with the simple Arduino API.
//
// This sketch uses only the core surface documented in docs/API.md:
// begin(), loadModel(), generate() and end(). It searches the default model
// paths under /sdcard/models and prints each token piece as it is produced.
//
// Build and upload with the normal PSRAM FQBN:
//   arduino-cli compile --fqbn \
//     "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240" \
//     --library . examples/minimal_generate

#include <LlmRuntime.h>

LlmRuntime rt;

static void report(const char *what) {
  Serial.printf("MINIMAL %s failed: %s (%d)\n", what, rt.lastErrorString(),
                rt.lastError());
}

void setup() {
  Serial.begin(921600);
  delay(300);
#ifdef MINIMAL_WAIT_FOR_GO
  // Local hardware qualification attaches after the upload resets the board.
  // This test-only build flag holds the sketch at a ready gate so the capture
  // starts before generation. Normal example builds do not define it.
  Serial.println("MINIMAL_READY");
  unsigned long wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }
#endif
  Serial.println("MINIMAL begin");

  if (!rt.begin()) {
    report("begin");
    Serial.println("MINIMAL_DONE");
    return;
  }

  if (!rt.loadModel()) {
    report("load");
    rt.end();
    Serial.println("MINIMAL_DONE");
    return;
  }

  int n = rt.generate("Once upon a time", 32,
                      [](void *, int, const char *piece) {
                        Serial.print(piece);
                        return true;
                      });
  if (n < 0) {
    report("generate");
  } else {
    const LlmRuntime::Stats &s = rt.stats();
    Serial.printf("\nMINIMAL generated=%d ttft_us=%u gen_us=%u tok_s=%.2f\n", n,
                  (unsigned)s.ttftUs, (unsigned)s.genUs, s.tokensPerSecond);
  }

  rt.end();
  Serial.println("MINIMAL_DONE");
}

void loop() { delay(1000); }

# First inference

This tutorial starts from a working install ([`INSTALL.md`](INSTALL.md)) and
ends with generated text, the token ids behind it and the memory and timing
that produced it. Every sketch named here is compiled in CI.

## 1. The smallest program

`examples/minimal_generate/minimal_generate.ino` is the whole core API:

```cpp
#include <LlmRuntime.h>

LlmRuntime rt;

void setup() {
  Serial.begin(921600);
  if (!rt.begin()) {
    Serial.println(rt.lastErrorString());
    return;
  }
  if (!rt.loadModel()) {
    Serial.println(rt.lastErrorString());
    return;
  }
  int n = rt.generate("Once upon a time", 32,
                      [](void *, int, const char *piece) {
                        Serial.print(piece);
                        return true;
                      });
  Serial.printf("\n%d tokens, %.2f tok/s\n", n, rt.stats().tokensPerSecond);
  rt.end();
}
```

The pieces:

- `begin()` checks PSRAM, mounts the card and prepares the worker. It does not
  load a model.
- `loadModel()` inspects the file, runs the memory plan, then allocates. A
  failure leaves the runtime usable and `lastError()` says why.
- `generate()` returns the number of tokens or a negative `RT_ERR_*` code. The
  callback receives the token id and its byte piece. Return `false` to stop.
- `stats()` is valid until the next call. It reports TTFT, decode time, token
  count, throughput, free heap and whether the context limit ended the run.
- `end()` frees the model and unmounts the card if this object mounted it.

Greedy decoding is the only reproducible mode in this line. `greedy = false`
returns `RT_ERR_UNSUPPORTED` rather than sampling with a hidden seed.

## 2. Use the committed smoke model

`models/synthetic48-q8.m8` is 147,456 B and is redistributable (CC0-1.0). Its
weights are trained for a tiny story corpus, so the text is not useful, but it
exercises the full path on any board. Copy it to the card:

```sh
tools/sd_install.py --port /dev/ttyACM0 \
    models/synthetic48-q8.m8 /sdcard/models/synthetic48-q8.m8
```

Then either keep the default search (rename it to `default.m8`) or pass the
path:

```cpp
rt.loadModel("/sdcard/models/synthetic48-q8.m8");
```

## 3. Read the result as ids

The callback gets the id before the piece. If you are comparing against a
reference, collect the ids in a small context struct. A lambda that is passed
as a plain function pointer cannot capture a local, so the state travels
through the `user` pointer:

```cpp
struct Sink { int ids[64]; int n = 0; };

Sink sink;
int n = rt.generate("Ben has a blue flower.", 8,
                    [](void *user, int id, const char *) {
                      Sink *s = static_cast<Sink *>(user);
                      s->ids[s->n++] = id;
                      return true;
                    }, &sink);
```

The committed ids for this prompt and model are in `examples/model_switch_test`
and the host regression. They are the correctness anchor: the same build
produces the same ids, and a different toolchain may differ in logit bits but
not in the greedy choice.

## 4. Plan before you load

`requiredMemory()` is pure arithmetic over the live heap. Call it on a model
you are about to load:

```cpp
LlmRuntime::ModelInfo info;
if (!rt.inspectModel("/sdcard/models/my.m8", &info)) {
  Serial.println(rt.lastErrorString());
  return;
}
LlmRuntime::MemoryRequirements plan = rt.requiredMemory(info, LlmRuntime::Config());
Serial.printf("plan %s internal=%u psram=%u\n", plan.statusName(),
              plan.internalLoad, plan.psramLoad);
if (!plan.ok()) {
  Serial.printf("blocked by %s\n", plan.failedItem);
  return;
}
```

`inspectModel()` does not allocate the working set. `requiredMemory()` allocates
nothing. `loadModel()` runs the same check again immediately before it
allocates, so a race with another allocation becomes a named refusal, not a
crash. The status values are `SUPPORTED`, `INSUFFICIENT_INTERNAL`,
`INSUFFICIENT_PSRAM`, `FRAGMENTATION_RISK` and `INSUFFICIENT_SWITCH_MEMORY`.

On a PC, the same decision is available without a board:

```sh
tools/model_tool.py inspect models/synthetic48-q8.m8
tools/model_tool.py inspect models/synthetic48-q8.m8 --verify-hash --json -
```

The PC estimate reports a range because the int8 embedding may be placed in
internal SRAM or PSRAM. The device planner is authoritative for a real board.

## 5. A shorter context

`Config::contextLength` reserves less KV memory. A value from 16 to the model's
`seq` is accepted; 0 means the model's own `ctx`.

```cpp
LlmRuntime::Config cfg;
cfg.contextLength = 128;
rt.begin(cfg);
```

The KV caches, rotary table and attention scratch shrink with it, and the
planner reports the smaller requirement. A prompt that does not fit returns
`RT_ERR_CTX` before anything is written.

## 6. Add experts

A model with a `MOE1` sidecar can route through experts. The default is the
resident sidecar with top-k 1:

```cpp
LlmRuntime::Config cfg;
cfg.moePath = "/sdcard/models/moe.bin";
cfg.topK = 2;
rt.begin(cfg);
rt.loadModel();
rt.bindMoe();          // loadModel() also binds a manifest-declared sidecar
```

`examples/moe_generalisation` walks top-k 1 to the expert count, disables one
layer and compares a mask of 0 with a fresh dense load. `examples/moe_policy_bench`
compares resident against the streamed policies. See [`MOE.md`](MOE.md) and
[`EXPERT-CACHE.md`](EXPERT-CACHE.md).

## 7. Memory configuration

`examples/mem_plan` is the acceptance test for the planner: it proves the plan
allocates nothing, an oversized model is refused before allocation, a switch
peak is reported, repeated inspection does not leak, and a failed load leaves
the active model usable. Run it and read the `PLAN` lines:

```
PLAN load status=SUPPORTED err=0 int_load=... psram_load=... ...
```

`examples/no_psram_bench` is the same idea for a `PSRAM=disabled` build. See
[`NO-PSRAM.md`](NO-PSRAM.md).

## 8. Benchmark it

Keep the raw serial capture. Convert it to a validated JSON report:

```sh
tools/model_tool.py benchmark \
    --capture logs/hw/my_run.log \
    --model /path/to/the/same/model.m8 \
    --firmware 0.6.3 \
    --json my_run.json
```

Every report names the firmware version and the model hash, and carries a
correctness verdict. [`BENCHMARKING.md`](BENCHMARKING.md) covers the examples,
the report schema and how to reproduce the published numbers.

## Where to go next

- [`API.md`](API.md): the tiers, the lifecycle and the error model.
- [`SUPPORTED-MODELS.md`](SUPPORTED-MODELS.md): the envelope and tested rows.
- [`CONVERSION.md`](CONVERSION.md): turn a checkpoint into a `.m8`.
- [`HARDWARE.md`](HARDWARE.md): board, card and memory budget.

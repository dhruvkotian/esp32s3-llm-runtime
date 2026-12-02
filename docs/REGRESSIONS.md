# Hardware regression record

Raw captures, build hashes and per-run results for the hardware regressions. These are evidence logs, not a getting-started guide. The short version is in the [README](../README.md); how captures are produced is in [BENCHMARKING.md](BENCHMARKING.md).

## Consumer install verification (2026-12-02)

The `0.6.1` release was installed from the public Arduino Library Manager index
in a separate consumer environment, with isolated `arduino-cli` data, download
and user directories. The sketch came from the installed library, not from the
development checkout. The pinned core was `esp32:esp32` 3.3.12 and
`arduino-cli` was 1.5.1.

Two builds were checked:

| Build | Command shape | Result |
|---|---|---|
| installed library root | `arduino-cli compile --fqbn "$FQBN" --library . examples/minimal_generate` | pass, 426,179 B |
| pure consumer | `arduino-cli compile --fqbn "$FQBN" minimal_generate` | pass, resolved `ESP32-S3 LLM Runtime 0.6.1` from the user library directory |

The consumer binary flashed and ran the default model at
`/sdcard/models/default.m8`. The same binary was reset and run a second time.
Both captures are unedited:

| Run | Capture | Bytes | SHA-256 |
|---|---|---:|---|
| cold boot | `logs/hw/minimal_generate_2026-12-02_cold.log` | 722 | `f66678bdee5f3969a7fa68563c9e5cb6207b68f6af2876812549ebdf339dd260` |
| after reset | `logs/hw/minimal_generate_2026-12-02_reboot.log` | 722 | `897a07efe7e4a1a64e8480554a05d0654874fa393355d96cde9897ce51a2ba82` |

| Step | Cold | Reboot |
|---|---:|---:|
| SD mount | 49,330 us | 49,099 us |
| `loadModel` | 257,192 us | 257,220 us |
| TTFT | 10,584 us | 10,571 us |
| generation, 32 tokens | 94,856 us | 95,011 us |
| throughput | 337.35 tok/s | 336.80 tok/s |
| end marker | `MINIMAL_DONE` | `MINIMAL_DONE` |

The installed sketch SHA-256 was
`623c4d080ed6c60a6e4dc1e840e2db9dc60d4334d1b732533e4682a106a46b7e`,
matching the repository copy. Consumer build artifact was 426,320 B with
SHA-256 `a2c94040d1eb2beea83e3de813664f40eb95a15f0b006242a1d149128f29be05`.

One documentation defect was found and fixed: the README build command used
`--library .`, which only works from a checkout. A Library Manager consumer must
omit the flag, and the installation and example pages now show that path.

## Hardware regression (2026-11-28)

Three raw captures, all unedited:

| Run | Capture | Bytes | SHA-256 |
|---|---|---:|---|
| first build | `logs/runtime_probe_1.log` | 1,538 | `aca9f042d0b098130fa00f1330fbca18d4e4fa38edc3ed91a69905a58b44776b` |
| final skeleton | `logs/runtime_probe_2.log` | 1,538 | `65e8408f56f540d1c2a43f8cd7eabfdb2ca44d76e14cb227f9c40d30770643bb` |
| platform shim (Phase 1) | `logs/runtime_phase1.log` | 1,538 | `acc90f4758fc5b2a3751e747ea06505d33890c828c3c43293323fcc39f31619d` |

All three reproduce the frozen ids. Results from the Phase 1 capture:

| Step | Result |
|---|---|
| SD mount | 48,964 µs, `SK32G`, 40 MHz, 30,436 MB |
| `loadModel` | 244,186 µs; dim 64, hidden 172, layers 5, heads 8, kv 4, vocab 512, ctx 512 |
| top-1 ids | `378,432,383,286,…`: `t1A_vs_frozen=MATCH` |
| top-2 ids | `432,383,261,378,…`: `t2A_vs_frozen=MATCH` |
| top-2 timing | TTFT 38,652 µs, generation 204,651 µs, 117.27 tok/s |
| after `end()` | PSRAM free 8,384,788, internal free 344,244 (no leak) |

The ESP-IDF reference values are 243,246 µs load and 38,604 / 203,688 µs with
117.83 tok/s. The ids are exact, and the timing difference is noise.

Build artifacts for the Phase 1 capture:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `companion_probe.ino.bin` | 399,088 | `d246c279a19111e4caa814e2da1206faa403e859c256a89618660be881f1d8e1` |
| `companion_probe.ino.elf` | 7,481,108 | `a93c78ccfc440db396d83750712b49a7820d81aabafa79f4f8e18a5e6e35b770` |

The skeleton artifacts were `6f40885d…` / `1eaef29f…`; the first build was
`03781414…` / `ffe7876b…`. Arduino/ESP-IDF builds embed time and path, so a
rebuild is not byte-identical.

The boot log also contains `esp_core_dump_flash: Incorrect size of core dump
image`, the same benign partition-scheme warning as the feasibility probe; it
does not affect the run.

After each test the board was restored from a full 16 MB read-back taken before
the upload, which contains the final published app (`e6f1e4fd…`, ELF
`3c86335b…`). The backup stays outside this repository.

## Hardware regression (2026-11-29): host port

The host port forced two small portability edits into the core. Both were
inert on paper, but one was not, and the board caught it.

Every figure in this table is **top-2**, because the probe's trailing `stats:`
line describes its last generation, which was the `t2A` arm. The top-1 rate is
higher and is measured separately in the next section.

| Build | Worker core | `dot_s8_i` | top-2 tok/s |
|---|---|---:|---:|
| Phase 1 (`logs/runtime_phase1.log`) | 1 | PIE asm | 117.27 |
| after the host edits (`logs/runtime_phase1e.log`) | 0 | scalar fallback | 64.77 |
| same, `DUAL_CORE=0` (`logs/runtime_single.log`) | n/a | scalar fallback | 63.67 |
| old core `a8f5125`, new sketch (worktree, capture not kept) | 1 | PIE asm | 117.38 |
| **fixed** (`logs/runtime_phase1f.log`) | 0 | PIE asm | **123.01** |

The guard around the inline `dot_s8_i` assembly was written as
`#if defined(__riscv)`. The ESP32-S3 is Xtensa, so the condition was false on
the device and every build silently took the portable scalar sum: the ids stay
correct because the integer sum is exact, but the 16-lane PIE MAC was lost,
which is the 2x. `dot_s8.S` is Xtensa assembly, which is the clue that should
have been checked first. The guard is now `__XTENSA__`.

With the asm restored, pinning the attention worker to the core opposite the
caller also pays off: the Arduino `loopTask` runs on core 1, so the worker on
core 0 is genuinely parallel (top-2 123 tok/s vs 63.67 single-core). Under
ESP-IDF `app_main` is on core 0 and the worker still lands on core 1, so the
same rule keeps the published behaviour.

## Hardware regression (2026-11-29): worker affinity

`logs/runtime_phase2a_affinity_5.log` measures top-1 and top-2 in the same
boot and then sweeps the affinity policy. `loopTask` is on core 1, so `auto`
resolves to core 0. The definitive figures are:

| Configuration | tok/s |
|---|---:|
| INT8 top-1, automatic affinity | 211.12 |
| INT8 top-1, measured best (`t1A`) | 211.25 |
| INT8 top-2 | 123.02 |
| INT8 top-1, pinned to the caller's core | 194.94 |

Raw arms: `t1A` (top-1, 211.25), `t2A` (top-2, 123.02), `auto` (211.12),
pinned 0 (211.01), pinned 1 (194.94). `211.12` and `211.25` are the same
placement; the difference is run-to-run noise. `123.02` is top-2, never
top-1.

The default (opposite the caller) is the fastest of the three; pinning the
worker onto the caller's core costs about 8% because the two halves
time-slice. That is why the default stays opposite-caller and why
`LLM_WORKER_SAME` is a testing tool, not a tuning knob. This is measured on
the current configuration only; it is not guaranteed optimal for every
ESP32-S3 application, and placement under a real application load (camera,
audio, SD reads) is still unmeasured.

`logs/runtime_phase2c_lifecycle.log` exercises the Layer 2 lifecycle: repeated
`begin`, a missing and a corrupt model, a failed `bindMoe`, top-1 and top-2,
cancellation, model switching, repeated `end` and re-`begin`. All 38 checks
pass and PSRAM returns to its starting level.

Final captures, all unedited:

| Run | Capture | Bytes | SHA-256 |
|---|---|---:|---|
| 1 | `logs/runtime_phase1f.log` | 2,477 | `0a10e23deaabd5c7f9b8c25378c2db0ea5b77687c2f73dd1d41574945eb32a0c` |
| 2 | `logs/runtime_phase1f_2.log` | 2,478 | `03874bbd77b803503902b80b84af127ef830b2cb3748e1feb23cb62a8ae34df4` |
| 3 | `logs/runtime_phase2a_affinity_5.log` | 2,968 | `2df7a36192834aaacdad7f3b871baf2b040032c1a5c79112879698461818a7e2` |
| 4 | `logs/runtime_phase2c_lifecycle.log` | 5,705 | `f4893d128a9cb6c9c366f5ba899aa391d682129fa44994f6c00b25173455bce2` |

| Step | Result |
|---|---|
| SD mount | 48–60 ms, `SK32G` |
| `loadModel` | 259,421 / 259,246 µs (phase 1f), 263,989 µs (phase 2a) |
| weights | 227,840 B internal, 32,768 B PSRAM (`slab no`) |
| attention worker | core 0 (caller core 1) |
| top-1 / top-2 ids | `MATCH` / `MATCH` |
| top-1 timing | 144,291 µs total, 211.25 tok/s |
| top-2 timing | TTFT 38,071 / 38,070 µs, generation 195,099 / 195,093 µs |
| after `end()` | PSRAM free 8,384,788, internal free 344,160 (no leak) |

The 227,840 / 32,768 split is the one the research firmware documents as
deliberate (`llm_int8_alloc`): the whole 260,608 B fits internal only if the
4 KB attention-worker stack is starved. It is unchanged from the published
build, not a side effect of the port.

Artifacts for these captures:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `companion_probe.ino.bin` | 399,200 | `c9cf7652ccf8550c536ef8e1a14d437bd7434f80ee988fb19d05a28a3cb1778a` |
| `companion_probe.ino.elf` | 7,482,632 | `51ba2794f1886cdfda6cf3474929d5e4d631786f3e9625ab400a1338841afdc8` |

## Hardware regression (2026-11-29): v0.2.0 model contract

`examples/model_switch_test` is the acceptance test for the release. It uses
only the public API and names no dimensions. The raw capture is
`logs/hw/model_switch_2026-11-29.log` (2,337 B, SHA-256
`ff7963b496b4aa5a43386401e85849716d04f03349309656a8d22f1c2c899e72`), taken
from the reset pulse through `SWITCH_DONE`.

Result: `SWITCH checks=23 fails=0 pass=1`.

| Check group | Result |
|---|---|
| find both models by manifest id | PASS, paths never hardcoded |
| inspect and hash both containers and the MoE sidecar | PASS |
| dimensions read from the containers | 64/5 for A, 48/4 for B |
| load A, generate, compare published ids | `378,432,383,286,261,376,298,315` |
| load B, generate, compare host ids | `410,459,423,423,412,300,419,261` |
| switch back to A, generate | ids reproduce exactly |
| truncated candidate | rejected, A still generates |
| missing candidate | rejected, A still generates |
| memory before, between and after | reported, no leak |

The second model ran at 579.92 tok/s for 8 tokens on the fp32 K/V fallback
(load 80,837 us, TTFT 20,712 us). It is a 48-dimensional model with
`head_size = 12`; see [`docs/MODEL2.md`](MODEL2.md) for why that selects
the fp32 cache and for the heap-corruption bug the board run found. The
reference model's v0.1.0 figures are unchanged.

Build artifacts:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `model_switch_test.ino.bin` | 413,440 | `63c5a4ee3ac1a6aa84e9c5a3d8b353d6b291cfc60aefb3c3b185ed13e7813a86` |
| `model_switch_test.ino.elf` | 7,576,328 | `155365bc2ba68cf8bc9ad688be8d63259b4c1ac2f3863b1f5594490673841ef5` |

The host side of the same contract is `host/atomicity_test.c`: 11 checks that
inject a truncated header, bad magic, corrupt payload, bad header CRC, an
unknown manifest id, an allocation failure, a post-commit failure, a failed
rollback and a reload after a failed rollback. Every case must leave the
previous model generating its expected tokens. All 11 pass.

Parser hardening is covered by `fuzz/fuzz_manifest.c`, `fuzz/fuzz_m8.c` and
`fuzz/fuzz_tokenizer.c`, and by the deterministic 56-case
`host/untrusted_probe.c` suite under ASan/UBSan. The campaigns found three
real defects in the tokenizer and model loader; all three are fixed and the
fixes are recorded in `provenance/`. See [`docs/FUZZING.md`](FUZZING.md).

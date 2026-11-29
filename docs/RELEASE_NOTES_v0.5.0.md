# v0.5.0: developer experience and deployment

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD or a flash
partition, generates greedy tokens, and reports memory and timing.

**v0.5.0 is the developer experience release.** A developer who has never seen
the research repositories can install the library, obtain or convert a
compatible model, inspect it on a PC, deploy it to a card or a partition, load
it from a sketch, generate text and turn a raw capture into a validated JSON
report. The public API is frozen for the 0.x line, with a documented
compatibility and deprecation policy.

The engine, the v0.1.0 reference ids and the published throughput are
unchanged. No model path or kernel changed in this release.

## What is new

| Area | Change |
|---|---|
| Public API | `docs/API.md` records the core, advanced and diagnostic tiers, the compatibility and deprecation policy, the lifecycle guarantees, the error model and the ownership rules. `begin()`, `generate()` and `generateTokens()` gained default-argument overloads. |
| Model tool | `tools/model_tool.py` provides `convert`, `inspect`, `verify`, `deploy` and `benchmark` over the existing `.m8` and `MOE1` formats. |
| PC inspector | `inspect` prints id, architecture, dense or MoE, quantisation, tokenizer identity, context, tensor sizes, checksums, the internal and PSRAM range, storage and `SUPPORTED` or the named failure. |
| Firmware cross-check | `host/inspect_json.c` links the real `rt_model_inspect()`, and `host/check_model_tool.sh` proves the Python verdict agrees on dense, MoE, out-of-envelope, legacy, tampered and manifest-contradicting fixtures. |
| Benchmarks | `tools/bench_report.py` defines schema v1 with the firmware version, model hash, board, architecture, quantisation, context, top-k, results, memory, cache conditions and a required correctness verdict. |
| Deployment | `deploy` stages SD files and writes the 16-byte-prefixed flash image, with a byte-for-byte copy check and a partition headroom check. |
| CI | New `arduino-lint`, `model-tool` and reproducible `archive` jobs sit beside the existing host, sanitizer, fuzz, provenance and Arduino jobs. |
| Packaging | `library.json` adds the PlatformIO manifest, `src/ESP32-S3_LLM_Runtime.h` is a compatibility header, and `tools/release_archive.py` reproduces the published archive. |
| Guides | `docs/INSTALL.md`, `docs/TUTORIAL.md`, `docs/CONVERSION.md`, `docs/HARDWARE.md`, `docs/BENCHMARKING.md`, `docs/DISTRIBUTION.md` and the generated `docs/SUPPORTED-MODELS.md`. |

## Tooling evidence

The tool gates run on the host with no board:

| Gate | Result |
|---|---|
| Tool envelope matches `src/core/llm.h` | pass |
| Python and firmware agree on every fixture | 7 of 7 |
| `inspect` verdict on dense, deep, legacy, bad-config and tampered models | 5 of 5 |
| Memory estimate is an ordered range | pass |
| `verify` accepts a valid model, rejects a tampered one, accepts a legacy model with `--allow-legacy` | 3 of 3 |
| `convert` builds a bundle that verifies, with the sidecar and `SHA256SUMS` | 3 of 3 |
| `deploy --target sd` copies byte-identical files | pass |
| `deploy --target flash` writes the 16-byte prefix and the sidecar | pass |
| Benchmark report parser and schema | 2 of 2 |
| Committed reports validate | 7 of 7 |
| Generated support table matches its sources | pass |

`arduino-lint --library-manager submit --compliance specification` reports 0
errors and 1 warning. The warning is that `library.properties` name
`ESP32-S3 LLM Runtime` contains spaces; spaces are supported, and the name is
the product name.

The release archive is reproducible. `tools/release_archive.py --ref v0.4.0
--check` rebuilds the published v0.4.0 assets byte for byte:

| Asset | SHA-256 |
|---|---|
| `esp32s3-llm-runtime-0.4.0.tar.gz` | `9ada21dc0fe86557d0876810ce6f6868d295bd0beb7757f53ef72cd667ceaf63` |
| `esp32s3-llm-runtime-0.4.0.zip` | `c08a0af44c356006d36d00745f0182b0007190347da9e8e8f19d66ed60b23461` |
| `RELEASE_NOTES_v0.4.0.md` | `c0ae9d1aa25dd04c6c5ac617acf95bc844be5af12b267c41a9bcfefdb7ccf91c` |

## Correctness

No model path changed. The frozen reference ids still hold:

- top-1: `378,432,383,286,261,376,298,315,421,395,...`
- top-2: `432,383,261,378,432,383,261,376,298,315,...`

The second model still produces `410,459,423,423,412,300,419,261` for
`"Ben has a blue flower."` on the host and on the board.

The host regression gates from v0.4.0 still pass with zero failures: envelope
41, MoE 516 across four fixtures, streamed cache 200, streamed faults 388,
storage 108, KV 49, untrusted 56 and atomicity 11.

## Version numbers

| Number | Value |
|---|---|
| Container format | `m8` version 1 |
| Manifest schema | `manifest_version` 1 |
| Runtime API | 0.5.0 |

`src/rt_version.h`, `library.properties` and `library.json` agree, and
`check-version` enforces it.

## Upgrade notes

- No source change is required for existing sketches. The new `begin()`,
  `generate()` and `generateTokens()` overloads are additive.
- A manifest's `runtime_min` is still compared against the runtime API version.
  A model built for 0.5.0 loads on 0.5.0 and later.
- Greedy decoding remains the only supported mode. `greedy = false` returns
  `RT_ERR_UNSUPPORTED`.
- The default model search, the SD pins and the board settings are unchanged.
- `library.json` is new; a PlatformIO project can depend on the tag directly.

## Known limitations

- The library is prepared for the Arduino Library Manager but not submitted.
  The pull request against `arduino/library-registry` needs the maintainer's
  account. `docs/DISTRIBUTION.md` records the exact steps.
- PlatformIO is supported as a source dependency, not as a registry
  submission, for this release. The decision and the reason are in
  `docs/DISTRIBUTION.md`.
- `convert --checkpoint` targets the legacy llama2.c v0 layout and a quantised
  payload under 512 KiB. Arbitrary Hugging Face checkpoints are out of scope.
- The PC memory estimate is a range, not a single number, because the int8
  embedding may land in internal SRAM or PSRAM. The device planner is
  authoritative.
- Energy per token is still not measured. The timing half is recorded and the
  missing instrument is documented as the blocker.
- The no-PSRAM profile, the affinity default and the storage comparison keep
  the limitations recorded in the v0.4.0 notes.
- One board profile: ESP32-S3, 8 MB OPI PSRAM, 16 MB flash, context 512.

## Licensing

The runtime is GPL-3.0-only. The committed model bundle records its own
licences: CC0-1.0 for the weights and manifest metadata, MIT for the embedded
tokenizer. The runtime licence does not grant redistribution rights for weights
or tokenizer assets, and an SPDX identifier in a manifest is metadata rather
than a redistribution grant.

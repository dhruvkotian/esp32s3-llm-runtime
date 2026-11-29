# Fuzzing the untrusted parsers

A model file is untrusted input. It arrives on a card, it can be truncated by a
bad copy, and nothing about it is authenticated yet. The parsers must therefore
treat every field as hostile: a length, an offset, a count or a string size can
be anything a corrupt file or an attacker chooses.

This document covers the three fuzz targets in `fuzz/`, the deterministic
regression that pins the defects they found, and how both run in CI.

## Targets

| Target | Entry point | Input |
|---|---|---|
| `fuzz_manifest` | `rt_manifest_parse()` | manifest JSON |
| `fuzz_m8` | `model_probe_file()` and `model_stage_file()` | `.m8` container |
| `fuzz_tokenizer` | `tok_parse()`, `tok_encode()`, `tok_decode()` | tokenizer blob |

`fuzz_manifest` is the simplest: the parser is documented as allocation-free
and non-destructive on failure, so any byte string that does not crash or
report a sanitizer error is acceptable.

`fuzz_m8` runs the real file path. The input is written to a `memfd` and
opened through `/proc/self/fd/N`, so the exact `open()`, `fstat()`, `read()`,
header, tensor table, payload hash and tokenizer checks execute without
touching a disk.

A checksum barrier would otherwise hide every deeper check, because a random
mutation almost never preserves the header CRC or the payload SHA-256. Each
input is therefore parsed twice: once raw, which exercises checksum rejection,
and once with the size fields, header CRC and payload hash repaired, which
exercises the tensor and tokenizer validation behind them.

`fuzz_tokenizer` is the target that matters most for memory safety. The blob
declares a vocabulary size and a per-token length, and both are used to size
and index buffers. The target caps the vocabulary at 512 so the run measures
the parser rather than the allocator.

## Building and running

```sh
cd fuzz
make            # build all three
make run        # 20000 iterations each
make run-smoke  # 30000 iterations each, the CI budget
make run-long   # 10 minutes each
```

The targets are built with `-fsanitize=fuzzer,address,undefined`. A crash, a
leak, a signed overflow or an out-of-bounds read is a real defect in code that
runs before any model is trusted.

Seeds live in `fuzz/seeds/`. The manifest seeds are a valid document plus
hand-written malformed variants; the `.m8` seed is the synthetic container
from `host/make_test_model.py`; the tokenizer seed is the MIT tinyllamas
tokenizer with a two-byte vocabulary prefix. `fuzz/seeds/README.md` records the
provenance of each file.

## Defects found and fixed

Fuzzing found three real defects. All were fixed at the parse boundary, not by
weakening the target.

1. **Vocabulary smaller than 259.** `tok_encode()` emits a raw byte as id
   `(byte + 3)`, so it indexes `vocab[3..258]`. `tok_parse()` accepted any
   positive vocabulary, and a container with `vocab < 259` made the encoder
   read past `vocab[]`. `tok_parse()` now rejects such a vocabulary and
   `tok_encode()` refuses one defensively.
2. **Attacker-controlled `max_token_length`.** `tok_encode()` sizes a scratch
   buffer from this field. A negative or absurd value became a huge allocation
   attempt. `tok_parse()` now bounds it to 1..1024, and `tok_encode()` repeats
   the check.
3. **Signed overflow in the geometry.** `dim * kv_heads` is computed as `int`,
   and both fields are `uint16`. A header with `dim = kv_heads = 65535` passed
   the divisibility checks and overflowed before the KV dimension was derived.
   The product is now computed in 64 bits and range-checked.

Defects 1 and 2 are in `src/core/tokenizer.c`; defect 3 is in
`src/core/model_lib.c`. `provenance/README.md` records all three and
`provenance/regen.sh` regenerates the diff against the base tree.

## Deterministic regression

Fuzzing is probabilistic; CI needs a result that is the same every time.
`host/check_untrusted.sh` builds `host/untrusted_probe.c` with AddressSanitizer
and UndefinedBehaviorSanitizer and runs 56 fixed cases:

- the three defects above, plus the crafted geometry overflow;
- header checksum and payload hash mismatches;
- zero or inconsistent geometry, divisibility failures, context larger than
  the sequence length;
- tensor count, duplicate ids, out-of-range ids, zero rows, unaligned strides
  and offsets, byte totals that do not add up;
- tokenizer offset and size outside the payload;
- malformed manifest documents (empty, truncated, duplicate key, unknown key,
  trailing comma, trailing data, non-integer version, non-ASCII escape).

Every container mutation except the checksum cases is applied together with a
recomputed header CRC and payload hash, so the case fails on the field it
names, not on the checksum in front of it.

Run it from `host/`:

```sh
./check_untrusted.sh
```

The suite prints `untrusted checks=56 fails=0` on success. If the compiler has
no sanitizer support it says so and runs the same cases unsanitized, so a
host without clang still gets the functional checks.

The same sanitizer build also generates 32 tokens with
`models/synthetic48-q8`. That model has `head_size = 12`, so it crosses the
point where the INT8 K/V fast path would be used and exercises the fp32
fallback instead. Before the shape guard, `quant_query()` wrote four bytes
past `qpad`; the board caught it as heap corruption, and this host run now
pins the fix under ASan. It is not a parser defect, but it is untrusted-shape
input in the same sense.

## Limits

- The targets run on the host. They exercise the same parser source the
  firmware compiles, not the Xtensa build.
- `fuzz_manifest` does not check that an accepted document is semantically
  sensible, only that parsing is memory-safe. Semantic rules are covered by
  `host/check_manifest.sh`.
- `fuzz_m8` does not run inference on accepted containers. It stops after the
  stage is validated and freed, which keeps the target fast and independent of
  model weights.
- Coverage is bounded by the seed corpus. Longer campaigns are worth running
  before a release; the CI budget is a regression floor, not a proof.

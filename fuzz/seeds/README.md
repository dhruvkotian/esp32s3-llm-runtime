# Fuzz seed corpus

Small, valid inputs so libFuzzer starts from the deep paths rather than from
random bytes. This directory is curated and read-only; new units produced by a
campaign go to `../corpus/`, which is gitignored.

| File | Provenance |
|---|---|
| `manifest/valid.json` | Derived from `host/models/default.manifest.json`, which describes a locally generated model |
| `manifest/array.json` | A top-level array instead of an object |
| `manifest/duplicate.json` | A duplicated key |
| `manifest/empty.json` | Zero bytes |
| `manifest/trailing.json` | Valid document followed by trailing data |
| `manifest/truncated.json` | A valid document cut mid-string |
| `manifest/unknown.json` | An unknown top-level key |
| `m8/synthetic.m8` | `host/make_test_model.py`, generated in this repository |
| `m8/synthetic.moe` | A minimal `MOE1` sidecar for the same synthetic model |
| `tokenizer/tok512.seed` | The tinyllamas 260K tokenizer by Andrej Karpathy, MIT licence, copied unmodified from the research tree |
| `tokenizer/small-vocab.crash` | The regression input for the `vocab < 259` heap overflow found by `fuzz_tokenizer` |

The `.m8` and tokenizer seeds contain no model weights that are not already
redistributable: the synthetic container has zero weights and a generated
minimal tokenizer, and the tokenizer seed is MIT.

Run a campaign from this directory (`fuzz/`):

```sh
make run-smoke
```

The first corpus argument is `corpus/<target>`, so libFuzzer writes its
evolved units there. The second is `seeds/<target>`, which is only read.

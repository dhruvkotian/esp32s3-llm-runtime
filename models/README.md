# Committed model bundle

`synthetic48-q8` is the second redistributable checkpoint in this repository.
It is a small fixture trained from scratch to prove that the runtime is driven
by the model and its manifest rather than by one hardcoded geometry. It is not
a general language model.

`docs/MODEL2.md` is the full record: architecture, corpus, training run,
packing, host and device evidence, the `head_size` finding and the limitations.

## Files

| File | Bytes | SHA-256 |
|---|---:|---|
| `synthetic48-q8.m8` | 147,456 | `dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14` |
| `synthetic48-q8.manifest.json` | 816 | `b755aadff73ce946776c2b9d782ac52713535405d1567301054305e1b64105c2` |

Verify both with:

```sh
sha256sum -c <<'EOF'
dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14  models/synthetic48-q8.m8
b755aadff73ce946776c2b9d782ac52713535405d1567301054305e1b64105c2  models/synthetic48-q8.manifest.json
EOF
python3 tools/m8_manifest.py --model models/synthetic48-q8.m8 --check
```

## Provenance

| Step | Input | Output | SHA-256 |
|---|---|---|---|
| Corpus | `tools/gen_corpus.py --lines 40000 --seed 7` | `runs/fixture-corpus.txt` | not committed |
| Tokens | `host/build/tok_encode $TRANSFORMER/model/tok512.bin 512 runs/fixture-corpus.txt runs/fixture.u16` | `runs/fixture.u16`, 2,277,155 tokens | not committed |
| Training | `tools/train_tiny.py`, 3000 steps, best val 0.6878 | `runs/fixture48.bin`, 517,852 B | `56310bef7c14efc50d3a2ab6fa58e85934c91fda742ff7feb8e1b693f8c00f67` |
| Packing | `tools/pack_m8.py` + `tools/m8_manifest.py` | the two files above | see the table |

`runs/` is a local working directory and is gitignored. The committed container
is the published artifact; retraining reproduces the procedure, not
necessarily the last bits.

## Geometry

`dim` 48, `hidden` 128, `layers` 4, `heads` 4, `kv_heads` 2, `head_size` 12,
`vocab` 512, `seq`/`ctx` 256, 126,384 parameters, no MoE.

The INT8 K cache requires `head_size == 8`, so this model keeps INT8 weights and
uses the fp32 K/V cache. The manifest's `config.kv` stays `"int8"` because that
field describes the container schema, not the selected kernel.

## Licences

The weights are CC0-1.0, the embedded tokenizer is MIT and the runtime is
GPL-3.0-only. See `LICENSE` in this directory. The runtime licence does not
grant rights to these files, and these licences do not change the runtime's
licence.

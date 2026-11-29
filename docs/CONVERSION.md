# Model conversion and deployment

`tools/model_tool.py` is the developer entry point for model files. It works on
the existing `.m8` container and the `MOE1` sidecar. It does not add a new
format and does not add arbitrary Hugging Face support.

```
tools/model_tool.py convert    build a versioned bundle or a bare container
tools/model_tool.py inspect    describe a model and its requirements
tools/model_tool.py verify     validate the files and their hashes
tools/model_tool.py deploy     copy to SD or build a flash partition image
tools/model_tool.py benchmark  turn a raw capture into a JSON report
```

Every subcommand returns 0 on success and 1 on a refusal, with the reason on
stderr. `inspect` and `verify` also emit JSON with `--json -` or `--json path`.

## Supported inputs

| Input | `convert` route | Notes |
|---|---|---|
| Existing `.m8` | `--model` | Re-wraps the container in a bundle with a generated manifest and `SHA256SUMS`. |
| Existing `.m8` plus `MOE1` v2 or v3 | `--model --moe` | The sidecar geometry must match the container. |
| llama2.c v0 fp32 checkpoint | `--checkpoint --tokenizer` | Quantised to INT8 with the firmware's `qmat_fill()` rule. |
| Hugging Face checkpoint | not supported | Out of scope for v0.5.0. |

The checkpoint path accepts the legacy llama2.c v0 layout: a 28-byte header of
seven little-endian `int32` fields (`dim`, `hidden`, `layers`, `heads`,
`kv_heads`, `vocab`, `seq`) followed by fp32 tensors in the fixed order
`tok_embeddings`, the attention and FFN RMS norms, `wq`, `wk`, `wv`, `wo`,
`w1`, `w2`, `w3`, `rms_final`, `freqs_cos`, `freqs_sin`. A negative `vocab`
(unshared classifier) is refused. The tokenizer argument is the raw tokenizer
blob, for example `tok512.bin`.

The packer caps the quantised payload at 512 KiB minus the 4 KiB header, so
this path is for small models within the envelope in
[`SUPPORTED-MODELS.md`](SUPPORTED-MODELS.md), not for a multi-million-parameter
checkpoint. That is a deliberate limit, not an accident: the runtime's resident
blob and the planner are sized for the ESP32-S3.

## Convert a checkpoint

```sh
tools/model_tool.py convert \
    --checkpoint model/stories260K.bin \
    --tokenizer model/tok512.bin \
    --out build/stories260k \
    --id stories260k-q8 \
    --name "TinyStories 260K q8" \
    --license-weights "MIT" \
    --license-tokenizer "MIT"
```

This writes `build/stories260k/stories260k-q8.m8`,
`stories260k-q8.manifest.json` and `SHA256SUMS`. The manifest records the
container size and SHA-256, the geometry, the tokenizer CRC, the derived KV
bytes, the feature set and the three licences.

To write only the container next to its manifest, pass a `.m8` path:

```sh
tools/model_tool.py convert \
    --checkpoint model/stories260K.bin --tokenizer model/tok512.bin \
    --out build/stories260k-q8.m8 \
    --id stories260k-q8 --name "TinyStories 260K q8"
```

## Wrap an existing model

```sh
tools/model_tool.py convert \
    --model /path/to/model.m8 \
    --moe /path/to/moe.bin \
    --out build/bundle \
    --id my-model --name "My model" \
    --license-weights "CC-BY-4.0" \
    --license-tokenizer "MIT"
```

If `--moe` is omitted, an existing sibling manifest that names a sidecar is
followed, so re-wrapping a complete model does not silently drop its experts.
The bundle copies the bytes rather than re-encoding them, then re-derives the
manifest from the copied files.

## Inspect and verify

```sh
tools/model_tool.py inspect models/synthetic48-q8.m8
tools/model_tool.py inspect models/synthetic48-q8.m8 --verify-hash --json -
tools/model_tool.py verify models/synthetic48-q8.m8
```

`inspect` prints the model id, architecture, dense or MoE configuration,
quantisation, tokenizer identity, context, tensor sizes, the internal and PSRAM
requirement range, storage and `SUPPORTED` or the named failure. It reads the
manifest rules the firmware uses; the host gate cross-checks the verdict
against `rt_model_inspect()` on dense, MoE, out-of-envelope, legacy, tampered
and manifest-contradicting fixtures.

`--verify-hash` hashes the whole container and sidecar. Without it, `inspect`
does not read the payload, so it stays fast on a large file. `verify` always
compares the declared SHA-256, re-derives the manifest facts from the bytes and
checks the KV figure against the geometry.

Integrity is not authenticity. A matching SHA-256 says the file is the one the
manifest expects. It does not say who produced it. The manifest records
`"signature": "none"`, and the tool prints the same.

## Deploy

To an SD card mounted on the host:

```sh
tools/model_tool.py deploy --target sd \
    --dest /media/card/models \
    --model build/bundle/my-model.m8
```

The tool copies the container, its manifest and the sidecar the manifest names,
then re-hashes every copy and fails if a byte differs. A deploy that silently
truncated is the failure mode this check exists for.

To a flash partition image:

```sh
tools/model_tool.py deploy --target flash \
    --moe /path/to/moe.bin \
    --out build/weights.img \
    --partition-size 10354688
```

The image is a 16-byte prefix followed by the sidecar. The prefix is a
little-endian `uint32` length and 12 zero bytes, so the expert blocks that
follow stay 16-byte aligned for the mapped backend. `--partition-size` is
optional; when given, the tool refuses an image that does not fit and prints
the headroom.

The image is written to a partition, not to an OTA slot. A shipping design
carves a dedicated weights partition from the unused FAT area; see
[`HARDWARE.md`](HARDWARE.md) and
[`STORAGE-BACKEND-COMPARISON.md`](STORAGE-BACKEND-COMPARISON.md).

## Sidecar versions

| Version | Per-expert CRC | Use |
|---|---|---|
| `MOE1` v2 | no | Resident source. |
| `MOE1` v3 | yes | Resident or streamed. The streamed source requires v3 so an entry becomes valid only after the whole block is read and the CRC matches. |

`convert` does not upgrade a v2 sidecar. Use `tools/moe_upgrade_v3.py` to add
the per-expert CRCs, then wrap the result.

## Licensing

A bundle records three independent licences: the runtime code
(`GPL-3.0-only`), the weights and the tokenizer. The runtime licence does not
grant redistribution rights for weights or tokenizer assets. An SPDX
identifier is metadata; it does not by itself establish those rights. Ship the
weights only if you have the right to, and keep the licence fields accurate.

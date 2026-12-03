# Model manifest

A model is a `.m8` container plus an optional `<base>.manifest.json`. The
manifest is the compatibility contract: it says what the container is, which
runtime can load it, what it needs in memory, and under which licences it may
be redistributed. `inspect()` answers "can I run this, and why not" from the
manifest and the 4 KiB container header alone, without allocating the
inference working set.

A model without a manifest still loads. It is a *legacy* model: valid, but not
described and not cross-checked. `inspect()` reports `manifest=false`.

## File naming

```
models/
  stories260k-q8.m8
  stories260k-q8.manifest.json
  moe.bin                    # optional, named by the manifest
```

The manifest is always `<container stem>.manifest.json`; the runtime derives
the path, so there is no search order to remember. The sidecar path inside the
manifest is relative to the manifest's directory and may not contain `..`.

## Schema v1

```json
{
  "manifest_version": 1,
  "id": "stories260k-q8",
  "name": "stories260K q8",
  "runtime_min": "0.1.0",
  "container": {
    "format": "m8",
    "version": 1,
    "bytes": 290816,
    "sha256": "<64 hex>"
  },
  "config": {
    "dim": 64, "hidden": 172, "layers": 5, "heads": 8, "kv_heads": 4,
    "vocab": 512, "seq": 512, "ctx": 512,
    "weights": "int8", "kv": "int8"
  },
  "tokenizer": { "source": "embedded", "crc32": "0xfd879e2c" },
  "memory": { "weights_bytes": 277472, "kv_bytes": 245760 },
  "features": ["top1", "moe", "top2"],
  "integrity": { "algorithm": "sha256", "signature": "none" },
  "licenses": {
    "runtime": "GPL-3.0-only",
    "weights": "unspecified: local research fixture",
    "tokenizer": "unspecified: local research fixture"
  },
  "moe": {
    "format": "moe1",
    "version": 1,
    "file": "moe.bin",
    "bytes": 707456,
    "sha256": "<64 hex>",
    "experts": 4,
    "top_k": [1, 2]
  }
}
```

### Fields

| Field | Required | Meaning |
|---|---|---|
| `manifest_version` | yes | Schema version. This runtime reads 1. |
| `id` | yes | Stable selector: `[a-z0-9._-]`, alphanumeric first, at most 32. |
| `name` | no | Display name. Defaults to `id`. |
| `runtime_min` | no | Oldest runtime API version that can load this model. |
| `container.format` | yes | `m8` only. |
| `container.version` | yes | Wire version. Newer than 1 is refused. |
| `container.bytes` | yes | Whole-file size. Must equal the file on disk. |
| `container.sha256` | no | Whole-file hash. Required to use `RT_INSPECT_HASH`. |
| `config.*` | yes | Must match the container header exactly. |
| `config.weights`, `config.kv` | yes | `int8` only in v0.2.0. See the KV kernel note below. |
| `tokenizer.source` | yes | `embedded` only. |
| `tokenizer.crc32` | no | CRC-32 of the embedded tokenizer bytes. |
| `memory.weights_bytes` | yes | Declared weight footprint. Advisory until v0.4.0. |
| `memory.kv_bytes` | yes | Exact int8 KV footprint, derived from the config. |
| `memory.measured_*` | no | Observed internal/PSRAM split from a real load. |
| `features` | no | Declared capabilities; must be a subset of this build's. |
| `integrity.algorithm` | yes | `sha256`. |
| `integrity.signature` | no | `none` only. Any other value is unsupported. |
| `licenses.runtime/weights/tokenizer` | yes | Separate, non-empty strings. |
| `moe.format` | if sidecar | `moe1` only. |
| `moe.file` | if sidecar | Relative sidecar path. |
| `moe.bytes`, `moe.sha256` | if sidecar | Size and whole-file hash. |
| `moe.experts` | if sidecar | Must match the sidecar header. |
| `moe.top_k` | if sidecar | `[min, max]`, 1..experts. |
| `moe.version` | if sidecar | `1`, `2` or `3`. A version 3 sidecar is the only one that can be read in streamed mode. |

The parser is strict. Unknown keys, duplicate keys, wrong types, negative or
fractional numbers, trailing data, trailing commas and non-ASCII escapes are
errors. A typo should fail loudly, not become a silently ignored field.

## Three version numbers

They move independently, and each is bumped only for its own kind of change.

| Version | Where | Bumped when |
|---|---|---|
| Container format | `container.version`, `.m8` header | The bytes on disk change incompatibly |
| Manifest schema | `manifest_version` | The manifest schema changes incompatibly |
| Runtime API | `library.properties`, `src/rt_version.h` | The public headers change |

`runtime_min` is a constraint that references the API version; it is not a
fourth version stream. A runtime older than `runtime_min` refuses the model
with `RT_ERR_RUNTIME_TOO_OLD`. A container or schema newer than the runtime
supports gets the same error, because the fix is the same: update the runtime.

## What inspect validates

`rt_model_inspect()` with `RT_INSPECT_DEFAULT`:

1. Reads the 4 KiB `.m8` header and checks magic, version, sizes, header CRC,
   the tensor table, every tensor's shape and byte range, the byte totals, the
   tokenizer range, and the tokenizer CRC.
2. Checks the shape against this build's envelope and records
   `shape_supported` and `shape_reason`. This happens for legacy models too;
   see [`docs/ENVELOPE.md`](ENVELOPE.md). A false verdict is not corruption.
3. Reads the manifest and validates its schema.
4. Cross-checks the manifest against the header: size, all eight config
   fields, tokenizer CRC, `kv_bytes`, and the feature set.
5. If a sidecar is declared, checks that it exists, its magic and version, its
   size, and that its dim, layers and expert count match.

`RT_INSPECT_HASH` additionally hashes the whole container (and the whole
sidecar) and compares with the manifest. That is an explicit option because it
reads every byte; the default reads only the header, the tokenizer and the
manifest. It allocates one transient buffer the size of the file, so it can
fail with `RT_ERR_NO_MEMORY` on a large sidecar.

Inspect never allocates the int8 arena, the KV cache or the tokenizer tables.

## Integrity is not authenticity

Per-tensor and whole-file SHA-256 detect corruption. They do not prove who
produced a model. A signature would establish that, and this runtime does not
implement one. The manifest records the distinction explicitly:
`"signature": "none"`. A manifest that declares any other scheme is refused
with `RT_ERR_UNSUPPORTED` rather than silently treated as verified.

A future release may add signatures. Until then, a hash is an integrity check
against a manifest you already trust.

## Memory fields

`kv_bytes` is exact and checked:

```
2 * layers * ctx * kv_dim  +  2 * layers * ctx * kv_heads * 4
```

where `kv_dim = dim * kv_heads / heads`. The second term is the per-head
scale.

`config.kv` declares the model's intended KV precision, but the runtime
chooses the cache implementation from the shape. The INT8 K cache addresses
16-byte records: 8-wide heads use one half (two KV heads share a record, or a
single KV head uses the narrow dot), 16-wide heads fill one record and
32-wide heads fill two. It is used for `head_size = dim / heads` equal to 8,
16 or 32. Other head sizes keep INT8 weights and use the fp32 K/V cache.
`memory.kv_bytes` is still the exact INT8 footprint; the fp32 cache is a
separate allocation. The second model in `models/` is an example: it has
`head_size = 12` and runs on the fp32 fallback.

`weights_bytes` is the container's own `q_bytes + scale_bytes + norm_bytes`.
It is declared, not enforced: the internal/PSRAM split depends on the heap at
load time, and the planner that makes it predictable lands in v0.4.0. Until
then a mismatch is a manifest bug only if it exceeds the container size.

## Licensing

Three separate fields, because the runtime, the weights and the tokenizer can
each carry a different licence:

- `licenses.runtime` is the licence of the code that runs the model.
- `licenses.weights` is the licence of the weights. The runtime's GPL-3.0-only
  does not grant redistribution rights for weights.
- `licenses.tokenizer` is the licence of the tokenizer assets.

An SPDX identifier in the manifest is useful metadata. It does not by itself
establish redistribution rights; a model bundle should ship its own `LICENSE`
and provenance record.

## Loading

```c
rt_model_info_t info;
int rc = rt_model_inspect("models/stories260k-q8.m8", RT_INSPECT_DEFAULT, &info);
if (rc == RT_OK) {
    // info.manifest.id, info.manifest.dim, info.manifest.has_moe, ...
}

// Or by id, without hardcoding a path:
rc = rt_core_load_id(&core, "/sdcard/models", "stories260k-q8");
```

`rt_core_load_id()` inspects first, then loads, then binds the declared
sidecar. An incompatible or corrupt model is rejected before the running model
is touched.

Atomicity is a load contract. A candidate that fails inspection or validation
never touches the running model. A candidate that fails during commit is rolled
back from the retained blob of the previous model: the previous model is
re-committed and keeps generating its expected ids. The retained blob costs one
model file of PSRAM (290 KB for stories260K) and avoids a second int8 arena,
which does not fit on this board. Only a failed rollback empties the context and
reports `RT_ERR_ROLLBACK`.

A declared sidecar is attached after the model commits. If the new model loads
but the sidecar cannot be bound, the new dense model stays loaded and usable and
the call reports the sidecar error. That is not a model-load failure, and it
does not restore the previous model. `bindMoe()` can be retried once the file is
fixed, and a failed bind never leaves a half-bound sidecar.

## Error codes

| Code | Meaning |
|---|---|
| `RT_ERR_MANIFEST` | Missing, malformed or inconsistent manifest |
| `RT_ERR_CORRUPT` | Bad magic, header CRC, size, tensor layout or tokenizer |
| `RT_ERR_UNSUPPORTED` | Format, quantisation or feature this build lacks |
| `RT_ERR_RUNTIME_TOO_OLD` | Container, schema or `runtime_min` newer than this runtime |
| `RT_ERR_INTEGRITY` | A declared SHA-256 does not match |
| `RT_ERR_NOTFOUND` | No manifest with that id in the directory |
| `RT_ERR_NO_MODEL` | The container or a declared sidecar is missing |
| `RT_ERR_NO_MEMORY` | Not enough memory for the transient inspect buffer |

`rt_manifest_strerror()` gives the text form.

## Generating a manifest

Never hand-write the derived fields. The converter reads the container and the
sidecar and writes the manifest:

```bash
tools/m8_manifest.py \
  --model models/stories260k-q8.m8 \
  --moe models/moe.bin \
  --id stories260k-q8 \
  --name "stories260K q8" \
  --license-weights "unspecified: local research fixture" \
  --license-tokenizer "unspecified: local research fixture"
```

`--check` re-derives the facts and compares them with the manifest on disk,
ignoring the editorial fields (`id`, `name`, `runtime_min`, licences). That is
the CI-safe drift check: if the container changes, the manifest must change.

## Scope

v0.2.0 does not add arbitrary checkpoint formats. The converter wraps the
existing `.m8` and `MOE1` files; converting from another framework is a later,
explicit decision.

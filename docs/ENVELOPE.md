# Supported shape envelope

The runtime does not accept every container that has a valid checksum. It runs
a documented set of shapes, and it says so before it allocates the inference
working set. A container outside that envelope is a valid file that this build
does not run, not a corrupt file.

The bounds live in `src/core/llm.h` (`LLM_ENV_*`), are re-exported by
`src/rt_envelope.h`, and are enforced twice:

- `rt_core_load()` checks the staged header and returns `RT_ERR_UNSUPPORTED`
  with the violated rule in the log, before the live model is touched. This
  preserves the v0.2.0 atomicity contract for shape refusals.
- `llm_init_config()` repeats the check as defense in depth, so a direct
  Layer 1 caller cannot bypass it. There it returns a shape error, which
  `model_commit()` maps to `MODEL_ERR_SHAPE`.

## Rules

| Field | Accepted | Why |
|---|---|---|
| `dim` | 8 to 4096, even | RoPE pairs adjacent dimensions, so the table has `dim / 2` entries. The lower bound keeps the smallest synthetic fixture valid. |
| `hidden` | 16 to 16384 | The FFN scratch is `hidden` floats. Rows are padded to a 16-byte stride, so `hidden` itself need not be a multiple of 16. |
| `layers` | 1 to 32 | Dense layers are allocated per model. The MOE1 sidecar uses the same 32-layer cap because its mask is a `uint32`. |
| `heads` | 1 to 64 | Attention is split across two cores by head; 64 covers the validated models with room to spare. |
| `kv_heads` | 1 to 64 | Must divide `heads`; the ratio is the query grouping factor. |
| `heads % kv_heads` | 0 | `kv_mul = heads / kv_heads` indexes the shared K/V head. |
| `dim % heads` | 0 | `head_size = dim / heads` must be an integer. |
| `head_size` | 1 to 256 | `quant_query()` pads each head to 16 bytes; 256 is a generous structural cap. |
| `kv_heads` when `head_size` is 8 | 1, or an even count | The packed 8-wide K record holds two KV heads; a single KV head uses the narrow dot. |
| `vocab` | 259 to 65535 | The tokenizer needs `<unk>`, `<s>`, `</s>` plus the 256 byte-fallback tokens. |
| `seq` | 1 to 8192 | The embedding and rotary tables are sized by sequence length. |
| `ctx` | clamped to `seq` | Existing behaviour: absent, zero or larger than `seq` means "use `seq`". |

Two additional constraints come from the build configuration rather than the
container:

| Build option | Constraint | Why |
|---|---|---|
| `DMA_PREFETCH=1` | `ctx % 64 == 0` | The V cache is stored in 64-position tiles. |
| `KV_INT8=1` | `head_size` 8, 16 or 32 for the INT8 K/V path | A 16-byte K record holds one 8-wide head per half (two KV heads), one 16-wide head, or two halves of a 32-wide head. Other head sizes keep INT8 weights and use the fp32 K/V cache. |
| `MOE_ACCESS_MODE` | sidecar `layers <= 32`, `experts <= 8` | `moe_stats_t` and the trace buffer are fixed-size, and the layer mask is a `uint32`. |

`KV_INT8` is the default. The head-size guard is a runtime branch, not a load
failure: `synthetic48-q8` has `head_size = 12` and runs on the fp32 K/V
fallback, which is correct and slower. For an 8-wide head with more than one
KV head, two KV heads share each 16-byte record, so the KV-head count must be
even; a single KV head uses the narrow eight-byte dot instead.

## Kernel shape guards

The specialised kernels stay, and each one states the shape it needs. The
envelope is what makes those guards sufficient.

| Kernel or table | Assumption | Guard |
|---|---|---|
| int8 matmul (`dot_s8_i`, `llm_mm_s8_64`) | 16-byte aligned rows, `stride` a multiple of 16 | Every row stride is `(cols + 15) & ~15`; `quant_vec()` zero-fills `cols..stride`, so the vector tail is real data, not a read past the activation. |
| 64-column tile | `stride == 64` means the activation is exactly four vector registers | The fast path is selected by the stride, not by `dim`, so a padded 49..64 column matrix takes it safely. |
| INT8 K/V cache | `head_size` 8, 16 or 32 | `kv8 = q8 && kv->int8_cache` in `forward_impl()`; `kv_cache_alloc()` enables 8, 16 and 32 and uses fp32 K/V for every other size. |
| RoPE table | `dim` is even | Envelope rule; `rope_stride = dim / 2`. |
| silu/exp interpolation | index `i + 1` must exist when `t` clamps to `LUT_N` | The tables have `LUT_N + 2` entries; the extra static entry is zero and is multiplied by `f == 0`. |
| Inspect path | 8 KiB Arduino loop stack | Header parsing is heap-backed and `rt_model_find()` uses constant stack. |

The LUT sentinel is the one audit finding that changed code: the tables were
`LUT_N + 1` entries, so `silu(16.0f)` and `exp(-16.0f)` read one float past
the end. The arithmetic at the clamp is unchanged. `host/check_moe.sh` pins
both edges under ASan.

## Asking before loading

```c
rt_envelope_t e;
rt_envelope_get(&e);                 // the bounds above

char why[96];
if (rt_shape_check(dim, hidden, layers, heads, kv_heads, vocab, seq, ctx,
                   why, sizeof(why)) != RT_OK) {
  // why names the first violated rule
}
```

`inspect()` answers the same question without loading:

```c
rt_model_info_t info;
rt_model_inspect(path, RT_INSPECT_DEFAULT, &info);
if (!info.shape_supported) {
  // info.shape_reason, for example "layers outside 1..32"
}
```

The Arduino adapter exposes it as `LlmRuntime::ModelInfo::supported` and
`unsupportedReason`. `ModelInfo` geometry now comes from the container header,
so it is populated for legacy models that have no manifest.

`rt_kv_kernel(dim, heads)` returns `"int8"` or `"fp32"` for the K/V path the
shape selects. This is a statement about the kernel, not about the weights,
which are INT8 in both cases.

## What the envelope does not cover

- **Quantisation.** The container must be 8-bit weights with 16-byte row
  alignment. That is checked by the `.m8` parser, not here.
- **Memory.** A shape inside the envelope can still fail to allocate on a
  particular board. The error is then `MODEL_ERR_NOMEM` / `RT_ERR_NOMEM`, and
  the atomicity path applies.
- **Manifest compatibility.** `runtime_min`, declared features and the
  weights/tokenizer licences are the manifest's job. See `docs/MANIFEST.md`.
- **Quality.** A shape can be supported and still be a poor model. The
  envelope is about whether the kernels can run it, not whether it is good.

## Evidence

`host/check_envelope.sh` builds with ASan and UBSan and runs 41 checks:

- every shipped shape (`stories260K`, `synthetic48-q8`, the synthetic fixture)
  is accepted;
- each rule is rejected with a reason that names it;
- a structurally valid 33-layer container is accepted by `inspect()` and
  reported as unsupported;
- `rt_core_load()` refuses it with `RT_ERR_UNSUPPORTED`;
- the live model, `synthetic48-q8` when present, still generates
  `410,459,423,423,412,300,419,261` after the refusal.

The deep container is generated by `host/make_test_model.py --layers 33`, so
the parser accepts it and only the envelope refuses it.

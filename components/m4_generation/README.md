# M4-I2 security-generation state machine

This component implements `SECURE_VERSION` as a unary security generation and
the staged advance described in
[`docs/M4-PROVISIONING.md`](../../docs/M4-PROVISIONING.md) sections 5.1, 5.1.1,
5.2, 5.3 and 5.5. It is split into three layers so the state machine can be
tested without a board.

| File | Layer | Hardware access |
|---|---|---|
| `m4_generation.c` | Pure policy | none |
| `m4_generation_txn.c` | Transaction and recovery state machine | none, through a `m4_gen_ops_t` table |
| `m4_generation_s3.c` | ESP32-S3 adapter | `esp_efuse_read_field_blob()` only |

## Policy

- `G = popcount(SECURE_VERSION)`. A prefix value has exactly the low `G` bits
  set. A non-prefix value is never read as its popcount.
- `C(G) = G * 1024`, `0 <= G <= 16`, cap `16384`.
- `G = 16` is terminal: floor `16384`, only model `16384`, no further advance.
- A non-prefix field yields `G_min = highest_set_bit + 1`. The repair plan
  completes the prefix to `max(G_min, staged_target)` and reports the missing
  bits. If the running firmware's `secure_version` is below that value, the
  plan is `BLOCKED` and the device fails closed.
- Release and model rules: `min_security_generation == floor(model_version /
  1024) == release_key_generation`, `G_target = max(G, min_generation)`, and a
  release below `G` is revoked.

## Transaction and recovery

The advance follows section 5.1.1:

1. write the pending NVS record,
2. verify the pending record,
3. request the anchor advance,
4. burn `SECURE_VERSION`,
5. read it back,
6. commit the NVS generation,
7. confirm the OTA image.

`m4_txn_boot()` implements the section 5.3 boot rules without writing. It
reports `OK`, `NVS_LOSS`, `NEEDS_REPAIR`, `NEEDS_ADVANCE`, `COMMIT_PENDING`,
`RESELECT_OTA`, `REJECT_FUTURE`, `ANCHOR_STALE`, `RELEASE_REVOKED` or
`BLOCKED`. `m4_txn_resume()` completes an interrupted advance, repairs a
partial prefix, rewrites a base record when the pending record is behind the
anchor, and then returns the boot decision.

The invariant the host fixture checks at every simulated power-loss point is
that an interrupted transition either completes or falls back to `C(G)`; it
never falls back below `C(G)` and never accepts a model below the effective
floor. A non-prefix field is never loadable until repaired.

## Adapter

`m4_generation_s3.c` reads `EFUSE_BLK0` bits 142..157 with
`esp_efuse_read_field_blob()`. It calls no write, batch-write, commit, protect
or `update_secure_version` API. `m4_gen_s3_advance_enabled()` returns `false`
and `m4_gen_s3_advance_secure_version()` returns `ESP_ERR_NOT_SUPPORTED`; a
target above 16 returns `ESP_ERR_INVALID_ARG` before anything else.

Physical advancement stays disabled until the host tests and the recovery
logic are accepted and a separate hardware qualification is approved.

## Host gate

```sh
cd host
make check-m4-generation
```

The gate builds the policy and state machine with sanitizers, runs the fixture
matrix and the power-loss matrix, and scans the sources for eFuse write APIs.

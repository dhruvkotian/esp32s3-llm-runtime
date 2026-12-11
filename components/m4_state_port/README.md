# M4-I3 provisioning-state NVS port

This component is the ESP-IDF mapping of the pure `m4_provisioning_state.c`
operations table onto:

- one NVS namespace holding the `slot0` and `slot1` 128-byte blobs;
- `K_state = HMAC-SHA256(D_ROOT, "m4/provisioning-state/v1")` through
  `esp_hmac_calculate` over eFuse `KEY2`;
- mbedTLS HMAC-SHA256 over the first 96 field bytes; and
- mbedTLS SHA-256 for the slot hash.

The lifecycle rules, the field ranges, the slot ordering and the
`prev_hash` chain stay in the pure core. The port only encodes, seals,
verifies, hashes and stores the core's canonical record.

It reads no eFuse field directly, writes no flash directly and performs no
irreversible operation. Identity presence, the identity digest and the
power-loss injection point are caller callbacks, so the record port never
guesses whether `m4keys` or `m4ds` hold a committed identity.

## Status

Compile-checked only. The compile record is
`logs/m4/state-port/build-check.json`, produced by
`tools/m4_state_port_build.py --write` against ESP-IDF v5.4.4. The structural
gate `host/check_m4_state_port.sh` runs without a board.

Execution is `BLOCKED` until the procedure in
[`docs/M4-I3-HARDWARE-QUALIFICATION.md`](../../docs/M4-I3-HARDWARE-QUALIFICATION.md)
passes on a sacrificial board. In particular, this component proves nothing
about NVS durability, a burned `D_ROOT`, the HMAC peripheral or a real
power cut.

## Contract

- Each port owns its own operations table, so two ports never share a context.
- `seal_record` writes the HMAC into the record's `hmac` field; the caller then
  stores the sealed record.
- `verify_record` compares the HMAC in constant time.
- `hash_record` hashes 128 bytes when `include_hmac` is true and 96 bytes
  otherwise.
- A missing slot returns false; the core treats it as absent.
- Key material is wiped through a volatile pointer.

# M4-I3 D_UNWRAP device port

This component is the ESP-IDF mapping of the pure `m4_unwrap.c` operations
table onto:

- mbedTLS AES-256-GCM for seal and open;
- `esp_fill_random` for the 12-byte nonce; and
- `esp_hmac_calculate` over eFuse `KEY2` for
  `K_wrap = HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")`.

It reads no eFuse field directly, writes no flash, touches no NVS and performs
no irreversible operation. `m4_unwrap_port_kwrap` returns false and zeroes its
output when the HMAC block is not provisioned for upstream use.

## Status

Compile-checked only. The compile record is
`logs/m4/unwrap-port/build-check.json`, produced by
`tools/m4_unwrap_port_build.py --write` against ESP-IDF v5.4.4. The structural
gate `host/check_m4_unwrap_port.sh` runs without a board.

Execution is `BLOCKED` until the procedure in
[`docs/M4-I3-HARDWARE-QUALIFICATION.md`](../../docs/M4-I3-HARDWARE-QUALIFICATION.md)
passes on a sacrificial board. In particular, this component proves nothing
about the HMAC peripheral, the TRNG, a burned `D_ROOT`, a real `D_UNWRAP` key
or the flash read path.

## Contract

- The record layout, AAD, padding and erased-tail rule stay in the pure core.
- `port_open` decrypts into scratch and copies to the caller only after the tag
  verifies, so a bad record never leaves plaintext in the destination.
- Key material is wiped through a volatile pointer.
- The nonce is 12 bytes, the tag is 16 bytes and the key is 32 bytes.
- The ciphertext cap is the core's 2048 bytes.

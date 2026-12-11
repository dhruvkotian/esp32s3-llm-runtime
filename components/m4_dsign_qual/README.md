# m4_dsign_qual

Qualification-only ESP32-S3 device adapter for the `D_SIGN` sequence in
[`docs/M4-PROVISIONING.md`](../../docs/M4-PROVISIONING.md) section 13.5.

This component does not own a provisioning sequence. The ordered state
machine, the durable write order, the section 13.6 decisions and the resume
rules stay in `components/m4_provisioning/m4_dsign.c` and
`m4_dsign_resume.c`. The adapter fills the two private operations tables with
ESP-IDF calls and exposes only two guarded entry points,
`m4_dsign_device_run()` and `m4_dsign_device_resume()`. The operations-table
builders are `static`; there is no public way to call the core around the
preflight. The tables map:

- `esp_ds_encrypt_params()` for the DS record;
- `esp_ds_sign()` with `HMAC_KEY3` for the self-test and the stored record;
- `esp_efuse_write_key()` with `EFUSE_BLK_KEY3` and purpose 7 for the burn;
- `esp_efuse_key_block_unused()` and the eFuse field reads for the raw
  `KEY3` state;
- `esp_partition_erase_range()`, `esp_partition_write()` and
  `esp_partition_read()` for the `m4ds` record;
- mbedTLS RSA-3072 key generation, the DS parameter conversion and the
  public-key verification.

## Interlock

`M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE` defaults to `0`. With that default,
`m4_dsign_device_authorize()` returns `ESP_ERR_NOT_SUPPORTED` and every eFuse
or partition write returns failure before it reaches hardware. A
qualification build may define the macro to `1`; the application must still
verify the signed per-step authorization and call
`m4_dsign_device_authorize()` with a non-zero token for that one run.

The interlock is a local guard, not an authentication protocol. It does not
replace the named operator, the independent witness or the written approval
that Gate 3 requires.

`m4_dsign_device_authorized()` reports whether the interlock is armed. The
application must refuse to start a resume unless it returns true. In the core a
refused `ds_sign` looks like a failed self-test, and a failed self-test
quarantines the board, so an unarmed resume would destroy a healthy unit.

`m4_dsign_device_preflight()` makes that refusal a result instead of an
assumption. It returns false for a disarmed device and writes `BLOCKED`,
`PRECONDITION` and policy `NONE`, so the application never calls the core and
no section 13.6 row is reached.

Both public entry points, `m4_dsign_device_run()` and
`m4_dsign_device_resume()`, call the preflight first and return `BLOCKED`
without building a table when it refuses. Because the table builders are
`static`, this is the only route to a side effect. `op_ds_sign` also checks the
interlock in its own body, so even a hypothetical bypassed preflight cannot
reach `esp_ds_sign()`.

## Partition identity

`m4_dsign_device_init()` accepts only the exact `m4ds` region: type `data`,
subtype `undefined`, label `m4ds`, exactly 4096 bytes, encrypted and not
read-only. Every read and write re-checks the same identity, so a same-sized
partition with another label or flag cannot be used by accident. A wrong
partition is an application defect and `init()` returns
`ESP_ERR_INVALID_ARG`.

## Injected state store

The adapter does not invent a second durable state format. Authenticated
`dsign_pending`, `dsign_fault`, `keys_ready`, the public-key PEM and the state
chain are supplied through `m4_dsign_device_store_t`. The qualification
application owns that store. A resume reads the exact public PEM that was
stored with the pending record; the adapter hashes those bytes and uses the
same digest the station records as `D_ID`. Re-encoding the PEM changes the
digest.

The adapter emits the canonical form: `SubjectPublicKeyInfo` DER, base64 in
64-column lines, `-----BEGIN PUBLIC KEY-----` and `-----END PUBLIC KEY-----`,
and a single LF after the `END` line. That is byte-for-byte what
`cryptography`'s `PublicFormat.SubjectPublicKeyInfo` PEM encoding produces, so
`tools/m4_identity.py` and the station compute the same `D_ID` from it.

## Not a production path

No board has run this adapter. The DS known-answer test (encrypt parameters,
sign with the burned key, verify independently) is still owed, and Gate 3
remains `BLOCKED`. The host gate proves the mapping structure and the
interlock; it does not prove hardware agreement.

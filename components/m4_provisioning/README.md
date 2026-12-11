# m4_provisioning

M4-I3 host-side provisioning records. This component currently contains the
pure five-state provisioning record from
[`docs/M4-PROVISIONING.md`](../../docs/M4-PROVISIONING.md) section 6.2.3, the
`D_UNWRAP` storage record from sections 3.4 and 3.4.1, the `KEY5`
decommission planner from section 5.4, and the host model of the OTA
selection and the approved Option A transition from
[`docs/M4-I3-OTA-COMPATIBILITY.md`](../../docs/M4-I3-OTA-COMPATIBILITY.md).

## What it owns

The record moves through:

```
blank -> keys_ready -> provisioned -> production_pending -> production_active
```

A durable identity can be adopted into `keys_ready` after a power loss, and a
retired device can repair a stale record to `production_active` after `G >= 1`.
The record never regenerates a committed identity.

The `D_UNWRAP` module seals the RSA-3072 private key under `K_wrap` with a
domain-separated AES-256-GCM record and applies the same mirror rule to the
`esp_ds_data_t` parameters.

The decommission planner models the `KEY5` marker, the terminal advance to
`G = 16`, the `WR_DIS.BLOCK_KEY5` freeze, the retry-once rule, the quarantine
rule and the ordered erase of `m4keys`, `m4ds`, the NVS floor and the model
packages. It refuses every protected operation whenever the marker is present
or the block is unreadable.

The OTA model mirrors the ESP-IDF 5.4.4 selection rules: the anti-rollback
filter, the highest-sequence `otadata` choice, the all-partition fallback, the
`PENDING_VERIFY` to `ABORTED` conversion, the initial-`otadata` path and the
`update_anti_rollback` burn. It states the approved Option A rule that the
inactive slot holds a valid image at or above `G_target` before every advance,
and it checks the rule for all generations 1 to 16.

## What it does not own

- The eFuse security generation. `m4_generation` remains the authority for `G`
  and `C(G) = G * 1024`. The state record only stores the generation it was
  written for, and the boot resolver always uses the caller's eFuse value.
- NVS, flash or OTA. The caller supplies a `m4_state_ops_t` table. The host
  fixture uses an in-memory two-slot store and a deterministic `K_state` MAC.
- The physical `KEY5` writer, the `WR_DIS` burn and the terminal advance. The
  planner takes a `m4_decom_caps_t` capability record. The current hardware
  reports every capability as false, so the planner returns `BLOCKED` before
  any irreversible step. A device adapter is a hardware-qualification
  deliverable.
- The `D_UNWRAP` mbedTLS backend and the factory OTA transition. Those are
  later M4-I3 work packages and stay `BLOCKED` on the hardware-qualification
  gate. The OTA model is a host model only; it performs no flash write, no
  `esp_ota_set_boot_partition` call and no eFuse advance.

The qualification-only `D_SIGN` sequence in `m4_dsign.c` is the exception to
"device adapters are later": it is the pure, interruptible implementation of
section 13.5 that HQ-3.10 and HQ-3.11 need. It is driven entirely through an
operations table, so the host matrix proves the durable order and every section
13.6 row without a board.

`m4_ds_params.c` is the second exception. ESP-IDF exposes `esp_ds_p_data_t` and
`esp_ds_encrypt_params()` but no public function that builds the plaintext
operands from a raw key. This module performs that conversion and is checked
byte-for-byte against `espressif/esp_secure_cert_mgr@59cb5cc`,
`tools/esp_secure_cert/configure_ds.py`, `calculate_rsa_ds_params`, which
matches ESP-IDF's own DS test generator. It also fixes the operand width: on
the ESP32-S3 Y, M and Rb are padded to 4096 bits (512 bytes) even for a
3072-bit key. Padding them to the key size is a latent defect that only the
peripheral would reveal.

The device adapter that maps those operations to `esp_efuse_write_key()`,
`esp_ds_encrypt_params()` and `esp_ds_sign()` is in
`components/m4_dsign_qual`. It compiles for the ESP32-S3 against ESP-IDF
v5.4.4, and every eFuse or partition write stays disabled unless the build
enables it and the caller authorises one run. It has not run on a board, and
section 13.5 still requires its output to pass an on-hardware known-answer
test, so the adapter stays `BLOCKED`.

## Host gate

Run from `host/`:

```
./check_m4_provisioning.sh
./check_m4_unwrap.sh
./check_m4_dsign.sh
./check_m4_dsign_device.sh
./check_m4_ds_params.sh
./check_m4_decommission.sh
./check_m4_ota.sh
```

The state gate builds with sanitizers, runs 118 fixture checks, and proves the
module has no eFuse, flash, NVS, OTA or partition symbol. The `D_UNWRAP` gate
runs 89 fixture checks and an AES-256-GCM known-answer cross-check. The `D_SIGN`
gate runs 77 checks over the durable order, every precondition refusal, a reset
at each durable point, nine injected failures and a resume path. The resume
table has no key generation, parameter build, encryption, m4ds write or `KEY3`
burn member, so a purpose-7 block can only be resumed by re-checking the stored
record with the existing key. The resume path also reads the durable terminal
state: a recorded `dsign_fault` or a durable `keys_ready` stops it before any
signature is attempted. The device adapter gate runs 121 structural checks,
including thirteen negative cases, and matches the committed ESP-IDF v5.4.4 compile
record. `m4_dsign_device_init()` accepts only the exact `m4ds` region, and every
read and write re-checks its label, type, subtype, size and flags. Every writing adapter function checks the interlock before its side
effect, a disarmed run is `BLOCKED` before the core, and a generation read
failure blocks as already provisioned. The DS parameter gate runs 49
checks against the pinned reference, including a 4096-bit boundary and thirteen
malformed-input refusals. The decommission gate runs 110 fixture checks,
including the disabled-adapter block. The OTA gate runs 116 fixture checks over
the anti-rollback filter, otadata selection, all-partition fallback,
initial-otadata path, the Option A symmetry rule, the transition order and the
power-loss checkpoints. Every gate also proves its module has no eFuse, flash,
NVS, OTA or partition symbol.

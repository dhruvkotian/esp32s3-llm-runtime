# M4-I3 read-only OTA observation port

This component is the ESP-IDF mapping that fills the pure
`m4_ota_model.c` bank from the live device:

- the `otadata` partition is read directly and each entry's CRC is checked
  with `esp_rom_crc32_le(UINT32_MAX, &ota_seq, 4)`, exactly as the bootloader
  does;
- each `ota_0` and `ota_1` descriptor is read with
  `esp_ota_get_partition_description`;
- each present image is verified with `esp_image_verify` in
  `ESP_IMAGE_VERIFY_SILENT` mode; and
- the running slot comes from `esp_ota_get_running_partition`.

In a Secure Boot build `esp_image_verify` enforces the appended signature over
the whole partition, not just the checksum. This port passes the partition
offset and full size, so the appended signature is in scope. The host probe can
only prove that the call is made with the right range; the signature verdict is
H3 on hardware.

It never writes flash, never calls `esp_ota_set_boot_partition`, never marks an
image valid and never touches eFuse. The selection rules, the symmetric
partner predicate and the ordered Option A transition stay in the pure model.

## Status

Compile-checked only. The compile record is
`logs/m4/ota-port/build-check.json`, produced by
`tools/m4_ota_port_build.py --write` against ESP-IDF v5.4.4. The structural
gate `host/check_m4_ota_port.sh` runs without a board.

Execution is `BLOCKED` until the procedure in
[`docs/M4-I3-HARDWARE-QUALIFICATION.md`](../../docs/M4-I3-HARDWARE-QUALIFICATION.md)
passes on a sacrificial board. In particular, this component proves nothing
about a real otadata pair, a real bootloader selection, secure boot or the
hardware anti-rollback counter.

## Contract

- A missing OTA slot is `present = false`, not an error; a factory-only image
  has no OTA slot.
- A missing or short `otadata` partition leaves every slot at
  `ota_seq = UINT32_MAX`, `ota_state = UNDEFINED` and `crc_ok = false`.
- The caller supplies the eFuse generation it already read; the port never
  reads eFuse.
- Unknown otadata state values map to `M4_OTA_IMG_UNDEFINED`.
- The port is observation only. It does not expose a write path.

# M4-I2 read-only generation inspector

This example builds the ESP32-S3 adapter in read-only mode. It reads
`SECURE_VERSION`, decodes the unary generation, prints the floor and terminal
state, and confirms that the advancement entry point returns
`ESP_ERR_NOT_SUPPORTED`. It does not touch NVS and does not write an eFuse.

```sh
idf.py -C examples/m4_generation set-target esp32s3
idf.py -C examples/m4_generation build
idf.py -C examples/m4_generation -p /dev/ttyACM0 flash monitor
```

Expected shape on the blank development board:

```
M4-I2 SECURE_VERSION generation report (read-only)
G=16 is terminal: floor 16384, only model 16384, no further advance
raw=0x0000 prefix=yes G=0 C=0
terminal=no can_advance=yes
advance_enabled=no
advance request to G=1: DISABLED, no burn performed
RESULT READ-ONLY
```

## Safety

- The adapter calls only `esp_efuse_read_field_blob()`.
- `m4_gen_s3_advance_enabled()` returns `false` and
  `m4_gen_s3_advance_secure_version()` returns `ESP_ERR_NOT_SUPPORTED`.
- Flashing this example changes application flash only.
- Physical `SECURE_VERSION` advancement stays disabled until the host recovery
  matrix is accepted and a separate hardware qualification is approved.

## Host tests

```sh
cd host
make check-m4-generation
```

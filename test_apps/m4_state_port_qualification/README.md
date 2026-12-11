# H2 real-NVS state-port qualification application

This application exercises `components/m4_state_port` against the real ESP-IDF
NVS backend on an ESP32-S3. It is the H2 execution vehicle, not a compile
check. The compile check lives in `test_apps/m4_state_port`.

The application writes NVS namespaces only, inside its own 64 KiB NVS
partition at `0x110000` (see `partitions.csv`). The device's existing NVS at
`0x9000` is absent from the test table and is not touched. It writes no eFuse,
no OTA image and no key. It derives `K_state` through the port, which on Board A
uses the qualification KAT root, so a pass here is NVS qualification and not an
H4 production-root result.

## What it covers

- An empty namespace boots `BLANK` at counter 0.
- `keys_ready` then `provisioned` commit and both 128-byte slots read back.
- Both slot HMACs verify and the two slots agree.
- A corrupted newest slot falls back to the older valid slot.
- Two corrupt slots resolve to `BLANK`, never to a trusted state.
- Adoption repairs after both slots are lost.
- A refused backend write returns `FAIL` instead of a silent commit.
- The full lifecycle reaches `production_active` at G=1; a record ahead of the
  eFuse generation is refused at G=0.
- The caller power-loss hook stages after the slot write and adopts on the next
  boot; the hook is not a real power cut.
- Namespace isolation and the identity callbacks.
- `keys_ready` and its slot HMAC survive `esp_restart()` at counter 1.

The second boot prints `STATE-PORT-QUAL: PASS` only when the durable record
revalidates. The first boot must also have passed every case.

## Build

```sh
IDF_PATH=/path/to/esp-idf-v5.4.4
. "$IDF_PATH/export.sh"
idf.py build
```

The committed compile record is `logs/m4/state-port-qual/build-check.json`,
produced by `tools/m4_state_port_qual_build.py --write`. The host structural
gate is `host/check_m4_state_port_qual.sh`, run by
`make check-m4-state-port-qual` from `host/`.

## Hardware procedure

Not authorised by this repository or by CI. A sacrificial board, a verified
full-flash backup and an explicit operator authorisation are required. Flash
the dedicated `partition-table.bin` at `0x8000` and the application at
`0x10000`, leaving the existing NVS at `0x9000` in place and unreferenced.
Capture both boots at `115200`, and store the transcript under `logs/m4/h2/`
with the board MAC redacted. Restore the full-flash backup afterwards.

A real power cut is not simulated. The in-application hook proves the ordering
and recovery rule; the cut fixture remains an outstanding instrument.

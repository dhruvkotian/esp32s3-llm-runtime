# H2 step 10 power-interruption bench image

This is a bench instrument for the physical power interruption in H2 step 10.
It is **not** the H2 qualification application and it prints no qualification
verdict. It exists because a real cut has to land inside an NVS record write,
which an operator cannot time by hand from the qualification suite.

It shares the qualification partition layout (`factory` at `0x10000`, a
dedicated 64 KiB `nvs` at `0x110000`, `phy_init` at `0x120000`). The device NVS
at `0x9000`, `m4keys` and `m4ds` are absent from the table and untouched. It
writes no eFuse, partition table, OTA image or key.

## What it does

It walks 16 namespaces `m4sq-b00` to `m4sq-b15` through the four writable
states using `m4_state_advance` and the real NVS state port, the same path the
production record uses. Before every slot write it commits a small write-intent
marker in `m4sq-int` naming the namespace and target state, then announces the
write and flushes:

```
PWR INTENT seq=13247 ns=5 target=3
PWR seq=13247 ns=m4sq-b05 cycle=1 target=production_pending(3) from=provisioned(2)
PWR done seq=13247 status=PASS committed=1 why=state advanced
```

A cut inside the slot write leaves an intent the next boot can read, even
though buffered serial output is lost at the cut. On the next boot the image
re-reads every namespace, prints the committed state and counter, and retries
the first write that did not commit:

```
PWR ns=m4sq-b05 cycle=1 state=provisioned(2) counter=2 status=PASS
PWR resume-first ns=m4sq-b05 target=3 intent_match=1
```

`intent_match=1` means the cut landed between the intent commit and the record
commit for that exact write. `intent_match=0` means the intent named a write
that had already committed (or the cut landed in the intent commit itself), so
the cut was outside the slot write. The protocol is self-checking.

After all namespaces reach `production_active` the image announces and erases
them (`PWR erase ns=...`) and starts a new cycle. A cut in that window is a
reset-window cut, not a slot-write result.

## Build

```sh
. /path/to/esp-idf-v5.4.4/export.sh
idf.py -B build-bench build
```

## Flash

```sh
esptool.py --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
  write_flash 0x0 build-bench/bootloader/bootloader.bin \
              0x8000 build-bench/partition_table/partition-table.bin \
              0x10000 build-bench/m4_power_bench.bin
```

## Procedure

1. Verify the full-flash backup first.
2. Flash the image and capture both boots at 115200.
3. Cut the DUT supply at arbitrary moments while `PWR seq=` lines scroll. Do
   not try to time the cut; the intent marker records the in-flight write.
4. Restore the supply after a few seconds and let the board boot and resume.
5. Repeat. A capture that survives USB re-enumeration is required; a plain
   one-shot serial read loses the post-cut boot.
6. Record each cut in `power-cut.txt` as a separate result from the
   `esp_restart()` durability result.

## Limitations

- On ESP32-S3 a rail cut and an EN-pin reset both report `rst:0x1 (POWERON)`.
  The log cannot prove which happened; the fixture description and the operator
  carry that attribution, and a witness is required for a complete result.
- The K_state HMAC uses the qualification root. This is storage and recovery
  qualification, not production-root authentication.
- Restore the full-flash backup afterwards.

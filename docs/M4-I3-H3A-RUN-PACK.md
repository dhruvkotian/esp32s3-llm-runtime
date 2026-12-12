# M4-I3 H3-A pre-boot otadata run pack

Status: **PREPARATION ONLY. NOT AUTHORISED TO EXECUTE.**

This pack defines the H3-A pre-boot metadata run: six crafted otadata cases,
each captured before the application bootloader can normalise the sectors and
then observed again after boot. It is a procedure. It is not a result, and it
does not authorise a flash write, an OTA transition, a first boot or a key
operation.

The instrument is `tools/m4_otadata_capture.py`; its host gate is
`host/check_m4_otadata_capture.sh` (15 checks). The generic H3 sequence is in
`docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md` section 3.

## 1. Why this run exists

The ESP-IDF bootloader normalises otadata before the application runs. An
application observer therefore cannot see the exact pre-boot bytes: an erased
pair or a lone `PENDING_VERIFY` entry is rewritten by the time the app prints.
H3-A captures the two metadata sectors while the chip is still in ROM download
mode, then compares that capture with the post-boot observer.

The three verification results stay distinct:

| Verification | What it proves | Status |
|---|---|---|
| OTA metadata CRC | metadata integrity | in scope here |
| Image checksum and descriptor | image structural integrity | in scope here |
| Secure Boot signature verification | publisher authenticity | out of scope, H3-B |

A CRC or descriptor rejection is not a signature result. Do not record one in
the signature column.

## 2. Authorisation checklist

Every item needs a recorded yes and a name before the first write. A single no
aborts the run.

| # | Item | Record |
|---|---|---|
| A1 | Target is a sacrificial, OTA-capable board, not Board A | board tag |
| A2 | The target's live partition table has a `data/ota` partition | offset and size |
| A3 | Named operator and an independent witness are present | names |
| A4 | Full-flash backup taken and its SHA-256 matches a restore read | hash |
| A5 | Six case images built and their hashes reviewed | `cases.json` hash |
| A6 | Per-run authorisation for the writes in section 6 | ticket id |
| A7 | Window and rollback plan agreed | start, end |
| A8 | Evidence path created under `logs/m4/h3/<date>-<board-tag>/` | path |

Do not run on Board A. The verified Board A backup has no `data/ota`
partition: the table places `m4keys` at `0xE000` and `m4ds` at `0xF000`. A read
at the IDF default would capture the key partition. Discovery, not an assumed
offset, is mandatory.

## 3. Preflight (read-only)

Build the case set. This writes only to a host directory outside the firmware:

```
python3 tools/m4_otadata_capture.py plan --out /tmp/opencode/h3a/cases
python3 tools/m4_otadata_capture.py selftest
```

Confirm the target layout and the otadata location. This reads the partition
table, leaves the chip in download mode and writes nothing to flash:

```
python3 tools/m4_otadata_capture.py read \
    --port /dev/ttyACM0 --board <board-tag> --out /tmp/opencode/h3a/preflight
```

Stop if the result is `no-otadata-partition` or the reported partition is not
the one agreed in A2. Compare `partition_table_sha256` with the backup's table
read.

## 4. Full-flash backup and restore

Backup before any staging. Read the whole flash, not only the app region:

```
esptool.py --port /dev/ttyACM0 read_flash 0x0 0x1000000 \
    /tmp/opencode/h3a/backup.bin
sha256sum /tmp/opencode/h3a/backup.bin
```

Record the hash. Prove the backup restores by reading the same range twice and
comparing, or by a restore on the sacrificial board inside the authorised
window:

```
esptool.py --port /dev/ttyACM0 write_flash 0x0 /tmp/opencode/h3a/backup.bin
esptool.py --port /dev/ttyACM0 read_flash 0x0 0x1000000 \
    /tmp/opencode/h3a/restore-check.bin
sha256sum /tmp/opencode/h3a/restore-check.bin
```

The two hashes must match before any case is staged. Keep the backup until the
run is reviewed and the board is returned to its recorded state.

## 5. Pre-boot capture, per case

Capture with the chip in download mode, before any application boot:

```
python3 tools/m4_otadata_capture.py read \
    --port /dev/ttyACM0 --board <board-tag> --out /tmp/opencode/h3a/<case>/pre
```

`read` uses esptool only for `read_flash` and passes `--after no_reset`, so the
bootloader does not run between the table read and the sector read. The
capture writes `otadata.bin`, `partition-table.bin` and `capture.json`. The
JSON records the flash offset, the partition, the table hash, the image hash
and both decoded entries.

For a layout with no table, pass the agreed range explicitly and record why:

```
python3 tools/m4_otadata_capture.py read --port /dev/ttyACM0 \
    --board <board-tag> --offset 0x15000 --size 0x2000 \
    --out /tmp/opencode/h3a/<case>/pre
```

## 6. Six-case staging

Staging changes the boot selection. Each case is a separate authorised write of
the two 4 KiB sectors at the agreed otadata offset. Between cases, restore the
sectors or the full image, re-capture, and confirm the baseline.

| Case | Pre-boot state | Expected classifier | Expected boot selection |
|---|---|---|---|
| 1 | erased pair | `erased` | factory or first slot |
| 2 | valid sequence | `valid` | slot with the highest valid sequence |
| 3 | lone `PENDING_VERIFY` | `pending-verify` | pending slot, then rollback rule |
| 4 | invalid CRC | `invalid-crc` | fall back to the other sector |
| 5 | both slots populated | `both-populated` | highest valid sequence |
| 6 | conflicting metadata | `conflicting` | fail closed, no silent switch |

Stage one case at a time. The two sector files come from the reviewed case set:

```
esptool.py --port /dev/ttyACM0 write_flash 0x15000 \
    /tmp/opencode/h3a/cases/case-<case>-sector0.bin
esptool.py --port /dev/ttyACM0 write_flash 0x16000 \
    /tmp/opencode/h3a/cases/case-<case>-sector1.bin
```

Then repeat the section 5 capture to `<case>/pre`. The write is the only
mutation in this pack and it is authorised per case, not by this document.

## 7. Post-boot observer

Only after the pre-boot capture is saved and hashed, boot the qualification
application and record its observer output:

- flash `test_apps/m4_ota_port_qualification` for the agreed slot;
- capture the full serial transcript to `<case>/post.txt`;
- require the `OTA-Q: OTADATA-PART`, `SLOT0`, `SLOT1` and `ACTIVE-SLOT` lines;
- record which slot actually ran.

If the boot loop resets, capture the reset reason and stop. A reset is a
result, not a retry prompt.

## 8. Pre-boot and post-boot comparison

For each case, fill one row from the machine-readable capture and one from the
observer transcript. They are compared, not merged.

| Case | Pre-boot entries (seq, state, crc) | Pre-boot verdict | Post-boot slot | Bootloader rewrite observed |
|---|---|---|---|---|
| 1 erased | | | | |
| 2 valid | | | | |
| 3 lone pending | | | | |
| 4 invalid CRC | | | | |
| 5 both populated | | | | |
| 6 conflicting | | | | |

A changed state between the two columns is the finding. Record the exact bytes
that changed, or state that the bootloader left the sector untouched.

## 9. Evidence pack

Under `logs/m4/h3/<date>-<board-tag>/`:

```
README.md          status, board tag redacted, build hash, operator, witness
results.json       per-case pre-boot verdict, post-boot slot, comparison
capture/           capture.json and hashes for each case
post/              post-boot transcripts, redacted for publication
backup.sha256      the verified backup hash
```

`results.json` carries, per case: pre-boot sector hashes, decoded entries, the
classifier verdict, the post-boot slot, whether the bootloader rewrote a
sector, and a verdict of `match`, `rewritten` or `inconclusive`. It must not
claim a signature result.

The schema is `m4-h3a-preboot-evidence/v1`. Validate the finished pack before
review or publication:

```
python3 tools/m4_h3_evidence_check.py check --pack logs/m4/h3/<date>-<board>
```

Required shape (abbreviated; every one of the six cases needs an entry):

```json
{
  "schema": "m4-h3a-preboot-evidence/v1",
  "status": "COMPLETE",
  "board_tag": "<tag>",
  "mac": "REDACTED",
  "operator": "<name>",
  "independent_witness": "<name>",
  "authorisation": "<ticket>",
  "backup": {"sha256": "<hex64>", "restore_sha256": "<hex64>",
             "restore_verified": true},
  "otadata": {"offset": "0x15000", "size": "0x2000",
              "partition_name": "data/ota", "discovered": true,
              "partition_table_sha256": "<hex64>"},
  "verification_tiers": {"ota_metadata_crc": "PASS",
                         "image_checksum_and_descriptor": "PASS",
                         "secure_boot_signature": "BLOCKED"},
  "cases": {
    "erased": {"pre": {"verdict": "erased"},
               "post": {"active_slot": "ota_0", "rewrite_observed": true},
               "verdict": "rewritten"}
  }
}
```

The validator fails a pack that omits a case, assumes the offset, mismatches
the restore hash, or sets `secure_boot_signature` to anything but `BLOCKED`.
It returns `INCOMPLETE` when a case is inconclusive or no witness is named.

## 10. Abort and rollback

Abort on an unexpected partition, a hash mismatch, a missing witness, an
unauthorised write or a boot loop. On abort, restore the full backup from
section 4, verify the hash, capture the restored state, and record the abort
reason. Do not resume with a case half-staged.

## 11. Publication rules

Publish only the redacted transcript, the comparison table and the
machine-readable verdicts. No secrets, no MAC, no absolute host paths, ASCII
only. State the board identity as redacted. Do not claim H3 acceptance from
this run alone: signature enforcement remains H3-B and board-dependent.

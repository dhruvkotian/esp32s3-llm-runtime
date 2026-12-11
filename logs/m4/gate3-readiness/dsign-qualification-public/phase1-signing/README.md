# Phase 1 public evidence bundle

This is a sanitised subset of the Phase 1 Secure Boot signing evidence for the
M4 D_SIGN qualification package. It is published so the signed artifacts,
public keys, signature-block listings, verification transcripts, structural
checks and build record can be inspected and re-hashed.

Local absolute paths are replaced with `.`, `~` or `<tmpfs-workdir>`. The
replacement changes presentation only. The artifact bytes and their hashes are
unchanged.

## Contents

| Group | Files |
| --- | --- |
| Signed images | `bootloader-dual-signed.bin`, `app-active-signed.bin`, `partition-table.bin` |
| Public key material | `active-public.pem`, `standby-public.pem`, `active-digest.bin`, `standby-digest.bin` |
| Signature blocks | `bootloader-signature-blocks.txt`, `app-signature-blocks.txt` |
| Verification | `digest-checks.txt`, `key-restore-checks.txt`, `recovery-verify.txt`, `standby-app-negative.log`, `standby-append.log`, `authorisation-verify.txt` |
| Structural checks | `structural-check-disarmed.txt`, `structural-check-secure.txt`, `structural-check-disposition.txt` |
| Layout and options | `partition-table.txt`, `secure-bootloader-options.txt`, `precheck-bootloader-options.txt`, `secure-bootloader-config.sha256`, `precheck-bootloader-config.sha256` |
| Provenance | `build-record.txt`, `build-record.config.json`, `configuration-provenance.json`, `test-build-record.log` |

## Verification

```sh
sha256sum -c SHA256SUMS
```

The signed images verify against the hashes in
`docs/M4-SECURE-BOOT-PHASE1-RESULTS.md`.

## Excluded and kept local

The signed Phase 1 authorisation and its detached signature, the key ceremony
record and signed amendments, the custody records, the backup archive path and
medium serial, board flash snapshots, the full execution record with custody
fields, and the unredacted operational transcripts remain in the restricted
local record.

No private key, passphrase or plaintext D_SIGN material is present in this
bundle.

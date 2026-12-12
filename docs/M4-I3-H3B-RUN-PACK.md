# M4-I3 H3-B Secure Boot signature-enforcement run pack

Status: **PREPARATION ONLY. NOT AUTHORISED TO EXECUTE. NO BURN.**

This pack defines the H3-B run: prove that the Secure Boot v2 ROM bootloader
accepts a correctly signed image and rejects a modified signed image, an image
signed with the wrong key and an image with a corrupted signature block. It is a
procedure. It does not authorise a key ceremony, an eFuse burn, a key
enrolment, a flash write or a first boot.

The instrument is `tools/m4_h3b_matrix.py`; its host gate is
`host/check_m4_h3b_matrix.sh` (17 checks). The generic H3 sequence is in
`docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md` section 3.

## 1. Why this run exists

Board A has Secure Boot disabled. On Board A a descriptor or checksum rejection
is an image-structure result, not a signature result, so signature enforcement
is `BLOCKED`. H3-B needs a separate sacrificial target with Secure Boot v2
enabled and an ephemeral test key digest enrolled.

The ROM bootloader is the verifier. Capture its rejection reason, not the
application's. An application that never runs is the expected outcome for the
three negative variants.

## 2. Authorisation checklist

Every item needs a recorded yes and a name before any burn or enrolment. A
single no aborts the run. Key custody is part of authorisation, not an
afterthought.

| # | Item | Record |
|---|---|---|
| B1 | Target is a separate sacrificial board, Secure Boot v2 capable | board tag |
| B2 | Secure Boot is currently disabled and eFuses are unset | summary hash |
| B3 | Named operator, independent witness and key custodian present | names |
| B4 | Ephemeral key pair A generated outside the repository | path, digest |
| B5 | Second ephemeral key B generated outside the repository | path, digest |
| B6 | Enrolment and burn authorised for this board and window | ticket id |
| B7 | Read-only eFuse summary captured before any change | summary hash |
| B8 | Recovery path and a same-model replacement agreed | plan |
| B9 | Destruction attestation template prepared | path |
| B10 | Evidence path under `logs/m4/h3/<date>-<board-tag>/` created | path |

Do not run on Board A and do not reuse any qualification or production key.
The keys are throwaway RSA-3072 Secure Boot v2 keys used once for this board.

## 3. Ephemeral key lifecycle

The matrix tool never generates or stores a private key. The operator supplies
two keys from outside the repository; the tool refuses any key path inside it.
Keep both keys in a directory outside the tree, for example under
`/tmp/opencode/h3b-keys/`, with owner-only permissions.

Lifecycle, in order:

1. Generate key A and key B outside the repository.
2. Record the SHA-256 of each public key and each digest file.
3. Enrol only key A's digest, and only inside the authorised window.
4. Run the four variants.
5. Sign nothing else with either key.
6. Destroy both private keys and any intermediate copies.
7. Record a destruction attestation signed by the operator and the witness.

The public key digest is the only key material that appears in the report. The
private keys, their paths and any passphrase never enter the repository, a
transcript or the published evidence.

## 4. Target preparation (read-only inspection)

Before any change, capture the eFuse and boot state. These commands only read:

```
espefuse.py --port /dev/ttyACM0 summary
espefuse.py --port /dev/ttyACM0 summary --format json
```

Record the summaries and their hashes. Confirm Secure Boot is disabled and the
secure-boot key digest fields are unset. Stop if any secure-boot eFuse is
already programmed: that board is not a clean sacrificial target.

## 5. Image build

Build the unsigned application from the agreed test app, then produce the four
variants. The tool signs with `espsecure.py sign_data --version 2`, appends a
4096-byte signature sector at the 4 KiB boundary and derives the public key
digest files:

```
python3 tools/m4_h3b_matrix.py plan --out /tmp/opencode/h3b/plan
python3 tools/m4_h3b_matrix.py build \
    --unsigned /tmp/opencode/h3b/app.bin \
    --key-a /tmp/opencode/h3b-keys/a.pem \
    --key-b /tmp/opencode/h3b-keys/b.pem \
    --out /tmp/opencode/h3b/images
python3 tools/m4_h3b_matrix.py selftest
```

The four variants and their expected ROM outcome:

| Variant | Signed with | Change | Expected |
|---|---|---|---|
| `control.bin` | key A | none | accepted and booted |
| `modified.bin` | key A | one payload byte | rejected |
| `wrong-key.bin` | key B | none | rejected |
| `invalid-block.bin` | key A | signature-block magic corrupted | rejected |

Confirm from `manifest.json` that `control` and `modified` differ by exactly one
payload byte and share the key A digest, that `wrong-key` carries the key B
digest, and that `invalid-block` differs from `control` only in the block magic.
The host gate pins these relations; re-check them on the actual artifacts.

## 6. Enrolment (authorised burn, not performed by this pack)

Enrolment writes the key digest to eFuse and cannot be undone. It is not
authorised by this document. When it is authorised, capture the read-only
summary immediately before and after, use the digest file produced in section
5, and record the command, the operator, the witness and the ticket id. Any
burn that differs from the authorised digest aborts the run.

Do not set the secure-boot-enable bit until the control image has been shown to
boot with the key enrolled. A wrong digest plus the enable bit bricks the
board.

## 7. Boot transcript, per variant

Flash one variant at a time on the sacrificial board, reset, and capture the
ROM bootloader output. Do not substitute a host verification for a boot.

| Variant | ROM verdict | Reset reason | Application reached | Signature-related message |
|---|---|---|---|---|
| control | | | | |
| modified | | | | |
| wrong-key | | | | |
| invalid-block | | | | |

For the control, require the application banner and a recorded image hash. For
each negative variant, require a boot rejection before the application and
record the exact ROM message. A reset loop without a rejection message is
`inconclusive`, not a pass.

The three negative variants exercise different checks: `modified` breaks the
signature over the payload, `wrong-key` breaks the key match, and
`invalid-block` breaks the signature block structure. Record them separately;
do not collapse them into one "rejected" line.

## 8. Results file

`results.json` carries, per variant: image SHA-256, signer digest, expected
outcome, observed ROM verdict, reset reason, whether the application ran, and a
verdict of `match`, `mismatch` or `inconclusive`. It also records the read-only
eFuse summaries before and after enrolment, the enrolled digest, and the key
destruction status.

The schema is `m4-h3b-signature-evidence/v1`. Validate the finished pack
before review or publication:

```
python3 tools/m4_h3_evidence_check.py check --pack logs/m4/h3/<date>-<board>
```

Required shape (abbreviated):

```json
{
  "schema": "m4-h3b-signature-evidence/v1",
  "status": "COMPLETE",
  "board_tag": "<tag>",
  "mac": "REDACTED",
  "operator": "<name>",
  "independent_witness": "<name>",
  "authorisation": "<ticket>",
  "secure_boot": {"enabled": true,
                  "enrolled_digest_sha256": "<hex64>",
                  "key_a_digest_sha256": "<hex64>"},
  "efuse": {"before_sha256": "<hex64>", "after_sha256": "<hex64>"},
  "variants": {
    "control": {"verdict": "match", "rom_verdict": "accepted",
                "application_reached": true, "reset_reason": "software"},
    "modified": {"verdict": "match", "rom_verdict": "rejected",
                 "application_reached": false, "reset_reason": "sig-check"}
  },
  "destruction": {"method": "<method>", "operator": "<name>",
                  "witness": "<name>", "no_copy_remains": true,
                  "digests": ["<hex64>", "<hex64>"]}
}
```

The validator fails a pack with Secure Boot disabled, an enrolled digest that
differs from key A, an accepted negative variant, a negative variant that
reached the application, a missing destruction attestation, or any MAC, key
marker or absolute host path. All four variants need an entry.

H3 signature enforcement passes only when the control boots and all three
negative variants are rejected by the ROM bootloader on the Secure Boot v2
target, with the enrolled digest matching key A.

## 9. Destruction attestation

After the run, destroy both private keys and every copy, including any shell
history entry that contains a passphrase. Record:

- the key digests and the destruction time;
- the destruction method;
- the operator and witness names;
- a statement that no copy remains outside the attestation record.

The attestation is the only key-lifecycle evidence that is published. It
contains digests, not key material.

## 10. Abort and recovery

Abort before enrolment on a dirty eFuse state, an unexpected digest, a missing
witness or an unauthorised window. Abort after enrolment on any boot behaviour
that differs from the section 7 table: the board is then quarantined, not
re-flashed blindly. Record the state and the read-only eFuse summary.

## 11. Publication rules

Publish the redacted transcripts, the four-variant table, the eFuse summary
hashes and the destruction attestation. No private key, passphrase, MAC,
absolute host path or non-ASCII text. State the board identity as redacted.
This run proves signature enforcement on one sacrificial board with an
ephemeral identity; it is not a production-key or Decision 3B result, and Gate
3 stays `BLOCKED`.

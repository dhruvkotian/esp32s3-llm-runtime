# M4-I3 H3, H4 and H5 software plan

Status: **H2 CLOSED; H3 PARTIAL; H4 SOFTWARE IN PROGRESS; H5 SOFTWARE IN
PROGRESS; GATE 3 BLOCKED**.

This note records the disposition agreed after the H2/H3 hardware runs on
2026-12-12 and the work plan for the next software increments. It does not
authorise a burn, an OTA transition, a Secure Boot enrolment or a production
root operation.

## 1. Disposition register

| Workstream | Result | Disposition |
|---|---|---|
| H2 NVS persistence | Hardware PASS, steps 1-9, plus a separate 21-cut physical interruption | `H2_HARDWARE_PASS_WITH_POWER_CUT_ATTRIBUTION_LIMITATION` |
| H3 OTA observation | Real metadata, both descriptors, CRC and image integrity PASS; pre-boot cases and signature enforcement outstanding | `PARTIAL`, signature `BLOCKED` |
| H4 D_UNWRAP | Public test root only | Production qualification `BLOCKED` |
| H5 D_SIGN | Software only; `KEY3` unprovisioned | Hardware `PENDING` |

H2 is closed and `m4_state_port` is frozen at source SHA-256
`9d758788e93c96c41312e5cb881968cc580f0e3c55f83835b311bd111b4aff28`.
H2 is not repeated without a specific new failure or requirement.

The power-cut limitation is named, not hidden: the rail-cut attribution is
operator-described because ESP32-S3 reports `rst:0x1 (POWERON)` for both a rail
cut and an EN reset, and no independent witness was present. H2 is not
reported as untested, and the cut experiment is not reported as independently
instrumented.

## 2. Two result classes

Every H4 and H5 statement carries exactly one class:

| Class | Meaning | Allowed on the current setup |
|---|---|---|
| A. Qualification-root functional verification | Derivation, encoding, storage and failure-path behaviour against the public qualification root and test material | Yes, host and adapter level |
| B. Production-root security qualification | Confidentiality and authentication of the production `D_ROOT` and `D_SIGN` identity | No; needs a production-root target and the approved ceremony |

Class A results never promote a Class B claim. The public KAT root and
`d_root.bin` are different keys and keep different names. Do not rename either
to imply that they are the same key.

## 3. H3-A pre-boot OTA metadata observation

H3-A is separate from signature enforcement. The bootloader changes OTA
metadata before the application starts, so the application observer cannot see
the exact pre-boot bytes. The empty and lone `PENDING_VERIFY` results recorded
on `board-a` are bootloader normalisations, not observed pre-boot states.

Instrument: `tools/m4_otadata_capture.py`, implemented read-only. It has
`plan` (write the six review images), `read` (locate the `data/ota` partition
in the live table, read it, and leave the chip in ROM download mode), `decode`,
`table` and `selftest`. `host/check_m4_otadata_capture.sh` runs the six-case
decoder self-test and proves there is no write path and no assumed offset.
Staging a case image is not implemented in the tool; it stays a separate
authorised esptool operation on a sacrificial board.

The offset is discovered, not assumed. The H3 qualification layout puts
otadata at `0x15000`, the IDF default is `0xE000`, and a factory-only image has
no `data/ota` partition at all. Reading `0xE000` on such an image would capture
the `m4keys` partition, not metadata. The tool reports the discovered partition
and its SHA-256 in `capture.json`.

- Read both otadata sectors with `esptool.py read_flash` and record the SHA-256
  of each sector before any reset.
- Decode each 32-byte `esp_ota_select_entry_t` independently: `ota_seq`,
  `crc`, and the state implied by the sequence and `seq_label`, with the
  standard CRC-32 over the first 4 bytes.
- Stage one of the six case images only by a separate, explicitly authorised
  operation with a verified full-flash backup path. The tool does not stage.
  The operator reads the sectors back and records the pre-boot bytes.
- Reset the board, capture the application observer, and compare the captured
  pre-boot record with the post-boot view.
- Feed the captured bytes into the existing host OTA model instead of
  synthesising them.

Case matrix:

| Case | Staged pre-boot state | Question |
|---|---|---|
| 1 | Both otadata sectors erased | Which slot does the bootloader select, and what does it write? |
| 2 | Two valid entries with a clear sequence order | Is the newest entry selected unchanged? |
| 3 | A lone `PENDING_VERIFY` entry | Is it normalised, and to what? |
| 4 | An entry with a bad CRC | Is it ignored, and is the older entry used? |
| 5 | Both slots populated with images | Is the newer valid entry used? |
| 6 | Conflicting sequence numbers and CRC states | Which rule wins, and is the loser repaired? |

Guardrails: the instrument is read-only by default. Staging changes boot
selection, so it needs explicit per-run authorisation, a verified full-flash
backup and a sacrificial board. It is not run on Board A by this plan. The H3
port stays read-only; the instrument never marks an image valid and never
changes a partition state through the port.

Acceptance: for each case, the pre-boot bytes, the decoded entry, the post-boot
observer view and the host-model input are recorded together. Explaining the
two current deviations is a `PASS` for H3-A; it does not change the OTA port.

`tools/m4_h3_evidence_check.py` validates the finished pack against
`m4-h3a-preboot-evidence/v1` before review: it refuses a missing case, an
assumed offset, a restore-hash mismatch and any signature claim, and returns
`INCOMPLETE` when a case is inconclusive or no witness is named.

## 4. H3-B Secure Boot v2 signature enforcement

Board A cannot prove this: Secure Boot is disabled. A separate sacrificial
target with Secure Boot v2 enabled and an ephemeral test signing identity is
required. Host verification is not a substitute.

Acceptance matrix:

| Image | Expected |
|---|---|
| Correctly signed image | Accepted and booted |
| Modified signed image | Rejected |
| Wrong signing key | Rejected |
| Invalid signature block | Rejected |

Preparation only:

- Build the four images from the same source with an ephemeral test key.
- Record the public key digest and the eFuse readback before and after
  enrolment. No production digest is used.
- Keep the test key outside the repository and destroy it after the run.
- Record each rejection reason from the ROM bootloader, not from the
  application.

Instrument: `tools/m4_h3b_matrix.py`, implemented as preparation only. It has
`plan` (write the four-variant matrix and guardrails), `build` (sign one
unsigned image with key A, sign it again with key B, flip one payload byte in
the control copy, and corrupt the signature-block magic in a third copy) and
`selftest`. `host/check_m4_h3b_matrix.sh` runs the transformation self-test and
proves the tool has no key-generation, enrolment, burn or flash path.

`build` shells out to `espsecure.py sign_data --version 2` and
`digest_rsa_public_key`. It refuses any key path inside the repository. The
operator supplies two ephemeral RSA-3072 keys from outside the repository and
destroys them after the run:

    espsecure.py generate_signing_key --version 2 --scheme rsa3072 /tmp/h3b/a.pem
    espsecure.py generate_signing_key --version 2 --scheme rsa3072 /tmp/h3b/b.pem
    tools/m4_h3b_matrix.py build --unsigned build/app.bin \
        --key-a /tmp/h3b/a.pem --key-b /tmp/h3b/b.pem --out /tmp/h3b/out

The modified byte is inside the image payload, not the header and not the
signature sector, so a rejection can only come from the signature check. The
tool writes `manifest.json` with each image SHA-256, the signature-block offset
and validity, and the host public-key digest. These are preparation artifacts;
none is a signature-enforcement result.

A host dry run signed an existing qualification app image with two throwaway
keys. The control and modified images differed at exactly one payload byte, the
invalid-block copy differed only at the signature magic, and key B produced a
different digest. Both keys and all outputs were destroyed. No image was
written to a board.

The hardware enforcement result stays `BLOCKED` until that target exists and
the enrolment is authorised. `tools/m4_h3_evidence_check.py` validates the
finished pack against `m4-h3b-signature-evidence/v1`: it refuses a disabled
Secure Boot target, an enrolled digest that differs from key A, an accepted
negative variant, a variant that reached the application, and a missing
destruction attestation.

## 5. H4 D_UNWRAP software work

Existing host coverage, which must not be duplicated:

| Area | Existing evidence |
|---|---|
| Record header, layout and validation | `host/check_m4_unwrap.sh`, `host/m4_unwrap_probe.c` |
| AAD construction and AES-256-GCM known answer | `check_m4_unwrap.sh` Python cross-check |
| Seal/open, tamper and tag rejection | `m4_unwrap_probe.c` tamper and nonce groups |
| `m4ds` mirror and erased tail | `m4_unwrap_probe.c` DS group |
| `K_state` KAT and domain separation | `host/check_m4_h1_probes.sh`, H1 evidence |
| Package tamper, truncation and signature | `python3 tools/model_package.py self-test` |

Work items:

| # | Item | Class | Status | Next test |
|---|---|---|---|---|
| H4.1 | `D_ROOT` derivation KAT and domain separation | A | `PASS` for `K_state` | Keep the H1 KAT; add the `K_wrap` KAT |
| H4.2 | `K_wrap` derivation KAT | A | Implemented in this increment | Pin HMAC-SHA256(public root, `m4/unwrap-key/v1`) and prove it differs from `K_state` |
| H4.3 | AES-256-GCM encrypt/decrypt KAT | A | `PASS`: full-record KAT against OpenSSL AES-256-GCM | Keep the record vector |
| H4.4 | Modified ciphertext and tag rejection | A | `PASS` | Keep the tamper group |
| H4.5 | Invalid lengths and failed unwrap | A | `PASS`: wrong key, undersized buffer and refused unwrap cases | Keep the cases |
| H4.6 | Package truncation, substitution and bounds | A | `PASS`: truncation, tamper and substitution | Keep the cases |
| H4.7 | Zeroisation and failure-path secrets | A | `PASS` for the record path: header, tag and wrong-key failures zero the whole output capacity | Keep the canary checks |
| H4.8 | Production-root functional and security qualification | B | `BLOCKED` | Different target, approved root provisioning |

The H4 host increments H4.2 to H4.7 are complete. H4.3 now exercises the whole
record through the core with OpenSSL AES-256-GCM, not only the header and AAD.
H4.8 is not attempted on Board A.

## 6. H5 D_SIGN software work

Existing host coverage:

| Area | Existing evidence |
|---|---|
| RSA-3072 parameter conversion, Y/M/Rb/M_prime KAT | `host/check_m4_ds_params.sh`, `m4_ds_params_probe.c` |
| DS parameter storage and `m4ds` mirror | `host/check_m4_unwrap.sh`, `m4_dsign_probe.c` |
| Pending record and durable order | `host/check_m4_dsign.sh` |
| Power-loss resume, quarantine and scrap | `m4_dsign_probe.c` groups |
| Key destruction and no hardware symbol | `check_m4_dsign.sh` |

Work items:

| # | Item | Class | Status | Next test |
|---|---|---|---|---|
| H5.1 | RSA-3072 parameter conversion | A | `PASS` | Keep the vector |
| H5.2 | Montgomery parameter KAT | A | `PASS` | Keep the vector |
| H5.3 | DS parameter encryption and storage format | A | Storage `PASS`; the device adapter compile time asserts `esp_ds_p_data_t` and `esp_ds_data_t` layout and the IV length | Keep the asserts and the storage checks |
| H5.4 | DS input encoding and endianness | A | `PASS` | Keep the EMSA little-endian checks |
| H5.5 | Signature verification against the expected public key | A | `PASS`: real RSA-3072 PKCS#1 v1.5 cross-check | Keep the vector |
| H5.6 | Failure handling and zeroisation | A | `PASS`: every refusal zeroes the output, and a poisoned success is proven fully overwritten | Keep the canaries |
| H5.7 | No software private-key fallback | A | `PASS`: structural ban extended to RSA private-key and PSA signing symbols | Keep the ban |
| H5.8 | `KEY3`-backed hardware execution | B | `PENDING` | Sacrificial board and authorised burn |

The H5 host increments H5.5, H5.6 and H5.7 are complete. H5 is not a hardware
`PASS` until `esp_ds_sign()` uses the provisioned DS identity and produces the
expected 384-byte signature.

## 7. Sequencing

1. Record the H2 disposition and freeze the port. Done in this increment.
2. Keep H2 out of the active workstream.
3. H4 and H5 host increments (Class A) proceed in parallel.
4. Prepare H3-A and H3-B artifacts without executing a write or a burn. The
   two preparation packs are `docs/M4-I3-H3A-RUN-PACK.md` and
   `docs/M4-I3-H3B-RUN-PACK.md`.
5. Re-open hardware only for an authorised sacrificial target.

Gate 3 stays `BLOCKED`. No item in this note grants Decision 3B, changes the
`m4-design-baseline-v1` tag or creates an M4 completion tag.

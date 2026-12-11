# M4 Secure Boot Phase 1 signing results (sanitised)

Status: **PHASE1_EXECUTED_PACKAGE_VERIFIED**. This is the public summary of the
Phase 1 signing session. It grants no authorisation: Decision 3B, 3C, 3D and 3E
are still not granted. It records results and hashes only. The signed
authorisation, the key ceremony record and amendments, custody details and the
full evidence tree stay in the restricted local record.

## 1. Scope of the session

The session executed the reviewed Phase 1 build and signing steps for the
D_SIGN qualification package:

- host preflight and Backup A recovery verification;
- secure build of the bootloader and application against the Candidate A
  partition layout;
- dual-signature bootloader (active and standby keys);
- active-key application signature;
- independent signature verification; and
- evidence generation and hashing.

No eFuse was written, nothing was flashed, there was no first boot, no key
ceremony, no tag move and no push during the session.

## 2. Build and margin results

| Item | Result |
| --- | --- |
| Precheck bootloader options | exactly four, PASS |
| Signed bootloader size | 45,056 bytes (0xb000) |
| Bootloader margin to partition table at 0xc000 | 4,096 bytes, PASS (minimum 4,096) |
| Application | fits the 3 MiB factory slot, PASS |
| Irreversible macros | `M4Q_ALLOW_IRREVERSIBLE=1`, `M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1` |
| Secure configuration expectations | all PASS |
| Partition table | matches `partitions.secure.csv` (Candidate A) |

## 3. Signature and verification results

| Check | Result |
| --- | --- |
| Bootloader active signature | PASS |
| Bootloader standby signature | PASS (two signature blocks) |
| Application active signature | PASS (one signature block) |
| Application standby signature | correctly absent / fails as expected |
| Recovery key set | independently verified |

The signature blocks and verification results above are the cryptographic
outcome. The private keys and the flash-encryption key material were shredded
after the session and never entered the evidence.

## 4. Artifact hashes

| Artifact | SHA-256 |
| --- | --- |
| Dual-signed bootloader | `b9ac01adfb716a1454e3757acfddea4e857e24ccde6593298d41de55cf9570d0` |
| Active-signed application | `cc6e390c145b2825c6b2155fe5b24f2823a8b3234770eca36451ede5696df1d3` |
| Generated partition table | `b1969c9aad72ad31d975fd92b922c3133d99e131bda3344bd52129e456549686` |
| Application ELF | `1ce85ae5cf703cc4642d5f338e5b31384e2da0e9aa6b25a1f09780efd07150e0` |

## 5. Provenance and review chain

| Record | SHA-256 |
| --- | --- |
| Source-freeze commit | `271a1fc81b1ea4cbbe82214186485d9debef1ba7` |
| Phase 1 execution record | `9f5b56cc8312cdce8db32d6a8556e231be53c1ce87b0aa3e04d44b51ee9a0a66` |
| Evidence manifest (`SHA256SUMS`) | `49cca8c47b4e985f5497a6763c2e851e4331b847e84a862341dc6d2abfc039c2` |
| Authorisation request | `503d19c545ccbe64abda3474bdd19f09f8cb3396cbd2960c6c2072e4601286af` |
| Review manifest | `11d2a8e100b2de93270e23c0a742e2d266a26cf72e2f38c4c7de63a2d81adecf` |
| Phase 1 authorisation document | `e785be17f0152072de29bab0a4e153938aa429035a972ee0d2d2e2325876b898` |
| Phase 1 authorisation signature (`.asc`) | `367eacdac36ceb798110e82a99bcf09cac0e4879296fdd7e954a8a915406190a` |

The authorisation was signed with a detached armored OpenPGP signature and
verified with `GOODSIG`, `VALIDSIG` and `TRUST_ULTIMATE`.

## 6. Evidence handling

- The evidence tree holds 48 files and verifies against its own `SHA256SUMS`.
- Text evidence is ASCII clean.
- No private key, passphrase or plaintext DS material is present.
- The temporary signing workspace and all private key material were removed
  after the session.
- The full evidence tree, the signed authorisation and custody records remain
  in the restricted local record and are not published here.

## 7. What this does not authorise

This summary does not authorise an eFuse write, a flash, a first boot, a key
ceremony, a tag move or a push. Those actions need their own recorded decision.
Decision 3B remains ungranted.

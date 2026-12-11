# H3 hardware evidence

Status: **PARTIAL - RUN ON 2026-12-12; SIGNATURE BLOCKED**.

The first H3 hardware result is under
`logs/m4/h3/2026-12-12-board-a/`. Read-only observation of both otadata
sectors, both image descriptors and the running slot passed, as did the CRC,
descriptor and checksum cases. Secure Boot signature enforcement is `BLOCKED`
because `board-a` has Secure Boot disabled. No independent witness was present.

The compile records in `logs/m4/ota-port-qual/`, the crafted-case probe and the
structural gate remain compile/host evidence. They are not H3 acceptance.

A real result goes under `logs/m4/h3/<date>-<board-tag>/` and must follow
`docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md`. It needs the operator authorisation,
a verified full-flash backup, an independent witness, the serial transcript,
the build hash and the starting state.

Keep metadata CRC, image structural integrity and Secure Boot publisher
authenticity as three separate results. The third is `BLOCKED` on Board A while
Secure Boot is disabled; it needs a Secure Boot v2 target with a test key
enrolled.

Do not add a `PASS` here without a transcript and a witness. Use only the
dedicated `otadata`, `ota_0`, `ota_1` layout, never the frozen Candidate A
provisioning layout.

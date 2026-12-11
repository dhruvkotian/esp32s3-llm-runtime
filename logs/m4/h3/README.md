# H3 hardware evidence

Status: **NOT RUN**.

No H3 board result exists. The compile records in
`logs/m4/ota-port-qual/`, the crafted-case probe and the structural gate are
compile/host evidence. They are not H3 acceptance.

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

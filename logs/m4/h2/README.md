# H2 hardware evidence

Status: **PARTIAL - RUN ON 2026-12-12**.

The first H2 hardware result is under
`logs/m4/h2/2026-12-12-board-a/`. Steps 1-9 passed on `board-a`; the physical
power interruption (step 10) was not run because there was no fixture, and no
independent witness was present. The result is a single-operator observation.

The compile record in `logs/m4/state-port-qual/build-check.json`, the host probe
and the structural gate remain compile/host evidence. They are not H2
acceptance.

A real result goes under `logs/m4/h2/<date>-<board-tag>/` and must follow
`docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md`. It needs the operator authorisation,
a verified full-flash backup, an independent witness, the serial transcript,
the build hash and the starting state.

Record the `esp_restart()` durability result and the physical
power-interruption result separately. The in-application power-loss hook is not
a physical cut.

Do not add a `PASS` here without a transcript and a witness. Do not globally
erase NVS, and do not write outside the `m4sq*` qualification namespaces.

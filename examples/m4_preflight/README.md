# M4-I1 read-only preflight

This example builds the read-only eFuse inspector. It links only
`components/m4_preflight`, never a provisioning component, and it does not
write an eFuse.

```sh
idf.py -C examples/m4_preflight set-target esp32s3
idf.py -C examples/m4_preflight build
idf.py -C examples/m4_preflight -p /dev/ttyACM0 flash monitor
```

The report starts with the manifest SHA-256 and the observed chip, flash,
`SECURE_VERSION` and key state, then prints one line per finding and a final
`RESULT PASS`, `RESULT FAIL` or `RESULT BLOCKED`. Secret key bytes are never
printed.

## Freezing the manifest

`main/manifest/factory.manifest` is the blank development baseline. It is
embedded with `EMBED_TXTFILES` at build time. A production batch freezes its own
copy with the chip revision, wafer version, block version and flash size from
the read-only inventory. Missing, unknown or out-of-range fields are rejected,
so a partial manifest cannot quietly check less.

## Host tests

The evaluator and parser run without a board:

```sh
cd host
make check-m4-preflight
```

That gate includes the fixture matrix, the shipped-manifest check, and a source
scan that fails if an eFuse write, protect, commit or burn API appears in this
example or in the preflight component.

## Safety

- No eFuse burn, no flash encryption enablement, no Secure Boot enablement.
- No production `D_ROOT`, no production Secure Boot digest and no production
  key material.
- Flashing this example changes application flash only. It does not change the
  eFuse state that the report inspects.

# DS parameter test vectors

These vectors pin the ESP32-S3 DS parameter conversion. They are inputs to
`tools/m4_ds_params_ref.py`, which regenerates `host/m4_ds_params_vector.h` and
checks the committed header reproduces them exactly. The host fixture
`host/m4_ds_params_probe.c` then compares the C converter against that header
byte-for-byte.

## Files

| File | Purpose |
|---|---|
| `rsa3072.json` | A fixed, test-only RSA-3072 key. Exercises the normal case: a 3072-bit key padded to the ESP32-S3's 4096-bit operand width. |
| `boundary4096.json` | A synthetic 4096-bit odd modulus with `d = 3`. It is not an RSA key. It forces the full-width carry branch of the modular doubling. |
| `reference-run.json` | The result of executing the exact pinned Espressif function against both fixtures. It records the reference source hash and the output block hash. |

## Provenance

The formulas and the operand encoding are taken from Espressif's own host
provisioning tool:

- repo: `espressif/esp_secure_cert_mgr`
- commit: `59cb5cce6c63424735393fbbe867b978a69d8cad`
- path: `tools/esp_secure_cert/configure_ds.py`
- function: `calculate_rsa_ds_params`

They match ESP-IDF's DS test generator,
`components/esp_security/test_apps/crypto_drivers/main/gen_digital_signature_tests.py`,
at ESP-IDF 5.4.4.

The conversion is:

```
Y       = d
M       = n
Rb      = 2^(2 * key_bits) mod n
M_prime = (-n^-1) mod 2^32
length  = key_bits / 32 - 1
```

Y, M and Rb are little-endian and zero padded to the target's maximum operand
width. On the ESP32-S3 that width is 4096 bits, so a 3072-bit key still uses
512 bytes per operand. `length` still names the key width, 95 for 3072 bits.

## These are not secrets

Both fixtures are test material and are published on purpose. The RSA private
exponent in `rsa3072.json` exists so the conversion can be checked byte-for-byte
on any machine. It must never be used on a device and is not part of the
station custody record. The custody record in
`logs/m4/gate3-readiness/test-keys/custody.json` covers the keys that Gate 3
will use, not these vectors.

## Run the exact reference

`tools/m4_ds_params_reference_run.py` fetches
`configure_ds.py` at the pinned commit, executes its own
`calculate_rsa_ds_params` and `number_as_bytes`, and checks the 1584-byte
plaintext block against both fixtures. The only substitutions are the RSA key
object (the fixture stores n and d, not p and q), `load_private_key`, and an
identity AES transform so the function returns the block it built. The
arithmetic and padding are the reference code, unchanged.

```
python3 tools/m4_ds_params_reference_run.py --record
```

This needs network access, so it is a separate target,
`make check-m4-ds-params-reference`, and is not part of the offline gate.

## Regenerate

```
python3 tools/m4_ds_params_ref.py --write
python3 tools/m4_ds_params_ref.py --check
make check-m4-ds-params
```

`--check` fails if the committed header does not match the fixtures. The host
gate fails if the C converter does not match the header, or if any malformed
input is accepted.

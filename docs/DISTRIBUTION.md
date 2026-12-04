# Distribution

This page records how the library is packaged, what has been prepared, and
which steps still need the maintainer's account. It does not claim a
submission that has not happened.

## Release archive

Every release is a `git archive` of its tag. That is reproducible: two runs on
the same commit produce the same bytes, and the published v0.4.0 assets
regenerate bit for bit from `v0.4.0`. The working tree is never archived, so an
uncommitted edit cannot leak into a release.

```sh
tools/release_archive.py --ref v0.6.3 --out dist
tools/release_archive.py --ref v0.6.3 --out dist --check
```

The tool writes:

- `esp32s3-llm-runtime-<version>.tar.gz`
- `esp32s3-llm-runtime-<version>.zip`
- `RELEASE_NOTES_v<version>.md`, read from the ref, not the working tree
- `SHA256SUMS`

`--check` rebuilds into a temporary directory, compares byte for byte with the
published files, and re-verifies `SHA256SUMS`. CI builds the archive twice and
compares, so a non-deterministic change fails before a tag is cut.

The tag itself is immutable. A fix goes into a new tag; an existing tag and its
archive are never replaced.

## Arduino Library Manager

Status: **accepted.** Pull request
[#9759](https://github.com/arduino/library-registry/pull/9759) added
`https://github.com/dhruvkotian/esp32s3-llm-runtime` to the registry and was
merged on 2026-11-29. The indexer picks up new tags from the same repository
URL, so a later release needs no second submission.

| Requirement | State |
|---|---|
| `library.properties` with all required fields | present |
| `library.json` for PlatformIO | present, version checked against `library.properties` |
| Header whose name matches the library name | `src/ESP32-S3_LLM_Runtime.h`, which includes `LlmRuntime.h` |
| Examples that compile | 14 Arduino examples, compiled in CI |
| Native integration | `examples/idf_minimal`, built with ESP-IDF 5.4.4 on the board |
| `arduino-lint --library-manager update --compliance specification` | 0 errors, 1 warning |
| Reproducible archive and checksums | `tools/release_archive.py` |

The remaining warning is that `library.properties` name `ESP32-S3 LLM Runtime`
contains spaces (LP015). Spaces are supported and the registry accepted the
name; the linter recommends against them. The name is kept because it is the
product name, and changing it would need a rename request and a new release.

Because the name is already in the index, lint runs in `update` mode. `submit`
mode returns LP017, "Library name ... is in use by a library in the Library
Manager index", even when the tree is valid.

For a later release, the maintainer:

1. Cuts the tag and publishes the archive and checksums.
2. Confirms `arduino-lint --library-manager update --compliance specification`
   still reports 0 errors on the tagged tree.
3. Waits for the hourly indexer to list the new version. No registry pull
   request is needed while the repository URL is unchanged.

The indexer log for this library is at
`https://downloads.arduino.cc/libraries/logs/github.com/dhruvkotian/esp32s3-llm-runtime/`.

## ESP Component Registry

Status: **published.** `dhruvkotian/esp32s3-llm-runtime` 0.6.3 is on the
registry at
`https://components.espressif.com/components/dhruvkotian/esp32s3-llm-runtime`.
The component archive is built from the same tree; the Arduino-only adapter,
the host port, the docs tree, the logs and the research models are excluded.

`idf_component.yml` declares the component name, version, description and
licence. It targets `esp32s3` and requires ESP-IDF 5.4.4 or newer.

| Requirement | State |
|---|---|
| `idf_component.yml` with name, version, description and licence | present |
| `targets: [esp32s3]` | present |
| `idf` dependency | `>=5.4.4` |
| Install example | `examples/idf_component_manager` |
| Version checked against `library.properties` | `make check-version` |
| Registry upload | published 0.6.3 |
| Install from the registry | verified with ESP-IDF 5.4.4 |

The published version resolved as:

```
dhruvkotian/esp32s3-llm-runtime  0.6.3  esp32s3
component_hash 337e83cbb9c24e571d12fc7e01451d6cbf45b07c1255c2718ba7522f03e705a0
```

That hash is the registry artifact hash, not a runtime or model hash. A fresh
project built `examples/idf_component_manager` against the registry with
`idf.py -B /var/tmp/idf-registry-test-build build`; the build completed with
the same `idf_component_manager.bin` size as the local archive. The exact
`idf.py add-dependency "dhruvkotian/esp32s3-llm-runtime^0.6.3"` flow was also
run in an empty project and built. The component was compiled, not flashed, so
this is an install verification, not a new board run.

Pack and inspect the archive locally:

```sh
compote component pack --name esp32s3-llm-runtime --dest-dir /var/tmp/idf-pack
tar tzf /var/tmp/idf-pack/esp32s3-llm-runtime_0.6.3.tgz
```

Upload with the official tooling. A dry run validates the archive without
creating a version:

```sh
compote component upload --name esp32s3-llm-runtime --namespace dhruvkotian --dry-run
compote component upload --name esp32s3-llm-runtime --namespace dhruvkotian
```

The namespace comes from the token profile or `--namespace`. The first real
upload creates the component; later uploads add versions. The upload command
needs `IDF_COMPONENT_API_TOKEN` in the environment.

Consumers install it with:

```sh
idf.py add-dependency "dhruvkotian/esp32s3-llm-runtime^0.6.3"
idf.py build
```

The ESP-IDF component exposes Layer 1 (`rt_core.h`) only. The Arduino Library
Manager remains the primary route for the Arduino API and the serving layer.

README images must use absolute URLs. The registry renders the README on its
own domain, so a relative `docs/assets/...` path resolves to a registry URL
that is not served. The reference board image now uses a raw GitHub URL. The
published 0.6.3 page keeps the original relative link because a registry
version cannot be replaced; the fix applies to the next component version.

## PlatformIO

Status: **decided: supported as a source dependency, not submitted to the
PlatformIO Registry for v0.6.3.**

`library.json` is present so a PlatformIO project can depend on the library
directly:

```ini
[env:esp32s3]
platform = espressif32
board = esp32-s3-devkitc-1
framework = arduino
board_build.arduino.memory_type = qio_opi
lib_deps = https://github.com/dhruvkotian/esp32s3-llm-runtime.git#v0.6.3
```

The reasons not to submit to the PlatformIO Registry yet:

- Arduino Library Manager is the primary route and the one the installation
  guide covers. A second registry doubles the release surface without adding a
  user who cannot already install from the tag.
- The registry submission needs a PlatformIO account token and a second
  versioning step that must stay in sync with `library.properties`. The
  `check-version` gate already catches drift between `library.json` and
  `library.properties`, but it does not publish anything.
- A source dependency from the tag is reproducible and needs no registry
  account.

The decision is revisited after v0.6.3 has been used from the source route. If
the registry is added, it is a new, documented step, not an assumption.

## Version numbers

Three numbers move independently:

| Number | Where | Meaning |
|---|---|---|
| Container format | `src/core/model_lib.h`, `.m8` header | The on-disk model format. |
| Manifest schema | `manifest_version` in the manifest | The JSON contract. |
| Runtime API | `src/rt_version.h`, `library.properties`, `library.json`, `idf_component.yml` | The C++ API, the Arduino library version and the ESP-IDF component version. |

`check-version` fails if `rt_version.h`, `library.properties`, `library.json`
or `idf_component.yml` disagree. A manifest's `runtime_min` is compared against
the runtime API version, so a model can declare the oldest runtime that can
load it.

## Licences

The runtime code is `GPL-3.0-only`, with an SPDX identifier in each source
file. Weights and tokenizer assets have their own licences, recorded per model
in the manifest. The runtime licence does not grant redistribution rights for
weights or tokenizer assets. An SPDX identifier is metadata; it does not by
itself establish those rights.

A model bundle ships its own licence record and provenance. The committed
`synthetic48-q8` model is CC0-1.0 weights and an MIT tokenizer, and its
manifest says so.

## What is published

The source archive, the release notes and `SHA256SUMS`. The repository does not
publish the manuscript, LaTeX sources, production PDFs, the `paper/` or
`submission/` trees, or the stories260K research weights. Those stay in the
research repositories.

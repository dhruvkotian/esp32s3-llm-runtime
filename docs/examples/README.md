# Machine-readable benchmark reports

Each `*_report.json` here is the JSON form of a raw UART capture in `logs/hw/`.
The raw capture stays the primary evidence: the report records the capture path
and the SHA-256 of its bytes, so a reader can check that the numbers came from
the published log rather than from a summary.

Every report carries the firmware version, the model name and hash, the board,
the architecture, the quantisation, the context, the top-k, the measured
results, the memory and cache conditions, and a correctness verdict. A report
that cannot name the firmware version or the model hash is marked
`"complete": false` and is rejected by `tools/bench_report.py` unless
`--allow-incomplete` is passed.

Regenerate a report from a capture:

    tools/model_tool.py benchmark \
        --capture logs/hw/kv_bench_v040.log \
        --model host/models/default.m8 \
        --model-name stories260k-q8 \
        --firmware 0.4.0 \
        --json docs/examples/kv_bench_report.json

Validate every committed report:

    for f in docs/examples/*_report.json; do
        tools/bench_report.py --validate "$f"
    done

The captures were made on the published v0.4.0 build, so `--firmware 0.4.0` is
passed explicitly. `host/models/default.m8` is the stories260K research model;
it is not redistributed from this repository, so the hash in these reports
identifies the model that produced the capture but the file itself is not in
the archive.

| Report | Capture | What it measures |
|---|---|---|
| `kv_bench_report.json` | `logs/hw/kv_bench_v040.log` | KV bytes, prefill, decode, reuse and reset |
| `moe_generalisation_report.json` | `logs/hw/moe_generalisation_v040.log` | Expert cache across top-k and layer masks |
| `moe_policy_report.json` | `logs/hw/moe_policy_2026-11-29.log` | Resident versus streamed policies, identical ids |
| `storage_report.json` | `logs/hw/storage_v040.log` | SD, partition and mapped flash, same payload |
| `mem_plan_report.json` | `logs/hw/mem_plan_v040.log` | Five-phase planner verdicts |
| `lifecycle_report.json` | `logs/hw/lifecycle_v040.log` | Load, switch, reset and failure steps |
| `energy_report.json` | `logs/hw/energy_2026-11-29.log` | Prefill and decode windows, energy not measured |

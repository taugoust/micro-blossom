#!/usr/bin/env python3
"""Parse an on-core bench run (one BATCH line per batch, from oncore-run.tcl).

  oncore_parse.py RUN.log MANIFEST.json OUT.json [--mhz 737]

Per batch the run fails unless: the batch is in the manifest with the right shot count; its state is done (2);
its OCM probe read back (write check); the result words are complete; and the firmware's mismatch and
status counters equal the expected-status shots of the manifest (expected_failures), with first_bad the first
of them. An expected-status shot (an accelerator status that the expected table records, e.g. status 4) is
counted, not a mismatch. Any other mismatch or status fails its batch, which is named.

Empty shots (no defects; ops == 0): the decoder returns before its first stamp, so the firmware's `pre` word
is not a measurement (it is the stamp value minus the call start, which wraps). The parser sets `pre` to 0 for
ops == 0 shots and checks the empty count against the manifest. The firmware is not changed.

Groups: all decoded shots, non-empty shots only, and the empty fraction. Timing statistics exclude the
expected-status shots (counted in expected_status). Percentiles are nearest rank (as the A72 bench).
Phase names: pre, solve, readout, prematch, materialize, reset, total; headline_solve_readout_prematch is the
A72-matching span (README section 1). Accelerator ops per decode: 64-bit window operations (p50, mean, p99, max).
"""

import argparse
import json
import math
import re
import sys

PHASES = [
    ("pre", ["pre"]),
    ("solve", ["solve"]),
    ("readout", ["readout"]),
    ("prematch", ["prematch"]),
    ("materialize", ["materialize"]),
    ("reset", ["reset"]),
    ("total", ["total"]),
    ("headline_solve_readout_prematch", ["solve", "readout", "prematch"]),
    ("matching_solve_readout", ["solve", "readout"]),
    ("decode_plus_reset", ["solve", "readout", "prematch", "materialize", "reset"]),
]

# words per shot, in the order the firmware writes them (service.c, ONCORE_R_*)
WORD_FIELDS = ["pre", "solve", "readout", "prematch", "materialize", "reset", "total", "ops"]
NO_BAD = 0xFFFFFFFF


def percentile(sorted_values, percent):
    if not sorted_values:
        return 0
    rank = max(1, math.ceil(percent * len(sorted_values) / 100))
    return sorted_values[rank - 1]


def parse_batch_line(line):
    fields = dict(re.findall(r"(\w+)=([^\s]+)", line))
    words = [int(v) for v in fields["words"].split(",")] if fields.get("words") else []
    return fields, words


def stats_of(rows, mhz):
    out = {}
    for name, parts in PHASES:
        values = sorted(sum(r[p] for p in parts) for r in rows)
        out[name] = {
            "p50_cycles": percentile(values, 50),
            "p99_cycles": percentile(values, 99),
            "max_cycles": values[-1] if values else 0,
            "p50_ns": round(percentile(values, 50) * 1000.0 / mhz),
            "p99_ns": round(percentile(values, 99) * 1000.0 / mhz),
            "max_ns": round((values[-1] if values else 0) * 1000.0 / mhz),
            "samples": len(values),
        }
    ops = sorted(r["ops"] for r in rows)
    out["accelerator_ops_per_decode"] = {
        "samples": len(ops),
        "p50": percentile(ops, 50),
        "mean": round(sum(ops) / len(ops), 3) if ops else 0,
        "p99": percentile(ops, 99),
        "max": ops[-1] if ops else 0,
    }
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("manifest")
    ap.add_argument("out")
    ap.add_argument("--mhz", type=float, default=737.0)
    args = ap.parse_args()

    with open(args.manifest) as f:
        manifest = json.load(f)
    specs = {i: b for i, b in enumerate(manifest["batches"])}
    errors = []
    rows_all = []       # decoded shots with a timing (includes empty shots), expected-status shots excluded
    expected_status = 0
    expected_status_list = []
    empty_seen = 0
    shots_seen = 0
    seen = set()
    with open(args.log) as f:
        lines = [line for line in f if line.startswith("BATCH ")]
    for line in lines:
        index = int(line.split()[1])
        fields, words = parse_batch_line(line)
        spec = specs.get(index)
        if spec is None:
            errors.append("batch %d is not in the manifest" % index)
            continue
        seen.add(index)
        shots = int(fields.get("shots", "0"))
        probe = int(fields.get("probe", "-1"))
        probe_back = int(fields.get("probe_back", "-2"))
        problems = []
        if shots != spec["shots"]:
            problems.append("returned %d shots, manifest %d" % (shots, spec["shots"]))
        if fields.get("state") != "2":
            problems.append("state %s, not done" % fields.get("state"))
        if probe != probe_back:
            problems.append("probe word did not read back (wrote %#x, read %#x): OCM write check failed"
                            % (probe, probe_back & 0xFFFFFFFF))
        exp_local = spec.get("expected_failures", [])
        mismatches = int(fields.get("mismatches", "-1"))
        status_failures = int(fields.get("status_failures", "-1"))
        first_bad = int(fields.get("first_bad", str(NO_BAD)))
        if mismatches != len(exp_local) or status_failures != len(exp_local):
            problems.append("%d mismatches and %d status failures, expected status shots %d"
                            % (mismatches, status_failures, len(exp_local)))
        elif exp_local and first_bad != exp_local[0]:
            problems.append("first bad shot %d, expected status shot %d" % (first_bad, exp_local[0]))
        elif not exp_local and first_bad != NO_BAD:
            problems.append("first bad shot %d with no expected status" % first_bad)
        if len(words) != shots * len(WORD_FIELDS):
            problems.append("%d result words, expected %d" % (len(words), shots * len(WORD_FIELDS)))
        if problems:
            errors.append("batch %d: %s" % (index, "; ".join(problems)))
            continue
        shots_seen += shots
        exp_set = set(exp_local)
        for k in range(shots):
            rec = dict(zip(WORD_FIELDS, words[k * len(WORD_FIELDS):(k + 1) * len(WORD_FIELDS)]))
            if k in exp_set:
                expected_status += 1
                st = spec["expected_statuses"][exp_local.index(k)]
                expected_status_list.append({"shot": spec["first_shot"] + k, "status": st})
                continue
            if rec["ops"] == 0:
                rec["pre"] = 0  # empty shot: no stamp was taken (see the module docstring)
                empty_seen += 1
            rec["batch"] = index
            rec["shot"] = spec["first_shot"] + k
            rows_all.append(rec)

    missing = sorted(set(specs) - seen)
    if missing:
        errors.append("batches not in the log: %s" % missing)
    expected_empty = manifest.get("empty_shots")
    empty_rows = [r for r in rows_all if r["ops"] == 0]
    if not errors and expected_empty is not None and expected_empty != empty_seen:
        errors.append("empty shots %d, manifest %d" % (empty_seen, expected_empty))
    if not errors and shots_seen != manifest["total_shots"]:
        errors.append("decoded %d shots of %d" % (shots_seen, manifest["total_shots"]))

    nonempty = [r for r in rows_all if r["ops"] != 0]
    n_all = len(rows_all)
    n_empty = len(empty_rows)
    out = {
        "mhz": args.mhz,
        "ok": not errors,
        "errors": errors,
        "shots_total": manifest["total_shots"],
        "shots_decoded": shots_seen,
        "expected_status_shots": expected_status,
        "expected_status_list": expected_status_list,
        "columns": {
            "all": {"shots": n_all, **stats_of(rows_all, args.mhz)},
            "nonempty": {"shots": len(nonempty), **stats_of(nonempty, args.mhz)},
        },
        "empty": {"shots": n_empty, "fraction": round(n_empty / n_all, 6) if n_all else 0},
    }
    with open(args.out, "w") as f:
        json.dump(out, f, indent=1)
    lines_out = []
    lines_out.append("shots total=%d decoded=%d expected_status=%d empty=%d (fraction %.4f)"
                     % (manifest["total_shots"], shots_seen, expected_status, n_empty,
                        out["empty"]["fraction"]))
    for group in ("all", "nonempty"):
        g = out["columns"][group]
        d = g["headline_solve_readout_prematch"]
        lines_out.append("[%s] n=%d decode span p50=%d p99=%d max=%d cycles (%d / %d / %d ns)"
                         % (group, g["shots"], d["p50_cycles"], d["p99_cycles"], d["max_cycles"],
                            d["p50_ns"], d["p99_ns"], d["max_ns"]))
        for name, _ in PHASES[:7]:
            s = g[name]
            lines_out.append("    %-12s p50=%d p99=%d max=%d cycles" % (name, s["p50_cycles"], s["p99_cycles"],
                                                                        s["max_cycles"]))
        o = g["accelerator_ops_per_decode"]
        lines_out.append("    accelerator ops per decode: p50=%d mean=%.3f p99=%d max=%d"
                         % (o["p50"], o["mean"], o["p99"], o["max"]))
    for line in lines_out:
        print(line)
    if expected_status_list:
        print("refused decodes (expected status, counted, not timed, not mismatches): " + ", ".join(
            "shot %d status %d" % (e["shot"], e["status"]) for e in expected_status_list))
    for e in errors:
        print("ERROR " + e)
    if errors:
        sys.exit(1)
    print("PASS byte-exact in every batch (expected-status shots counted), probe read back in every batch")


if __name__ == "__main__":
    main()

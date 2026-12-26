#!/usr/bin/env python3
"""Parse an on-core bench run (one BATCH line per batch, from oncore-run.tcl).

  oncore_parse.py RUN.log MANIFEST.json OUT.json [--mhz 737] [--classify CLASS.json]

Byte-exact mode (no --classify): per batch the run fails unless: the batch is in the manifest with the right shot
count; its state is done (2); its OCM probe read back (write check); the result words are complete; and the
firmware's mismatch and status counters equal the expected-status shots of the manifest (expected_failures), with
first_bad the first of them. An expected-status shot (an accelerator status that the expected table records, e.g.
status 4) is counted, not a mismatch. Any other mismatch or status fails its batch, which is named.

Classified mode (--classify CLASS.json, the output of oncore_mismatch.py on the same run): a mismatch is accepted
when it is classified TIE (a valid syndrome matching at the fusion minimum weight, not the reference's edges) or it
is an expected-status shot with the expected status. The run fails unless: every mismatch the firmware counted is
in the log (a batch with more than 64 mismatches fails: the log keeps 64); the status failures equal the
expected-status shots; first_bad is the first logged mismatch; and every logged mismatch is one of those two.
Any INVALID, WEIGHT_ABOVE, WEIGHT_BELOW, SAME_AS_MODEL, TRUNCATED or EDGE_COUNT shot fails its batch, which is named.
The output reports the tie count as "validated: exact or minimum-weight tie (N ties)".

Empty shots (no defects; ops == 0): the decoder returns before its first stamp, so the firmware's `pre` word
is not a measurement (it is the stamp value minus the call start, which wraps). The parser sets `pre` to 0 for
ops == 0 shots and checks the empty count against the manifest. The firmware is not changed.

Groups: all decoded shots, non-empty shots only, and the empty fraction. Timing statistics exclude the
expected-status shots (counted in expected_status). Percentiles are nearest rank (as the A72 bench).
Phase names: pre, solve, readout, prematch, materialize, reset, total; headline_solve_readout_prematch is the
A72-matching span (README section 1). Accelerator ops per decode: 64-bit window operations (p50, mean, p99, max).
"""

import argparse
import collections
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
# the host's fill pattern of an unwritten record (see the batch check of unwritten records)
UNWRITTEN_RECORD = [0xFFFFFFFF, 15] * (len(WORD_FIELDS) // 2)
LOG_CAPACITY = 64  # ONCORE_LOG_ENTRIES in service.c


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


def check_classified_batch(index, spec, mismatches, status_failures, first_bad, rows, exp_local):
    """Problems of one batch in classified mode, the number of tie shots, and the classes seen."""
    problems = []
    first = spec["first_shot"]
    logged = len(rows)
    if mismatches != logged:
        if logged == LOG_CAPACITY and mismatches > logged:
            problems.append("%d mismatches, log holds %d: more than %d mismatches, the rest are not classified"
                            % (mismatches, logged, LOG_CAPACITY))
        else:
            problems.append("%d mismatches, %d logged: mismatches missing from the log" % (mismatches, logged))
    if status_failures != len(exp_local):
        problems.append("%d status failures, expected status shots %d" % (status_failures, len(exp_local)))
    if logged:
        first_logged = min(r["shot"] for r in rows) - first
        if first_bad != first_logged:
            problems.append("first bad shot %d, first logged mismatch %d" % (first_bad, first_logged))
    elif first_bad != NO_BAD:
        problems.append("first bad shot %d with no mismatch" % first_bad)
    expected = {k: spec["expected_statuses"][i] for i, k in enumerate(exp_local)}
    ties = 0
    refused = 0
    classes = collections.Counter()
    for r in rows:
        classes[r["class"]] += 1
        local = r["shot"] - first
        if local in expected:
            if r["class"] == "STATUS" and r["status"] == expected[local]:
                refused += 1
            else:
                problems.append("shot %d: expected status %d, got class %s status %d"
                                % (r["shot"], expected[local], r["class"], r["status"]))
        elif r["class"] == "TIE":
            ties += 1
        else:
            problems.append("shot %d: class %s (not a valid minimum-weight tie)" % (r["shot"], r["class"]))
    return problems, ties, refused, classes


def main_single():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("manifest")
    ap.add_argument("out")
    ap.add_argument("--mhz", type=float, default=737.0)
    ap.add_argument("--classify", default="", help="classification JSON from oncore_mismatch.py for this run")
    args = ap.parse_args()

    with open(args.manifest) as f:
        manifest = json.load(f)
    specs = {i: b for i, b in enumerate(manifest["batches"])}
    classified = None
    if args.classify:
        with open(args.classify) as f:
            report = json.load(f)
        classified = collections.defaultdict(list)
        for row in report["shots"]:
            classified[row["batch"]].append(row)
    errors = []
    rows_all = []       # decoded shots with a timing (includes empty shots), expected-status shots excluded
    expected_status = 0
    expected_status_list = []
    empty_seen = 0
    shots_seen = 0
    seen = set()
    ties_total = 0
    refused_logged = 0
    classes_total = collections.Counter()
    mismatches_total = 0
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
        mismatches_total += max(mismatches, 0)
        if classified is None:
            if mismatches != len(exp_local) or status_failures != len(exp_local):
                problems.append("%d mismatches and %d status failures, expected status shots %d"
                                % (mismatches, status_failures, len(exp_local)))
            elif exp_local and first_bad != exp_local[0]:
                problems.append("first bad shot %d, expected status shot %d" % (first_bad, exp_local[0]))
            elif not exp_local and first_bad != NO_BAD:
                problems.append("first bad shot %d with no expected status" % first_bad)
        else:
            rows = classified.get(index, [])
            cls_problems, ties, refused, classes = check_classified_batch(
                index, spec, mismatches, status_failures, first_bad, rows, exp_local)
            problems.extend(cls_problems)
            ties_total += ties
            refused_logged += refused
            classes_total.update(classes)
        if len(words) != shots * len(WORD_FIELDS):
            problems.append("%d result words, expected %d" % (len(words), shots * len(WORD_FIELDS)))
        else:
            # A record the core never wrote still holds the host's fill pattern. The firmware reports no decoded count, so
            # the decoded shots are the records that were written: they must be all the batch's shots (expected-status
            # shots excepted: their records are not timed).
            width = len(WORD_FIELDS)
            unwritten = [k for k in range(shots)
                         if k not in set(exp_local) and words[k * width:(k + 1) * width] == UNWRITTEN_RECORD]
            if unwritten:
                problems.append("%d of %d shots not decoded (records unwritten, first shot %d): the core did not run "
                                "this batch" % (len(unwritten), shots, unwritten[0]))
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
    if classified is not None:
        stray = sorted(b for b in classified if b not in seen)
        if stray:
            errors.append("classified shots in batches not in the log: %s" % stray)
    expected_empty = manifest.get("empty_shots")
    empty_rows = [r for r in rows_all if r["ops"] == 0]
    if not errors and expected_empty is not None and expected_empty != empty_seen:
        errors.append("empty shots %d, manifest %d" % (empty_seen, expected_empty))
    if not errors and shots_seen != manifest["total_shots"]:
        errors.append("decoded %d shots of %d" % (shots_seen, manifest["total_shots"]))

    nonempty = [r for r in rows_all if r["ops"] != 0]
    n_all = len(rows_all)
    n_empty = len(empty_rows)
    validation = None
    if classified is not None:
        validation = {
            "mode": "classified",
            "classification": args.classify,
            "label": "validated: exact or minimum-weight tie (%d ties)" % ties_total,
            "ties": ties_total,
            "mismatches_counted": mismatches_total,
            "logged_classes": dict(classes_total),
            "refused_logged": refused_logged,
        }
    out = {
        "mhz": args.mhz,
        "ok": not errors,
        "errors": errors,
        "shots_total": manifest["total_shots"],
        "shots_decoded": shots_seen,
        "expected_status_shots": expected_status,
        "expected_status_list": expected_status_list,
        "validation": validation,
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
    if validation is not None:
        print(validation["label"] if not errors else "NOT validated: %d ties before the errors below" % ties_total)
        print("  mismatches counted by the firmware: %d; logged classes: %s"
              % (mismatches_total, ", ".join("%s=%d" % kv for kv in sorted(classes_total.items())) or "none"))
    for e in errors:
        print("ERROR " + e)
    if errors:
        sys.exit(1)
    if validation is not None:
        print("PASS every mismatch is a minimum-weight tie (%d) or an expected-status shot (%d); "
              "no unclassified or missing mismatch" % (ties_total, refused_logged))
    else:
        print("PASS byte-exact in every batch (expected-status shots counted), probe read back in every batch")


def split_by_lever(lines):
    """Lever-tagged runs: map each BATCH index to (manifest batch, lever), and rewrite each lever's BATCH and LOG lines
    to the manifest batch index, so that each lever is one run in the single-lever format."""
    where = {}
    for line in lines:
        if line.startswith("BATCH "):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", line))
            index = int(line.split()[1])
            where[index] = (int(fields.get("batch", index)), int(fields.get("lever", 0)))
    levers = sorted({lever for _, lever in where.values()})
    per_lever = {}
    for lever in levers:
        out = []
        for line in lines:
            if line.startswith("BATCH ") or line.startswith("LOG "):
                tag, index_text, rest = line.split(" ", 2)
                batch, line_lever = where.get(int(index_text), (None, None))
                if line_lever != lever:
                    continue
                line = "%s %d %s" % (tag, batch, rest)
            out.append(line)
        per_lever[lever] = out
    return levers, per_lever


def main():
    """One lever: the single-lever parse. Several levers in one run: each lever is parsed on its own (same checks, and
    the classification, when given, applies to a single-lever run only) and the run passes only if every lever does."""
    import os
    import subprocess
    import tempfile

    with open(sys.argv[1]) as f:
        lines = [line for line in f if line.startswith(("BATCH ", "LOG "))]
    levers, per_lever = split_by_lever(lines)
    if len(levers) <= 1:
        return main_single()
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("manifest")
    ap.add_argument("out")
    ap.add_argument("--mhz", type=float, default=737.0)
    ap.add_argument("--classify", default="")
    args = ap.parse_args()
    if args.classify:
        sys.exit("--classify is for a single-lever run (the classification keys batches by their BATCH index)")
    combined = {"levers": levers, "ok": True, "by_lever": {}}
    failed = []
    with tempfile.TemporaryDirectory() as tmp:
        for lever in levers:
            log_path = os.path.join(tmp, "lever%d.log" % lever)
            out_path = os.path.join(tmp, "lever%d.json" % lever)
            with open(log_path, "w") as f:
                f.writelines(per_lever[lever])
            proc = subprocess.run(
                [sys.executable, "-I", os.path.abspath(__file__), log_path, args.manifest, out_path, "--mhz", str(args.mhz)],
                capture_output=True, text=True)
            print("lever %d" % lever)
            print(proc.stdout.rstrip())
            if proc.stderr.strip():
                print(proc.stderr.rstrip(), file=sys.stderr)
            if proc.returncode != 0:
                failed.append(lever)
                combined["ok"] = False
            with open(out_path) as f:
                combined["by_lever"][str(lever)] = json.load(f)
    with open(args.out, "w") as f:
        json.dump(combined, f, indent=1)
    if failed:
        print("ERROR levers failing: %s" % failed)
        sys.exit(1)
    print("PASS byte-exact in every batch of every lever (levers %s)" % levers)


if __name__ == "__main__":
    main()

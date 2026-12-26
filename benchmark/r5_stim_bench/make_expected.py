#!/usr/bin/env python3
"""Expected outputs for a Stim set (made by make_stim_sets.py), in the two formats the benches use.

For every shot the set's defects are decoded by two independent solvers:
  reference   microblossom_a72_reference expected: serial fusion-blossom minimum-weight matching;
              writes expected.txt (the A72 harness format, same as r5-vs-a72/a72-d9 sets/r5d9).
  hosted      the R5 service's own code on the host: the d9 offloading service.c and Rust decoder
              with the software accelerator (circuit_hosted_harness.c, the model the R5 golden
              records came from). Its correction edges and operations are the R5 expected output.

Checks per shot (any failure stops the run, nothing is written to the set):
  status 0, magic, class, schema, padding, graph identity 9582b1c0...,
  edges ascending and in range, the correction's syndrome equals the defects,
  the correction weight equals the fusion-blossom minimum (expected.txt matching_weight).

Outputs in SET/:
  expected.txt          A72 format (written by the reference run)
  expected.bin          u32 shot count; per shot u32 correction weight, u32 CRC32 of the correction
                        payload (u16 edge count, then u16 edge indices, little-endian; zlib CRC32)
  expected-summary.json
Work files (requests, selftest) go to WORK/. The hosted model runs in --jobs shards in parallel.

Usage: make_expected.py --set SET --reference BIN --hosted BIN --work WORK [--golden GOLDEN.json] [--jobs N]
  --golden: first run the six golden cases of a session golden (request and response must be
  byte-identical to the golden), so the hosted model is shown to be the golden's model.
"""
import argparse
import collections
import concurrent.futures
import json
import pathlib
import re
import struct
import subprocess
import sys
import zlib

import numpy as np

import r5_records as r5


def load_graph_edges(path):
    graph = json.loads(pathlib.Path(path).read_bytes())
    if graph["vertex_num"] != 433:
        raise SystemExit("graph vertex count differs")
    virtual = set(graph["virtual_vertices"])
    edges = [(e["l"], e["r"], e["w"]) for e in graph["weighted_edges"]]
    return edges, virtual


def syndrome_of(edges, virtual, correction):
    s = set()
    for e in correction:
        left, right, _ = edges[e]
        for v in (left, right):
            if v not in virtual:
                s ^= {v}
    return sorted(s)


def read_cases(path):
    words = np.frombuffer(pathlib.Path(path).read_bytes(), dtype="<u4")
    cases, cur = [], []
    for w in words.tolist():
        if w == 0xFFFFFFFF:
            cases.append(cur)
            cur = []
        else:
            cur.append(w)
    if cur:
        raise SystemExit(f"{path}: last shot has no terminator")
    return cases


def read_expected(path):
    rows = []
    pat = re.compile(r"^index=(\d+) defects=(\S+) matching_weight=(\d+) correction_weight=(\d+)$")
    for line in pathlib.Path(path).read_text().splitlines():
        m = pat.match(line)
        if not m:
            raise SystemExit(f"{path}: unexpected line {line!r}")
        rows.append((int(m.group(1)), m.group(2), int(m.group(3)), int(m.group(4))))
    return rows


def run_hosted(hosted, requests_path, on_shot):
    """Calls on_shot(case id, response bytes) for every CASE line of the hosted model's stdout."""
    with open(requests_path, "rb") as stdin:
        proc = subprocess.Popen([hosted], stdin=stdin, stdout=subprocess.PIPE, text=True)
        pending = None
        for line in proc.stdout:
            line = line.rstrip("\n")
            if line.startswith("CASE "):
                _, cid, hx = line.split(" ", 2)
                pending = (cid, bytes.fromhex(hx))
            elif line.startswith("DECODE "):
                cid = line.split(" ", 2)[1]
                if pending is None or pending[0] != cid:
                    raise SystemExit(f"DECODE {cid} without its CASE line")
                on_shot(cid, pending[1])
                pending = None
        if proc.wait() != 0:
            raise SystemExit(f"hosted model exited {proc.returncode}")


def check_shot(k, resp, defects, expected_row, edges, virtual, weights):
    """Returns the per-shot record, or raises ValueError naming the failed check.

    Status 4 (MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE) is a decoder capacity refusal, not a
    fault: the record is valid and carries no correction, so the shot is recorded as incomplete.
    """
    rec = r5.parse_response(resp)
    if not rec["magic_ok"] or rec["class"] != r5.CLASS_CORRECTION or rec["schema"] != r5.SCHEMA_RESULT:
        raise ValueError("record header")
    if rec["graph_sha256"] != r5.GRAPH_SHA256 or not rec["padding_zero"]:
        raise ValueError("graph identity or padding")
    if rec["status"] == r5.STATUS_ACCELERATOR_INCOMPLETE:
        if rec["edges"]:
            raise ValueError("status 4 with a correction")
        return {"incomplete": True, "status": rec["status"], "weight": None, "crc": None,
                "ops": rec["operations"], "edges": 0}
    if rec["status"] != 0:
        raise ValueError(f"status {rec['status']}")
    corr = rec["edges"]
    if any(e >= len(edges) for e in corr) or any(b <= a for a, b in zip(corr, corr[1:])):
        raise ValueError("edges not ascending and in range")
    if syndrome_of(edges, virtual, corr) != sorted(defects):
        raise ValueError("syndrome of the correction differs from the defects")
    weight = sum(weights[e] for e in corr)
    _, _, want_match, want_corr = expected_row
    if weight != want_match or weight != want_corr:
        raise ValueError(f"weight {weight} != fusion-blossom {want_match}")
    return {
        "incomplete": False,
        "status": 0,
        "weight": weight,
        "crc": zlib.crc32(r5.correction_payload(corr)) & 0xFFFFFFFF,
        "ops": rec["operations"],
        "edges": len(corr),
    }


def golden_selftest(golden_path, hosted, work):
    golden = json.loads(pathlib.Path(golden_path).read_text())
    if golden["graph_sha"] != r5.GRAPH_SHA256:
        raise SystemExit("golden graph sha differs")
    req_path = work / "selftest-requests.txt"
    with open(req_path, "w") as f:
        for c in golden["cases"]:
            req = r5.build_request(c["defects"]).hex()
            if req != c["request_hex"]:
                raise SystemExit(f"request of {c['id']} differs from the golden")
            f.write(f"{c['id']} {req}\n")
    seen = {}
    run_hosted(hosted, req_path, lambda cid, resp: seen.__setitem__(cid, resp.hex()))
    for c in golden["cases"]:
        if seen.get(c["id"]) != c["response_hex"]:
            raise SystemExit(f"golden case {c['id']}: hosted response differs from the golden")
    print(f"SELFTEST golden {golden_path} cases={len(golden['cases'])} requests and responses byte-identical")


def decode_shard(hosted, shard_path, first, expected, cases, edges, virtual, weights):
    """Runs the hosted model on one shard; returns {shot index: record} and failure counts."""
    out, failures = {}, collections.Counter()

    def on_shot(cid, resp):
        k = int(cid[1:])
        try:
            out[k] = check_shot(k, resp, cases[k], expected[k], edges, virtual, weights)
        except ValueError as exc:
            failures[str(exc)] += 1

    run_hosted(hosted, shard_path, on_shot)
    return out, failures


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--set", required=True, type=pathlib.Path)
    ap.add_argument("--reference", required=True)
    ap.add_argument("--hosted", required=True)
    ap.add_argument("--work", required=True, type=pathlib.Path)
    ap.add_argument("--golden")
    ap.add_argument("--jobs", type=int, default=8)
    a = ap.parse_args(argv)
    a.work.mkdir(parents=True, exist_ok=True)

    if a.golden:
        golden_selftest(a.golden, a.hosted, a.work)

    cases = read_cases(a.set / "cases.defects")
    edges, virtual = load_graph_edges(a.set / "graph.json")
    weights = [w for _, _, w in edges]
    subprocess.run([a.reference, "expected", str(a.set / "graph.json"), str(a.set / "cases.defects"),
                    str(a.set / "expected.txt")], check=True)
    expected = read_expected(a.set / "expected.txt")
    if len(expected) != len(cases):
        raise SystemExit("expected.txt has a different number of shots")

    # contiguous shards, one request file each
    n = len(cases)
    jobs = max(1, min(a.jobs, n))
    bounds = [round(i * n / jobs) for i in range(jobs + 1)]
    shard_paths = []
    for s in range(jobs):
        path = a.work / f"requests-{s:02d}.txt"
        with open(path, "w") as f:
            for k in range(bounds[s], bounds[s + 1]):
                f.write(f"s{k:06d} {r5.build_request(cases[k]).hex()}\n")
        shard_paths.append(path)

    results = {}
    failures = collections.Counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [pool.submit(decode_shard, a.hosted, shard_paths[s], bounds[s], expected, cases, edges,
                               virtual, weights) for s in range(jobs)]
        for fut in futures:
            out, fails = fut.result()
            results.update(out)
            failures.update(fails)

    failed = n - len(results)
    if failed:
        raise SystemExit(f"{failed} of {n} shots failed the hosted checks: {dict(failures)}")
    incomplete = sorted(k for k in range(n) if results[k]["incomplete"])
    complete = [results[k] for k in range(n) if not results[k]["incomplete"]]
    if any(r["crc"] == r5.INCOMPLETE_CRC for r in complete):
        raise SystemExit("a correction CRC equals the incomplete marker; change the marker")

    blob = bytearray(struct.pack("<I", n))
    for k in range(n):
        r = results[k]
        if r["incomplete"]:
            blob += struct.pack("<II", expected[k][2], r5.INCOMPLETE_CRC)
        else:
            blob += struct.pack("<II", r["weight"], r["crc"])
    (a.set / "expected.bin").write_bytes(bytes(blob))

    ops = np.array([results[k]["ops"] for k in range(n) if not results[k]["incomplete"]])
    edge_counts = np.array([r["edges"] for r in complete])
    weight_arr = np.array([r["weight"] for r in complete])
    summary = {
        "shots": n,
        "reference_expected_txt": "A72 format, serial fusion-blossom (microblossom_a72_reference expected)",
        "r5_model": "hosted d9 offloading service (service.c + Rust decoder, software accelerator)",
        "shots_complete": len(complete),
        "shots_incomplete_status4": len(incomplete),
        "incomplete_shots": [{"shot": k, "defects": len(cases[k]), "fusion_weight": expected[k][2]}
                             for k in incomplete],
        "incomplete_marker": "expected.bin crc field 0xffffffff: status 4 (ACCELERATOR_INCOMPLETE), no correction",
        "complete_shots_passing_all_checks": len(complete),
        "weight_equal_to_fusion_blossom": len(complete),
        "correction_syndrome_equal": len(complete),
        "operations": {"mean": float(ops.mean()), "p50": float(np.percentile(ops, 50)),
                       "p99": float(np.percentile(ops, 99)), "max": int(ops.max())},
        "correction_edges": {"mean": float(edge_counts.mean()), "max": int(edge_counts.max())},
        "weight": {"mean": float(weight_arr.mean()), "max": int(weight_arr.max())},
    }
    (a.set / "expected-summary.json").write_text(json.dumps(summary, indent=1) + "\n")
    print(f"EXPECTED set={a.set} shots={n} complete={len(complete)} incomplete_status4={len(incomplete)} "
          f"ops_mean={summary['operations']['mean']:.2f} "
          f"ops_max={summary['operations']['max']} edges_max={summary['correction_edges']['max']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

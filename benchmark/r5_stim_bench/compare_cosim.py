#!/usr/bin/env python3
"""Cross-check of Stim shots against the offloading RTL co-simulation (rtl-cosim flake).

The co-simulation decodes the golden corpus (6 cases), then the shots of the cases file in order
(decodes.jsonl rows with kind "stim"). This script takes the first N shots of each set in the same
order and checks, per shot:
  RTL vs hosted R5 model: the same correction edges and the same operations count (both computed here,
                          the hosted model by re-running it on the same request);
  RTL vs expected.bin:    the RTL correction weight and CRC32 equal the set's expected.bin entry;
  RTL vs reference:       the RTL correction's weight equals the serial minimum the harness computed
                          and the set's expected.txt matching_weight;
  RTL status 0, match true (the harness's own check: syndrome, weight, pre-matching readout).

Usage: compare_cosim.py --decodes decodes.jsonl --set P=SET_DIR [--set P=SET_DIR ...]
                        --shots N --hosted BIN --work WORK [--jobs 8]
  --set labels are the shot-order blocks of the cases file (first the first set, then the second).
"""
import argparse
import collections
import json
import pathlib
import struct
import sys
import zlib

import make_expected as me
import r5_records as r5


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--decodes", required=True, type=pathlib.Path)
    ap.add_argument("--set", action="append", required=True, help="LABEL=SET_DIR, in cases-file order")
    ap.add_argument("--shots", type=int, required=True)
    ap.add_argument("--hosted", required=True)
    ap.add_argument("--work", required=True, type=pathlib.Path)
    ap.add_argument("--jobs", type=int, default=8)
    a = ap.parse_args(argv)
    a.work.mkdir(parents=True, exist_ok=True)

    blocks = []
    for item in a.set:
        label, path = item.split("=", 1)
        set_dir = pathlib.Path(path)
        cases = me.read_cases(set_dir / "cases.defects")[: a.shots]
        blob = (set_dir / "expected.bin").read_bytes()
        n_exp = struct.unpack_from("<I", blob, 0)[0]
        exp = [struct.unpack_from("<II", blob, 4 + 8 * k) for k in range(n_exp)]
        exp_txt = me.read_expected(set_dir / "expected.txt")
        blocks.append((label, set_dir, cases, exp, exp_txt))
    edges, virtual = me.load_graph_edges(blocks[0][1] / "graph.json")
    weights = [w for _, _, w in edges]

    rtl = {}
    stim_rows = []
    with a.decodes.open() as f:
        for line in f:
            row = json.loads(line)
            if row.get("kind") == "stim":
                stim_rows.append(row)
    expected_rows = sum(len(c) for _, _, c, _, _ in blocks)
    if len(stim_rows) != expected_rows:
        raise SystemExit(f"{len(stim_rows)} stim decodes for {expected_rows} shots")

    # hosted model on the same requests (shot order: block by block)
    shots = []
    for label, set_dir, cases, exp, exp_txt in blocks:
        for k, defects in enumerate(cases):
            shots.append((label, k, defects))
    jobs = max(1, min(a.jobs, len(shots)))
    bounds = [round(i * len(shots) / jobs) for i in range(jobs + 1)]
    paths = []
    for s in range(jobs):
        path = a.work / f"cosim-requests-{s:02d}.txt"
        with open(path, "w") as f:
            for idx in range(bounds[s], bounds[s + 1]):
                f.write(f"c{idx:06d} {r5.build_request(shots[idx][2]).hex()}\n")
        paths.append(path)
    hosted = {}
    import concurrent.futures
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = []
        for path in paths:
            def run(path=path):
                local = {}
                me.run_hosted(a.hosted, path, lambda cid, resp: local.__setitem__(int(cid[1:]), resp))
                return local
            futures.append(pool.submit(run))
        for fut in futures:
            hosted.update(fut.result())

    counts = collections.Counter()
    per_block = collections.defaultdict(collections.Counter)
    for idx, (label, k, defects) in enumerate(shots):
        row = stim_rows[idx]
        set_exp = next(b for b in blocks if b[0] == label)
        _, _, _, exp, exp_txt = set_exp
        rtl_edges = row["corrections"]
        rtl_ops = row["operations"]
        h = r5.parse_response(hosted[idx])
        ok = True
        reasons = []
        if row["status"] != 0 or not row["match"]:
            ok = False; reasons.append("rtl status/match")
        if row["defects"] != sorted(defects):
            ok = False; reasons.append("rtl defects")
        if rtl_edges != h["edges"]:
            ok = False; reasons.append("rtl edges != hosted")
        if rtl_ops != h["operations"]:
            ok = False; reasons.append("rtl operations != hosted")
        weight = sum(weights[e] for e in rtl_edges)
        if weight != row["serial_weight"] or weight != exp_txt[k][2]:
            ok = False; reasons.append("weight")
        crc = zlib.crc32(r5.correction_payload(rtl_edges)) & 0xFFFFFFFF
        if (weight, crc) != exp[k]:
            ok = False; reasons.append("expected.bin entry")
        counts["shots"] += 1
        per_block[label]["shots"] += 1
        if ok:
            counts["pass"] += 1
            per_block[label]["pass"] += 1
        else:
            counts["fail"] += 1
            per_block[label]["fail"] += 1
            if counts["fail"] <= 10:
                print(f"COSIM_FAIL {label} shot={k} {reasons}")
    for label in per_block:
        c = per_block[label]
        print(f"COSIM_COMPARE {label} shots={c['shots']} pass={c['pass']} fail={c['fail']}")
    print(f"COSIM_COMPARE_TOTAL shots={counts['shots']} pass={counts['pass']} fail={counts['fail']}")
    return 0 if counts["fail"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

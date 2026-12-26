#!/usr/bin/env python3
"""Per-shot report of RTL co-simulation decodes for chosen shots of a set.

The co-simulation's cases file lists the chosen shots in the order given by --indices; decodes.jsonl
has one kind "stim" row per shot, in that order. For every shot this writes the RTL correction, its
weight and CRC32 in expected.bin's format, and whether they equal the set's expected.bin entry, the
fusion-blossom minimum (expected.txt) and the hosted R5 model (edges and operations).

Usage: probe_cosim.py --decodes decodes.jsonl --set SET --indices 157,1227,... --hosted BIN --work WORK --out FILE
"""
import argparse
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
    ap.add_argument("--set", required=True, type=pathlib.Path)
    ap.add_argument("--indices", required=True)
    ap.add_argument("--hosted", required=True)
    ap.add_argument("--work", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--rows", default="", help="stim-row numbers (0-based, file order) of --indices; default 0..N-1")
    ap.add_argument("--repro", type=pathlib.Path, help="rose repro JSON (r5_edges, plain_model_edges per shot)")
    ap.add_argument("--repro-map", default="", help="GLOBAL:REPRO_SHOT pairs, e.g. 157:6,1227:7")
    a = ap.parse_args(argv)
    a.work.mkdir(parents=True, exist_ok=True)

    indices = [int(x) for x in a.indices.split(",")]
    cases = me.read_cases(a.set / "cases.defects")
    raw = (a.set / "expected.bin").read_bytes()
    exp_bin = [struct.unpack_from("<II", raw, 4 + 8 * k) for k in range(struct.unpack_from("<I", raw, 0)[0])]
    exp_txt = me.read_expected(a.set / "expected.txt")
    edges, virtual = me.load_graph_edges(a.set / "graph.json")
    weights = [w for _, _, w in edges]

    stim_all = [json.loads(line) for line in a.decodes.open() if json.loads(line).get("kind") == "stim"]
    rows = [int(x) for x in a.rows.split(",")] if a.rows else list(range(len(indices)))
    if len(rows) != len(indices) or max(rows) >= len(stim_all):
        raise SystemExit(f"{len(stim_all)} stim decodes; {len(rows)} rows for {len(indices)} shots")
    stim = [stim_all[r] for r in rows]

    req = a.work / "probe-requests.txt"
    with open(req, "w") as f:
        for k in indices:
            f.write(f"p{k:06d} {r5.build_request(cases[k]).hex()}\n")
    hosted = {}
    me.run_hosted(a.hosted, req, lambda cid, resp: hosted.__setitem__(int(cid[1:]), resp))

    shots = []
    for row, k in zip(stim, indices):
        rtl_edges = row["corrections"]
        rtl_weight = sum(weights[e] for e in rtl_edges)
        rtl_crc = zlib.crc32(r5.correction_payload(rtl_edges)) & 0xFFFFFFFF
        h = r5.parse_response(hosted[k])
        shots.append({
            "shot": k,
            "defects": len(cases[k]),
            "rtl": {
                "status": row["status"],
                "match": row["match"],
                "edges": rtl_edges,
                "weight": rtl_weight,
                "crc32": rtl_crc,
                "operations": row["operations"],
            },
            "expected_bin": {"weight": exp_bin[k][0], "crc32": exp_bin[k][1]},
            "fusion_minimum": exp_txt[k][2],
            "hosted": {"edges": h["edges"], "operations": h["operations"], "weight": sum(weights[e] for e in h["edges"])},
            "rtl_equals_expected_bin": (rtl_weight, rtl_crc) == exp_bin[k],
            "rtl_weight_equals_fusion": rtl_weight == exp_txt[k][2],
            "rtl_edges_equal_hosted": rtl_edges == h["edges"],
            "rtl_operations_equal_hosted": row["operations"] == h["operations"],
            "rtl_syndrome_equal": me.syndrome_of(edges, virtual, rtl_edges) == sorted(cases[k]),
        })
    if a.repro:
        repro = {r["shot"]: r for r in json.loads(a.repro.read_text())["shots"]}
        pairs = dict((int(g), int(r)) for g, r in (x.split(":") for x in a.repro_map.split(",") if x))
        for s_ in shots:
            r_id = pairs.get(s_["shot"])
            if r_id is None or r_id not in repro:
                continue
            rr = repro[r_id]
            s_["repro"] = {"repro_shot": r_id, "r5_edges": rr["r5_edges"], "plain_model_edges": rr["plain_model_edges"],
                           "offloading_model_edges": rr["offloading_model_edges"]}
            s_["rtl_equals_r5_edges"] = s_["rtl"]["edges"] == rr["r5_edges"]
            s_["rtl_equals_plain_model_edges"] = s_["rtl"]["edges"] == rr["plain_model_edges"]
            s_["rtl_equals_offloading_model_edges"] = s_["rtl"]["edges"] == rr["offloading_model_edges"]
    report = {"set": str(a.set), "decodes": str(a.decodes), "shots": shots}
    a.out.write_text(json.dumps(report, indent=1) + "\n")
    for s in shots:
        print(f"PROBE shot={s['shot']} rtl_w={s['rtl']['weight']} fusion={s['fusion_minimum']} "
              f"expected_bin={s['rtl_equals_expected_bin']} edges_eq_hosted={s['rtl_edges_equal_hosted']} "
              f"ops rtl={s['rtl']['operations']} hosted={s['hosted']['operations']} status={s['rtl']['status']}"
              + (f" rtl==r5:{s['rtl_equals_r5_edges']} rtl==plain:{s['rtl_equals_plain_model_edges']} "
                 f"rtl==offloading:{s['rtl_equals_offloading_model_edges']}" if "repro" in s else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())

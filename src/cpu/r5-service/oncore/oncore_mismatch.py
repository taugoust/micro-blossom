#!/usr/bin/env python3
"""Classify the mismatches of an on-core run from its LOG lines (service.c oncore_log).

  oncore_mismatch.py RUN.log MANIFEST.json SET_DIR --plain MODEL_PLAIN.bin [--offloading MODEL_OFF.bin] [--out OUT.json]

For each logged mismatch (batch, local shot), the R5's correction is checked against:
  - the syndrome: the correction's edges, as parity of endpoints (virtual vertices excluded), reproduce the
    shot's defects;
  - the fusion-blossom minimum (expected.txt correction_weight), and the weight of the R5 correction (graph.json
    edge weights, `w`);
  - the hosted plain model's correction and the hosted offloading model's correction (equal or not).
Class per shot:
  INVALID        the correction does not reproduce the syndrome;
  WEIGHT_ABOVE   a valid correction heavier than the minimum;
  TIE            a valid minimum-weight correction that differs from the plain model's (an alternative minimum);
  STATUS         a non-OK decode status (the R5 reports status counts; a LOG line carries the status);
  SAME_AS_MODEL  the R5 correction equals the plain model's but its CRC differs (a CRC or encoding fault: investigate).
The defects come from shots.bin; the edges from the LOG line (up to 32 per shot; the count is checked).
"""

import argparse
import json
import os
import re
import struct
import sys


def read_model(path):
    with open(path, "rb") as f:
        d = f.read()
    out = []
    off = 0
    while off < len(d):
        status, count = struct.unpack_from("<HH", d, off)
        off += 4
        edges = list(struct.unpack_from("<%dH" % count, d, off)) if count else []
        off += 2 * count
        out.append((status, edges))
    return out


def read_defects(path, index):
    with open(path, "rb") as f:
        d = f.read()
    off = 4
    for _ in range(index):
        n = struct.unpack_from("<H", d, off)[0]
        off += (2 + 2 * n + 3) & ~3
    n = struct.unpack_from("<H", d, off)[0]
    return list(struct.unpack_from("<%dH" % n, d, off + 2))


def parse_log_line(line):
    m = re.match(r"LOG (\d+) count=(\d+) words=(.*)$", line.strip())
    if not m:
        return None
    batch, count = int(m.group(1)), int(m.group(2))
    words = [int(v) for v in m.group(3).split(",")]
    entries = []
    for k in range(count):
        w = words[21 * k: 21 * (k + 1)]
        shot, crc, edge_count, status, ops = w[0:5]
        packed = w[5:21]
        edges = []
        for word in packed:
            edges.append(word & 0xFFFF)
            edges.append(word >> 16)
        entries.append({"local": shot, "crc": crc, "edge_count": edge_count, "status": status,
                        "operations": ops, "edges": edges[: min(edge_count, 32)]})
    return batch, entries


def syndrome_ok(edges, defects, graph):
    virt = set(graph["virtual_vertices"])
    parity = {}
    for e in edges:
        ed = graph["weighted_edges"][e]
        for v in (ed["l"], ed["r"]):
            if v not in virt:
                parity[v] = parity.get(v, 0) ^ 1
    return {v for v, p in parity.items() if p} == set(defects)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("manifest")
    ap.add_argument("set_dir")
    ap.add_argument("--plain", required=True)
    ap.add_argument("--offloading")
    ap.add_argument("--out", default="")
    args = ap.parse_args()

    with open(args.manifest) as f:
        manifest = json.load(f)
    with open(os.path.join(args.set_dir, "graph.json")) as f:
        graph = json.load(f)
    fusion = {}
    with open(os.path.join(args.set_dir, "expected.txt")) as f:
        for line in f:
            p = dict(x.split("=", 1) for x in line.split() if "=" in x)
            fusion[int(p["index"])] = int(p["correction_weight"])
    weights = [e["w"] for e in graph["weighted_edges"]]
    plain = read_model(args.plain)
    off = read_model(args.offloading) if args.offloading else None
    defects_path = os.path.join(args.set_dir, "shots.bin")
    specs = {i: b for i, b in enumerate(manifest["batches"])}

    rows = []
    with open(args.log) as f:
        for line in f:
            if not line.startswith("LOG "):
                continue
            parsed = parse_log_line(line)
            if parsed is None:
                continue
            batch, entries = parsed
            first = specs[batch]["first_shot"]
            for e in entries:
                shot = first + e["local"]
                defects = read_defects(defects_path, shot)
                edges = e["edges"]
                weight = sum(weights[x] for x in edges)
                ok = syndrome_ok(edges, defects, graph)
                pm = plain[shot][1]
                row = {
                    "shot": shot,
                    "batch": batch,
                    "defects": len(defects),
                    "status": e["status"],
                    "r5_edges": edges,
                    "r5_edge_count": e["edge_count"],
                    "r5_weight": weight,
                    "fusion_weight": fusion[shot],
                    "r5_syndrome_ok": ok,
                    "plain_model_edges": pm,
                    "plain_model_weight": sum(weights[x] for x in pm),
                    "r5_equals_plain_model": sorted(edges) == sorted(pm),
                }
                if off is not None:
                    row["offloading_model_edges"] = off[shot][1]
                    row["r5_equals_offloading_model"] = sorted(edges) == sorted(off[shot][1])
                    row["plain_equals_offloading"] = sorted(pm) == sorted(off[shot][1])
                if e["status"] != 0:
                    cls = "STATUS"
                elif e["edge_count"] != len(edges) and e["edge_count"] <= 32:
                    cls = "EDGE_COUNT"
                elif not ok:
                    cls = "INVALID"
                elif weight > fusion[shot]:
                    cls = "WEIGHT_ABOVE"
                elif sorted(edges) == sorted(pm):
                    cls = "SAME_AS_MODEL"
                else:
                    cls = "TIE"
                row["class"] = cls
                rows.append(row)

    counts = {}
    for r in rows:
        counts[r["class"]] = counts.get(r["class"], 0) + 1
    report = {"logged": len(rows), "classes": counts, "shots": rows}
    if args.out:
        with open(args.out, "w") as f:
            json.dump(report, f, indent=1)
    print("logged mismatches: %d" % len(rows))
    for cls, n in sorted(counts.items()):
        print("  %-14s %d" % (cls, n))
    for r in rows[:40]:
        print("shot %6d batch %2d defects %2d status %d r5 weight %d (fusion %d) r5==plain %s valid %s class %s"
              % (r["shot"], r["batch"], r["defects"], r["status"], r["r5_weight"], r["fusion_weight"],
                 r["r5_equals_plain_model"], r["r5_syndrome_ok"], r["class"]))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Stim syndrome sets on the circuit-level d9 decoding graph (fixture circuit-level-d9-v1).

The graph is the one the R5 firmware and the A72 bench decode: 433 vertices (360 stabilizer
vertices and 73 virtual boundary vertices), 1737 edges, graph sha256 9582b1c0...

Syndromes are sampled from Stim's rotated memory-Z circuit with the parameters of QEC-Playground's
stim-noise-model (benchmark/behavior/offloading_rate_hardware/prepare_with_p.py uses it for the
same graph family): distance 9, 8 noisy measurement rounds (nm = d - 1), the last round being the
data-qubit readout, and after_clifford_depolarization = before_round_data_depolarization =
before_measure_flip_probability = after_reset_flip_probability = p.

Only the Z-stabilizer detectors are kept (360 of Stim's 640 detectors): they are the graph's
vertices. A detector (x, y, t) maps to the vertex (i, j, t') with

    i = 9 + (y - x) / 2,    j = 18 - (x + y) / 2,    t' = 2 (t + 1)

Before sampling, the map is checked against the graph: its 360 images are exactly the non-virtual
vertices, and the detector error model's mechanisms that flip two Z detectors (1647) or one (90)
are exactly the graph's 1647 real-real edges and 90 boundary edges.

Outputs (OUT/):
  graph.json       copy of the fixture (sha256 checked)
  cases.defects    A72 format: little-endian u32 vertex indices per shot, each shot ends in 0xffffffff
  shots.bin        compact format: u32 shot count; per shot u16 n, n x u16 vertex index, padded to 4 B
  histogram.tsv    defect count, shots
  manifest.json    parameters, versions, checks, statistics and sha256 of every file

Run with a Python that has stim and numpy (see README.md), e.g.
  make_stim_sets.py --p 1e-3 --shots 50000 --seed 20261226 --graph FIXTURE/graph.json --out OUT
"""
import argparse
import collections
import hashlib
import json
import pathlib
import platform
import struct
import sys

import numpy as np
import stim

GRAPH_SHA256 = "9582b1c0539c72a7ea76e1a7ca7290df36ff89f8e84f53f65f77d86899bba41a"
DISTANCE = 9
ROUNDS = 8
VERTICES, EDGES, VIRTUAL, REAL = 433, 1737, 73, 360
MAX_DEFECTS = 360  # MICROBLOSSOM_MAX_DEFECTS (the R5 request holds one u16 per real vertex)
SENTINEL = 0xFFFFFFFF


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def load_graph(path):
    raw = pathlib.Path(path).read_bytes()
    if sha256_bytes(raw) != GRAPH_SHA256:
        raise SystemExit(f"{path}: sha256 {sha256_bytes(raw)} is not {GRAPH_SHA256}")
    graph = json.loads(raw)
    virtual = set(graph["virtual_vertices"])
    if graph["vertex_num"] != VERTICES or len(graph["weighted_edges"]) != EDGES or len(virtual) != VIRTUAL:
        raise SystemExit("graph counts differ from circuit-level-d9-v1")
    real = {}
    for v in range(VERTICES):
        if v in virtual:
            continue
        p = graph["positions"][v]
        key = (p["i"], p["j"], p["t"])
        if key in real:
            raise SystemExit(f"two vertices at {key}")
        real[key] = v
    if len(real) != REAL:
        raise SystemExit(f"{len(real)} non-virtual vertices, expected {REAL}")
    return raw, graph, virtual, real


def stim_circuit(p):
    return stim.Circuit.generated(
        "surface_code:rotated_memory_z",
        distance=DISTANCE,
        rounds=ROUNDS,
        after_clifford_depolarization=p,
        before_round_data_depolarization=p,
        before_measure_flip_probability=p,
        after_reset_flip_probability=p,
    )


def to_vertex_key(x, y, t):
    return (9.0 + (y - x) / 2.0, 18.0 - (x + y) / 2.0, 2.0 * (t + 1.0))


def z_detector_vertices(circuit, real):
    coords = circuit.get_detector_coordinates()
    # Z-stabilizer ancillas: the sites of the round-0 detectors (deterministic for |0...0>).
    z_sites = {(c[0], c[1]) for c in coords.values() if c[2] == 0.0}
    if len(z_sites) != 40:
        raise SystemExit(f"{len(z_sites)} Z-stabilizer sites, expected 40")
    pairs = []
    for k in sorted(coords):
        c = coords[k]
        if (c[0], c[1]) not in z_sites:
            continue
        v = real.get(to_vertex_key(c[0], c[1], c[2]))
        if v is None:
            raise SystemExit(f"detector {k} at {c} maps to no graph vertex")
        pairs.append((k, v))
    if len(pairs) != REAL or len({v for _, v in pairs}) != REAL:
        raise SystemExit("Z detectors do not map one-to-one onto the real vertices")
    return pairs


def check_topology(circuit, z_pairs, graph, virtual):
    z_vertex = dict(z_pairs)
    graph_pairs, graph_boundary = set(), set()
    for e in graph["weighted_edges"]:
        left, right = e["l"], e["r"]
        if left in virtual and right in virtual:
            raise SystemExit("virtual-virtual edge")
        if left in virtual or right in virtual:
            graph_boundary.add(right if left in virtual else left)
        else:
            graph_pairs.add(frozenset((left, right)))
    dem = circuit.detector_error_model(decompose_errors=False, ignore_decomposition_failures=True)
    stim_pairs, stim_boundary, hyper = set(), set(), 0
    for inst in dem.flattened():
        if inst.type != "error":
            continue
        zs = [t.val for t in inst.targets_copy() if t.is_relative_detector_id() and t.val in z_vertex]
        if len(zs) == 1:
            stim_boundary.add(z_vertex[zs[0]])
        elif len(zs) == 2:
            stim_pairs.add(frozenset(z_vertex[d] for d in zs))
        elif len(zs) > 2:
            hyper += 1
    report = {
        "stim_pair_mechanisms": len(stim_pairs),
        "graph_real_real_edges": len(graph_pairs),
        "stim_boundary_vertices": len(stim_boundary),
        "graph_boundary_vertices": len(graph_boundary),
        "hyperedges": hyper,
        "pairs_equal": stim_pairs == graph_pairs,
        "boundary_equal": stim_boundary == graph_boundary,
    }
    if not (report["pairs_equal"] and report["boundary_equal"] and hyper == 0):
        raise SystemExit(f"Stim detector error model does not match the graph: {report}")
    return report


def sample_defects(circuit, z_pairs, shots, seed):
    sampler = circuit.compile_detector_sampler(seed=seed)
    columns = np.array([k for k, _ in z_pairs])
    vertex_of = np.array([v for _, v in z_pairs])
    out = []
    left, batch = shots, 10000
    while left > 0:
        n = min(batch, left)
        dets = sampler.sample(n)
        for row in dets[:, columns]:
            out.append(sorted(int(v) for v in vertex_of[np.flatnonzero(row)]))
        left -= n
    return out


def stats(values):
    arr = np.array(values)
    return {
        "mean": float(arr.mean()),
        "p50": float(np.percentile(arr, 50)),
        "p99": float(np.percentile(arr, 99)),
        "max": int(arr.max()),
    }


def write_outputs(out, defects, graph_raw, manifest):
    out.mkdir(parents=True, exist_ok=True)
    (out / "graph.json").write_bytes(graph_raw)
    words = []
    for d in defects:
        words.extend(d)
        words.append(SENTINEL)
    cases = np.array(words, dtype="<u4")
    (out / "cases.defects").write_bytes(cases.tobytes())
    blob = bytearray(struct.pack("<I", len(defects)))
    for d in defects:
        rec = struct.pack(f"<H{len(d)}H", len(d), *d) if d else struct.pack("<H", 0)
        blob += rec + b"\0" * (-len(rec) % 4)
    (out / "shots.bin").write_bytes(bytes(blob))
    hist = collections.Counter(len(d) for d in defects)
    lines = ["# defects shots\n"] + [f"{k} {hist[k]}\n" for k in sorted(hist)]
    (out / "histogram.tsv").write_text("".join(lines))
    files = {}
    for name in ("graph.json", "cases.defects", "shots.bin", "histogram.tsv"):
        files[name] = sha256_bytes((out / name).read_bytes())
    manifest["files"] = files
    manifest["histogram"] = {str(k): hist[k] for k in sorted(hist)}
    (out / "manifest.json").write_text(json.dumps(manifest, indent=1) + "\n")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--p", type=float, required=True)
    ap.add_argument("--shots", type=int, default=50000)
    ap.add_argument("--seed", type=int, required=True)
    ap.add_argument("--graph", required=True, help="circuit-level-d9-v1 graph.json (sha256 9582b1c0...)")
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)

    graph_raw, graph, virtual, real = load_graph(a.graph)
    circuit = stim_circuit(a.p)
    z_pairs = z_detector_vertices(circuit, real)
    topology = check_topology(circuit, z_pairs, graph, virtual)
    defects = sample_defects(circuit, z_pairs, a.shots, a.seed)
    counts = [len(d) for d in defects]
    if max(counts) > MAX_DEFECTS:
        raise SystemExit(f"{sum(c > MAX_DEFECTS for c in counts)} shots exceed {MAX_DEFECTS} defects")
    manifest = {
        "graph": "circuit-level-d9-v1",
        "graph_sha256": GRAPH_SHA256,
        "graph_vertices": VERTICES,
        "graph_edges": EDGES,
        "graph_virtual_vertices": VIRTUAL,
        "p": a.p,
        "seed": a.seed,
        "shots": len(defects),
        "distance": DISTANCE,
        "rounds": ROUNDS,
        "noise_model": "stim-noise-model (qecp) = Stim surface_code:rotated_memory_z, all four rates = p",
        "stim_version": stim.__version__,
        "stim_detectors_total": circuit.num_detectors,
        "z_detectors": len(z_pairs),
        "topology_check": topology,
        "defects": {
            "mean": float(np.mean(counts)),
            "max": max(counts),
            "shots_with_zero": sum(1 for c in counts if c == 0),
            "capacity": MAX_DEFECTS,
            "over_capacity": sum(1 for c in counts if c > MAX_DEFECTS),
            **stats(counts),
        },
        "python": sys.version.split()[0],
        "host": platform.node(),
        "command": " ".join(sys.argv),
    }
    write_outputs(pathlib.Path(a.out), defects, graph_raw, manifest)
    print(f"STIM_SET p={a.p} shots={len(defects)} seed={a.seed} z_detectors={len(z_pairs)} "
          f"mean_defects={manifest['defects']['mean']:.3f} max_defects={max(counts)} "
          f"zero={manifest['defects']['shots_with_zero']} topology=equal out={a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

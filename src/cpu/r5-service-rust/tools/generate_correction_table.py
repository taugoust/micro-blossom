#!/usr/bin/env python3
"""Generate the R5 correction predecessor table from a generated graph module.

For every non-virtual vertex s (a possible matching source), the table stores the
predecessor arc of every vertex v in the shortest-path tree rooted at s. The tree is
built with the same rules as the R5 materializer's frontier search: vertices settle in
increasing (distance, index) order, a neighbour is relaxed only while unsettled, and a
candidate replaces the recorded predecessor when it is shorter, or equal with a lower
edge index. A settled vertex's predecessor never changes, so the path from s to any
target is the chain of predecessors walked back from the target.

Output blob (little-endian), for V vertices and R non-virtual vertices:

  rank[V]    u16: row index of a non-virtual vertex, 0xffff for a virtual vertex
  rows[R]    each row is ceil(V / 2) bytes; vertex v is nibble (v & 1) of byte v >> 1,
             holding the position of the predecessor arc in v's CSR row (0..14),
             or 0xf when v is the source or unreachable from it
  peers[A]   u16 per CSR arc a (A arcs, in CSR order): the other endpoint of the arc's edge,
             that is the vertex the arc leads to from the vertex whose row holds it

The rank and row parts are the same bytes as before the peer table was added; the peer table
is appended after them.

usage: generate_correction_table.py GRAPH_RS OUT_BIN [--summary OUT_JSON]
"""

import argparse
import hashlib
import heapq
import json
import re
import sys
from pathlib import Path

NO_ROW = 0xFFFF
NO_SLOT = 0xF
NO_DISTANCE = None


def array_body(text, name):
    match = re.search(rf"pub static {name}\b[^=]*=\s*\[(.*?)\];", text, re.S)
    if match is None:
        raise SystemExit(f"graph module has no static {name}")
    return match.group(1)


def parse_graph(path):
    text = Path(path).read_text()
    vertex_count = int(re.search(r"pub const VERTEX_COUNT: usize = (\d+);", text).group(1))
    edge_count = int(re.search(r"pub const EDGE_COUNT: usize = (\d+);", text).group(1))
    edges = [
        (int(left), int(right), int(weight))
        for left, right, weight in re.findall(
            r"WeightedEdge::new\((\d+), (\d+), (\d+)\)", array_body(text, "WEIGHTED_EDGES")
        )
    ]
    row = [int(x) for x in re.findall(r"\d+", array_body(text, "CSR_ROW_OFFSETS"))]
    arcs = [int(x) for x in re.findall(r"\d+", array_body(text, "CSR_EDGE_INDICES"))]
    bitmap = [
        int(x, 0)
        for x in re.findall(r"0x[0-9a-fA-F]+|\d+", array_body(text, "VIRTUAL_VERTEX_BITMAP"))
    ]
    if len(edges) != edge_count or len(row) != vertex_count + 1:
        raise SystemExit("graph module tables disagree with VERTEX_COUNT/EDGE_COUNT")
    if row[-1] != len(arcs) or row[0] != 0:
        raise SystemExit("CSR row offsets do not cover the arc list")
    virtual = [bool((bitmap[v >> 3] >> (v & 7)) & 1) for v in range(vertex_count)]
    for vertex in range(vertex_count):
        degree = row[vertex + 1] - row[vertex]
        if degree > NO_SLOT - 1:
            raise SystemExit(f"vertex {vertex} degree {degree} does not fit a 4-bit slot")
    return vertex_count, edges, row, arcs, virtual


def other_endpoint(edge, vertex):
    left, right, _ = edge
    if vertex == left:
        return right
    if vertex == right:
        return left
    return None


def shortest_path_tree(vertex_count, edges, row, arcs, source):
    """Predecessor arc index (edge index) of each vertex in the frontier-search tree from source."""
    distance = [NO_DISTANCE] * vertex_count
    predecessor = [NO_DISTANCE] * vertex_count
    settled = [False] * vertex_count
    distance[source] = 0
    heap = [(0, source)]
    while heap:
        current, vertex = heapq.heappop(heap)
        if settled[vertex] or current != distance[vertex]:
            continue
        settled[vertex] = True
        for edge_index in arcs[row[vertex] : row[vertex + 1]]:
            neighbour = other_endpoint(edges[edge_index], vertex)
            if neighbour is None:
                raise SystemExit(f"arc {edge_index} is not incident to vertex {vertex}")
            if settled[neighbour]:
                continue
            candidate = current + edges[edge_index][2]
            existing = distance[neighbour]
            if (
                existing is None
                or candidate < existing
                or (candidate == existing and edge_index < predecessor[neighbour])
            ):
                distance[neighbour] = candidate
                predecessor[neighbour] = edge_index
                heapq.heappush(heap, (candidate, neighbour))
    return predecessor


def peer_table(edges, row, arcs):
    """u16 per CSR arc: the vertex the arc leads to from the row's vertex."""
    vertex_count = len(row) - 1
    peers = bytearray()
    for vertex in range(vertex_count):
        for edge_index in arcs[row[vertex] : row[vertex + 1]]:
            peer = other_endpoint(edges[edge_index], vertex)
            if peer is None:
                raise SystemExit(f"arc {edge_index} is not incident to vertex {vertex}")
            peers += peer.to_bytes(2, "little")
    return bytes(peers)


def generate(vertex_count, edges, row, arcs, virtual):
    real_vertices = [v for v in range(vertex_count) if not virtual[v]]
    rank = [NO_ROW] * vertex_count
    for index, vertex in enumerate(real_vertices):
        rank[vertex] = index
    row_bytes = (vertex_count + 1) // 2

    blob = bytearray()
    for vertex in range(vertex_count):
        blob += rank[vertex].to_bytes(2, "little")

    for source in real_vertices:
        predecessor = shortest_path_tree(vertex_count, edges, row, arcs, source)
        packed = bytearray(row_bytes)
        for vertex in range(vertex_count):
            edge_index = predecessor[vertex]
            if vertex == source or edge_index is None:
                slot = NO_SLOT
            else:
                arc_range = arcs[row[vertex] : row[vertex + 1]]
                if edge_index not in arc_range:
                    raise SystemExit(f"predecessor of {vertex} in tree {source} is not its arc")
                slot = arc_range.index(edge_index)
                # The predecessor vertex is the other endpoint, and it must be closer.
                if other_endpoint(edges[edge_index], vertex) is None:
                    raise SystemExit("predecessor arc has no endpoint")
            packed[vertex >> 1] |= slot << (4 * (vertex & 1))
        blob += packed

    blob += peer_table(edges, row, arcs)
    return bytes(blob), len(real_vertices), row_bytes


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("graph_rs")
    parser.add_argument("out_bin")
    parser.add_argument("--summary")
    args = parser.parse_args(argv)

    vertex_count, edges, row, arcs, virtual = parse_graph(args.graph_rs)
    blob, source_count, row_bytes = generate(vertex_count, edges, row, arcs, virtual)
    arc_count = len(arcs)
    expected = 2 * vertex_count + source_count * row_bytes + 2 * len(arcs)
    if len(blob) != expected:
        raise SystemExit("generated blob has the wrong size")
    Path(args.out_bin).write_bytes(blob)
    summary = {
        "vertex_count": vertex_count,
        "source_count": source_count,
        "row_bytes": row_bytes,
        "rank_bytes": 2 * vertex_count,
        "arc_count": arc_count,
        "peer_bytes": 2 * arc_count,
        "blob_bytes": len(blob),
        "blob_sha256": hashlib.sha256(blob).hexdigest(),
        "graph_sha256": hashlib.sha256(Path(args.graph_rs).read_bytes()).hexdigest(),
    }
    if args.summary:
        Path(args.summary).write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n")
    print(json.dumps(summary, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

use crate::{correction_table, graph};
use core::ptr;

#[cfg(test)]
const NONE: u16 = u16::MAX;

pub const MATCH_TARGET_PEER_NODE: u16 = 0;
pub const MATCH_TARGET_VIRTUAL_VERTEX: u16 = 1;

#[repr(C)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct MatchingEndpoint {
    pub source_node: u16,
    pub target: u16,
    pub target_kind: u16,
}

impl MatchingEndpoint {
    pub const fn peer(source_node: u16, target_node: u16) -> Self {
        Self {
            source_node,
            target: target_node,
            target_kind: MATCH_TARGET_PEER_NODE,
        }
    }

    pub const fn virtual_vertex(source_node: u16, target_vertex: u16) -> Self {
        Self {
            source_node,
            target: target_vertex,
            target_kind: MATCH_TARGET_VIRTUAL_VERTEX,
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum MaterializationError {
    TooManyDefects,
    DefectsNotStrictlyIncreasing,
    InvalidDefectVertex,
    TooManyMatchingEndpoints,
    InvalidMatchingNode,
    InvalidMatchingTarget,
    MatchingDoesNotCoverDefects,
    GraphInvariant,
    DistanceOverflow,
    TargetUnreachable,
    InvalidPredecessorChain,
    OutputCapacity,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Materialization {
    pub edge_count: usize,
    pub total_weight: u32,
}

const CORRECTION_WORDS: usize = (graph::EDGE_COUNT + 31) / 32;
const TOUCHED_WORDS: usize = (CORRECTION_WORDS + 31) / 32;

#[repr(C)]
pub struct MaterializerWorkspace {
    /// Edges of the correction, one bit per edge index. Each matched pair toggles the edges
    /// of its path here. All zero between materializations: the output scan clears the words
    /// it reads, and a failed materialization clears the whole map.
    correction_bitmap: [u32; CORRECTION_WORDS],
    /// One bit per `correction_bitmap` word that a toggle reached during this
    /// materialization, so the output scan reads only those words. All zero between
    /// materializations, like the bitmap.
    touched_words: [u32; TOUCHED_WORDS],
}

impl MaterializerWorkspace {
    pub const fn new() -> Self {
        Self {
            correction_bitmap: [0; CORRECTION_WORDS],
            touched_words: [0; TOUCHED_WORDS],
        }
    }

    /// Initializes the integer-only workspace directly at `destination`.
    ///
    /// # Safety
    ///
    /// `destination` must be aligned, writable, and valid for one `Self`.
    /// It must not point to a live value.
    pub unsafe fn initialize_in_place(destination: *mut Self) {
        unsafe {
            ptr::write_bytes(destination, 0, 1);
        }
    }

    fn clear_correction(&mut self) {
        for word in &mut self.correction_bitmap {
            *word = 0;
        }
        for word in &mut self.touched_words {
            *word = 0;
        }
    }

    fn toggle_correction_edge(&mut self, edge: usize) {
        let word = edge / 32;
        self.correction_bitmap[word] ^= 1u32 << (edge % 32);
        self.touched_words[word / 32] |= 1u32 << (word % 32);
    }

    #[cfg(test)]
    fn correction_contains(&self, edge: usize) -> bool {
        self.correction_bitmap[edge / 32] & (1u32 << (edge % 32)) != 0
    }

    /// Edge indices in the correction, in increasing order, without changing the map.
    #[cfg(test)]
    fn correction_edges(&self) -> impl Iterator<Item = usize> + '_ {
        (0..graph::EDGE_COUNT).filter(move |&edge| self.correction_contains(edge))
    }

    /// Writes the edge indices of the correction to `output` in increasing order and
    /// returns their number and total weight. Only the touched words are read, and the
    /// map is left all zero. `limit` bounds the number of edges written; a correction
    /// with more edges than `limit` is reported as `OutputCapacity` and nothing is
    /// written.
    fn drain_correction(
        &mut self,
        output: &mut [u16],
        limit: usize,
        weigh: bool,
    ) -> Result<(usize, u32), MaterializationError> {
        // Only edges below the edge count are toggled (table_path_xor), so the map holds at
        // most EDGE_COUNT edges: with room for that many, the correction always fits and
        // is not counted first.
        if limit < graph::EDGE_COUNT || output.len() < graph::EDGE_COUNT {
            let mut count = 0usize;
            let mut touched_index = 0usize;
            while touched_index < TOUCHED_WORDS {
                let mut touched = self.touched_words[touched_index];
                while touched != 0 {
                    let word_index = touched_index * 32 + touched.trailing_zeros() as usize;
                    touched &= touched - 1;
                    count += self.correction_bitmap[word_index].count_ones() as usize;
                }
                touched_index += 1;
            }
            if count > limit || count > output.len() {
                self.clear_correction();
                return Err(MaterializationError::OutputCapacity);
            }
        }
        let mut written = 0usize;
        let mut total_weight = 0u32;
        let mut touched_index = 0usize;
        while touched_index < TOUCHED_WORDS {
            let mut touched = self.touched_words[touched_index];
            self.touched_words[touched_index] = 0;
            while touched != 0 {
                let word_index = touched_index * 32 + touched.trailing_zeros() as usize;
                touched &= touched - 1;
                let mut bits = self.correction_bitmap[word_index];
                self.correction_bitmap[word_index] = 0;
                while bits != 0 {
                    let edge_index = word_index * 32 + bits.trailing_zeros() as usize;
                    bits &= bits - 1;
                    output[written] = edge_index as u16;
                    written += 1;
                    if weigh {
                        total_weight += graph::WEIGHTED_EDGES[edge_index].weight() as u32;
                    }
                }
            }
            touched_index += 1;
        }
        Ok((written, total_weight))
    }

    /// Toggles the edges of one shortest path from `source` to `target`.
    ///
    /// The path is read from the predecessor table: each step from a vertex goes through
    /// the arc the table records for that vertex in the tree of `source`, and the walk
    /// ends at `source`. The table holds the tree the frontier search builds, so the
    /// toggled edges are the same ones.
    fn table_path_xor(&mut self, source: u16, target: u16) -> Result<(), MaterializationError> {
        let source = source as usize;
        let target = target as usize;
        if source >= graph::VERTEX_COUNT || target >= graph::VERTEX_COUNT || source == target {
            return Err(MaterializationError::InvalidMatchingTarget);
        }
        let row =
            correction_table::source_row(source).ok_or(MaterializationError::GraphInvariant)?;
        let mut current = target;
        let mut path_edges = 0usize;
        while current != source {
            if path_edges >= graph::VERTEX_COUNT {
                return Err(MaterializationError::InvalidPredecessorChain);
            }
            let slot = correction_table::predecessor_slot(row, current)
                .ok_or(MaterializationError::GraphInvariant)?;
            if slot == correction_table::NO_SLOT {
                return Err(MaterializationError::TargetUnreachable);
            }
            let start = *graph::CSR_ROW_OFFSETS
                .get(current)
                .ok_or(MaterializationError::GraphInvariant)? as usize;
            let end = *graph::CSR_ROW_OFFSETS
                .get(current + 1)
                .ok_or(MaterializationError::GraphInvariant)? as usize;
            let arc = start + slot as usize;
            if start > end || end > graph::ARC_COUNT || arc >= end {
                return Err(MaterializationError::GraphInvariant);
            }
            let edge_index = *graph::CSR_EDGE_INDICES
                .get(arc)
                .ok_or(MaterializationError::GraphInvariant)? as usize;
            if edge_index >= graph::EDGE_COUNT {
                return Err(MaterializationError::GraphInvariant);
            }
            // The other endpoint of the arc's edge, from the graph tables in TCM (the
            // correction table's peer entries are in the OCM, a separate round trip per load).
            let edge = graph::WEIGHTED_EDGES[edge_index];
            let (left, right) = (edge.left() as usize, edge.right() as usize);
            if left != current && right != current {
                return Err(MaterializationError::GraphInvariant);
            }
            let predecessor = left ^ right ^ current;
            self.toggle_correction_edge(edge_index);
            current = predecessor;
            path_edges += 1;
        }
        Ok(())
    }
}

impl Default for MaterializerWorkspace {
    fn default() -> Self {
        Self::new()
    }
}

fn validate_defects(defects: &[u16]) -> Result<(), MaterializationError> {
    if defects.len() > graph::MAX_DEFECTS || defects.len() > graph::DEFECT_NODE_CAPACITY {
        return Err(MaterializationError::TooManyDefects);
    }
    let mut previous = None;
    for &defect in defects {
        if defect as usize >= graph::VERTEX_COUNT || graph::is_virtual(defect) {
            return Err(MaterializationError::InvalidDefectVertex);
        }
        if previous.is_some_and(|value| value >= defect) {
            return Err(MaterializationError::DefectsNotStrictlyIncreasing);
        }
        previous = Some(defect);
    }
    Ok(())
}

fn endpoint_vertices(
    defects: &[u16],
    endpoint: MatchingEndpoint,
) -> Result<(u16, u16), MaterializationError> {
    let source = *defects
        .get(endpoint.source_node as usize)
        .ok_or(MaterializationError::InvalidMatchingNode)?;
    let target = match endpoint.target_kind {
        MATCH_TARGET_PEER_NODE => {
            if endpoint.target == endpoint.source_node {
                return Err(MaterializationError::InvalidMatchingTarget);
            }
            *defects
                .get(endpoint.target as usize)
                .ok_or(MaterializationError::InvalidMatchingNode)?
        }
        MATCH_TARGET_VIRTUAL_VERTEX => {
            if endpoint.target as usize >= graph::VERTEX_COUNT
                || !graph::is_virtual(endpoint.target)
            {
                return Err(MaterializationError::InvalidMatchingTarget);
            }
            endpoint.target
        }
        _ => return Err(MaterializationError::InvalidMatchingTarget),
    };
    Ok((source, target))
}

fn validate_matching(
    defects: &[u16],
    matching: &[MatchingEndpoint],
) -> Result<(), MaterializationError> {
    if matching.len() > defects.len() {
        return Err(MaterializationError::TooManyMatchingEndpoints);
    }
    for &endpoint in matching {
        endpoint_vertices(defects, endpoint)?;
    }
    validate_coverage(defects, matching)
}

/// Every defect is the source or the peer target of exactly one endpoint.
///
/// One pass over the endpoints marks each defect node they name (sources, and peer targets);
/// a node named twice, or a defect left unnamed, fails. Nodes at or above the defect count
/// are not defects and are not counted, as in the per-node count (`validate_coverage_by_node`),
/// which gives the same result.
fn validate_coverage(
    defects: &[u16],
    matching: &[MatchingEndpoint],
) -> Result<(), MaterializationError> {
    if matching.len() > defects.len() {
        return Err(MaterializationError::TooManyMatchingEndpoints);
    }
    let count = defects.len();
    if count <= 32 {
        // At most 32 defects (every decode this accelerator finishes): the marks are one word.
        let mut seen = 0u32;
        let mut repeated = 0u32;
        for endpoint in matching {
            let source = endpoint.source_node as usize;
            if source < count {
                let bit = 1u32 << source;
                repeated |= seen & bit;
                seen |= bit;
            }
            let target = endpoint.target as usize;
            if endpoint.target_kind == MATCH_TARGET_PEER_NODE && target < count {
                let bit = 1u32 << target;
                repeated |= seen & bit;
                seen |= bit;
            }
        }
        let full = if count == 32 { u32::MAX } else { (1u32 << count) - 1 };
        if repeated != 0 || seen != full {
            return Err(MaterializationError::MatchingDoesNotCoverDefects);
        }
        return Ok(());
    }
    if count > COVERAGE_WORDS * 32 {
        return validate_coverage_by_node(defects, matching);
    }
    let mut seen = [0u32; COVERAGE_WORDS];
    let mut repeated = 0u32;
    let mut mark = |node: u16| {
        let node = node as usize;
        if node < count {
            let bit = 1u32 << (node % 32);
            repeated |= seen[node / 32] & bit;
            seen[node / 32] |= bit;
        }
    };
    for endpoint in matching {
        mark(endpoint.source_node);
        if endpoint.target_kind == MATCH_TARGET_PEER_NODE {
            mark(endpoint.target);
        }
    }
    let mut unnamed = 0u32;
    let mut word = 0usize;
    while word * 32 < count {
        let remaining = count - word * 32;
        let full = if remaining >= 32 { u32::MAX } else { (1u32 << remaining) - 1 };
        unnamed |= seen[word] ^ full;
        word += 1;
    }
    if repeated != 0 || unnamed != 0 {
        return Err(MaterializationError::MatchingDoesNotCoverDefects);
    }
    Ok(())
}

/// Words of the coverage marks: one bit per defect node.
const COVERAGE_WORDS: usize = (graph::MAX_DEFECTS + 31) / 32;

/// Every defect is the source or the peer target of exactly one endpoint, counted node by
/// node.
fn validate_coverage_by_node(
    defects: &[u16],
    matching: &[MatchingEndpoint],
) -> Result<(), MaterializationError> {
    if matching.len() > defects.len() {
        return Err(MaterializationError::TooManyMatchingEndpoints);
    }

    let mut node = 0;
    while node < defects.len() {
        let mut occurrences = 0usize;
        for endpoint in matching {
            if endpoint.source_node as usize == node {
                occurrences += 1;
            }
            if endpoint.target_kind == MATCH_TARGET_PEER_NODE && endpoint.target as usize == node {
                occurrences += 1;
            }
        }
        if occurrences != 1 {
            return Err(MaterializationError::MatchingDoesNotCoverDefects);
        }
        node += 1;
    }
    Ok(())
}

pub fn materialize_correction(
    workspace: &mut MaterializerWorkspace,
    defects: &[u16],
    matching: &[MatchingEndpoint],
    correction_edges: &mut [u16],
) -> Result<Materialization, MaterializationError> {
    validate_defects(defects)?;
    validate_matching(defects, matching)?;
    materialize_paths(workspace, defects, matching, correction_edges, true)
}

/// Materializes a correction whose defects the decoder has validated before its first
/// accelerator operation: below the vertex count, not virtual, strictly increasing. The
/// matching's endpoints are checked by the path walk, and its coverage here, so every
/// check of `materialize_correction` runs once.
pub fn materialize_validated_correction(
    workspace: &mut MaterializerWorkspace,
    defects: &[u16],
    matching: &[MatchingEndpoint],
    correction_edges: &mut [u16],
) -> Result<Materialization, MaterializationError> {
    validate_coverage(defects, matching)?;
    // The decoder reads only the edge count, so the total weight is not summed here.
    materialize_paths(workspace, defects, matching, correction_edges, false)
}

fn materialize_paths(
    workspace: &mut MaterializerWorkspace,
    defects: &[u16],
    matching: &[MatchingEndpoint],
    correction_edges: &mut [u16],
    weigh: bool,
) -> Result<Materialization, MaterializationError> {
    if matching.is_empty() {
        return Ok(Materialization {
            edge_count: 0,
            total_weight: 0,
        });
    }

    for &endpoint in matching {
        let toggled = endpoint_vertices(defects, endpoint)
            .and_then(|(source, target)| workspace.table_path_xor(source, target));
        if let Err(error) = toggled {
            workspace.clear_correction();
            return Err(error);
        }
    }

    let (edge_count, total_weight) =
        workspace.drain_correction(correction_edges, graph::MAX_CORRECTION_EDGES, weigh)?;
    Ok(Materialization {
        edge_count,
        total_weight,
    })
}

const _: [(); 6] = [(); core::mem::size_of::<MatchingEndpoint>()];
const _: [(); 2] = [(); core::mem::align_of::<MatchingEndpoint>()];
const _: () = assert!(
    core::mem::size_of::<MaterializerWorkspace>() == 4 * (CORRECTION_WORDS + TOUCHED_WORDS)
);
const _: () = assert!(
    core::mem::size_of::<MaterializerWorkspace>() <= graph::MATERIALIZER_PROJECTED_WORKSPACE_BYTES
);
const _: () = assert!(core::mem::align_of::<MaterializerWorkspace>() <= 8);

#[cfg(test)]
mod tests {
    use super::*;

    /// The one-pass coverage check accepts exactly the matchings the per-node count accepts.
    #[test]
    fn coverage_matches_per_node_count() {
        let mut state = 0x2545_f491_4f6c_dd1du64;
        let mut next = |bound: usize| {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            (state % bound as u64) as usize
        };
        // The check reads only the defect count: counts past MAX_DEFECTS (small graphs)
        // exercise the multi-word and per-node paths too.
        let pool = graph::MAX_DEFECTS.max(80);
        let defects: Vec<u16> = (0..pool as u16).collect();
        let mut accepted = 0usize;
        for round in 0..200_000usize {
            let count = match round % 4 {
                0 => next(5),
                1 => next(40),
                2 => 30 + next(5),
                _ => next(pool + 1),
            };
            let defects = &defects[..count];
            let mut matching = Vec::new();
            if round % 3 == 0 && count > 0 {
                // A valid cover: shuffled nodes paired, an odd one out to a virtual vertex.
                let mut nodes: Vec<u16> = (0..count as u16).collect();
                for index in (1..nodes.len()).rev() {
                    nodes.swap(index, next(index + 1));
                }
                let mut index = 0;
                while index < nodes.len() {
                    if index + 1 < nodes.len() && next(4) != 0 {
                        matching.push(MatchingEndpoint::peer(nodes[index], nodes[index + 1]));
                        index += 2;
                    } else {
                        matching.push(MatchingEndpoint::virtual_vertex(nodes[index], 0));
                        index += 1;
                    }
                }
                // Sometimes damage it.
                if next(2) == 0 && !matching.is_empty() {
                    let slot = next(matching.len());
                    match next(3) {
                        0 => matching[slot].source_node = next(count + 3) as u16,
                        1 => matching[slot].target = next(count + 3) as u16,
                        _ => matching[slot].target_kind = next(3) as u16,
                    }
                }
            } else {
                let length = next(count + 2);
                for _ in 0..length {
                    let source = next(count + 2) as u16;
                    let target = next(count + 2) as u16;
                    matching.push(MatchingEndpoint {
                        source_node: source,
                        target,
                        target_kind: next(3) as u16,
                    });
                }
            }
            let fast = validate_coverage(defects, &matching);
            let reference = validate_coverage_by_node(defects, &matching);
            assert_eq!(fast, reference, "count {count} matching {matching:?}");
            accepted += usize::from(fast.is_ok());
        }
        assert!(accepted > 10_000, "only {accepted} accepted cases");
    }

    struct CorpusCase {
        name: &'static str,
        defects: &'static [u16],
        matching: &'static [MatchingEndpoint],
        solver_serial_minimum_weight: u32,
    }

    const D3_CASES: &[CorpusCase] = &[
        CorpusCase {
            name: "empty",
            defects: &[],
            matching: &[],
            solver_serial_minimum_weight: 0,
        },
        CorpusCase {
            name: "singleton-smoke-v0",
            defects: &[0],
            matching: &[MatchingEndpoint::virtual_vertex(0, 1)],
            solver_serial_minimum_weight: 12,
        },
        CorpusCase {
            name: "singleton-non-smoke-v18",
            defects: &[18],
            matching: &[MatchingEndpoint::virtual_vertex(0, 12)],
            solver_serial_minimum_weight: 12,
        },
        CorpusCase {
            name: "direct-pair-edge-1",
            defects: &[0, 3],
            matching: &[MatchingEndpoint::peer(0, 1)],
            solver_serial_minimum_weight: 14,
        },
        CorpusCase {
            name: "four-defect-spread",
            defects: &[0, 7, 14, 18],
            matching: &[
                MatchingEndpoint::peer(1, 2),
                MatchingEndpoint::virtual_vertex(0, 1),
                MatchingEndpoint::virtual_vertex(3, 12),
            ],
            solver_serial_minimum_weight: 36,
        },
        CorpusCase {
            name: "blossom-producing-lexicographic-first",
            defects: &[0, 3, 4, 13],
            matching: &[MatchingEndpoint::peer(0, 1), MatchingEndpoint::peer(2, 3)],
            solver_serial_minimum_weight: 28,
        },
        CorpusCase {
            name: "tie-exercising-alternate-policy-differs",
            defects: &[3, 6],
            matching: &[MatchingEndpoint::peer(0, 1)],
            solver_serial_minimum_weight: 26,
        },
    ];

    const D9_CASES: &[CorpusCase] = &[
        CorpusCase {
            name: "empty",
            defects: &[],
            matching: &[],
            solver_serial_minimum_weight: 0,
        },
        CorpusCase {
            name: "singleton-smoke-v0",
            defects: &[0],
            matching: &[MatchingEndpoint::virtual_vertex(0, 1)],
            solver_serial_minimum_weight: 12,
        },
        CorpusCase {
            name: "singleton-non-smoke-v432",
            defects: &[432],
            matching: &[MatchingEndpoint::virtual_vertex(0, 390)],
            solver_serial_minimum_weight: 12,
        },
        CorpusCase {
            name: "direct-pair-edge-1",
            defects: &[0, 3],
            matching: &[MatchingEndpoint::peer(0, 1)],
            solver_serial_minimum_weight: 14,
        },
        CorpusCase {
            name: "four-defect-spread",
            defects: &[0, 147, 294, 432],
            matching: &[
                MatchingEndpoint::virtual_vertex(0, 1),
                MatchingEndpoint::virtual_vertex(1, 148),
                MatchingEndpoint::virtual_vertex(2, 295),
                MatchingEndpoint::virtual_vertex(3, 390),
            ],
            solver_serial_minimum_weight: 48,
        },
        CorpusCase {
            name: "tie-exercising-two-defect-peer",
            defects: &[0, 6],
            matching: &[MatchingEndpoint::peer(0, 1)],
            solver_serial_minimum_weight: 52,
        },
    ];

    fn corpus() -> &'static [CorpusCase] {
        match (graph::VERTEX_COUNT, graph::EDGE_COUNT) {
            (19, 39) => D3_CASES,
            (433, 1737) => D9_CASES,
            _ => panic!("the correction corpus is defined only for frozen circuit d3/d9"),
        }
    }

    fn assert_reconstructed_syndrome(defects: &[u16], edges: &[u16]) {
        let mut syndrome = [0u8; graph::VIRTUAL_BITMAP_BYTES];
        for &edge_index in edges {
            let edge = graph::WEIGHTED_EDGES[edge_index as usize];
            for vertex in [edge.left(), edge.right()] {
                if !graph::is_virtual(vertex) {
                    syndrome[vertex as usize / 8] ^= 1u8 << (vertex as usize % 8);
                }
            }
        }
        let mut expected_offset = 0usize;
        for vertex in 0..graph::VERTEX_COUNT {
            let actual = syndrome[vertex / 8] & (1u8 << (vertex % 8)) != 0;
            let expected =
                expected_offset < defects.len() && defects[expected_offset] as usize == vertex;
            assert_eq!(actual, expected, "syndrome mismatch at vertex {vertex}");
            if expected {
                expected_offset += 1;
            }
        }
        assert_eq!(expected_offset, defects.len());
    }

    #[test]
    fn generated_graph_has_compact_deterministic_csr() {
        let expected = match (graph::VERTEX_COUNT, graph::EDGE_COUNT) {
            (19, 39) => (6, 64, 394, 160),
            (433, 1737) => (10, 1024, 16_556, 2_904),
            _ => panic!("unexpected graph"),
        };
        assert_eq!(graph::VERTEX_BITS, expected.0);
        assert_eq!(graph::NODE_CAPACITY, expected.1);
        assert_eq!(graph::GRAPH_RODATA_BYTES, expected.2);
        assert_eq!(graph::MATERIALIZER_PROJECTED_WORKSPACE_BYTES, expected.3);
        assert_eq!(graph::ARC_COUNT, graph::EDGE_COUNT * 2);
        assert_eq!(graph::CSR_ROW_OFFSETS[0], 0);
        assert_eq!(
            graph::CSR_ROW_OFFSETS[graph::VERTEX_COUNT] as usize,
            graph::ARC_COUNT
        );
        for vertex in 0..graph::VERTEX_COUNT {
            let start = graph::CSR_ROW_OFFSETS[vertex] as usize;
            let end = graph::CSR_ROW_OFFSETS[vertex + 1] as usize;
            let row = &graph::CSR_EDGE_INDICES[start..end];
            assert!(row.windows(2).all(|pair| pair[0] < pair[1]));
            for &edge_index in row {
                assert!(graph::WEIGHTED_EDGES[edge_index as usize]
                    .neighbor(vertex as u16)
                    .is_some());
            }
        }
    }

    #[test]
    fn materializes_frozen_semantic_corpus() {
        let mut workspace = MaterializerWorkspace::new();
        let mut correction = [u16::MAX; graph::MAX_CORRECTION_EDGES];
        for case in corpus() {
            let result = materialize_correction(
                &mut workspace,
                case.defects,
                case.matching,
                &mut correction,
            )
            .unwrap_or_else(|error| panic!("{}: {error:?}", case.name));
            let edges = &correction[..result.edge_count];
            assert!(edges.windows(2).all(|pair| pair[0] < pair[1]));
            assert!(edges
                .iter()
                .all(|&edge| (edge as usize) < graph::EDGE_COUNT));
            assert_reconstructed_syndrome(case.defects, edges);
            assert_eq!(
                result.total_weight, case.solver_serial_minimum_weight,
                "{}: minimum weight differs from SolverSerial",
                case.name
            );
        }
        println!(
            "MICROBLOSSOM_R5_MATERIALIZER_PASS graph={} cases={}",
            graph::GRAPH_ID,
            corpus().len()
        );
    }

    #[test]
    fn rejects_noncanonical_or_incomplete_inputs_without_partial_output() {
        let mut workspace = MaterializerWorkspace::new();
        let mut output = [0x55aau16; 1];
        assert_eq!(
            materialize_correction(
                &mut workspace,
                &[3, 0],
                &[MatchingEndpoint::peer(0, 1)],
                &mut output,
            ),
            Err(MaterializationError::DefectsNotStrictlyIncreasing)
        );
        assert_eq!(output, [0x55aa]);
        assert_eq!(
            materialize_correction(&mut workspace, &[0, 3], &[], &mut output),
            Err(MaterializationError::MatchingDoesNotCoverDefects)
        );
        assert_eq!(output, [0x55aa]);
        assert_eq!(
            materialize_correction(
                &mut workspace,
                &[0, 3],
                &[MatchingEndpoint::peer(0, 1)],
                &mut [],
            ),
            Err(MaterializationError::OutputCapacity)
        );
    }

    struct Xorshift(u64);

    impl Xorshift {
        fn next(&mut self) -> u64 {
            let mut value = self.0;
            value ^= value << 13;
            value ^= value >> 7;
            value ^= value << 17;
            self.0 = value;
            value
        }

        fn below(&mut self, bound: usize) -> usize {
            (self.next() % bound as u64) as usize
        }
    }

    /// The shortest-path search before the frontier rewrite: every iteration scans all
    /// vertices for the next one to settle and runs until nothing reachable is left.
    /// Its edge list (for one path) is the behavioural reference.
    fn reference_path_edges(
        source: usize,
        target: usize,
    ) -> Result<Vec<u16>, MaterializationError> {
        let mut distance = vec![NONE; graph::VERTEX_COUNT];
        let mut predecessor_vertex = vec![NONE; graph::VERTEX_COUNT];
        let mut predecessor_edge = vec![NONE; graph::VERTEX_COUNT];
        let mut settled = vec![false; graph::VERTEX_COUNT];
        distance[source] = 0;
        loop {
            let mut selected = NONE;
            for vertex in 0..graph::VERTEX_COUNT {
                if !settled[vertex] && distance[vertex] != NONE {
                    let current = selected as usize;
                    if selected == NONE
                        || distance[vertex] < distance[current]
                        || (distance[vertex] == distance[current] && vertex < current)
                    {
                        selected = vertex as u16;
                    }
                }
            }
            if selected == NONE {
                break;
            }
            let vertex = selected as usize;
            settled[vertex] = true;
            let start = graph::CSR_ROW_OFFSETS[vertex] as usize;
            let end = graph::CSR_ROW_OFFSETS[vertex + 1] as usize;
            for &edge_index in &graph::CSR_EDGE_INDICES[start..end] {
                let edge = graph::WEIGHTED_EDGES[edge_index as usize];
                let neighbor = edge.neighbor(selected).unwrap() as usize;
                if settled[neighbor] {
                    continue;
                }
                let candidate = distance[vertex] + edge.weight() as u16;
                let existing = distance[neighbor];
                let tie_is_better = candidate == existing
                    && (edge_index < predecessor_edge[neighbor]
                        || (edge_index == predecessor_edge[neighbor]
                            && selected < predecessor_vertex[neighbor]));
                if candidate < existing || tie_is_better {
                    distance[neighbor] = candidate;
                    predecessor_vertex[neighbor] = selected;
                    predecessor_edge[neighbor] = edge_index;
                }
            }
        }
        if distance[target] == NONE {
            return Err(MaterializationError::TargetUnreachable);
        }
        let mut edges = Vec::new();
        let mut current = target;
        while current != source {
            edges.push(predecessor_edge[current]);
            current = predecessor_vertex[current] as usize;
        }
        edges.sort_unstable();
        Ok(edges)
    }

    fn correction_edge_list(workspace: &MaterializerWorkspace) -> Vec<u16> {
        (0..graph::EDGE_COUNT)
            .filter(|&edge| workspace.correction_contains(edge))
            .map(|edge| edge as u16)
            .collect()
    }

    /// The frontier search that the predecessor table replaces. It settles vertices in
    /// increasing (distance, index) order, stops once the target settles, and returns the
    /// sorted edges of the path. It is the oracle for the table.
    fn frontier_path_edges(source: usize, target: usize) -> Result<Vec<u16>, MaterializationError> {
        let mut distance = vec![NONE; graph::VERTEX_COUNT];
        let mut predecessor_edge = vec![NONE; graph::VERTEX_COUNT];
        let mut settled = vec![false; graph::VERTEX_COUNT];
        let mut frontier: Vec<usize> = vec![source];
        distance[source] = 0;
        while !frontier.is_empty() {
            let mut best = 0usize;
            for slot in 1..frontier.len() {
                let (left, right) = (frontier[slot], frontier[best]);
                if distance[left] < distance[right]
                    || (distance[left] == distance[right] && left < right)
                {
                    best = slot;
                }
            }
            let vertex = frontier.swap_remove(best);
            settled[vertex] = true;
            if vertex == target {
                break;
            }
            let start = graph::CSR_ROW_OFFSETS[vertex] as usize;
            let end = graph::CSR_ROW_OFFSETS[vertex + 1] as usize;
            for &edge_index in &graph::CSR_EDGE_INDICES[start..end] {
                let edge = graph::WEIGHTED_EDGES[edge_index as usize];
                let neighbor = edge.neighbor(vertex as u16).unwrap() as usize;
                if settled[neighbor] {
                    continue;
                }
                let candidate = distance[vertex] + edge.weight() as u16;
                let existing = distance[neighbor];
                if existing == NONE {
                    frontier.push(neighbor);
                }
                if candidate < existing
                    || (candidate == existing && edge_index < predecessor_edge[neighbor])
                {
                    distance[neighbor] = candidate;
                    predecessor_edge[neighbor] = edge_index;
                }
            }
        }
        if distance[target] == NONE {
            return Err(MaterializationError::TargetUnreachable);
        }
        let mut edges = Vec::new();
        let mut current = target;
        while current != source {
            let edge_index = predecessor_edge[current];
            edges.push(edge_index);
            current = graph::WEIGHTED_EDGES[edge_index as usize]
                .neighbor(current as u16)
                .unwrap() as usize;
        }
        edges.sort_unstable();
        Ok(edges)
    }

    #[test]
    fn frontier_search_matches_full_scan_reference() {
        let mut random = Xorshift(0x9e37_79b9_7f4a_7c15);
        for _ in 0..400 {
            let source = random.below(graph::VERTEX_COUNT);
            let target = random.below(graph::VERTEX_COUNT);
            if source == target {
                continue;
            }
            let expected = reference_path_edges(source, target);
            let actual = frontier_path_edges(source, target);
            match (expected, actual) {
                (Ok(expected), Ok(actual)) => assert_eq!(actual, expected, "{source} -> {target}"),
                (Err(expected), Err(actual)) => assert_eq!(actual, expected),
                (expected, actual) => panic!("{source} -> {target}: {expected:?} vs {actual:?}"),
            }
        }
    }

    /// The predecessor table reproduces the frontier search for every (non-virtual source,
    /// any other target) pair of the graph.
    #[test]
    fn table_matches_frontier_search_for_every_pair() {
        let mut workspace = MaterializerWorkspace::new();
        let mut pairs = 0usize;
        for source in 0..graph::VERTEX_COUNT {
            if graph::is_virtual(source as u16) {
                continue;
            }
            for target in 0..graph::VERTEX_COUNT {
                if target == source {
                    continue;
                }
                workspace.clear_correction();
                let expected = frontier_path_edges(source, target);
                let actual = workspace
                    .table_path_xor(source as u16, target as u16)
                    .map(|()| {
                        workspace
                            .correction_edges()
                            .map(|edge| edge as u16)
                            .collect::<Vec<u16>>()
                    });
                match (expected, actual) {
                    (Ok(expected), Ok(actual)) => {
                        assert_eq!(actual, expected, "{source} -> {target}")
                    }
                    (Err(expected), Err(actual)) => {
                        assert_eq!(actual, expected, "{source} -> {target}")
                    }
                    (expected, actual) => {
                        panic!("{source} -> {target}: {expected:?} vs {actual:?}")
                    }
                }
                pairs += 1;
            }
        }
        println!(
            "MICROBLOSSOM_R5_CORRECTION_TABLE_PAIRS_PASS graph={} pairs={pairs}",
            graph::GRAPH_ID
        );
    }

    #[test]
    fn materialization_matches_full_scan_reference() {
        let mut workspace = MaterializerWorkspace::new();
        let mut random = Xorshift(0x2545_f491_4f6c_dd1d);
        let virtual_vertices: Vec<u16> = (0..graph::VERTEX_COUNT as u16)
            .filter(|&vertex| graph::is_virtual(vertex))
            .collect();
        let real_vertices: Vec<u16> = (0..graph::VERTEX_COUNT as u16)
            .filter(|&vertex| !graph::is_virtual(vertex))
            .collect();
        let mut correction = [0u16; graph::MAX_CORRECTION_EDGES];
        for _ in 0..200 {
            let defect_count = 1 + random.below(graph::MAX_DEFECTS.min(6));
            let mut defects: Vec<u16> = Vec::new();
            while defects.len() < defect_count {
                let vertex = real_vertices[random.below(real_vertices.len())];
                if !defects.contains(&vertex) {
                    defects.push(vertex);
                }
            }
            defects.sort_unstable();

            let mut matching = Vec::new();
            let mut paired = vec![false; defect_count];
            for node in 0..defect_count {
                if paired[node] {
                    continue;
                }
                paired[node] = true;
                let partner = (node + 1..defect_count).find(|&other| !paired[other]);
                match partner {
                    Some(other) if random.below(2) == 0 => {
                        paired[other] = true;
                        matching.push(MatchingEndpoint::peer(node as u16, other as u16));
                    }
                    _ => {
                        let vertex = virtual_vertices[random.below(virtual_vertices.len())];
                        matching.push(MatchingEndpoint::virtual_vertex(node as u16, vertex));
                    }
                }
            }

            let mut expected = vec![false; graph::EDGE_COUNT];
            for endpoint in &matching {
                let source = defects[endpoint.source_node as usize] as usize;
                let target = match endpoint.target_kind {
                    MATCH_TARGET_PEER_NODE => defects[endpoint.target as usize] as usize,
                    _ => endpoint.target as usize,
                };
                for edge in reference_path_edges(source, target).unwrap() {
                    expected[edge as usize] ^= true;
                }
            }
            let expected: Vec<u16> = (0..graph::EDGE_COUNT)
                .filter(|&edge| expected[edge])
                .map(|edge| edge as u16)
                .collect();

            let result =
                materialize_correction(&mut workspace, &defects, &matching, &mut correction)
                    .unwrap();
            assert_eq!(
                &correction[..result.edge_count],
                expected.as_slice(),
                "{defects:?} {matching:?}"
            );
        }
    }
}

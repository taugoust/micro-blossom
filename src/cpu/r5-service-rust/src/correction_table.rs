//! Predecessor table of the correction materializer.
//!
//! The blob is generated from the graph module by `tools/generate_correction_table.py`
//! (layout described there). For a non-virtual source, a row holds, for every vertex, the
//! position of the predecessor arc in that vertex's CSR row, so a path back to the source
//! is a walk over table lookups.

use crate::graph;

pub const NO_ROW: u16 = u16::MAX;
pub const NO_SLOT: u8 = 0xf;
pub const RANK_BYTES: usize = 2 * graph::VERTEX_COUNT;
pub const ROW_BYTES: usize = (graph::VERTEX_COUNT + 1) / 2;
pub const SOURCE_COUNT: usize = graph::NONVIRTUAL_VERTEX_COUNT;
pub const PEER_OFFSET: usize = RANK_BYTES + SOURCE_COUNT * ROW_BYTES;
pub const BLOB_BYTES: usize = PEER_OFFSET + 2 * graph::ARC_COUNT;

// On the R5 the blob is placed by the link script (`.correction_table`), which keeps it
// out of the TCM sections that hold code, graph tables and the decoder workspace.
#[cfg_attr(target_os = "none", link_section = ".correction_table")]
static BLOB: [u8; BLOB_BYTES] = *include_bytes!(env!("MICROBLOSSOM_R5_CORRECTION_TABLE"));

/// Row of a non-virtual vertex, or `None` when the vertex has no row.
pub fn source_row(source: usize) -> Option<usize> {
    let low = *BLOB.get(2 * source)?;
    let high = *BLOB.get(2 * source + 1)?;
    let rank = u16::from_le_bytes([low, high]);
    if rank == NO_ROW {
        None
    } else {
        Some(rank as usize)
    }
}

/// The vertex a CSR arc leads to, from the row's vertex (the arc's edge's other endpoint).
pub fn arc_peer(arc: usize) -> Option<u16> {
    if arc >= graph::ARC_COUNT {
        return None;
    }
    let low = *BLOB.get(PEER_OFFSET + 2 * arc)?;
    let high = *BLOB.get(PEER_OFFSET + 2 * arc + 1)?;
    Some(u16::from_le_bytes([low, high]))
}

/// Position of the predecessor arc of `vertex` in its CSR row, within the tree of `row`.
pub fn predecessor_slot(row: usize, vertex: usize) -> Option<u8> {
    let byte = *BLOB.get(RANK_BYTES + row * ROW_BYTES + vertex / 2)?;
    Some((byte >> (4 * (vertex & 1))) & 0xf)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Every peer entry is the other endpoint of the arc's edge, from the arc's row vertex.
    #[test]
    fn arc_peers_are_the_other_endpoints() {
        for vertex in 0..graph::VERTEX_COUNT {
            let start = graph::CSR_ROW_OFFSETS[vertex] as usize;
            let end = graph::CSR_ROW_OFFSETS[vertex + 1] as usize;
            for arc in start..end {
                let edge = graph::WEIGHTED_EDGES[graph::CSR_EDGE_INDICES[arc] as usize];
                assert_eq!(arc_peer(arc), edge.neighbor(vertex as u16), "arc {arc}");
            }
        }
        assert_eq!(arc_peer(graph::ARC_COUNT), None);
    }
}

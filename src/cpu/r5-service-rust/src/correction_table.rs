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
pub const BLOB_BYTES: usize = RANK_BYTES + SOURCE_COUNT * ROW_BYTES;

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

/// Position of the predecessor arc of `vertex` in its CSR row, within the tree of `row`.
pub fn predecessor_slot(row: usize, vertex: usize) -> Option<u8> {
    let byte = *BLOB.get(RANK_BYTES + row * ROW_BYTES + vertex / 2)?;
    Some((byte >> (4 * (vertex & 1))) & 0xf)
}

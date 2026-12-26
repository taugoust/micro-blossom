//! Recovery of the pairs an offloading accelerator matched by itself.
//!
//! With offloading (pre-matching), the accelerator matches a defect with a
//! neighbouring defect, or with a virtual (boundary) vertex, over a single
//! tight edge and never reports those defects in an obstacle. When the dual
//! phase ends, every defect missing from the primal matching was matched this
//! way, and the register window does not expose the pairs. They are recovered
//! from the decoding graph.
//!
//! The recovered pairs are a minimum-weight matching of the missing defects
//! over direct edges (defect-defect edges and defect-virtual edges). The
//! accelerator's own pairs are such a matching: they use direct edges, and a
//! lighter one would complete the primal matching to a perfect matching
//! lighter than the minimum the dual phase certified. So the primal matching
//! plus the recovered pairs is a minimum-weight perfect matching of the
//! syndrome. The missing defects split into small components of the
//! direct-edge graph; each component is solved exactly by a bounded
//! depth-first search over the fixed graph tables, without allocation.
//!
//! Ties keep the first matching found: the lowest-weight virtual edge of the
//! lowest member (lowest virtual vertex on equal weight), then its peers in
//! the graph's adjacency order.

use crate::correction_table;
use crate::graph;
use crate::materializer::MatchingEndpoint;

/// The largest component of missing defects solved exactly.
pub const MAX_COMPONENT: usize = 16;
/// Search steps allowed for one component.
pub const SEARCH_BUDGET: u32 = 1 << 16;

const DEFECT_BITMAP_BYTES: usize = (graph::MAX_DEFECTS + 7) / 8;
const NO_PEER: u8 = u8::MAX;
/// `reach` entry of a neighbour index distance that does not fit a byte
const UNBOUNDED: u8 = u8::MAX;
/// `boundary_edge` entry of a vertex without a virtual edge
const NO_EDGE: u16 = u16::MAX;
const _: () = assert!(graph::EDGE_COUNT < NO_EDGE as usize);
const _: () = assert!(graph::MAX_DEFECTS <= u16::MAX as usize);

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum CompletionError {
    /// a matching endpoint names a node outside the syndrome
    InvalidMatching,
    /// more missing defects form one component than `MAX_COMPONENT`
    ComponentTooLarge,
    /// a component has no perfect matching over direct edges
    Unmatchable,
    /// a component exceeded `SEARCH_BUDGET`
    SearchBudget,
    /// the matching buffer cannot hold the recovered pairs
    Capacity,
    GraphInvariant,
}

/// Fixed storage for one completion.
pub struct CompletionWorkspace {
    /// defect indices that are matched (by the primal or by a finished component)
    covered: [u8; DEFECT_BITMAP_BYTES],
    /// defect indices of the current component, ascending
    members: [u16; MAX_COMPONENT],
    member_count: usize,
    /// per search depth: the member matched and its peer position (`NO_PEER`: virtual)
    path: [(u8, u8); MAX_COMPONENT],
    best: [(u8, u8); MAX_COMPONENT],
    best_depth: usize,
    best_weight: u32,
    steps: u32,
    /// per vertex: its defect index in the decode that last named it; valid only
    /// when the current syndrome has that vertex at that index, so it is never cleared
    slot: [u16; graph::VERTEX_COUNT],
    /// per vertex: the edge of its lightest virtual edge (lowest virtual vertex on
    /// equal weight), `NO_EDGE` if it has none; fixed by the graph
    boundary_edge: [u16; graph::VERTEX_COUNT],
    /// per vertex: how far below and above it its neighbours' indices reach
    /// (`UNBOUNDED`: further than a byte); fixed by the graph
    reach: [(u8, u8); graph::VERTEX_COUNT],
    boundary_ready: bool,
}

impl CompletionWorkspace {
    pub const fn new() -> Self {
        Self {
            covered: [0; DEFECT_BITMAP_BYTES],
            members: [0; MAX_COMPONENT],
            member_count: 0,
            path: [(0, 0); MAX_COMPONENT],
            best: [(0, 0); MAX_COMPONENT],
            best_depth: 0,
            best_weight: u32::MAX,
            steps: 0,
            slot: [0; graph::VERTEX_COUNT],
            boundary_edge: [NO_EDGE; graph::VERTEX_COUNT],
            reach: [(UNBOUNDED, UNBOUNDED); graph::VERTEX_COUNT],
            boundary_ready: false,
        }
    }

    /// Initializes the workspace in place, with the graph's boundary table, so
    /// that no decode builds it and no large value passes through the stack.
    ///
    /// # Safety
    /// `destination` must be valid for writes and not point to a live value.
    pub unsafe fn initialize_in_place(destination: *mut Self) {
        unsafe {
            core::ptr::write_bytes(destination, 0, 1);
            let workspace = &mut *destination;
            workspace.best_weight = u32::MAX;
            let _ = workspace.prepare_boundary();
        }
    }

    /// Builds `boundary_edge` and `reach` once.
    fn prepare_boundary(&mut self) -> Result<(), CompletionError> {
        if self.boundary_ready {
            return Ok(());
        }
        let mut vertex = 0usize;
        while vertex < graph::VERTEX_COUNT {
            let mut best: Option<(u32, u16, u16)> = None;
            let (mut below, mut above) = (0usize, 0usize);
            for &edge_index in arcs(vertex as u16)? {
                let (peer, weight) = arc(vertex as u16, edge_index)?;
                let peer_index = peer as usize;
                below = below.max(vertex.saturating_sub(peer_index));
                above = above.max(peer_index.saturating_sub(vertex));
                if graph::is_virtual(peer)
                    && best.map_or(true, |(w, v, _)| (weight, peer) < (w, v))
                {
                    best = Some((weight, peer, edge_index));
                }
            }
            self.boundary_edge[vertex] = best.map_or(NO_EDGE, |(_, _, edge)| edge);
            let byte = |distance: usize| {
                if distance < UNBOUNDED as usize {
                    distance as u8
                } else {
                    UNBOUNDED
                }
            };
            self.reach[vertex] = (byte(below), byte(above));
            vertex += 1;
        }
        self.boundary_ready = true;
        Ok(())
    }

    /// The lightest virtual edge of a vertex: (weight, virtual vertex), lowest
    /// virtual vertex on equal weight.
    fn boundary(&self, vertex: u16) -> Result<Option<(u32, u16)>, CompletionError> {
        let edge = *self
            .boundary_edge
            .get(vertex as usize)
            .ok_or(CompletionError::GraphInvariant)?;
        if edge == NO_EDGE {
            return Ok(None);
        }
        arc(vertex, edge).map(|(peer, weight)| Some((weight, peer)))
    }

    /// Whether an uncovered defect other than `member` lies within the index
    /// reach of `member`'s neighbours (`defects` is strictly increasing). If none
    /// does, no neighbour of `member` is an uncovered defect.
    fn uncovered_within_reach(&self, defects: &[u16], member: usize) -> bool {
        let vertex = defects[member];
        let (below, above) = self.reach[vertex as usize];
        let low = if below == UNBOUNDED { 0 } else { vertex.saturating_sub(below as u16) };
        let high = if above == UNBOUNDED { u16::MAX } else { vertex.saturating_add(above as u16) };
        let mut index = member;
        while index > 0 && defects[index - 1] >= low {
            index -= 1;
            if !self.is_covered(index) {
                return true;
            }
        }
        let mut index = member + 1;
        while index < defects.len() && defects[index] <= high {
            if !self.is_covered(index) {
                return true;
            }
            index += 1;
        }
        false
    }

    /// The defect index of a syndrome vertex.
    fn defect_index(&self, defects: &[u16], vertex: u16) -> Option<usize> {
        let index = *self.slot.get(vertex as usize)? as usize;
        (defects.get(index) == Some(&vertex)).then_some(index)
    }

    fn is_covered(&self, defect: usize) -> bool {
        self.covered[defect / 8] & (1u8 << (defect % 8)) != 0
    }

    fn cover(&mut self, defect: usize) {
        self.covered[defect / 8] |= 1u8 << (defect % 8);
    }

    fn position(&self, defect: usize) -> Option<usize> {
        self.members[..self.member_count]
            .iter()
            .position(|&member| member as usize == defect)
    }
}

impl Default for CompletionWorkspace {
    fn default() -> Self {
        Self::new()
    }
}

/// Arcs (edge indices) of a vertex in the graph's adjacency order.
fn arcs(vertex: u16) -> Result<&'static [u16], CompletionError> {
    let vertex = vertex as usize;
    let start = *graph::CSR_ROW_OFFSETS
        .get(vertex)
        .ok_or(CompletionError::GraphInvariant)? as usize;
    let end = *graph::CSR_ROW_OFFSETS
        .get(vertex + 1)
        .ok_or(CompletionError::GraphInvariant)? as usize;
    graph::CSR_EDGE_INDICES
        .get(start..end)
        .ok_or(CompletionError::GraphInvariant)
}

/// The CSR arc range of a vertex (indices into `graph::CSR_EDGE_INDICES`, in adjacency order).
fn arc_range(vertex: u16) -> Result<core::ops::Range<usize>, CompletionError> {
    let vertex = vertex as usize;
    let start = *graph::CSR_ROW_OFFSETS
        .get(vertex)
        .ok_or(CompletionError::GraphInvariant)? as usize;
    let end = *graph::CSR_ROW_OFFSETS
        .get(vertex + 1)
        .ok_or(CompletionError::GraphInvariant)? as usize;
    if start > end {
        return Err(CompletionError::GraphInvariant);
    }
    Ok(start..end)
}

/// The vertex a CSR arc leads to, from the peer table in the correction-table blob.
fn arc_peer(arc_index: usize) -> Result<u16, CompletionError> {
    correction_table::arc_peer(arc_index).ok_or(CompletionError::GraphInvariant)
}

/// The weight of an arc of `vertex`, read from its edge (only for arcs that are used).
fn arc_weight(vertex: u16, arc_index: usize) -> Result<u32, CompletionError> {
    let edge_index = *graph::CSR_EDGE_INDICES
        .get(arc_index)
        .ok_or(CompletionError::GraphInvariant)?;
    arc(vertex, edge_index).map(|(_, weight)| weight)
}

/// The other end and weight of an arc of `vertex`.
fn arc(vertex: u16, edge_index: u16) -> Result<(u16, u32), CompletionError> {
    let edge = graph::WEIGHTED_EDGES
        .get(edge_index as usize)
        .copied()
        .ok_or(CompletionError::GraphInvariant)?;
    let peer = edge
        .neighbor(vertex)
        .ok_or(CompletionError::GraphInvariant)?;
    if peer as usize >= graph::VERTEX_COUNT {
        return Err(CompletionError::GraphInvariant);
    }
    Ok((peer, edge.weight() as u32))
}

/// Appends to `matching[*count..]` a minimum-weight matching, over direct
/// edges, of every defect that `matching[..*count]` leaves uncovered.
/// Returns the number of pairs appended.
pub fn complete(
    workspace: &mut CompletionWorkspace,
    defects: &[u16],
    matching: &mut [MatchingEndpoint],
    count: &mut usize,
) -> Result<usize, CompletionError> {
    if defects.len() > graph::MAX_DEFECTS || *count > matching.len() {
        return Err(CompletionError::InvalidMatching);
    }
    workspace.prepare_boundary()?;
    // only the bits of this syndrome's defects are read
    for byte in &mut workspace.covered[..(defects.len() + 7) / 8] {
        *byte = 0;
    }
    for (index, &vertex) in defects.iter().enumerate() {
        *workspace
            .slot
            .get_mut(vertex as usize)
            .ok_or(CompletionError::InvalidMatching)? = index as u16;
    }
    for endpoint in &matching[..*count] {
        let source = endpoint.source_node as usize;
        if source >= defects.len() {
            return Err(CompletionError::InvalidMatching);
        }
        workspace.cover(source);
        if endpoint.target_kind == crate::materializer::MATCH_TARGET_PEER_NODE {
            let target = endpoint.target as usize;
            if target >= defects.len() {
                return Err(CompletionError::InvalidMatching);
            }
            workspace.cover(target);
        }
    }

    let first = *count;
    let mut start = 0usize;
    while start < defects.len() {
        if workspace.is_covered(start) {
            start += 1;
            continue;
        }
        if !workspace.uncovered_within_reach(defects, start) {
            // A component of one member: it takes its virtual edge, as the search would.
            workspace.cover(start);
            let (_, virtual_vertex) = workspace
                .boundary(defects[start])?
                .ok_or(CompletionError::Unmatchable)?;
            if *count >= matching.len() {
                return Err(CompletionError::Capacity);
            }
            matching[*count] = MatchingEndpoint::virtual_vertex(start as u16, virtual_vertex);
            *count += 1;
            start += 1;
            continue;
        }
        collect_component(workspace, defects, start)?;
        solve_component(workspace, defects)?;
        emit_component(workspace, defects, matching, count)?;
        start += 1;
    }
    Ok(*count - first)
}

/// Collects the component of uncovered defects connected to `start` by
/// direct edges; marks its members covered.
fn collect_component(
    workspace: &mut CompletionWorkspace,
    defects: &[u16],
    start: usize,
) -> Result<(), CompletionError> {
    workspace.members[0] = start as u16;
    workspace.member_count = 1;
    workspace.cover(start);
    let mut cursor = 0usize;
    while cursor < workspace.member_count {
        let member = workspace.members[cursor] as usize;
        if !workspace.uncovered_within_reach(defects, member) {
            cursor += 1;
            continue;
        }
        let vertex = defects[member];
        for arc_index in arc_range(vertex)? {
            let peer = arc_peer(arc_index)?;
            let Some(peer_defect) = workspace.defect_index(defects, peer) else {
                continue;
            };
            if workspace.is_covered(peer_defect) {
                continue;
            }
            if workspace.member_count == MAX_COMPONENT {
                return Err(CompletionError::ComponentTooLarge);
            }
            workspace.members[workspace.member_count] = peer_defect as u16;
            workspace.member_count += 1;
            workspace.cover(peer_defect);
        }
        cursor += 1;
    }
    workspace.members[..workspace.member_count].sort_unstable();
    Ok(())
}

fn solve_component(
    workspace: &mut CompletionWorkspace,
    defects: &[u16],
) -> Result<(), CompletionError> {
    workspace.best_weight = u32::MAX;
    workspace.best_depth = 0;
    workspace.steps = 0;
    if workspace.member_count == 1 {
        // a lone member can only take its virtual edge (what the search finds)
        let vertex = defects[workspace.members[0] as usize];
        if let Some((weight, _)) = workspace.boundary(vertex)? {
            workspace.path[0] = (0, NO_PEER);
            workspace.best[0] = (0, NO_PEER);
            workspace.best_depth = 1;
            workspace.best_weight = weight;
        }
    } else if workspace.member_count == 2 {
        // Two members: the search's order, without its recursion. First both virtual
        // edges, then each direct edge from the lower member in adjacency order, kept
        // only if strictly lighter.
        let first = defects[workspace.members[0] as usize];
        let second = defects[workspace.members[1] as usize];
        if let (Some((first_weight, _)), Some((second_weight, _))) =
            (workspace.boundary(first)?, workspace.boundary(second)?)
        {
            workspace.best[0] = (0, NO_PEER);
            workspace.best[1] = (1, NO_PEER);
            workspace.best_depth = 2;
            workspace.best_weight = first_weight + second_weight;
        }
        for arc_index in arc_range(first)? {
            if arc_peer(arc_index)? != second {
                continue;
            }
            let edge_weight = arc_weight(first, arc_index)?;
            if edge_weight < workspace.best_weight {
                workspace.best[0] = (0, 1);
                workspace.best_depth = 1;
                workspace.best_weight = edge_weight;
            }
        }
    } else {
        let all = (1u32 << workspace.member_count) - 1;
        search(workspace, defects, all, 0, 0)?;
    }
    if workspace.best_weight == u32::MAX {
        return Err(CompletionError::Unmatchable);
    }
    Ok(())
}

/// Depth-first search over the matchings of the members in `remaining`; keeps
/// the first lightest one in `best`.
fn search(
    workspace: &mut CompletionWorkspace,
    defects: &[u16],
    remaining: u32,
    depth: usize,
    weight: u32,
) -> Result<(), CompletionError> {
    if weight >= workspace.best_weight {
        return Ok(());
    }
    if remaining == 0 {
        workspace.best_weight = weight;
        workspace.best_depth = depth;
        workspace.best[..depth].copy_from_slice(&workspace.path[..depth]);
        return Ok(());
    }
    workspace.steps += 1;
    if workspace.steps > SEARCH_BUDGET {
        return Err(CompletionError::SearchBudget);
    }
    let first = remaining.trailing_zeros() as usize;
    let rest = remaining & !(1u32 << first);
    let vertex = defects[workspace.members[first] as usize];
    if let Some((boundary_weight, _)) = workspace.boundary(vertex)? {
        workspace.path[depth] = (first as u8, NO_PEER);
        search(
            workspace,
            defects,
            rest,
            depth + 1,
            weight + boundary_weight,
        )?;
    }
    for arc_index in arc_range(vertex)? {
        let peer = arc_peer(arc_index)?;
        let Some(peer_defect) = workspace.defect_index(defects, peer) else {
            continue;
        };
        let Some(position) = workspace.position(peer_defect) else {
            continue;
        };
        if rest & (1u32 << position) == 0 {
            continue;
        }
        let edge_weight = arc_weight(vertex, arc_index)?;
        workspace.path[depth] = (first as u8, position as u8);
        search(
            workspace,
            defects,
            rest & !(1u32 << position),
            depth + 1,
            weight + edge_weight,
        )?;
    }
    Ok(())
}

fn emit_component(
    workspace: &CompletionWorkspace,
    defects: &[u16],
    matching: &mut [MatchingEndpoint],
    count: &mut usize,
) -> Result<(), CompletionError> {
    for &(member, peer) in &workspace.best[..workspace.best_depth] {
        if *count >= matching.len() {
            return Err(CompletionError::Capacity);
        }
        let source = workspace.members[member as usize];
        matching[*count] = if peer == NO_PEER {
            let (_, virtual_vertex) = workspace
                .boundary(defects[source as usize])?
                .ok_or(CompletionError::GraphInvariant)?;
            MatchingEndpoint::virtual_vertex(source, virtual_vertex)
        } else {
            MatchingEndpoint::peer(source, workspace.members[peer as usize])
        };
        *count += 1;
    }
    Ok(())
}

const _: () = assert!(MAX_COMPONENT < 32);
const _: () = assert!(MAX_COMPONENT < NO_PEER as usize);

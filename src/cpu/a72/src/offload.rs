//! Completion of the pairs an offloading accelerator matched by itself.
//!
//! With offloading (pre-matching), the accelerator matches a defect with a
//! neighbouring defect, or with a boundary (virtual) vertex, over a single
//! tight edge and never reports those defects to the CPU. When the dual phase
//! ends, every defect missing from the primal module's matching was matched
//! this way. Their pairs are not readable from the register map, so the
//! decoder recovers them from the decoding graph.
//!
//! The recovered pairs are a minimum-weight perfect matching of the missing
//! defects over direct edges (defect-defect edges and defect-boundary edges).
//! The accelerator's own pairs form such a matching too: they use direct
//! edges, and a cheaper one would complete the primal matching to a perfect
//! matching lighter than the minimum. So the primal matching plus the
//! recovered pairs is a minimum-weight perfect matching of the syndrome, and
//! it has the accelerator's total weight. The missing defects are few and
//! split into small components of the direct-edge graph; each component is
//! solved exactly.

use std::cell::RefCell;
use std::collections::HashMap;

/// A matched pair: two defects, or a defect and a virtual vertex.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Pair {
    Peer(u32, u32),
    Virtual(u32, u32),
}

/// The largest component of missing defects solved exactly.
const MAX_COMPONENT: usize = 24;
/// Components up to this size keep their memo in a table indexed by the mask.
const TABLE_COMPONENT: usize = 12;

/// The direct edges of the decoding graph, prepared once so that completing a
/// decode allocates nothing: the cheapest boundary edge of every vertex and its
/// real neighbours, deduplicated to the lightest edge and sorted by vertex.
pub struct DirectEdges {
    boundary: Vec<Option<(i64, u32)>>,
    neighbour_start: Vec<u32>,
    neighbours: Vec<(u32, i64)>,
    scratch: RefCell<Scratch>,
}

/// Buffers reused across decodes.
#[derive(Default)]
struct Scratch {
    /// per graph vertex: (call stamp, local index) when it is missing in the current call
    local_of: Vec<(u32, u32)>,
    stamp: u32,
    /// per missing defect: range of its entries in `local_neighbours`
    local_start: Vec<u32>,
    /// (local index, weight) of the missing neighbours of each missing defect
    local_neighbours: Vec<(usize, i64)>,
    component_of: Vec<usize>,
    members: Vec<usize>,
    table: Vec<Memo>,
    map: HashMap<u32, Option<(i64, Choice)>>,
}

#[derive(Clone, Copy)]
enum Memo {
    Unknown,
    Known(Option<(i64, Choice)>),
}

fn field<'a>(value: &'a serde_json::Value, name: &str) -> Result<&'a serde_json::Value, String> {
    value.get(name).ok_or_else(|| format!("graph has no {name:?}"))
}

fn index(value: &serde_json::Value, what: &str) -> Result<u64, String> {
    value.as_u64().ok_or_else(|| format!("{what} is not an unsigned integer"))
}

impl DirectEdges {
    /// Read the decoding graph (`vertex_num`, `weighted_edges`, `virtual_vertices`).
    pub fn from_graph_json(text: &str) -> Result<Self, String> {
        let graph: serde_json::Value = serde_json::from_str(text).map_err(|error| format!("invalid graph: {error}"))?;
        let vertex_num = index(field(&graph, "vertex_num")?, "vertex_num")? as usize;
        let mut is_virtual = vec![false; vertex_num];
        for virtual_vertex in field(&graph, "virtual_vertices")?
            .as_array()
            .ok_or("virtual_vertices is not an array")?
        {
            let vertex = index(virtual_vertex, "virtual vertex")? as usize;
            *is_virtual
                .get_mut(vertex)
                .ok_or_else(|| format!("virtual vertex {vertex} out of range"))? = true;
        }
        let mut edges = vec![];
        for edge in field(&graph, "weighted_edges")?
            .as_array()
            .ok_or("weighted_edges is not an array")?
        {
            let left = index(field(edge, "l")?, "edge end")? as usize;
            let right = index(field(edge, "r")?, "edge end")? as usize;
            let weight = field(edge, "w")?.as_i64().ok_or("edge weight is not an integer")?;
            if left >= vertex_num || right >= vertex_num || left == right {
                return Err(format!("invalid edge {left}-{right}"));
            }
            edges.push((left as u32, right as u32, weight));
        }
        Ok(Self::new(vertex_num, &is_virtual, &edges))
    }

    fn new(vertex_num: usize, is_virtual: &[bool], edges: &[(u32, u32, i64)]) -> Self {
        let mut boundary: Vec<Option<(i64, u32)>> = vec![None; vertex_num];
        let mut adjacency: Vec<Vec<(u32, i64)>> = vec![vec![]; vertex_num];
        for &(left, right, weight) in edges {
            for (vertex, peer) in [(left, right), (right, left)] {
                if is_virtual[peer as usize] {
                    let best = &mut boundary[vertex as usize];
                    if best.map_or(true, |(w, p)| (weight, peer) < (w, p)) {
                        *best = Some((weight, peer));
                    }
                } else {
                    adjacency[vertex as usize].push((peer, weight));
                }
            }
        }
        let mut neighbour_start = Vec::with_capacity(vertex_num + 1);
        let mut neighbours = vec![];
        for mut list in adjacency {
            neighbour_start.push(neighbours.len() as u32);
            list.sort_unstable();
            list.dedup_by_key(|(peer, _)| *peer); // keeps the lightest edge of each peer
            neighbours.extend(list);
        }
        neighbour_start.push(neighbours.len() as u32);
        Self {
            boundary,
            neighbour_start,
            neighbours,
            scratch: RefCell::new(Scratch::default()),
        }
    }

    pub fn vertex_num(&self) -> usize {
        self.boundary.len()
    }

    /// Append to `pairs` a minimum-weight matching of `missing` (sorted
    /// ascending, distinct real vertices) over direct edges.
    pub fn complete(&self, missing: &[u32], pairs: &mut Vec<Pair>) -> Result<(), String> {
        if missing.is_empty() {
            return Ok(());
        }
        let mut scratch = self.scratch.borrow_mut();
        let Scratch {
            local_of,
            stamp,
            local_start,
            local_neighbours,
            component_of,
            members,
            table,
            map,
        } = &mut *scratch;
        // local index of every missing defect, valid for this call's stamp
        if local_of.len() != self.boundary.len() || *stamp == u32::MAX {
            local_of.clear();
            local_of.resize(self.boundary.len(), (0, 0));
            *stamp = 0;
        }
        *stamp += 1;
        for (i, &vertex) in missing.iter().enumerate() {
            if let Some(entry) = local_of.get_mut(vertex as usize) {
                *entry = (*stamp, i as u32);
            }
        }
        // missing neighbours of every missing defect, in local-index order
        local_start.clear();
        local_neighbours.clear();
        let boundary_of = |vertex: u32| -> Result<Option<(i64, u32)>, String> {
            self.boundary
                .get(vertex as usize)
                .copied()
                .ok_or_else(|| format!("defect {vertex} is not a graph vertex"))
        };
        for &vertex in missing {
            boundary_of(vertex)?;
            local_start.push(local_neighbours.len() as u32);
            let range = self.neighbour_start[vertex as usize] as usize..self.neighbour_start[vertex as usize + 1] as usize;
            for &(peer, weight) in &self.neighbours[range] {
                let (entry_stamp, j) = local_of[peer as usize];
                if entry_stamp == *stamp {
                    local_neighbours.push((j as usize, weight));
                }
            }
        }
        local_start.push(local_neighbours.len() as u32);
        let (local_start, local_neighbours): (&[u32], &[(usize, i64)]) = (local_start, local_neighbours);
        let neighbours_of = move |i: usize| &local_neighbours[local_start[i] as usize..local_start[i + 1] as usize];
        let boundary_at = |i: usize| self.boundary[missing[i] as usize];

        component_of.clear();
        component_of.resize(missing.len(), usize::MAX);
        for start in 0..missing.len() {
            if component_of[start] != usize::MAX {
                continue;
            }
            members.clear();
            members.push(start);
            component_of[start] = start;
            let mut cursor = 0;
            while cursor < members.len() {
                for &(j, _) in neighbours_of(members[cursor]) {
                    if component_of[j] == usize::MAX {
                        component_of[j] = start;
                        members.push(j);
                    }
                }
                cursor += 1;
            }
            match members.len() {
                // the common cases, in closed form with the solver's tie-breaking
                1 => {
                    let i = members[0];
                    let (_, virtual_vertex) = boundary_at(i).ok_or_else(|| unmatched(members, missing))?;
                    pairs.push(Pair::Virtual(missing[i], virtual_vertex));
                }
                2 => {
                    members.sort_unstable();
                    let (i, j) = (members[0], members[1]);
                    let peer = neighbours_of(i).iter().find(|(k, _)| *k == j).map(|&(_, w)| w).unwrap();
                    match (boundary_at(i), boundary_at(j)) {
                        (Some((wi, vi)), Some((wj, vj))) if wi + wj <= peer => {
                            pairs.push(Pair::Virtual(missing[i], vi));
                            pairs.push(Pair::Virtual(missing[j], vj));
                        }
                        _ => pairs.push(Pair::Peer(missing[i], missing[j])),
                    }
                }
                size => {
                    if size > MAX_COMPONENT {
                        return Err(format!(
                            "{size} pre-matched defects form one component (at most {MAX_COMPONENT} supported)"
                        ));
                    }
                    members.sort_unstable();
                    let memo = if size <= TABLE_COMPONENT {
                        table.clear();
                        table.resize(1 << size, Memo::Unknown);
                        MemoStore::Table(table)
                    } else {
                        map.clear();
                        MemoStore::Map(map)
                    };
                    let mut solver = Component {
                        members: &members[..],
                        missing,
                        boundary: &self.boundary,
                        local_start,
                        local_neighbours,
                        memo,
                    };
                    let full = (1u32 << size) - 1;
                    if solver.best(full).is_none() {
                        return Err(unmatched(solver.members, missing));
                    }
                    let mut mask = full;
                    while mask != 0 {
                        let (_, choice) = solver.best(mask).unwrap();
                        let first = mask.trailing_zeros() as usize;
                        let i = solver.members[first];
                        match choice {
                            Choice::Boundary => {
                                pairs.push(Pair::Virtual(missing[i], boundary_at(i).unwrap().1));
                                mask &= !(1 << first);
                            }
                            Choice::Peer(position) => {
                                let j = solver.members[position];
                                pairs.push(Pair::Peer(missing[i], missing[j]));
                                mask &= !(1 << first) & !(1 << position);
                            }
                        }
                    }
                }
            }
        }
        Ok(())
    }
}

fn unmatched(members: &[usize], missing: &[u32]) -> String {
    format!(
        "pre-matched defects {:?} cannot be matched over direct edges",
        members.iter().map(|&i| missing[i]).collect::<Vec<_>>()
    )
}

#[derive(Clone, Copy)]
enum Choice {
    Boundary,
    /// position of the peer in the component
    Peer(usize),
}

enum MemoStore<'a> {
    Table(&'a mut Vec<Memo>),
    Map(&'a mut HashMap<u32, Option<(i64, Choice)>>),
}

struct Component<'m, 'n> {
    /// local indices of the component, ascending
    members: &'m [usize],
    missing: &'n [u32],
    /// boundary edge of every graph vertex
    boundary: &'n [Option<(i64, u32)>],
    local_start: &'n [u32],
    local_neighbours: &'n [(usize, i64)],
    memo: MemoStore<'m>,
}

impl Component<'_, '_> {
    /// Minimum weight of matching the members in `mask`, and the choice for
    /// the first of them. Ties keep the boundary, then the lowest peer.
    fn best(&mut self, mask: u32) -> Option<(i64, Choice)> {
        if mask == 0 {
            return Some((0, Choice::Boundary));
        }
        let known = match &self.memo {
            MemoStore::Table(table) => match table[mask as usize] {
                Memo::Known(value) => Some(value),
                Memo::Unknown => None,
            },
            MemoStore::Map(map) => map.get(&mask).copied(),
        };
        if let Some(value) = known {
            return value;
        }
        let first = mask.trailing_zeros() as usize;
        let i = self.members[first];
        let rest = mask & !(1 << first);
        let mut result: Option<(i64, Choice)> = None;
        if let Some((weight, _)) = self.boundary[self.missing[i] as usize] {
            if let Some((tail, _)) = self.best(rest) {
                result = Some((weight + tail, Choice::Boundary));
            }
        }
        let neighbours = &self.local_neighbours[self.local_start[i] as usize..self.local_start[i + 1] as usize];
        for &(j, weight) in neighbours {
            let position = self.members.binary_search(&j).expect("neighbour outside the component");
            if rest & (1 << position) == 0 {
                continue;
            }
            if let Some((tail, _)) = self.best(rest & !(1 << position)) {
                if result.map_or(true, |(current, _)| weight + tail < current) {
                    result = Some((weight + tail, Choice::Peer(position)));
                }
            }
        }
        match &mut self.memo {
            MemoStore::Table(table) => table[mask as usize] = Memo::Known(result),
            MemoStore::Map(map) => {
                map.insert(mask, result);
            }
        }
        result
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn graph() -> DirectEdges {
        // 0 - 1 - 2 - 3 (real), 4 and 5 virtual: 0-4 (w 6), 3-5 (w 2), 1-2 (w 2), 0-1 (w 4), 2-3 (w 4)
        DirectEdges::from_graph_json(
            r#"{"vertex_num":6,"virtual_vertices":[4,5],"weighted_edges":[
            {"l":0,"r":1,"w":4},{"l":1,"r":2,"w":2},{"l":2,"r":3,"w":4},{"l":0,"r":4,"w":6},{"l":3,"r":5,"w":2}]}"#,
        )
        .unwrap()
    }

    #[test]
    fn pairs_and_boundaries() {
        let graph = graph();
        let mut pairs = vec![];
        graph.complete(&[0, 1, 2, 3], &mut pairs).unwrap();
        // 0-1 (4) + 2-3 (4) = 8 beats 0-4 (6) + 1-2 (2) + 3-5 (2) = 10
        assert_eq!(pairs, vec![Pair::Peer(0, 1), Pair::Peer(2, 3)]);
        pairs.clear();
        graph.complete(&[3], &mut pairs).unwrap();
        assert_eq!(pairs, vec![Pair::Virtual(3, 5)]);
        pairs.clear();
        assert!(graph.complete(&[1], &mut pairs).is_err());
    }

    /// The first implementation (per-decode maps), kept as the reference
    /// the prepared one must reproduce pair for pair.
    mod reference {
        use super::super::Pair;
        use std::collections::HashMap;

        /// The largest component of missing defects solved exactly.
        const MAX_COMPONENT: usize = 24;

        pub struct ReferenceEdges {
            /// (neighbour, weight) of every vertex
            adjacency: Vec<Vec<(u32, i64)>>,
            is_virtual: Vec<bool>,
        }

        #[allow(dead_code)]
        fn field<'a>(value: &'a serde_json::Value, name: &str) -> Result<&'a serde_json::Value, String> {
            value.get(name).ok_or_else(|| format!("graph has no {name:?}"))
        }

        #[allow(dead_code)]
        fn index(value: &serde_json::Value, what: &str) -> Result<u64, String> {
            value.as_u64().ok_or_else(|| format!("{what} is not an unsigned integer"))
        }

        impl ReferenceEdges {
            /// Read the decoding graph (`vertex_num`, `weighted_edges`, `virtual_vertices`).
            #[allow(dead_code)]
            pub fn from_graph_json(text: &str) -> Result<Self, String> {
                let graph: serde_json::Value =
                    serde_json::from_str(text).map_err(|error| format!("invalid graph: {error}"))?;
                let vertex_num = index(field(&graph, "vertex_num")?, "vertex_num")? as usize;
                let mut adjacency = vec![vec![]; vertex_num];
                let mut is_virtual = vec![false; vertex_num];
                for virtual_vertex in field(&graph, "virtual_vertices")?
                    .as_array()
                    .ok_or("virtual_vertices is not an array")?
                {
                    let vertex = index(virtual_vertex, "virtual vertex")? as usize;
                    *is_virtual
                        .get_mut(vertex)
                        .ok_or_else(|| format!("virtual vertex {vertex} out of range"))? = true;
                }
                for edge in field(&graph, "weighted_edges")?
                    .as_array()
                    .ok_or("weighted_edges is not an array")?
                {
                    let left = index(field(edge, "l")?, "edge end")? as usize;
                    let right = index(field(edge, "r")?, "edge end")? as usize;
                    let weight = field(edge, "w")?.as_i64().ok_or("edge weight is not an integer")?;
                    if left >= vertex_num || right >= vertex_num || left == right {
                        return Err(format!("invalid edge {left}-{right}"));
                    }
                    adjacency[left].push((right as u32, weight));
                    adjacency[right].push((left as u32, weight));
                }
                Ok(Self { adjacency, is_virtual })
            }

            /// Append to `pairs` a minimum-weight matching of `missing` (sorted
            /// ascending, distinct real vertices) over direct edges.
            pub fn complete(&self, missing: &[u32], pairs: &mut Vec<Pair>) -> Result<(), String> {
                if missing.is_empty() {
                    return Ok(());
                }
                let local: HashMap<u32, usize> = missing.iter().enumerate().map(|(i, &v)| (v, i)).collect();
                // cheapest boundary edge and lightest edge to every other missing defect
                let mut boundary: Vec<Option<(i64, u32)>> = vec![None; missing.len()];
                let mut neighbours: Vec<Vec<(usize, i64)>> = vec![vec![]; missing.len()];
                for (i, &vertex) in missing.iter().enumerate() {
                    let edges = self
                        .adjacency
                        .get(vertex as usize)
                        .ok_or_else(|| format!("defect {vertex} is not a graph vertex"))?;
                    for &(peer, weight) in edges {
                        if self.is_virtual[peer as usize] {
                            if boundary[i].map_or(true, |(best, best_peer)| (weight, peer) < (best, best_peer)) {
                                boundary[i] = Some((weight, peer));
                            }
                        } else if let Some(&j) = local.get(&peer) {
                            match neighbours[i].iter_mut().find(|(k, _)| *k == j) {
                                Some(entry) => entry.1 = entry.1.min(weight),
                                None => neighbours[i].push((j, weight)),
                            }
                        }
                    }
                    neighbours[i].sort_unstable();
                }
                // connected components of the direct-edge graph, solved one by one
                let mut component_of = vec![usize::MAX; missing.len()];
                for start in 0..missing.len() {
                    if component_of[start] != usize::MAX {
                        continue;
                    }
                    let mut members = vec![start];
                    component_of[start] = start;
                    let mut cursor = 0;
                    while cursor < members.len() {
                        for &(j, _) in neighbours[members[cursor]].iter() {
                            if component_of[j] == usize::MAX {
                                component_of[j] = start;
                                members.push(j);
                            }
                        }
                        cursor += 1;
                    }
                    members.sort_unstable();
                    if members.len() > MAX_COMPONENT {
                        return Err(format!(
                            "{} pre-matched defects form one component (at most {MAX_COMPONENT} supported)",
                            members.len()
                        ));
                    }
                    let mut solver = Component {
                        members: &members,
                        boundary: &boundary,
                        neighbours: &neighbours,
                        memo: HashMap::new(),
                    };
                    let full = (1u32 << members.len()) - 1;
                    if solver.best(full).is_none() {
                        return Err(format!(
                            "pre-matched defects {:?} cannot be matched over direct edges",
                            members.iter().map(|&i| missing[i]).collect::<Vec<_>>()
                        ));
                    }
                    let mut mask = full;
                    while mask != 0 {
                        let (_, choice) = solver.best(mask).unwrap();
                        let first = mask.trailing_zeros() as usize;
                        let i = members[first];
                        match choice {
                            Choice::Boundary => {
                                pairs.push(Pair::Virtual(missing[i], boundary[i].unwrap().1));
                                mask &= !(1 << first);
                            }
                            Choice::Peer(position) => {
                                let j = members[position];
                                pairs.push(Pair::Peer(missing[i], missing[j]));
                                mask &= !(1 << first) & !(1 << position);
                            }
                        }
                    }
                }
                Ok(())
            }
        }

        #[derive(Clone, Copy)]
        enum Choice {
            Boundary,
            /// position of the peer in the component
            Peer(usize),
        }

        struct Component<'a> {
            members: &'a [usize],
            boundary: &'a [Option<(i64, u32)>],
            neighbours: &'a [Vec<(usize, i64)>],
            memo: HashMap<u32, Option<(i64, Choice)>>,
        }

        impl Component<'_> {
            /// Minimum weight of matching the members in `mask`, and the choice for
            /// the first of them. Ties keep the boundary, then the lowest peer.
            fn best(&mut self, mask: u32) -> Option<(i64, Choice)> {
                if mask == 0 {
                    return Some((0, Choice::Boundary));
                }
                if let Some(&known) = self.memo.get(&mask) {
                    return known;
                }
                let first = mask.trailing_zeros() as usize;
                let i = self.members[first];
                let rest = mask & !(1 << first);
                let mut result: Option<(i64, Choice)> = None;
                if let Some((weight, _)) = self.boundary[i] {
                    if let Some((tail, _)) = self.best(rest) {
                        result = Some((weight + tail, Choice::Boundary));
                    }
                }
                for &(j, weight) in self.neighbours[i].iter() {
                    let position = self.members.binary_search(&j).expect("neighbour outside the component");
                    if rest & (1 << position) == 0 {
                        continue;
                    }
                    if let Some((tail, _)) = self.best(rest & !(1 << position)) {
                        if result.map_or(true, |(current, _)| weight + tail < current) {
                            result = Some((weight + tail, Choice::Peer(position)));
                        }
                    }
                }
                self.memo.insert(mask, result);
                result
            }
        }

        impl ReferenceEdges {
            pub fn new(vertex_num: usize, is_virtual: &[bool], edges: &[(u32, u32, i64)]) -> Self {
                let mut adjacency = vec![vec![]; vertex_num];
                for &(l, r, w) in edges {
                    adjacency[l as usize].push((r, w));
                    adjacency[r as usize].push((l, w));
                }
                Self {
                    adjacency,
                    is_virtual: is_virtual.to_vec(),
                }
            }
        }
    }

    /// xorshift: deterministic random graphs without a dependency
    struct Random(u64);
    impl Random {
        fn next(&mut self, bound: u64) -> u64 {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            self.0 % bound
        }
    }

    #[test]
    fn same_pairs_as_the_reference() {
        let mut random = Random(0x9e3779b97f4a7c15);
        let mut pairs = vec![];
        let mut expected = vec![];
        for _ in 0..300 {
            let real = 4 + random.next(40) as usize;
            let virtual_count = 1 + random.next(6) as usize;
            let vertex_num = real + virtual_count;
            let is_virtual: Vec<bool> = (0..vertex_num).map(|v| v >= real).collect();
            let mut edges = vec![];
            for _ in 0..(real * 2 + random.next(real as u64) as usize) {
                let l = random.next(real as u64) as u32;
                let r = random.next(vertex_num as u64) as u32;
                if l != r {
                    // few distinct weights: many ties
                    edges.push((l, r, 2 * (1 + random.next(3) as i64)));
                }
            }
            let prepared = DirectEdges::new(vertex_num, &is_virtual, &edges);
            let reference = reference::ReferenceEdges::new(vertex_num, &is_virtual, &edges);
            for _ in 0..50 {
                let mut missing: Vec<u32> = (0..real as u32).filter(|_| random.next(3) == 0).collect();
                missing.truncate(16);
                pairs.clear();
                expected.clear();
                let got = prepared.complete(&missing, &mut pairs);
                let want = reference.complete(&missing, &mut expected);
                assert_eq!(got.is_ok(), want.is_ok(), "missing {missing:?}: {got:?} vs {want:?}");
                if want.is_ok() {
                    assert_eq!(pairs, expected, "missing {missing:?}");
                }
            }
        }
    }
}

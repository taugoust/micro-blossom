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

use std::collections::HashMap;

/// A matched pair: two defects, or a defect and a virtual vertex.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Pair {
    Peer(u32, u32),
    Virtual(u32, u32),
}

/// The largest component of missing defects solved exactly.
const MAX_COMPONENT: usize = 24;

pub struct DirectEdges {
    /// (neighbour, weight) of every vertex
    adjacency: Vec<Vec<(u32, i64)>>,
    is_virtual: Vec<bool>,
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

    pub fn vertex_num(&self) -> usize {
        self.adjacency.len()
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
}

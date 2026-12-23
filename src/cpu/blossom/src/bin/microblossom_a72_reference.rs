//! Generate decode cases for the A72 MicroBlossom binary and check its results
//! against the serial minimum-weight perfect matching reference.
//!
//! ```sh
//! microblossom_a72_reference generate GRAPH.json CASES.defects --cases 200 --seed 1 --error-rate 0.05
//! microblossom_a72_reference compare GRAPH.json CASES.defects A72.log
//! microblossom_a72_reference expected GRAPH.json CASES.defects EXPECTED.txt
//! microblossom_a72_reference canonical GRAPH.json CASES.defects A72.log OBSERVED.txt
//! microblossom_a72_reference corrections GRAPH.json CASES.defects A72.log CORRECTIONS.jsonl
//! microblossom_a72_reference layers GRAPH.json LAYERS.txt
//! microblossom_a72_reference prematch GRAPH.json CASES.defects A72.log PRE_MATCHINGS.jsonl
//! ```
//!
//! `layers` writes the graph's layer table for the A72 binary's `--layers`:
//! `num_layers N`, then one `VERTEX LAYER` line per vertex of a measurement
//! round (the graph's `layer_fusion.vertex_layer_id`).
//!
//! `expected` writes one line per case with the minimum matching and
//! correction weights found by the serial fusion-blossom solver. `canonical`
//! writes the same line for the A72's matching after checking that it is a
//! valid perfect matching whose correction reproduces the syndrome, so a
//! correct decoder's file is byte-identical to the expected file.
//!
//! `corrections` writes one JSON line per case with the correction edges of the
//! A72's matching (edge indices of the graph), its counters (MMIO accesses,
//! obstacles) and fusion-blossom's correction. It fails unless every matching
//! is a valid perfect matching of minimum weight.
//!
//! `prematch` checks the pairs the A72 completed for an offloading
//! accelerator (`prematched=` in its log) against the pairs the simulated
//! accelerator really matched by itself (the bridge's `--pre-matchings` log):
//! for every decode, the same defects and the same total weight.
//!
//! The defects file uses the embedded firmware format: little-endian `u32`
//! vertex indices, each syndrome terminated by `0xffffffff`.

use fusion_blossom::dual_module::*;
use fusion_blossom::mwpm_solver::{PrimalDualSolver, SolverSerial};
use fusion_blossom::pointers::*;
use fusion_blossom::primal_module::{PerfectMatching, SubGraphBuilder};
use fusion_blossom::util::*;
use micro_blossom::resources::MicroBlossomSingle;
use micro_blossom::simulation_tcp_client::PreMatchingData;
use rand::{Rng, SeedableRng};
use rand_xoshiro::Xoshiro256StarStar;
use std::cmp::Reverse;
use std::collections::{BTreeMap, BTreeSet, BinaryHeap};
use std::process::ExitCode;

fn load_graph(path: &str) -> Result<MicroBlossomSingle, String> {
    let json = std::fs::read_to_string(path).map_err(|error| format!("cannot read {path}: {error}"))?;
    serde_json::from_str(&json).map_err(|error| format!("cannot parse {path}: {error}"))
}

fn read_cases(path: &str) -> Result<Vec<Vec<VertexIndex>>, String> {
    let bytes = std::fs::read(path).map_err(|error| format!("cannot read {path}: {error}"))?;
    if bytes.len() % 4 != 0 {
        return Err(format!("{path} is not a sequence of u32 words"));
    }
    let mut cases = vec![];
    let mut current = vec![];
    for chunk in bytes.chunks_exact(4) {
        let word = u32::from_le_bytes(chunk.try_into().unwrap());
        if word == u32::MAX {
            cases.push(std::mem::take(&mut current));
        } else {
            current.push(word as VertexIndex);
        }
    }
    if !current.is_empty() {
        return Err(format!("{path} ends without a syndrome terminator"));
    }
    Ok(cases)
}

fn option_value(args: &[String], name: &str) -> Result<Option<String>, String> {
    match args.iter().position(|arg| arg == name) {
        Some(index) => args
            .get(index + 1)
            .cloned()
            .map(Some)
            .ok_or_else(|| format!("{name} requires a value")),
        None => Ok(None),
    }
}

/// Sample independent edge errors and keep every syndrome with at least one defect.
fn generate(args: &[String]) -> Result<(), String> {
    let graph = load_graph(&args[0])?;
    let output = &args[1];
    let cases: usize = option_value(args, "--cases")?
        .map_or(Ok(100), |value| value.parse())
        .map_err(|error| format!("invalid --cases: {error}"))?;
    let seed: u64 = option_value(args, "--seed")?
        .map_or(Ok(1), |value| value.parse())
        .map_err(|error| format!("invalid --seed: {error}"))?;
    let error_rate: f64 = option_value(args, "--error-rate")?
        .map_or(Ok(0.05), |value| value.parse())
        .map_err(|error| format!("invalid --error-rate: {error}"))?;
    let max_defects: Option<usize> = option_value(args, "--edge-cases")?
        .map(|value| value.parse())
        .transpose()
        .map_err(|error| format!("invalid --edge-cases: {error}"))?;
    let virtual_vertices: BTreeSet<usize> = graph.virtual_vertices.iter().cloned().collect();
    let mut rng = Xoshiro256StarStar::seed_from_u64(seed);
    let mut words: Vec<u32> = vec![];
    let mut produced = 0;
    let mut total_defects = 0;
    // Fixed cases first: no defect, one defect, two neighbouring defects, and
    // the largest syndrome the accelerator accepts taken from either end of
    // the real vertex range.
    let mut edge_cases: Vec<Vec<usize>> = vec![];
    if let Some(max_defects) = max_defects {
        let real: Vec<usize> = (0..graph.vertex_num)
            .filter(|vertex| !virtual_vertices.contains(vertex))
            .collect();
        if max_defects == 0 || max_defects > real.len() {
            return Err(format!(
                "--edge-cases {max_defects} must be between 1 and the {} real vertices",
                real.len()
            ));
        }
        edge_cases.push(vec![]);
        edge_cases.push(vec![real[0]]);
        if let Some(edge) = graph
            .weighted_edges
            .iter()
            .find(|edge| !virtual_vertices.contains(&edge.l) && !virtual_vertices.contains(&edge.r))
        {
            edge_cases.push(vec![edge.l.min(edge.r), edge.l.max(edge.r)]);
        }
        edge_cases.push(real[..max_defects].to_vec());
        if max_defects < real.len() {
            edge_cases.push(real[real.len() - max_defects..].to_vec());
        }
    }
    for defects in edge_cases.iter() {
        total_defects += defects.len();
        words.extend(defects.iter().map(|&vertex| vertex as u32));
        words.push(u32::MAX);
    }
    while produced < cases {
        let mut parity = vec![false; graph.vertex_num];
        for edge in graph.weighted_edges.iter() {
            if rng.gen::<f64>() < error_rate {
                parity[edge.l] ^= true;
                parity[edge.r] ^= true;
            }
        }
        let defects: Vec<usize> = (0..graph.vertex_num)
            .filter(|vertex| parity[*vertex] && !virtual_vertices.contains(vertex))
            .collect();
        if defects.is_empty() {
            continue;
        }
        total_defects += defects.len();
        words.extend(defects.iter().map(|&vertex| vertex as u32));
        words.push(u32::MAX);
        produced += 1;
    }
    let bytes: Vec<u8> = words.iter().flat_map(|word| word.to_le_bytes()).collect();
    std::fs::write(output, bytes).map_err(|error| format!("cannot write {output}: {error}"))?;
    println!(
        "A72_CASES cases={} random_cases={cases} edge_cases={} seed={seed} error_rate={error_rate} mean_defects={:.2}",
        cases + edge_cases.len(),
        edge_cases.len(),
        total_defects as f64 / (cases + edge_cases.len()).max(1) as f64
    );
    Ok(())
}

/// Shortest-path distance between two vertices of the decoding graph.
struct Distances {
    adjacency: Vec<Vec<(usize, Weight)>>,
}

impl Distances {
    fn new(initializer: &SolverInitializer) -> Self {
        let mut adjacency = vec![vec![]; initializer.vertex_num as usize];
        for &(left, right, weight) in initializer.weighted_edges.iter() {
            adjacency[left as usize].push((right as usize, weight));
            adjacency[right as usize].push((left as usize, weight));
        }
        Self { adjacency }
    }

    fn between(&self, source: usize, target: usize) -> Option<Weight> {
        let mut best = vec![Weight::MAX; self.adjacency.len()];
        let mut queue = BinaryHeap::new();
        best[source] = 0;
        queue.push(Reverse((0, source)));
        while let Some(Reverse((distance, vertex))) = queue.pop() {
            if vertex == target {
                return Some(distance);
            }
            if distance > best[vertex] {
                continue;
            }
            for &(next, weight) in self.adjacency[vertex].iter() {
                let candidate = distance + weight;
                if candidate < best[next] {
                    best[next] = candidate;
                    queue.push(Reverse((candidate, next)));
                }
            }
        }
        None
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Pair {
    Peer(usize, usize),
    Virtual(usize, usize),
}

struct CaseResult {
    defects: Vec<usize>,
    matching: Vec<Pair>,
    /// pairs the A72 completed for an offloading accelerator (part of `matching`)
    prematched: Vec<Pair>,
    fields: BTreeMap<String, u64>,
}

fn parse_pairs(value: &str) -> Result<Vec<Pair>, String> {
    let mut pairs = vec![];
    if value != "-" {
        for item in value.split(';') {
            let parts: Vec<&str> = item.split(':').collect();
            if parts.len() != 3 {
                return Err(format!("malformed matching {item:?}"));
            }
            let a = parts[1].parse::<usize>().map_err(|error| error.to_string())?;
            let b = parts[2].parse::<usize>().map_err(|error| error.to_string())?;
            pairs.push(match parts[0] {
                "p" => Pair::Peer(a, b),
                "v" => Pair::Virtual(a, b),
                other => return Err(format!("unknown matching kind {other:?}")),
            });
        }
    }
    Ok(pairs)
}

fn parse_case_line(line: &str) -> Result<(usize, CaseResult), String> {
    let mut index = None;
    let mut defects = None;
    let mut matching = None;
    let mut prematched = vec![];
    let mut fields = BTreeMap::new();
    for token in line.split_whitespace().skip(1) {
        let (key, value) = token.split_once('=').ok_or_else(|| format!("malformed token {token:?}"))?;
        let parse_list = |value: &str| -> Result<Vec<usize>, String> {
            if value == "-" {
                return Ok(vec![]);
            }
            value
                .split(',')
                .map(|item| item.parse::<usize>().map_err(|error| format!("bad vertex {item:?}: {error}")))
                .collect()
        };
        match key {
            "index" => index = Some(value.parse::<usize>().map_err(|error| error.to_string())?),
            "defects" => defects = Some(parse_list(value)?),
            "matching" => matching = Some(parse_pairs(value)?),
            "prematched" => prematched = parse_pairs(value)?,
            other => {
                fields.insert(
                    other.to_string(),
                    value.parse::<u64>().map_err(|error| format!("bad {other}: {error}"))?,
                );
            }
        }
    }
    Ok((
        index.ok_or("missing index")?,
        CaseResult {
            defects: defects.ok_or("missing defects")?,
            matching: matching.ok_or("missing matching")?,
            prematched,
            fields,
        },
    ))
}

fn defect_node(index: usize, vertex: usize, belonging: &DualModuleInterfaceWeak) -> DualNodePtr {
    DualNodePtr::new_value(DualNode {
        index: index as NodeIndex,
        class: DualNodeClass::DefectVertex {
            defect_index: vertex as VertexIndex,
        },
        defect_size: nonzero::nonzero!(1usize),
        grow_state: DualNodeGrowState::Stay,
        parent_blossom: None,
        dual_variable_cache: (0, 0),
        belonging: belonging.clone(),
    })
}

fn matching_weight(distances: &Distances, matching: &PerfectMatching) -> Result<Weight, String> {
    let vertex_of = |ptr: &DualNodePtr| match ptr.read_recursive().class {
        DualNodeClass::DefectVertex { defect_index } => defect_index as usize,
        _ => unreachable!("perfect matchings only contain defect vertices"),
    };
    let mut weight = 0;
    let pairs = matching
        .peer_matchings
        .iter()
        .map(|(a, b)| (vertex_of(a), vertex_of(b)))
        .chain(matching.virtual_matchings.iter().map(|(a, v)| (vertex_of(a), *v as usize)));
    for (a, b) in pairs {
        weight += distances
            .between(a, b)
            .ok_or_else(|| format!("vertices {a} and {b} are disconnected"))?;
    }
    Ok(weight)
}

/// Return a description of the mismatch, if any.
fn check_case(
    initializer: &SolverInitializer,
    distances: &Distances,
    virtual_vertices: &BTreeSet<usize>,
    reference: &mut SolverSerial,
    expected_defects: &[VertexIndex],
    result: &CaseResult,
) -> Result<Option<String>, String> {
    let expected: Vec<usize> = expected_defects.iter().map(|&v| v as usize).collect();
    if result.defects != expected {
        return Ok(Some(format!(
            "decoded defects {:?} differ from input {:?}",
            result.defects, expected
        )));
    }
    // the matching must cover every defect exactly once
    let mut covered: BTreeMap<usize, usize> = BTreeMap::new();
    for pair in result.matching.iter() {
        match *pair {
            Pair::Peer(a, b) => {
                *covered.entry(a).or_default() += 1;
                *covered.entry(b).or_default() += 1;
            }
            Pair::Virtual(a, v) => {
                *covered.entry(a).or_default() += 1;
                if !virtual_vertices.contains(&v) {
                    return Ok(Some(format!("defect {a} matched to non-virtual vertex {v}")));
                }
            }
        }
    }
    let expected_cover: BTreeMap<usize, usize> = expected.iter().map(|&v| (v, 1)).collect();
    if covered != expected_cover {
        return Ok(Some(format!("matching does not cover each defect exactly once: {covered:?}")));
    }

    let interface = DualModuleInterfacePtr::new_empty();
    let belonging = interface.downgrade();
    let node_of: BTreeMap<usize, usize> = expected.iter().enumerate().map(|(index, &v)| (v, index)).collect();
    let mut matching = PerfectMatching::new();
    for pair in result.matching.iter() {
        match *pair {
            Pair::Peer(a, b) => matching.peer_matchings.push((
                defect_node(node_of[&a], a, &belonging),
                defect_node(node_of[&b], b, &belonging),
            )),
            Pair::Virtual(a, v) => matching
                .virtual_matchings
                .push((defect_node(node_of[&a], a, &belonging), v as VertexIndex)),
        }
    }
    let mut builder = SubGraphBuilder::new(initializer);
    builder.load_perfect_matching(&matching);
    let correction = builder.get_subgraph();
    let correction_weight = builder.total_weight();
    let syndrome = initializer.syndrome_of(&correction);
    let expected_syndrome: BTreeSet<VertexIndex> = expected_defects.iter().cloned().collect();
    if syndrome != expected_syndrome {
        return Ok(Some(format!("correction {correction:?} has syndrome {syndrome:?}")));
    }
    let a72_matching_weight = matching_weight(distances, &matching)?;

    reference.clear();
    reference.solve_visualizer(&SyndromePattern::new_vertices(expected_defects.to_vec()), None);
    let reference_matching = reference.perfect_matching_visualizer(None);
    let reference_matching_weight = matching_weight(distances, &reference_matching)?;
    let reference_correction = reference.subgraph_visualizer(None);
    builder.load_subgraph(&reference_correction);
    let reference_correction_weight = builder.total_weight();

    if a72_matching_weight != reference_matching_weight || correction_weight != reference_correction_weight {
        return Ok(Some(format!(
            "matching weight {a72_matching_weight} vs reference {reference_matching_weight}, \
             correction weight {correction_weight} vs reference {reference_correction_weight}"
        )));
    }
    Ok(None)
}

#[derive(Default)]
struct Stat {
    sum: u64,
    min: u64,
    max: u64,
    count: u64,
}

impl Stat {
    fn add(&mut self, value: u64) {
        if self.count == 0 || value < self.min {
            self.min = value;
        }
        self.max = self.max.max(value);
        self.sum += value;
        self.count += 1;
    }
    fn describe(&self) -> String {
        let mean = if self.count == 0 {
            0.0
        } else {
            self.sum as f64 / self.count as f64
        };
        format!("mean={mean:.2} min={} max={}", self.min, self.max)
    }
}

fn compare(args: &[String]) -> Result<bool, String> {
    let graph = load_graph(&args[0])?;
    let cases = read_cases(&args[1])?;
    let log = std::fs::read_to_string(&args[2]).map_err(|error| format!("cannot read {}: {error}", args[2]))?;
    let initializer = graph.get_initializer();
    let distances = Distances::new(&initializer);
    let virtual_vertices: BTreeSet<usize> = graph.virtual_vertices.iter().cloned().collect();
    let mut reference = SolverSerial::new(&initializer);

    let mut results = BTreeMap::new();
    for line in log.lines().filter(|line| line.starts_with("A72_CASE ")) {
        let (index, result) = parse_case_line(line)?;
        if results.insert(index, result).is_some() {
            return Err(format!("duplicate result for case {index}"));
        }
    }

    let mut mismatches = 0usize;
    let mut checked = 0usize;
    let mut stats: BTreeMap<&str, Stat> = BTreeMap::new();
    for (index, defects) in cases.iter().enumerate() {
        let Some(result) = results.get(&index) else {
            mismatches += 1;
            println!("A72_MISMATCH index={index} missing result");
            continue;
        };
        checked += 1;
        if let Some(reason) = check_case(&initializer, &distances, &virtual_vertices, &mut reference, defects, result)? {
            mismatches += 1;
            println!("A72_MISMATCH index={index} {reason}");
        }
        for key in [
            "reads",
            "writes",
            "load_reads",
            "load_writes",
            "solve_reads",
            "solve_writes",
            "reset_reads",
            "reset_writes",
            "obstacles",
        ] {
            if let Some(&value) = result.fields.get(key) {
                stats.entry(key).or_default().add(value);
            }
        }
        let prematched_defects = result
            .prematched
            .iter()
            .map(|pair| match pair {
                Pair::Peer(..) => 2,
                Pair::Virtual(..) => 1,
            })
            .sum::<u64>();
        stats.entry("prematched_defects").or_default().add(prematched_defects);
        if let (Some(&reads), Some(&writes), false) =
            (result.fields.get("reads"), result.fields.get("writes"), defects.is_empty())
        {
            let per_defect = |value: u64| (value as f64 / defects.len() as f64 * 100.0).round() as u64;
            stats.entry("reads_per_defect_x100").or_default().add(per_defect(reads));
            stats.entry("writes_per_defect_x100").or_default().add(per_defect(writes));
        }
    }
    if results.len() > cases.len() {
        mismatches += results.len() - cases.len();
        println!("A72_MISMATCH {} results without an input case", results.len() - cases.len());
    }
    for (key, stat) in stats.iter() {
        println!("A72_MMIO {key} {}", stat.describe());
    }
    println!("A72_COMPARE cases={} checked={checked} mismatches={mismatches}", cases.len());
    Ok(mismatches == 0 && checked > 0)
}

/// Fusion-blossom's minimum weights for one syndrome.
fn reference_weights(
    distances: &Distances,
    builder: &mut SubGraphBuilder,
    reference: &mut SolverSerial,
    defects: &[VertexIndex],
) -> Result<(Weight, Weight), String> {
    reference.clear();
    reference.solve_visualizer(&SyndromePattern::new_vertices(defects.to_vec()), None);
    let matching = reference.perfect_matching_visualizer(None);
    let matching_weight = matching_weight(distances, &matching)?;
    let correction = reference.subgraph_visualizer(None);
    builder.load_subgraph(&correction);
    Ok((matching_weight, builder.total_weight()))
}

fn canonical_line(index: usize, defects: &[VertexIndex], weights: Result<(Weight, Weight), String>) -> String {
    let defects: Vec<String> = defects.iter().map(|vertex| vertex.to_string()).collect();
    let defects = if defects.is_empty() {
        "-".to_string()
    } else {
        defects.join(",")
    };
    match weights {
        Ok((matching, correction)) => {
            format!("index={index} defects={defects} matching_weight={matching} correction_weight={correction}\n")
        }
        Err(reason) => format!("index={index} defects={defects} invalid={}\n", reason.replace(' ', "_")),
    }
}

/// The weights of the A72's matching, or why it is not a valid perfect matching.
fn a72_weights(
    initializer: &SolverInitializer,
    distances: &Distances,
    virtual_vertices: &BTreeSet<usize>,
    expected_defects: &[VertexIndex],
    result: &CaseResult,
) -> Result<(Weight, Weight, Vec<EdgeIndex>), String> {
    let expected: Vec<usize> = expected_defects.iter().map(|&v| v as usize).collect();
    if result.defects != expected {
        return Err(format!("decoded defects {:?}", result.defects));
    }
    let mut covered: BTreeMap<usize, usize> = BTreeMap::new();
    for pair in result.matching.iter() {
        match *pair {
            Pair::Peer(a, b) => {
                *covered.entry(a).or_default() += 1;
                *covered.entry(b).or_default() += 1;
            }
            Pair::Virtual(a, v) => {
                *covered.entry(a).or_default() += 1;
                if !virtual_vertices.contains(&v) {
                    return Err(format!("defect {a} matched to non-virtual vertex {v}"));
                }
            }
        }
    }
    let expected_cover: BTreeMap<usize, usize> = expected.iter().map(|&v| (v, 1)).collect();
    if covered != expected_cover {
        return Err("matching does not cover each defect exactly once".to_string());
    }
    let interface = DualModuleInterfacePtr::new_empty();
    let belonging = interface.downgrade();
    let node_of: BTreeMap<usize, usize> = expected.iter().enumerate().map(|(index, &v)| (v, index)).collect();
    let mut matching = PerfectMatching::new();
    for pair in result.matching.iter() {
        match *pair {
            Pair::Peer(a, b) => matching.peer_matchings.push((
                defect_node(node_of[&a], a, &belonging),
                defect_node(node_of[&b], b, &belonging),
            )),
            Pair::Virtual(a, v) => matching
                .virtual_matchings
                .push((defect_node(node_of[&a], a, &belonging), v as VertexIndex)),
        }
    }
    let mut builder = SubGraphBuilder::new(initializer);
    builder.load_perfect_matching(&matching);
    let correction = builder.get_subgraph();
    let correction_weight = builder.total_weight();
    let syndrome = initializer.syndrome_of(&correction);
    let expected_syndrome: BTreeSet<VertexIndex> = expected_defects.iter().cloned().collect();
    if syndrome != expected_syndrome {
        return Err("correction does not reproduce the syndrome".to_string());
    }
    Ok((matching_weight(distances, &matching)?, correction_weight, correction))
}

fn write_lines(path: &str, lines: &[String]) -> Result<(), String> {
    std::fs::write(path, lines.concat()).map_err(|error| format!("cannot write {path}: {error}"))
}

fn expected(args: &[String]) -> Result<bool, String> {
    let graph = load_graph(&args[0])?;
    let cases = read_cases(&args[1])?;
    let initializer = graph.get_initializer();
    let distances = Distances::new(&initializer);
    let mut builder = SubGraphBuilder::new(&initializer);
    let mut reference = SolverSerial::new(&initializer);
    let mut lines = vec![];
    for (index, defects) in cases.iter().enumerate() {
        let weights = reference_weights(&distances, &mut builder, &mut reference, defects)?;
        lines.push(canonical_line(index, defects, Ok(weights)));
    }
    write_lines(&args[2], &lines)?;
    println!("A72_EXPECTED cases={} output={}", cases.len(), args[2]);
    Ok(true)
}

fn canonical(args: &[String]) -> Result<bool, String> {
    let graph = load_graph(&args[0])?;
    let cases = read_cases(&args[1])?;
    let log = std::fs::read_to_string(&args[2]).map_err(|error| format!("cannot read {}: {error}", args[2]))?;
    let initializer = graph.get_initializer();
    let distances = Distances::new(&initializer);
    let virtual_vertices: BTreeSet<usize> = graph.virtual_vertices.iter().cloned().collect();
    let mut results = BTreeMap::new();
    for line in log.lines().filter(|line| line.starts_with("A72_CASE ")) {
        let (index, result) = parse_case_line(line)?;
        if results.insert(index, result).is_some() {
            return Err(format!("duplicate result for case {index}"));
        }
    }
    let mut lines = vec![];
    for (index, defects) in cases.iter().enumerate() {
        let weights = match results.get(&index) {
            Some(result) => a72_weights(&initializer, &distances, &virtual_vertices, defects, result)
                .map(|(matching, correction, _)| (matching, correction)),
            None => Err("missing result".to_string()),
        };
        lines.push(canonical_line(index, defects, weights));
    }
    for index in results.keys().filter(|&&index| index >= cases.len()) {
        lines.push(format!("index={index} invalid=result_without_input_case\n"));
    }
    write_lines(&args[3], &lines)?;
    println!(
        "A72_CANONICAL cases={} results={} output={}",
        cases.len(),
        results.len(),
        args[3]
    );
    Ok(true)
}

fn corrections(args: &[String]) -> Result<bool, String> {
    let graph = load_graph(&args[0])?;
    let cases = read_cases(&args[1])?;
    let log = std::fs::read_to_string(&args[2]).map_err(|error| format!("cannot read {}: {error}", args[2]))?;
    let initializer = graph.get_initializer();
    let distances = Distances::new(&initializer);
    let virtual_vertices: BTreeSet<usize> = graph.virtual_vertices.iter().cloned().collect();
    let mut builder = SubGraphBuilder::new(&initializer);
    let mut reference = SolverSerial::new(&initializer);
    let mut results = BTreeMap::new();
    for line in log.lines().filter(|line| line.starts_with("A72_CASE ")) {
        let (index, result) = parse_case_line(line)?;
        if results.insert(index, result).is_some() {
            return Err(format!("duplicate result for case {index}"));
        }
    }
    if results.len() != cases.len() || results.keys().any(|&index| index >= cases.len()) {
        return Err(format!("{} results for {} cases", results.len(), cases.len()));
    }
    let mut lines = vec![];
    let mut invalid = 0usize;
    for (index, defects) in cases.iter().enumerate() {
        let result = &results[&index];
        let (reference_matching, reference_correction_weight) =
            reference_weights(&distances, &mut builder, &mut reference, defects)?;
        let reference_correction = reference.subgraph_visualizer(None);
        let line = match a72_weights(&initializer, &distances, &virtual_vertices, defects, result) {
            Ok((matching, correction_weight, correction))
                if matching == reference_matching && correction_weight == reference_correction_weight =>
            {
                serde_json::json!({
                    "index": index,
                    "correction": correction,
                    "matching_weight": matching,
                    "correction_weight": correction_weight,
                    "reference_correction": reference_correction,
                    "counters": result.fields,
                })
            }
            Ok((matching, correction_weight, _)) => {
                invalid += 1;
                println!(
                    "A72_MISMATCH index={index} matching weight {matching} vs reference {reference_matching}, \
                     correction weight {correction_weight} vs reference {reference_correction_weight}"
                );
                continue;
            }
            Err(reason) => {
                invalid += 1;
                println!("A72_MISMATCH index={index} {reason}");
                continue;
            }
        };
        lines.push(format!("{line}\n"));
    }
    write_lines(&args[3], &lines)?;
    println!(
        "A72_CORRECTIONS cases={} valid={} invalid={invalid} output={}",
        cases.len(),
        lines.len(),
        args[3]
    );
    Ok(invalid == 0)
}

/// Lightest direct edge between two vertices.
fn direct_weight(graph: &MicroBlossomSingle, a: usize, b: usize) -> Option<isize> {
    graph
        .weighted_edges
        .iter()
        .filter(|edge| (edge.l == a && edge.r == b) || (edge.l == b && edge.r == a))
        .map(|edge| edge.w)
        .min()
}

fn prematch(args: &[String]) -> Result<bool, String> {
    let graph = load_graph(&args[0])?;
    let cases = read_cases(&args[1])?;
    let log = std::fs::read_to_string(&args[2]).map_err(|error| format!("cannot read {}: {error}", args[2]))?;
    let reports = std::fs::read_to_string(&args[3]).map_err(|error| format!("cannot read {}: {error}", args[3]))?;
    let mut results = BTreeMap::new();
    for line in log.lines().filter(|line| line.starts_with("A72_CASE ")) {
        let (index, result) = parse_case_line(line)?;
        results.insert(index, result);
    }
    // every decode (case and pass) is followed by one reset, so the last
    // `samples` reports belong to the decodes in order; earlier ones to the
    // initial resets
    let samples: usize = log
        .lines()
        .find(|line| line.starts_with("A72_LATENCY phase=decode "))
        .and_then(|line| line.split_whitespace().find_map(|token| token.strip_prefix("samples=")))
        .ok_or("no A72_LATENCY decode line")?
        .parse()
        .map_err(|error| format!("bad samples: {error}"))?;
    let reports: Vec<Vec<PreMatchingData>> = reports
        .lines()
        .map(|line| serde_json::from_str(line).map_err(|error| format!("bad pre-matching report {line:?}: {error}")))
        .collect::<Result<_, _>>()?;
    if results.len() != cases.len() || samples % cases.len().max(1) != 0 || reports.len() < samples {
        return Err(format!(
            "{} results, {} cases, {samples} decodes, {} pre-matching reports",
            results.len(),
            cases.len(),
            reports.len()
        ));
    }
    let virtual_vertices: BTreeSet<usize> = graph.virtual_vertices.iter().cloned().collect();
    let pair_weight = |pair: &Pair| -> Option<isize> {
        match *pair {
            Pair::Peer(a, b) => direct_weight(&graph, a, b),
            Pair::Virtual(a, v) => direct_weight(&graph, a, v).filter(|_| virtual_vertices.contains(&v)),
        }
    };
    let (mut with_prematch, mut identical, mut equal_weight, mut mismatches, mut prematched_defects) =
        (0usize, 0usize, 0usize, 0usize, 0usize);
    for (decode, report) in reports[reports.len() - samples..].iter().enumerate() {
        let index = decode % cases.len();
        let result = &results[&index];
        let mut actual: Vec<Pair> = vec![];
        let mut actual_weight = 0isize;
        for pre_matching in report.iter() {
            let edge = graph
                .weighted_edges
                .get(pre_matching.edge_index)
                .ok_or_else(|| format!("pre-matching edge {} out of range", pre_matching.edge_index))?;
            actual_weight += edge.w;
            let (a, b) = (pre_matching.vertex1 as usize, pre_matching.vertex2 as usize);
            actual.push(if pre_matching.node2.is_some() {
                Pair::Peer(a.min(b), a.max(b))
            } else {
                Pair::Virtual(a, b)
            });
        }
        let normalize = |pairs: &[Pair]| -> BTreeSet<(usize, usize, bool)> {
            pairs
                .iter()
                .map(|pair| match *pair {
                    Pair::Peer(a, b) => (a.min(b), a.max(b), true),
                    Pair::Virtual(a, v) => (a, v, false),
                })
                .collect()
        };
        let defects_of = |pairs: &[Pair]| -> BTreeSet<usize> {
            pairs
                .iter()
                .flat_map(|pair| match *pair {
                    Pair::Peer(a, b) => vec![a, b],
                    Pair::Virtual(a, _) => vec![a],
                })
                .collect()
        };
        let completed_weight: Option<isize> = result.prematched.iter().map(pair_weight).sum();
        if !actual.is_empty() || !result.prematched.is_empty() {
            with_prematch += 1;
        }
        if decode < cases.len() {
            prematched_defects += defects_of(&actual).len();
        }
        if normalize(&actual) == normalize(&result.prematched) {
            identical += 1;
        } else if defects_of(&actual) == defects_of(&result.prematched) && completed_weight == Some(actual_weight) {
            equal_weight += 1;
        } else {
            mismatches += 1;
            println!(
                "A72_PREMATCH_MISMATCH decode={decode} index={index} accelerator={actual:?} (weight {actual_weight}) \
                 a72={:?} (weight {completed_weight:?})",
                result.prematched
            );
        }
    }
    println!(
        "A72_PREMATCH decodes={samples} with_prematch={with_prematch} identical={identical} \
         equal_weight={equal_weight} mismatches={mismatches} first_pass_prematched_defects={prematched_defects}"
    );
    Ok(mismatches == 0)
}

fn usage() -> String {
    "usage:\n  microblossom_a72_reference generate GRAPH.json OUT.defects [--cases N] [--seed S] [--error-rate P] \
     [--edge-cases MAX_DEFECTS]\n  \
     microblossom_a72_reference compare GRAPH.json CASES.defects A72_OUTPUT.log\n  \
     microblossom_a72_reference expected GRAPH.json CASES.defects EXPECTED.txt\n  \
     microblossom_a72_reference canonical GRAPH.json CASES.defects A72_OUTPUT.log OBSERVED.txt\n  \
     microblossom_a72_reference corrections GRAPH.json CASES.defects A72_OUTPUT.log CORRECTIONS.jsonl\n  \
     microblossom_a72_reference layers GRAPH.json LAYERS.txt\n  \
     microblossom_a72_reference prematch GRAPH.json CASES.defects A72_OUTPUT.log PRE_MATCHINGS.jsonl"
        .to_string()
}

fn layers(args: &[String]) -> Result<bool, String> {
    let graph = load_graph(&args[0])?;
    let layer_fusion = graph
        .layer_fusion
        .as_ref()
        .ok_or_else(|| format!("{} has no layer_fusion section", args[0]))?;
    let mut text = format!("num_layers {}\n", layer_fusion.num_layers);
    for (vertex, layer) in &layer_fusion.vertex_layer_id {
        if *vertex >= graph.vertex_num || *layer >= layer_fusion.num_layers {
            return Err(format!("invalid layer_fusion entry vertex {vertex} layer {layer}"));
        }
        text += &format!("{vertex} {layer}\n");
    }
    std::fs::write(&args[1], text).map_err(|error| format!("cannot write {}: {error}", args[1]))?;
    Ok(true)
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let outcome = match args.first().map(String::as_str) {
        Some("generate") if args.len() >= 3 => generate(&args[1..]).map(|_| true),
        Some("compare") if args.len() == 4 => compare(&args[1..]),
        Some("expected") if args.len() == 4 => expected(&args[1..]),
        Some("canonical") if args.len() == 5 => canonical(&args[1..]),
        Some("corrections") if args.len() == 5 => corrections(&args[1..]),
        Some("layers") if args.len() == 3 => layers(&args[1..]),
        Some("prematch") if args.len() == 5 => prematch(&args[1..]),
        _ => Err(usage()),
    };
    match outcome {
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => ExitCode::FAILURE,
        Err(message) => {
            eprintln!("microblossom_a72_reference: {message}");
            ExitCode::FAILURE
        }
    }
}

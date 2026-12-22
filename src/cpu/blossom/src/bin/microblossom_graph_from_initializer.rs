//! Build a MicroBlossom decoding graph from an explicit solver initializer.
//!
//! ```sh
//! microblossom_graph_from_initializer INPUT.json GRAPH.json
//! ```
//!
//! `INPUT.json` holds `initializer` (`vertex_num`, `weighted_edges` as
//! `[left, right, weight]`, `virtual_vertices`) and `positions` (one `[i, j, t]`
//! per vertex). Weights must be positive and even, as the accelerator grows
//! half-weights. The output is the graph format the RTL generator, the
//! simulators and the A72 decoder consume; edge order is preserved, so edge
//! indices of a correction refer to the input edges.

use fusion_blossom::util::SolverInitializer;
use fusion_blossom::visualize::VisualizePosition;
use micro_blossom::resources::MicroBlossomSingle;
use serde::Deserialize;
use std::collections::BTreeSet;
use std::process::ExitCode;

#[derive(Deserialize)]
struct Input {
    initializer: SolverInitializer,
    positions: Vec<[f64; 3]>,
}

fn run() -> Result<(), String> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.len() != 2 {
        return Err("usage: microblossom_graph_from_initializer INPUT.json GRAPH.json".to_string());
    }
    let json = std::fs::read_to_string(&args[0]).map_err(|error| format!("cannot read {}: {error}", args[0]))?;
    let input: Input = serde_json::from_str(&json).map_err(|error| format!("cannot parse {}: {error}", args[0]))?;
    let init = &input.initializer;
    let vertex_num = init.vertex_num as usize;
    if input.positions.len() != vertex_num {
        return Err(format!("{} positions for {vertex_num} vertices", input.positions.len()));
    }
    let virtual_vertices: BTreeSet<_> = init.virtual_vertices.iter().copied().collect();
    if virtual_vertices.len() != init.virtual_vertices.len() || virtual_vertices.iter().any(|&v| v as usize >= vertex_num) {
        return Err("virtual vertices must be distinct graph vertices".to_string());
    }
    for (index, &(left, right, weight)) in init.weighted_edges.iter().enumerate() {
        if left as usize >= vertex_num || right as usize >= vertex_num || left == right {
            return Err(format!("edge {index} has invalid endpoints"));
        }
        if virtual_vertices.contains(&left) && virtual_vertices.contains(&right) {
            return Err(format!("edge {index} joins two virtual vertices"));
        }
        if weight <= 0 || weight % 2 != 0 {
            return Err(format!("edge {index} weight {weight} is not a positive even integer"));
        }
    }
    let positions: Vec<_> = input
        .positions
        .iter()
        .map(|p| VisualizePosition::new(p[0], p[1], p[2]))
        .collect();
    let graph = MicroBlossomSingle::new(init, &positions);
    let output = serde_json::to_string(&graph).map_err(|error| error.to_string())?;
    std::fs::write(&args[1], output).map_err(|error| format!("cannot write {}: {error}", args[1]))?;
    println!(
        "GRAPH vertices={vertex_num} edges={} virtual={} output={}",
        init.weighted_edges.len(),
        init.virtual_vertices.len(),
        args[1]
    );
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("microblossom_graph_from_initializer: {message}");
            ExitCode::FAILURE
        }
    }
}

//! Decode one syndrome through the QShell service RTL with the host primal.
//!
//! ```sh
//! microblossom_qshell_bench_decode --graph GRAPH.json --graph-sha256 HEX --bridge BRIDGE \
//!     --cases CASES.defects --index N
//! ```
//!
//! The bridge is a beat-level simulation of the QShell application (for example
//! the native-versus-QShell latency bench, which reports its own cycle counts).
//! The decoded correction must reproduce the syndrome with minimum weight; the
//! result line carries the correction's edge indices of `GRAPH.json`.

use clap::Parser;
use fusion_blossom::mwpm_solver::{PrimalDualSolver, SolverSerial};
use fusion_blossom::util::{SyndromePattern, VertexIndex};
use micro_blossom::dual_module_qshell::SolverEmbeddedQshellCoyote;
use micro_blossom::resources::MicroBlossomSingle;
use serde_json::json;
use std::collections::BTreeSet;
use std::path::PathBuf;

#[derive(Debug, Parser)]
struct Args {
    #[arg(long)]
    graph: PathBuf,
    #[arg(long)]
    graph_sha256: String,
    #[arg(long)]
    bridge: PathBuf,
    /// syndromes in the embedded format: little-endian u32 vertices, each syndrome ended by 0xffffffff
    #[arg(long)]
    cases: PathBuf,
    #[arg(long)]
    index: usize,
}

fn syndrome(cases: &[u8], index: usize) -> Result<Vec<VertexIndex>, String> {
    if cases.len() % 4 != 0 {
        return Err("cases file is not a sequence of u32 words".into());
    }
    let mut current = vec![];
    let mut seen = 0;
    for chunk in cases.chunks_exact(4) {
        let word = u32::from_le_bytes(chunk.try_into().unwrap());
        if word != u32::MAX {
            current.push(word as VertexIndex);
            continue;
        }
        if seen == index {
            return Ok(current);
        }
        seen += 1;
        current.clear();
    }
    Err(format!("cases file has {seen} syndromes, no index {index}"))
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args = Args::parse();
    let graph: MicroBlossomSingle = serde_json::from_slice(&std::fs::read(&args.graph)?)?;
    let init = graph.get_initializer();
    let defects = syndrome(&std::fs::read(&args.cases)?, args.index)?;
    let pattern = SyndromePattern::new_vertices(defects.clone());
    let mut solver = SolverEmbeddedQshellCoyote::new(
        graph,
        json!({"dual": {
            "bridge_executable": args.bridge,
            "graph_sha256": args.graph_sha256,
            "request_id": 0x4d423031_u32,
            "context_id": 0,
            "initial_round_id": 0,
            "source_endpoint_id": 0x4d420001_u32,
            "route_capability_id": 0x4d420001_u32,
            "expected_decoder_endpoint_id": null,
            "vfpga_id": 0,
            "timeout_ms": 600000
        }}),
    );
    solver.solve_visualizer(&pattern, None);
    let correction = solver.subgraph_visualizer(None);
    let expected: BTreeSet<VertexIndex> = defects.iter().copied().collect();
    if init.syndrome_of(&correction) != expected {
        return Err("RTL-driven correction does not reproduce the syndrome".into());
    }
    let mut reference = SolverSerial::new(&init);
    reference.solve_visualizer(&pattern, None);
    let weight: isize = correction.iter().map(|e| init.weighted_edges[*e].2).sum();
    let reference_weight: isize = reference
        .subgraph_visualizer(None)
        .iter()
        .map(|e| init.weighted_edges[*e].2)
        .sum();
    if weight != reference_weight {
        return Err(format!("RTL-driven correction weight {weight} is not minimum ({reference_weight})").into());
    }
    let driver = &mut solver.dual_module.driver.driver;
    let operations = driver.operations();
    if driver.finish_job()? != operations {
        return Err("completed operation count mismatch".into());
    }
    println!(
        "QSHELL_BENCH_DECODE {}",
        json!({
            "index": args.index,
            "defects": defects,
            "correction": correction,
            "weight": weight,
            "reference_weight": reference_weight,
            "operations": operations,
        })
    );
    Ok(())
}

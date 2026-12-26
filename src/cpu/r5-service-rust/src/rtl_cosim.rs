//! Co-simulation of the production decoder against the generated accelerator
//! RTL (Verilator through the Scala `MicroBlossomHost`).
//!
//! The decoder's seven-register window is translated to the accelerator's
//! native AXI4 map exactly as `microblossom_coprocessor_mmio.sv` does. Every
//! decode must be a minimum-weight correction (SolverSerial), and with an
//! offloading accelerator the pairs the decoder recovers must equal the pairs
//! the simulated accelerator matched by itself, read from the simulator right
//! before the decode's closing reset.
//!
//! Inputs (all required, so the test cannot silently run another
//! configuration):
//!   MICROBLOSSOM_R5_COSIM_GRAPH      graph.json of the RTL generator
//!   MICROBLOSSOM_R5_COSIM_RTL        generated MicroBlossomBus.v (parity)
//!   MICROBLOSSOM_R5_COSIM_CONFIG     JSON: broadcastDelay, convergecastDelay,
//!                                    maxGrowablePipelineLatency, injectRegisters,
//!                                    supportOffloading
//!   MICROBLOSSOM_R5_COSIM_CASES      random syndromes after the corpus
//!   MICROBLOSSOM_R5_COSIM_RATE       per-edge error rate of the random syndromes
//!   MICROBLOSSOM_R5_COSIM_SEED       seed of the random syndromes
//!   MICROBLOSSOM_R5_COSIM_OUT        directory for the per-decode evidence

use super::*;
use fusion_blossom::mwpm_solver::{PrimalDualSolver, SolverSerial};
use micro_blossom_nostd::instruction::Instruction32;
#[cfg(feature = "readout-push")]
use crate::decoder::set_readout_mailbox;
use fusion_blossom::util::{EdgeIndex, SolverInitializer, SyndromePattern, VertexIndex, Weight};
use micro_blossom::resources::MicroBlossomSingle;
use micro_blossom::simulation_tcp_client::{
    PreMatchingData, SimulationConfig, SimulationTcpClient,
};
use std::collections::BTreeSet;
use std::ffi::c_void;
use std::io::Write;

const INSTRUCTION_OFFSET: u16 = 0x010;
const RESET_INSTRUCTION: u64 = 0x24;

type Pair = (u16, u16, bool);

struct Cosim {
    client: SimulationTcpClient,
    /// pre-matchings reported right before each reset
    pre_matchings: Vec<Vec<PreMatchingData>>,
    failed: Option<String>,
    reads: u64,
    writes: u64,
    /// readout push: the mailbox (32 bytes) that each find's record is copied to, 0 when unused
    mailbox: usize,
    /// readout push: each find's record is fetched from the simulated readout stream
    readout_push: bool,
    records: u64,
}

fn find_instruction() -> u64 {
    Instruction32::find_obstacle().0 as u64
}

fn native(offset: u16) -> Option<u64> {
    Some(match offset {
        0x000 => 0x000008,
        0x008 => 0x000010,
        0x010 => 0x001000,
        0x018 => 0x020000,
        0x020 => 0x020010,
        0x028 => 0x020020,
        0x030 => 0x020028,
        _ => return None,
    })
}

impl Cosim {
    fn read64(&mut self, offset: u16) -> Result<u64, String> {
        let address = native(offset).ok_or(format!("read outside the window: {offset:#x}"))?;
        let line = self
            .client
            .read_line(format!("read(8, {address})"))
            .map_err(|error| format!("simulated read failed: {error}"))?;
        self.reads += 1;
        line.trim()
            .parse::<u64>()
            .map_err(|error| format!("bad read value {line:?}: {error}"))
    }

    fn write64(&mut self, offset: u16, value: u64, strobe: u8) -> Result<(), String> {
        let address = native(offset).ok_or(format!("write outside the window: {offset:#x}"))?;
        let bytes = match strobe {
            0xff => 8,
            0x03 => 2,
            other => return Err(format!("unsupported strobe {other:#x}")),
        };
        if offset == INSTRUCTION_OFFSET && value == RESET_INSTRUCTION {
            let line = self
                .client
                .read_line("pre_matchings()".to_string())
                .map_err(|error| format!("pre-matching query failed: {error}"))?;
            let report: Vec<PreMatchingData> = serde_json::from_str(line.trim())
                .map_err(|error| format!("bad pre-matching report {line:?}: {error}"))?;
            self.pre_matchings.push(report);
        }
        let finds = self.readout_push && offset == INSTRUCTION_OFFSET && value == find_instruction();
        let value = if bytes == 8 { value } else { value & 0xffff };
        self.client
            .write_line(format!("write({bytes}, {address}, {value})"))
            .map_err(|error| format!("simulated write failed: {error}"))?;
        self.writes += 1;
        if finds {
            self.fill_record()?;
        }
        Ok(())
    }

    /// Copies the next record of the simulated readout stream to the mailbox, as the platform
    /// writes it: low, high, sequence, check (four 64-bit words, little-endian).
    fn fill_record(&mut self) -> Result<(), String> {
        let line = self
            .client
            .read_line("readout_record()".to_string())
            .map_err(|error| format!("readout record query failed: {error}"))?;
        let words: Vec<u64> = line
            .split_whitespace()
            .map(|word| word.parse::<u64>())
            .collect::<Result<_, _>>()
            .map_err(|error| format!("bad readout record {line:?}: {error}"))?;
        if words.len() != 4 {
            return Err(format!("readout record has {} words: {line:?}", words.len()));
        }
        for (index, word) in words.iter().enumerate() {
            unsafe { std::ptr::write_volatile((self.mailbox + 8 * index) as *mut u64, *word) };
        }
        self.records += 1;
        Ok(())
    }
}

/// The Stim syndromes of a `cases.defects` file: each shot is its defect vertices, u32 little-endian,
/// terminated by 0xffffffff.
fn stim_syndromes(path: &str, limit: usize) -> Vec<Vec<u16>> {
    let bytes = std::fs::read(path).expect("syndrome file");
    let mut shots = Vec::new();
    let mut current = Vec::new();
    for word in bytes.chunks_exact(4) {
        let value = u32::from_le_bytes([word[0], word[1], word[2], word[3]]);
        if value == u32::MAX {
            shots.push(std::mem::take(&mut current));
            if shots.len() == limit {
                break;
            }
        } else {
            current.push(value as u16);
        }
    }
    shots
}

unsafe extern "C" fn read_callback(context: *mut c_void, offset: u16, value: *mut u64) -> u16 {
    let cosim = unsafe { &mut *context.cast::<Cosim>() };
    match cosim.read64(offset) {
        Ok(result) => {
            unsafe { value.write(result) };
            0
        }
        Err(error) => {
            cosim.failed.get_or_insert(error);
            1
        }
    }
}

unsafe extern "C" fn write_callback(
    context: *mut c_void,
    offset: u16,
    value: u64,
    strobe: u8,
) -> u16 {
    let cosim = unsafe { &mut *context.cast::<Cosim>() };
    match cosim.write64(offset, value, strobe) {
        Ok(()) => 0,
        Err(error) => {
            cosim.failed.get_or_insert(error);
            1
        }
    }
}

fn required(name: &str) -> String {
    std::env::var(name).unwrap_or_else(|_| panic!("{name} is required"))
}

fn initializer() -> SolverInitializer {
    SolverInitializer {
        vertex_num: graph::VERTEX_COUNT,
        weighted_edges: graph::WEIGHTED_EDGES
            .iter()
            .map(|edge| {
                (
                    edge.left() as VertexIndex,
                    edge.right() as VertexIndex,
                    edge.weight() as Weight,
                )
            })
            .collect(),
        virtual_vertices: (0..graph::VERTEX_COUNT)
            .filter(|&vertex| graph::is_virtual(vertex as u16))
            .map(|vertex| vertex as VertexIndex)
            .collect(),
    }
}

fn serial_minimum_weight(initializer: &SolverInitializer, defects: &[u16]) -> Weight {
    let syndrome =
        SyndromePattern::new_vertices(defects.iter().map(|&v| v as VertexIndex).collect());
    let mut solver = SolverSerial::new(initializer);
    solver.solve_visualizer(&syndrome, None);
    solver
        .subgraph_visualizer(None)
        .iter()
        .map(|&edge| initializer.weighted_edges[edge as usize].2)
        .sum()
}

fn pairs_of(report: &[PreMatchingData]) -> BTreeSet<Pair> {
    report
        .iter()
        .map(|pre_matching| {
            let (a, b) = (pre_matching.vertex1, pre_matching.vertex2);
            if pre_matching.node2.is_some() {
                (a.min(b), a.max(b), true)
            } else if graph::is_virtual(b) {
                (a, b, false)
            } else {
                (b, a, false)
            }
        })
        .collect()
}

fn normalized_rtl(text: &str) -> String {
    text.lines()
        .map(|line| match line.find(" /* verilator public") {
            // `name /* verilator public */ ;` -> `name;` (simulation-only marker)
            Some(start) => match line[start..].find("*/") {
                Some(end) => format!("{}{}", &line[..start], line[start + end + 2..].trim_start()),
                None => line.to_string(),
            },
            None => line.to_string(),
        })
        .collect::<Vec<_>>()
        .join("\n")
}

fn find_file(root: &std::path::Path, name: &str) -> Option<std::path::PathBuf> {
    for entry in std::fs::read_dir(root).ok()? {
        let path = entry.ok()?.path();
        if path.is_dir() {
            if let Some(found) = find_file(&path, name) {
                return Some(found);
            }
        } else if path.file_name().is_some_and(|file| file == name) {
            return Some(path);
        }
    }
    None
}

fn random_syndromes(count: usize, rate: f64, seed: u64) -> Vec<Vec<u16>> {
    let mut state = seed | 1;
    let mut next = move || {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        (state >> 11) as f64 / (1u64 << 53) as f64
    };
    (0..count)
        .map(|_| {
            let mut parity = vec![false; graph::VERTEX_COUNT];
            for edge in graph::WEIGHTED_EDGES.iter() {
                if next() < rate {
                    parity[edge.left() as usize] ^= true;
                    parity[edge.right() as usize] ^= true;
                }
            }
            (0..graph::VERTEX_COUNT as u16)
                .filter(|&vertex| parity[vertex as usize] && !graph::is_virtual(vertex))
                .collect()
        })
        .collect()
}

#[test]
#[ignore = "needs the Scala/Verilator simulator; run through the Nix co-simulation check"]
fn rtl_cosimulation() {
    let graph_path = required("MICROBLOSSOM_R5_COSIM_GRAPH");
    let rtl_path = required("MICROBLOSSOM_R5_COSIM_RTL");
    let config: serde_json::Value =
        serde_json::from_str(&required("MICROBLOSSOM_R5_COSIM_CONFIG")).expect("config JSON");
    let cases: usize = required("MICROBLOSSOM_R5_COSIM_CASES").parse().unwrap();
    let rate: f64 = required("MICROBLOSSOM_R5_COSIM_RATE").parse().unwrap();
    let seed: u64 = required("MICROBLOSSOM_R5_COSIM_SEED").parse().unwrap();
    let out = std::path::PathBuf::from(required("MICROBLOSSOM_R5_COSIM_OUT"));
    std::fs::create_dir_all(&out).unwrap();
    let support_offloading = config["supportOffloading"].as_bool().unwrap();
    assert_eq!(support_offloading, cfg!(feature = "offloading"));

    let graph_text = std::fs::read_to_string(&graph_path).unwrap();
    let accelerator_graph: MicroBlossomSingle = serde_json::from_str(&graph_text).unwrap();
    assert_eq!(accelerator_graph.vertex_num, graph::VERTEX_COUNT);
    assert_eq!(accelerator_graph.weighted_edges.len(), graph::EDGE_COUNT);
    let sim_config: SimulationConfig = serde_json::from_value(serde_json::json!({
        "with_waveform": false,
        "dump_debugger_files": false,
        "bus_type": "Axi4",
        "use_64_bus": true,
        "context_depth": 1,
        "broadcast_delay": config["broadcastDelay"],
        "convergecast_delay": config["convergecastDelay"],
        "conflict_channels": 1,
        "hard_code_weights": true,
        "support_add_defect_vertex": true,
        "support_offloading": support_offloading,
        "support_layer_fusion": false,
        "support_load_stall_emulator": false,
        "inject_registers": config["injectRegisters"],
        "clock_divide_by": 2.0,
        "max_growable_pipeline_latency": config["maxGrowablePipelineLatency"],
    }))
    .unwrap();
    let readout_push = cfg!(feature = "readout-push");
    if readout_push {
        // the simulated accelerator elaborates its readout record stream (the host reads this)
        std::env::set_var("MICROBLOSSOM_SIM_READOUT_PUSH", "1");
    }
    let name = format!("r5cosim{}", std::process::id());
    let client = SimulationTcpClient::new(
        "MicroBlossomHost",
        accelerator_graph,
        name.clone(),
        sim_config,
    )
    .expect("simulator");

    // the simulated accelerator is the generated one
    let work = std::env::var("MICROBLOSSOM_SIM_WORKDIR").unwrap_or_else(|_| ".".to_string());
    let sim_root = std::path::Path::new(&work)
        .join("simWorkspace/MicroBlossomHost")
        .join(&name);
    let sim_rtl = find_file(&sim_root, "MicroBlossomBus.v").expect("simulated MicroBlossomBus.v");
    let simulated = normalized_rtl(&std::fs::read_to_string(&sim_rtl).unwrap());
    let generated = normalized_rtl(&std::fs::read_to_string(&rtl_path).unwrap());
    if simulated != generated {
        std::fs::copy(&sim_rtl, out.join("simulated-MicroBlossomBus.v")).unwrap();
        let differing: Vec<_> = simulated
            .lines()
            .zip(generated.lines())
            .enumerate()
            .filter(|(_, (a, b))| a != b)
            .take(10)
            .collect();
        panic!(
            "simulated RTL {sim_rtl:?} differs from {rtl_path} ({} vs {} lines): {differing:#?}",
            simulated.lines().count(),
            generated.lines().count()
        );
    }
    println!("MICROBLOSSOM_R5_COSIM_RTL_PARITY identical rtl={rtl_path}");

    // the mailbox the readout records are copied to (four 64-bit words, 8-byte aligned)
    let mut mailbox = Box::new([0u64; 4]);
    let mailbox_address = mailbox.as_mut_ptr() as usize;
    let mut cosim = Box::new(Cosim {
        client,
        pre_matchings: vec![],
        failed: None,
        reads: 0,
        writes: 0,
        mailbox: if readout_push { mailbox_address } else { 0 },
        readout_push,
        records: 0,
    });
    if readout_push {
        #[cfg(feature = "readout-push")]
        set_readout_mailbox(mailbox_address);
        // readout enable: context 0, subaddress 48, bit 0
        if let Err(error) = cosim.client.write_line("write(8, 131120, 1)".to_string()) {
            panic!("readout push enable failed: {error}");
        }
    }
    let mmio = MicroblossomRustMmio {
        context: (&mut *cosim as *mut Cosim).cast(),
        read64: Some(read_callback),
        write64: Some(write_callback),
    };

    let initializer = initializer();
    let mut syndromes: Vec<Vec<u16>> = crate::callback_oracle::corpus()
        .iter()
        .map(|case| case.defects.to_vec())
        .collect();
    let corpus_len = syndromes.len();
    if let Ok(path) = std::env::var("MICROBLOSSOM_R5_COSIM_DEFECTS") {
        let limit = std::env::var("MICROBLOSSOM_R5_COSIM_LIMIT")
            .ok()
            .and_then(|value| value.parse::<usize>().ok())
            .unwrap_or(usize::MAX);
        syndromes.extend(stim_syndromes(&path, limit));
    } else {
        syndromes.extend(random_syndromes(cases, rate, seed));
    }
    let random_count = syndromes.len() - corpus_len;

    let mut log = std::fs::File::create(out.join("decodes.jsonl")).unwrap();
    let (mut mismatches, mut identical, mut with_prematch, mut prematched_defects) =
        (0usize, 0usize, 0usize, 0usize);
    // the software model the hosted service and the golden corpus use
    let mut model = crate::callback_oracle::SoftwareAccelerator::new();
    let mut model_identical = 0usize;
    let mut corpus_identical = 0usize;
    for (index, defects) in syndromes.iter().enumerate() {
        let _guard = test_decode_guard();
        let encoded: Vec<u8> = defects.iter().flat_map(|d| d.to_le_bytes()).collect();
        let mut corrections = vec![0u16; graph::MAX_CORRECTION_EDGES];
        let mut correction_count = 0u16;
        let mut operations = 0u16;
        let resets_before = cosim.pre_matchings.len();
        let status = unsafe {
            microblossom_rust_service_decode(
                &mmio,
                encoded.as_ptr(),
                defects.len() as u16,
                corrections.as_mut_ptr(),
                corrections.len() as u16,
                &mut correction_count,
                &mut operations,
            )
        };
        if let Some(error) = cosim.failed.take() {
            panic!("decode {index}: {error}");
        }
        corrections.truncate(correction_count as usize);
        #[cfg(feature = "offloading")]
        let recovered: BTreeSet<Pair> = crate::decoder::LAST_PREMATCHED
            .lock()
            .unwrap()
            .iter()
            .copied()
            .collect();
        #[cfg(not(feature = "offloading"))]
        let recovered: BTreeSet<Pair> = BTreeSet::new();
        let (model_status, model_corrections, model_operations) =
            crate::callback_oracle::decode_locked(&mut model, defects);
        // with the readout push the decoder's operations differ from the model's by design (the
        // two readout loads become one find store), so only the status and the corrections compare
        let model_same = model_status == status
            && model_corrections == corrections
            && (readout_push || model_operations == operations);
        model_identical += usize::from(model_same);
        if index < corpus_len && model_status == status && model_corrections == corrections {
            corpus_identical += 1;
        }
        drop(_guard);

        let typed: Vec<EdgeIndex> = corrections.iter().map(|&e| e as EdgeIndex).collect();
        let syndrome: Vec<u16> = initializer
            .syndrome_of(&typed)
            .into_iter()
            .map(|v| v as u16)
            .collect();
        let weight: Weight = corrections
            .iter()
            .map(|&e| initializer.weighted_edges[e as usize].2)
            .sum();
        let minimum = serial_minimum_weight(&initializer, defects);
        // the decode resets the accelerator at its start and at its end
        let closing = cosim
            .pre_matchings
            .len()
            .checked_sub(1)
            .filter(|&i| i >= resets_before + 1);
        let actual = closing.map(|i| pairs_of(&cosim.pre_matchings[i]));
        // An empty syndrome is decoded without the accelerator (no reset, so no closing
        // pre-matching readout); its result is checked like any other decode.
        let untouched_empty = defects.is_empty() && operations == 0 && recovered.is_empty();
        let ok = status == MICROBLOSSOM_DECODE_OK
            && syndrome == *defects
            && weight == minimum
            && (actual.as_ref() == Some(&recovered) || (untouched_empty && actual.is_none()));
        if let Some(actual) = actual.as_ref() {
            if !actual.is_empty() {
                with_prematch += 1;
                prematched_defects += actual.iter().map(|p| 1 + p.2 as usize).sum::<usize>();
            }
        }
        if ok {
            identical += 1;
        } else {
            mismatches += 1;
        }
        writeln!(
            log,
            "{}",
            serde_json::json!({
                "index": index,
                "kind": if index < corpus_len { "corpus" } else { "random" },
                "defects": defects,
                "status": status,
                "corrections": corrections,
                "weight": weight,
                "serial_weight": minimum,
                "operations": operations,
                "recovered": recovered.iter().collect::<Vec<_>>(),
                "accelerator_prematched": actual.as_ref().map(|a| a.iter().collect::<Vec<_>>()),
                "match": ok,
                "model_corrections": model_corrections,
                "model_operations": model_operations,
                "model_identical": model_same,
            })
        )
        .unwrap();
        if !ok {
            println!(
                "MICROBLOSSOM_R5_COSIM_MISMATCH index={index} status={status} defects={defects:?} \
                 weight={weight} serial={minimum} recovered={recovered:?} accelerator={actual:?}"
            );
        }
    }
    let summary = format!(
        "MICROBLOSSOM_R5_COSIM graph={} offloading={} decodes={} corpus={corpus_len} random={random_count} \
         rate={rate} seed={seed} mismatches={mismatches} identical={identical} with_prematch={with_prematch} \
         prematched_defects={prematched_defects} model_identical={model_identical} golden_identical={corpus_identical} \
         readout_push={readout_push} records={} reads={} writes={}",
        graph::GRAPH_ID,
        support_offloading,
        syndromes.len(),
        cosim.records,
        cosim.reads,
        cosim.writes
    );
    println!("{summary}");
    std::fs::write(out.join("summary.txt"), format!("{summary}\n")).unwrap();
    assert_eq!(mismatches, 0);
    if support_offloading {
        assert!(with_prematch > 0, "no decode exercised pre-matching");
    }
}

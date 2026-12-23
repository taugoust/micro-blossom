//! Fixture-driven decode loop: the embedded primal module and the embedded
//! dual driver, operating the accelerator through the installed MMIO binding.

use crate::binding;
use crate::mmio::AccessCounts;
use crate::offload::{DirectEdges, Pair};
use core::cell::UnsafeCell;
use embedded_blossom::defects_reader::DefectsReader;
use embedded_blossom::dual_driver::DualDriver;
use embedded_blossom::extern_c::MicroBlossomHardwareFlags;
use micro_blossom_nostd::dual_driver_tracked::DualDriverTracked;
use micro_blossom_nostd::dual_module_stackless::DualModuleStackless;
use micro_blossom_nostd::interface::{DualInterface, PrimalInterface};
use micro_blossom_nostd::ni;
use micro_blossom_nostd::primal_module_embedded::PrimalModuleEmbedded;
use micro_blossom_nostd::util::*;
use std::fmt::Write;

pub const MAX_NODE_NUM: usize = 65536;

struct Modules {
    primal: UnsafeCell<PrimalModuleEmbedded<MAX_NODE_NUM>>,
    dual: UnsafeCell<DualModuleStackless<DualDriverTracked<DualDriver, MAX_NODE_NUM>>>,
}

// The program is single-threaded; the modules live in static storage because
// they are too large for the default stack, exactly as in the firmware mains.
unsafe impl Sync for Modules {}

static MODULES: Modules = Modules {
    primal: UnsafeCell::new(PrimalModuleEmbedded::new()),
    dual: UnsafeCell::new(DualModuleStackless::new(DualDriverTracked::new(DualDriver::new()))),
};

#[derive(Debug, Default, Clone, Copy)]
pub struct PhaseCounts {
    pub load: AccessCounts,
    pub solve: AccessCounts,
    pub reset: AccessCounts,
    pub obstacles: u64,
}

impl PhaseCounts {
    pub fn total(&self) -> AccessCounts {
        AccessCounts {
            reads: self.load.reads + self.solve.reads + self.reset.reads,
            writes: self.load.writes + self.solve.writes + self.reset.writes,
        }
    }
}

fn join_defects(defects: &[u32]) -> String {
    if defects.is_empty() {
        return "-".to_string();
    }
    defects.iter().map(|d| d.to_string()).collect::<Vec<_>>().join(",")
}

/// CPU timestamp for latency measurement: the virtual counter (CNTVCT_EL0) on
/// the A72, after an instruction barrier so earlier instructions have retired.
#[cfg(target_arch = "aarch64")]
fn timestamp() -> u64 {
    let count: u64;
    unsafe { core::arch::asm!("isb", "mrs {}, cntvct_el0", out(reg) count, options(nostack)) };
    count
}

#[cfg(not(target_arch = "aarch64"))]
fn timestamp() -> u64 {
    binding::cpu_counter().0
}

fn percentile(sorted: &[u64], percent: usize) -> u64 {
    if sorted.is_empty() {
        return 0;
    }
    // nearest-rank percentile
    let rank = (percent * sorted.len()).div_ceil(100).max(1);
    sorted[rank - 1]
}

/// Decode every syndrome of an embedded-format defects stream, printing one
/// `A72_CASE` line per syndrome and a final `A72_SUMMARY` line.
///
/// With `repeat > 1` the whole syndrome set is decoded `repeat` times. Only the
/// first pass prints `A72_CASE` lines; later passes must reproduce the first
/// pass's matching exactly. Each decode (loading the defects, resolving every
/// obstacle and reading out the perfect matching) is timed with the CPU
/// counter, and `A72_LATENCY` reports the distribution over all passes.
///
/// An accelerator with offloading matches some defects by itself; the decode
/// then completes the matching from `graph` (see [`crate::offload`]), inside
/// the timed decode, and reports those pairs again in `prematched`. The CPU
/// time of that completion is reported per case (`complete_ticks`) and as the
/// `complete` latency phase over the decodes that have pre-matched defects.
pub fn run(
    defects_words: &[u32],
    context_id: u16,
    max_cases: usize,
    repeat: usize,
    graph: Option<&DirectEdges>,
) -> Result<usize, String> {
    let hardware_info = binding::checked_hardware_info()?;
    let words = binding::hardware_info_words();
    let offloading = hardware_info.flags.contains(MicroBlossomHardwareFlags::SUPPORT_OFFLOADING);
    println!(
        "A72_HARDWARE info={:08x},{:08x},{:08x},{:08x} context_depth={} vertex_bits={} readout_base={:#x} offloading={}",
        words[0],
        words[1],
        words[2],
        words[3],
        hardware_info.context_depth,
        hardware_info.vertex_bits,
        binding::readout_base(),
        offloading as u8
    );
    if offloading && graph.is_none() {
        return Err("the accelerator pre-matches defects (offloading); pass the decoding graph with --graph".to_string());
    }
    unsafe { hardware_info.reset_all() };
    if context_id as u32 >= hardware_info.context_depth {
        return Err(format!(
            "context {context_id} is outside the accelerator's {} contexts",
            hardware_info.context_depth
        ));
    }
    let primal = unsafe { &mut *MODULES.primal.get() };
    let dual = unsafe { &mut *MODULES.dual.get() };
    // node indices below `blossom_begin` are defects, above are blossoms; this
    // mirrors the firmware split of the accelerator's node index space
    let blossom_begin = (1usize << hardware_info.vertex_bits) / 2;
    primal.nodes.blossom_begin = blossom_begin;
    dual.driver.driver.context_id = context_id;
    primal.reset();
    dual.reset();

    let repeat = repeat.max(1);
    let mut first_pass_matchings: Vec<String> = vec![];
    let mut decode_ticks: Vec<u64> = vec![];
    let mut total_ticks: Vec<u64> = vec![];
    // CPU time of the completion of pre-matched pairs, in decodes that have some
    let mut complete_ticks: Vec<u64> = vec![];
    let mut repeat_mismatches = 0usize;
    let mut cases = 0usize;
    let mut sum = PhaseCounts::default();
    let mut max_total = AccessCounts::default();
    let mut matching = String::new();
    let mut prematched_text = String::new();
    let mut covered: Vec<bool> = vec![];
    let mut missing: Vec<u32> = vec![];
    let mut prematched: Vec<Pair> = vec![];
    let mut total_prematched = 0usize;
    for pass in 0..repeat {
        let mut reader = DefectsReader::new(defects_words);
        let mut case_index = 0usize;
        while let Some(defects) = reader.next() {
            if max_cases != 0 && case_index >= max_cases {
                break;
            }
            if defects.len() >= blossom_begin {
                return Err(format!(
                    "case {cases} has {} defects; the accelerator node space allows at most {}",
                    defects.len(),
                    blossom_begin - 1
                ));
            }
            let mut counts = PhaseCounts::default();

            let start_time = timestamp();
            let start = binding::access_counts();
            for (node_index, &vertex_index) in defects.iter().enumerate() {
                dual.add_defect(ni!(vertex_index), ni!(node_index));
            }
            let loaded = binding::access_counts();
            counts.load = loaded - start;

            let (mut obstacle, _) = dual.find_obstacle();
            counts.obstacles += 1;
            while !obstacle.is_none() {
                primal.resolve(dual, obstacle);
                (obstacle, _) = dual.find_obstacle();
                counts.obstacles += 1;
            }
            let solved = binding::access_counts();
            counts.solve = solved - loaded;

            matching.clear();
            covered.clear();
            covered.resize(defects.len(), false);
            primal.iterate_perfect_matching(|_, node_index, target, _| {
                let vertex = defects[node_index.get() as usize];
                covered[node_index.get() as usize] = true;
                if !matching.is_empty() {
                    matching.push(';');
                }
                match target {
                    CompactMatchTarget::Peer(peer) => {
                        covered[peer.get() as usize] = true;
                        let _ = write!(matching, "p:{vertex}:{}", defects[peer.get() as usize]);
                    }
                    CompactMatchTarget::VirtualVertex(virtual_vertex) => {
                        let _ = write!(matching, "v:{vertex}:{}", virtual_vertex.get());
                    }
                }
            });
            // defects the accelerator matched by itself (offloading)
            missing.clear();
            missing.extend(
                defects
                    .iter()
                    .zip(covered.iter())
                    .filter(|(_, &is_covered)| !is_covered)
                    .map(|(&vertex, _)| vertex),
            );
            prematched.clear();
            let mut case_complete_ticks = 0;
            if !missing.is_empty() {
                let complete_start = timestamp();
                let graph = graph
                    .filter(|_| offloading)
                    .ok_or_else(|| format!("case {case_index}: the primal matching leaves defects {missing:?} unmatched"))?;
                missing.sort_unstable();
                graph
                    .complete(&missing, &mut prematched)
                    .map_err(|error| format!("case {case_index}: {error}"))?;
                case_complete_ticks = timestamp().wrapping_sub(complete_start);
                complete_ticks.push(case_complete_ticks);
                for pair in prematched.iter() {
                    if !matching.is_empty() {
                        matching.push(';');
                    }
                    match *pair {
                        Pair::Peer(a, b) => {
                            let _ = write!(matching, "p:{a}:{b}");
                        }
                        Pair::Virtual(a, v) => {
                            let _ = write!(matching, "v:{a}:{v}");
                        }
                    }
                }
            }
            if matching.is_empty() {
                matching.push('-');
            }
            let decoded_time = timestamp();

            primal.reset();
            dual.reset();
            counts.reset = binding::access_counts() - solved;
            // the reset is complete once its posted writes are
            binding::drain_writes();
            let end_time = timestamp();
            decode_ticks.push(decoded_time.wrapping_sub(start_time));
            total_ticks.push(end_time.wrapping_sub(start_time));

            if pass > 0 {
                if first_pass_matchings.get(case_index) != Some(&matching) {
                    repeat_mismatches += 1;
                    println!("A72_REPEAT_MISMATCH pass={pass} index={case_index} matching={matching}");
                }
                case_index += 1;
                continue;
            }
            first_pass_matchings.push(matching.clone());

            prematched_text.clear();
            for pair in prematched.iter() {
                if !prematched_text.is_empty() {
                    prematched_text.push(';');
                }
                let _ = match *pair {
                    Pair::Peer(a, b) => write!(prematched_text, "p:{a}:{b}"),
                    Pair::Virtual(a, v) => write!(prematched_text, "v:{a}:{v}"),
                };
            }
            if prematched_text.is_empty() {
                prematched_text.push('-');
            }
            total_prematched += missing.len();
            let total = counts.total();
            println!(
                "A72_CASE index={cases} defects={} matching={matching} prematched={prematched_text} obstacles={} \
             load_reads={} load_writes={} solve_reads={} solve_writes={} \
             reset_reads={} reset_writes={} reads={} writes={} decode_ticks={} complete_ticks={case_complete_ticks}",
                join_defects(defects),
                counts.obstacles,
                counts.load.reads,
                counts.load.writes,
                counts.solve.reads,
                counts.solve.writes,
                counts.reset.reads,
                counts.reset.writes,
                total.reads,
                total.writes,
                decoded_time.wrapping_sub(start_time),
            );
            sum.load.reads += counts.load.reads;
            sum.load.writes += counts.load.writes;
            sum.solve.reads += counts.solve.reads;
            sum.solve.writes += counts.solve.writes;
            sum.reset.reads += counts.reset.reads;
            sum.reset.writes += counts.reset.writes;
            sum.obstacles += counts.obstacles;
            max_total.reads = max_total.reads.max(total.reads);
            max_total.writes = max_total.writes.max(total.writes);
            cases += 1;
            case_index += 1;
        }
    }

    let frequency = binding::cpu_counter().1.max(1);
    let to_ns = |ticks: u64| (ticks as f64 * 1e9 / frequency as f64).round() as u64;
    decode_ticks.sort_unstable();
    total_ticks.sort_unstable();
    complete_ticks.sort_unstable();
    for (name, samples) in [
        ("decode", &decode_ticks),
        ("decode_and_reset", &total_ticks),
        ("complete", &complete_ticks),
    ] {
        if samples.is_empty() {
            continue;
        }
        let (p50, p99) = (percentile(samples, 50), percentile(samples, 99));
        let (min, max) = (samples.first().copied().unwrap_or(0), samples.last().copied().unwrap_or(0));
        println!(
            "A72_LATENCY phase={name} samples={} passes={repeat} counter_hz={frequency} \
             min_ticks={min} p50_ticks={p50} p99_ticks={p99} max_ticks={max} \
             min_ns={} p50_ns={} p99_ns={} max_ns={}",
            samples.len(),
            to_ns(min),
            to_ns(p50),
            to_ns(p99),
            to_ns(max),
        );
    }

    let error_counter = binding::get_error_counter();
    let total = sum.total();
    let mean = |value: u64| if cases == 0 { 0.0 } else { value as f64 / cases as f64 };
    println!(
        "A72_SUMMARY cases={cases} reads={} writes={} mean_reads={:.2} mean_writes={:.2} \
         max_reads={} max_writes={} mean_obstacles={:.2} mean_prematched={:.2} \
         accelerator_errors={error_counter} repeat_mismatches={repeat_mismatches}",
        total.reads,
        total.writes,
        mean(total.reads),
        mean(total.writes),
        max_total.reads,
        max_total.writes,
        mean(sum.obstacles),
        mean(total_prematched as u64),
    );
    if error_counter != 0 {
        return Err(format!("accelerator error counter is {error_counter}"));
    }
    if repeat_mismatches != 0 {
        return Err(format!("{repeat_mismatches} repeated decodes differ from the first pass"));
    }
    Ok(cases)
}

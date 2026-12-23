//! Fixture-driven decode loop: the embedded primal module and the embedded
//! dual driver, operating the accelerator through the installed MMIO binding.
//!
//! Two modes exist:
//! - batch (default): every measurement round of a syndrome is present when
//!   the decode starts; the defects are loaded, every obstacle is resolved and
//!   the perfect matching is read out, all timed with the CPU counter.
//! - layer fusion ([`LayerFusion`]): the rounds arrive one by one, as
//!   MicroBlossom's evaluation emulates them. The defects are staged in the
//!   accelerator beforehand (the syndrome stream of the quantum control system)
//!   and stay invisible until their round is loaded with `LoadDefectsExternal`.
//!   The accelerator's load-stall emulator holds the load of round `k` until
//!   `arrival + k * interval`, and the decoder solves the rounds received so far
//!   while later ones are still being measured. Latency is MicroBlossom's: from
//!   the arrival of the last round to the accelerator's last empty
//!   `FindObstacle` (both on the accelerator's timer); the total decode time
//!   counts from the arrival of the first round.

use crate::binding;
use crate::mmio::AccessCounts;
use crate::offload::{DirectEdges, Pair};
use core::cell::UnsafeCell;
use embedded_blossom::defects_reader::DefectsReader;
use embedded_blossom::dual_driver::DualDriver;
use embedded_blossom::extern_c::MicroBlossomHardwareFlags;
use micro_blossom_nostd::dual_driver_tracked::DualDriverTracked;
use micro_blossom_nostd::dual_module_stackless::DualModuleStackless;
use micro_blossom_nostd::instruction::Instruction32;
use micro_blossom_nostd::interface::{DualInterface, PrimalInterface};
use micro_blossom_nostd::ni;
use micro_blossom_nostd::primal_module_embedded::PrimalModuleEmbedded;
use micro_blossom_nostd::util::*;
use std::fmt::Write;

pub const MAX_NODE_NUM: usize = 65536;
/// vertices the primal module's layer table covers (the accelerator's vertex
/// index space never exceeds the node index space)
pub const MAX_VERTEX_NUM: usize = MAX_NODE_NUM;

struct Modules {
    primal: UnsafeCell<PrimalModuleEmbedded<MAX_NODE_NUM, MAX_VERTEX_NUM>>,
    dual: UnsafeCell<DualModuleStackless<DualDriverTracked<DualDriver, MAX_NODE_NUM>>>,
}

// The program is single-threaded; the modules live in static storage because
// they are too large for the default stack, exactly as in the firmware mains.
unsafe impl Sync for Modules {}

static MODULES: Modules = Modules {
    primal: UnsafeCell::new(PrimalModuleEmbedded::new()),
    dual: UnsafeCell::new(DualModuleStackless::new(DualDriverTracked::new(DualDriver::new()))),
};

/// Layer of every real vertex that belongs to a measurement round, as in the
/// decoding graph's `layer_fusion.vertex_layer_id`.
#[derive(Debug, Clone)]
pub struct LayerTable {
    pub num_layers: usize,
    pub vertex_layer: Vec<(u32, u8)>,
}

impl LayerTable {
    /// Text format: `num_layers N`, then one `VERTEX LAYER` pair per line
    /// (`microblossom_a72_reference layers GRAPH.json OUT` writes it).
    pub fn parse(text: &str) -> Result<Self, String> {
        let mut lines = text
            .lines()
            .map(str::trim)
            .filter(|line| !line.is_empty() && !line.starts_with('#'));
        let num_layers = lines
            .next()
            .and_then(|line| line.strip_prefix("num_layers "))
            .ok_or("layer table must start with `num_layers N`")?
            .trim()
            .parse::<usize>()
            .map_err(|error| format!("bad num_layers: {error}"))?;
        if num_layers == 0 || num_layers > u8::MAX as usize {
            return Err(format!("unsupported number of layers {num_layers}"));
        }
        let mut vertex_layer = vec![];
        for line in lines {
            let mut fields = line.split_whitespace();
            let parse = |field: Option<&str>| -> Result<u64, String> {
                field
                    .ok_or_else(|| format!("malformed layer table line {line:?}"))?
                    .parse::<u64>()
                    .map_err(|error| format!("malformed layer table line {line:?}: {error}"))
            };
            let (vertex, layer) = (parse(fields.next())?, parse(fields.next())?);
            if fields.next().is_some() || vertex as usize >= MAX_VERTEX_NUM || layer as usize >= num_layers {
                return Err(format!("invalid layer table line {line:?}"));
            }
            vertex_layer.push((vertex as u32, layer as u8));
        }
        Ok(Self {
            num_layers,
            vertex_layer,
        })
    }
}

/// Streaming decode with layer fusion; times are in ns of the respective clock.
#[derive(Debug, Clone, Copy)]
pub struct LayerFusion {
    /// time between the arrivals of two consecutive measurement rounds
    pub interval_ns: u64,
    /// arrival of the first round after the decoder reads the accelerator time
    pub arrival_delay_ns: u64,
    /// load every round that has already arrived before solving (MicroBlossom's
    /// default); otherwise solve after each round
    pub multiple_fusion: bool,
}

#[derive(Debug, Clone)]
pub struct DecodeOptions {
    pub context_id: u16,
    pub max_cases: usize,
    pub repeat: usize,
    pub layers: Option<LayerTable>,
    pub layer_fusion: Option<LayerFusion>,
}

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
/// the A72, after an instruction barrier so earlier instructions have retired;
/// the modeled timeline when the window is a simulation that models it.
#[cfg(target_arch = "aarch64")]
fn timestamp() -> u64 {
    if binding::time_is_modeled() {
        return binding::cpu_time().0;
    }
    let count: u64;
    unsafe { core::arch::asm!("isb", "mrs {}, cntvct_el0", out(reg) count, options(nostack)) };
    count
}

#[cfg(not(target_arch = "aarch64"))]
fn timestamp() -> u64 {
    binding::cpu_time().0
}

fn percentile(sorted: &[u64], percent: usize) -> u64 {
    if sorted.is_empty() {
        return 0;
    }
    // nearest-rank percentile
    let rank = (percent * sorted.len()).div_ceil(100).max(1);
    sorted[rank - 1]
}

fn print_latency(name: &str, samples: &mut [u64], repeat: usize, frequency: u64) {
    let to_ns = |ticks: u64| (ticks as f64 * 1e9 / frequency as f64).round() as u64;
    samples.sort_unstable();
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

/// Accelerator-timer results of one layer-fusion decode.
#[derive(Debug, Default, Clone)]
struct FusionTiming {
    /// accelerator cycles from the arrival of the last round to the decode result
    latency: u64,
    /// accelerator cycles from the arrival of the first round to the decode result
    total: u64,
    /// accelerator cycles by which the last round was loaded after its arrival
    last_load_delay: u64,
    /// number of solve steps (groups of rounds fused before solving)
    steps: u64,
    /// rounds per solve step, in order
    schedule: Vec<u8>,
    /// accelerator time at which the first round arrives
    first_arrival: u64,
    /// modeled time only: ns from the arrival of the last round until the CPU
    /// has read out the matching
    cpu_latency_ns: Option<u64>,
}

/// Decode every syndrome of an embedded-format defects stream, printing one
/// `A72_CASE` line per syndrome and a final `A72_SUMMARY` line.
///
/// With `repeat > 1` the whole syndrome set is decoded `repeat` times. Only the
/// first pass prints `A72_CASE` lines; later passes must reproduce the first
/// pass's matching exactly (with layer fusion: whenever the rounds were fused in
/// the same groups, since the groups depend on timing). Each decode (loading the
/// defects, resolving every obstacle and reading out the perfect matching) is
/// timed with the CPU counter, and `A72_LATENCY` reports the distribution over
/// all passes.
///
/// An accelerator with offloading matches some defects by itself; the decode
/// then completes the matching from `graph` (see [`crate::offload`]), inside
/// the timed decode, and reports those pairs again in `prematched`. The CPU
/// time of that completion is reported per case (`complete_ticks`) and as the
/// `complete` latency phase over the decodes that have pre-matched defects.
pub fn run(defects_words: &[u32], options: &DecodeOptions, graph: Option<&DirectEdges>) -> Result<usize, String> {
    let context_id = options.context_id;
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
    // An accelerator with layer fusion keeps the vertices of every round virtual
    // until the round is loaded, so even a batch decode loads every round.
    let hardware_layers = if hardware_info.flags.contains(MicroBlossomHardwareFlags::SUPPORT_LAYER_FUSION) {
        hardware_info.num_layers as usize
    } else {
        0
    };
    if let Some(table) = &options.layers {
        if table.num_layers != hardware_layers {
            return Err(format!(
                "the layer table has {} rounds, the accelerator {hardware_layers} (layer fusion {})",
                table.num_layers,
                if hardware_layers == 0 { "unsupported" } else { "supported" }
            ));
        }
    }
    let fusion = options.layer_fusion;
    let timer_hz = binding::get_native_frequency() as f64;
    let (interval_cycles, arrival_delay_cycles) = match fusion {
        None => (0, 0),
        Some(fusion) => {
            let required =
                MicroBlossomHardwareFlags::SUPPORT_LAYER_FUSION | MicroBlossomHardwareFlags::SUPPORT_LOAD_STALL_EMULATOR;
            if !hardware_info.flags.contains(required) || hardware_layers == 0 {
                return Err(
                    "layer fusion needs an accelerator built with layer fusion and the load-stall emulator".to_string(),
                );
            }
            if options.layers.is_none() {
                return Err("layer fusion needs the graph's layer table (--layers)".to_string());
            }
            let to_cycles = |ns: u64| (ns as f64 * timer_hz / 1e9).round() as u64;
            let interval_cycles = to_cycles(fusion.interval_ns);
            if interval_cycles > u32::MAX as u64 {
                return Err(format!("round interval {} ns is too long", fusion.interval_ns));
            }
            println!(
                "A72_LAYER_FUSION layers={hardware_layers} interval_ns={} interval_cycles={interval_cycles} \
                 arrival_delay_ns={} arrival_delay_cycles={} multiple_fusion={} timer_hz={timer_hz:.0} \
                 modeled_time={}",
                fusion.interval_ns,
                fusion.arrival_delay_ns,
                to_cycles(fusion.arrival_delay_ns),
                fusion.multiple_fusion as u8,
                binding::time_is_modeled() as u8,
            );
            (interval_cycles, to_cycles(fusion.arrival_delay_ns))
        }
    };
    let primal = unsafe { &mut *MODULES.primal.get() };
    let dual = unsafe { &mut *MODULES.dual.get() };
    // node indices below `blossom_begin` are defects, above are blossoms; this
    // mirrors the firmware split of the accelerator's node index space
    let blossom_begin = (1usize << hardware_info.vertex_bits) / 2;
    primal.nodes.blossom_begin = blossom_begin;
    if let Some(table) = &options.layers {
        // the primal module breaks matchings with a virtual vertex of a round
        // when that round is fused
        for &(vertex, layer) in &table.vertex_layer {
            if vertex as usize >= (blossom_begin * 2).min(MAX_VERTEX_NUM) {
                return Err(format!("layer table vertex {vertex} is outside the accelerator"));
            }
            primal.layer_fusion.vertex_layer_id[vertex as usize] = OptionCompactLayerId::new(layer);
        }
    }
    dual.driver.driver.context_id = context_id;
    primal.reset();
    dual.reset();
    let load_layer = |layer: usize| unsafe {
        embedded_blossom::extern_c::execute_instruction(Instruction32::load_syndrome_external(ni!(layer)).into(), context_id)
    };

    let repeat = options.repeat.max(1);
    let mut first_pass_matchings: Vec<String> = vec![];
    let mut first_pass_schedules: Vec<Vec<u8>> = vec![];
    let mut decode_ticks: Vec<u64> = vec![];
    let mut total_ticks: Vec<u64> = vec![];
    let mut latency_cycles: Vec<u64> = vec![];
    let mut fusion_total_cycles: Vec<u64> = vec![];
    let mut cpu_latency_ns: Vec<u64> = vec![];
    // CPU time of the completion of pre-matched pairs, in decodes that have some
    let mut complete_ticks: Vec<u64> = vec![];
    let mut repeat_mismatches = 0usize;
    let mut schedule_variants = 0usize;
    let mut late_last_loads = 0usize;
    let mut cases = 0usize;
    let mut sum = PhaseCounts::default();
    let mut max_total = AccessCounts::default();
    let mut matching = String::new();
    let (_, cpu_frequency) = binding::cpu_time();
    let ns_since = |since: u64| -> u64 { (timestamp().wrapping_sub(since) as f64 * 1e9 / cpu_frequency as f64) as u64 };
    let mut prematched_text = String::new();
    let mut covered: Vec<bool> = vec![];
    let mut missing: Vec<u32> = vec![];
    let mut prematched: Vec<Pair> = vec![];
    let mut total_prematched = 0usize;
    for pass in 0..repeat {
        let mut reader = DefectsReader::new(defects_words);
        let mut case_index = 0usize;
        while let Some(defects) = reader.next() {
            if options.max_cases != 0 && case_index >= options.max_cases {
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
            let mut timing = None;
            let start_time;
            let start = binding::access_counts();
            let loaded;

            if let Some(fusion) = fusion {
                primal.layer_fusion.count_pending_breaks = 0;
                // stage the syndrome: the defects of a round become visible
                // only when the round is loaded
                for (node_index, &vertex_index) in defects.iter().enumerate() {
                    dual.add_defect(ni!(vertex_index), ni!(node_index));
                }
                loaded = binding::access_counts();
                counts.load = loaded - start;
                // The 64-bit timer is read as three 32-bit words, so the CPU
                // aligns its own clock to the middle of the read when it
                // decides which rounds have already arrived.
                let before_timer = timestamp();
                let native_start = binding::get_native_time();
                start_time = timestamp();
                let timer_sample = before_timer + start_time.wrapping_sub(before_timer) / 2;
                let first_arrival = native_start + arrival_delay_cycles;
                binding::setup_load_stall_emulator(first_arrival, interval_cycles as u32, context_id);
                let mut fusion_timing = FusionTiming {
                    first_arrival,
                    ..FusionTiming::default()
                };
                let mut layer = 0usize;
                while layer < hardware_layers {
                    let group_start = layer;
                    loop {
                        load_layer(layer);
                        primal.fuse_layer(dual, CompactLayerId::new(layer as CompactLayerNum).unwrap());
                        layer += 1;
                        // fuse every further round that has already arrived
                        if !fusion.multiple_fusion
                            || layer >= hardware_layers
                            || ns_since(timer_sample) <= fusion.arrival_delay_ns + layer as u64 * fusion.interval_ns
                        {
                            break;
                        }
                    }
                    fusion_timing.schedule.push((layer - group_start) as u8);
                    fusion_timing.steps += 1;
                    let (mut obstacle, _) = dual.find_obstacle();
                    counts.obstacles += 1;
                    while !obstacle.is_none() {
                        primal.resolve(dual, obstacle);
                        (obstacle, _) = dual.find_obstacle();
                        counts.obstacles += 1;
                    }
                }
                timing = Some(fusion_timing);
            } else {
                start_time = timestamp();
                for (node_index, &vertex_index) in defects.iter().enumerate() {
                    dual.add_defect(ni!(vertex_index), ni!(node_index));
                }
                for layer in 0..hardware_layers {
                    load_layer(layer);
                }
                loaded = binding::access_counts();
                counts.load = loaded - start;
                let (mut obstacle, _) = dual.find_obstacle();
                counts.obstacles += 1;
                while !obstacle.is_none() {
                    primal.resolve(dual, obstacle);
                    (obstacle, _) = dual.find_obstacle();
                    counts.obstacles += 1;
                }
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

            if let Some(fusion_timing) = timing.as_mut() {
                // the accelerator's timestamps, read after the decode
                let last_load = binding::get_last_load_time(context_id);
                let finish = binding::get_last_finish_time(context_id);
                let first_arrival = fusion_timing.first_arrival;
                let last_arrival = first_arrival + (hardware_layers as u64 - 1) * interval_cycles;
                if last_load < last_arrival || finish == u64::MAX || finish < last_load {
                    return Err(format!(
                        "case {case_index} pass {pass}: inconsistent accelerator timestamps: first arrival \
                         {first_arrival}, last arrival {last_arrival}, last load {last_load}, finish {finish}"
                    ));
                }
                fusion_timing.latency = finish - last_arrival;
                fusion_timing.total = finish - first_arrival;
                fusion_timing.last_load_delay = last_load - last_arrival;
                if binding::time_is_modeled() {
                    // the modeled CPU time (ns) and the simulated accelerator's
                    // timer share their origin
                    let last_arrival_ns = (last_arrival as f64 * 1e9 / timer_hz).round() as u64;
                    let latency = decoded_time.saturating_sub(last_arrival_ns);
                    fusion_timing.cpu_latency_ns = Some(latency);
                    cpu_latency_ns.push(latency);
                }
                if fusion_timing.last_load_delay > interval_cycles {
                    late_last_loads += 1;
                }
                latency_cycles.push(fusion_timing.latency);
                fusion_total_cycles.push(fusion_timing.total);
            }
            let before_reset = binding::access_counts();
            primal.reset();
            dual.reset();
            counts.reset = binding::access_counts() - before_reset;
            // the reset is complete once its posted writes are
            binding::drain_writes();
            let end_time = timestamp();
            decode_ticks.push(decoded_time.wrapping_sub(start_time));
            total_ticks.push(end_time.wrapping_sub(start_time));

            if pass > 0 {
                let schedule = timing.as_ref().map(|timing| timing.schedule.clone()).unwrap_or_default();
                if first_pass_schedules.get(case_index) != Some(&schedule) {
                    // the rounds were fused in other groups: another (equally
                    // valid) sequence of instructions
                    schedule_variants += 1;
                } else if first_pass_matchings.get(case_index) != Some(&matching) {
                    repeat_mismatches += 1;
                    println!("A72_REPEAT_MISMATCH pass={pass} index={case_index} matching={matching}");
                }
                case_index += 1;
                continue;
            }
            first_pass_matchings.push(matching.clone());
            first_pass_schedules.push(timing.as_ref().map(|timing| timing.schedule.clone()).unwrap_or_default());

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
            let fusion_fields = match &timing {
                None => String::new(),
                Some(timing) => format!(
                    " fusion_steps={} latency_cycles={} total_cycles={} last_load_delay_cycles={}{}",
                    timing.steps,
                    timing.latency,
                    timing.total,
                    timing.last_load_delay,
                    timing
                        .cpu_latency_ns
                        .map(|latency| format!(" cpu_latency_ns={latency}"))
                        .unwrap_or_default()
                ),
            };
            println!(
                "A72_CASE index={cases} defects={} matching={matching} prematched={prematched_text} obstacles={} \
             load_reads={} load_writes={} solve_reads={} solve_writes={} \
             reset_reads={} reset_writes={} reads={} writes={} decode_ticks={} complete_ticks={case_complete_ticks}{fusion_fields}",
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

    let frequency = cpu_frequency.max(1);
    print_latency("decode", &mut decode_ticks, repeat, frequency);
    print_latency("decode_and_reset", &mut total_ticks, repeat, frequency);
    if !complete_ticks.is_empty() {
        print_latency("complete", &mut complete_ticks, repeat, frequency);
    }
    if fusion.is_some() {
        // MicroBlossom's latency (last round's arrival to the decode result) and
        // the total decode time (first round's arrival to the decode result),
        // both on the accelerator's timer
        let timer = timer_hz.round() as u64;
        print_latency("last_round", &mut latency_cycles, repeat, timer);
        print_latency("total", &mut fusion_total_cycles, repeat, timer);
        if !cpu_latency_ns.is_empty() {
            // modeled time: from the last round's arrival until the CPU holds the matching
            print_latency("last_round_cpu", &mut cpu_latency_ns, repeat, 1_000_000_000);
        }
        println!(
            "A72_LAYER_FUSION_SUMMARY decodes={} late_last_loads={late_last_loads} schedule_variants={schedule_variants}",
            latency_cycles.len()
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

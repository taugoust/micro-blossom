//! Fixture-driven decode loop: the embedded primal module and the embedded
//! dual driver, operating the accelerator through the installed MMIO binding.

use crate::binding;
use crate::mmio::AccessCounts;
use core::cell::UnsafeCell;
use embedded_blossom::defects_reader::DefectsReader;
use embedded_blossom::dual_driver::DualDriver;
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

/// Decode every syndrome of an embedded-format defects stream, printing one
/// `A72_CASE` line per syndrome and a final `A72_SUMMARY` line.
pub fn run(defects_words: &[u32], context_id: u16, max_cases: usize) -> Result<usize, String> {
    let hardware_info = binding::checked_hardware_info()?;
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

    let mut reader = DefectsReader::new(defects_words);
    let mut cases = 0usize;
    let mut sum = PhaseCounts::default();
    let mut max_total = AccessCounts::default();
    let mut matching = String::new();
    while let Some(defects) = reader.next() {
        if max_cases != 0 && cases >= max_cases {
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
        primal.iterate_perfect_matching(|_, node_index, target, _| {
            let vertex = defects[node_index.get() as usize];
            if !matching.is_empty() {
                matching.push(';');
            }
            match target {
                CompactMatchTarget::Peer(peer) => {
                    let _ = write!(matching, "p:{vertex}:{}", defects[peer.get() as usize]);
                }
                CompactMatchTarget::VirtualVertex(virtual_vertex) => {
                    let _ = write!(matching, "v:{vertex}:{}", virtual_vertex.get());
                }
            }
        });
        if matching.is_empty() {
            matching.push('-');
        }

        primal.reset();
        dual.reset();
        counts.reset = binding::access_counts() - solved;

        let total = counts.total();
        println!(
            "A72_CASE index={cases} defects={} matching={matching} obstacles={} \
             load_reads={} load_writes={} solve_reads={} solve_writes={} \
             reset_reads={} reset_writes={} reads={} writes={}",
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
    }

    let error_counter = binding::get_error_counter();
    let total = sum.total();
    let mean = |value: u64| if cases == 0 { 0.0 } else { value as f64 / cases as f64 };
    println!(
        "A72_SUMMARY cases={cases} reads={} writes={} mean_reads={:.2} mean_writes={:.2} \
         max_reads={} max_writes={} mean_obstacles={:.2} accelerator_errors={error_counter}",
        total.reads,
        total.writes,
        mean(total.reads),
        mean(total.writes),
        max_total.reads,
        max_total.writes,
        mean(sum.obstacles),
    );
    if error_counter != 0 {
        return Err(format!("accelerator error counter is {error_counter}"));
    }
    Ok(cases)
}

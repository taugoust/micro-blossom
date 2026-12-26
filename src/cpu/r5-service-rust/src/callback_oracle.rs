use super::*;
use fusion_blossom::mwpm_solver::{PrimalDualSolver, SolverSerial};
use fusion_blossom::util::{EdgeIndex, SolverInitializer, SyndromePattern, VertexIndex, Weight};
use fusion_blossom::visualize::VisualizePosition;
use micro_blossom::dual_module_comb::{DualCombConfig, DualModuleCombDriver};
use micro_blossom::resources::MicroBlossomSingle;
use micro_blossom_nostd::dual_driver_tracked::DualTrackedDriver;
use micro_blossom_nostd::dual_module_stackless::DualStacklessDriver;
use micro_blossom_nostd::interface::CompactObstacle;
use micro_blossom_nostd::util::{
    CompactGrowState, CompactNodeIndex, CompactNodeNum, CompactVertexIndex, CompactWeight,
};
#[cfg(feature = "readout-push")]
use micro_blossom_nostd::instruction::Instruction32;
use std::collections::BTreeSet;
use std::ffi::c_void;

const HARDWARE_VERSION: u32 = 0x2401_23c0;
const HARDWARE_FLAGS: u16 = (1 << 0)
    | (1 << 3)
    | (1 << 5)
    | if cfg!(feature = "offloading") {
        1 << 1
    } else {
        0
    }
    | if cfg!(feature = "readout-push") {
        1 << 7
    } else {
        0
    };
const CALLBACK_FAILURE: u16 = 1;

pub(crate) struct CorpusCase {
    name: &'static str,
    pub(crate) defects: &'static [u16],
    expect_blossom: bool,
}

const D3_CASES: &[CorpusCase] = &[
    CorpusCase {
        name: "empty",
        defects: &[],
        expect_blossom: false,
    },
    CorpusCase {
        name: "singleton-smoke-v0",
        defects: &[0],
        expect_blossom: false,
    },
    CorpusCase {
        name: "singleton-non-smoke-v18",
        defects: &[18],
        expect_blossom: false,
    },
    CorpusCase {
        name: "direct-pair-edge-1",
        defects: &[0, 3],
        expect_blossom: false,
    },
    CorpusCase {
        name: "four-defect-spread",
        defects: &[0, 7, 14, 18],
        expect_blossom: true,
    },
    CorpusCase {
        name: "blossom-producing-lexicographic-first",
        defects: &[0, 3, 4, 13],
        expect_blossom: true,
    },
    CorpusCase {
        name: "tie-exercising-alternate-policy-differs",
        defects: &[3, 6],
        expect_blossom: false,
    },
];

const D9_CASES: &[CorpusCase] = &[
    CorpusCase {
        name: "empty",
        defects: &[],
        expect_blossom: false,
    },
    CorpusCase {
        name: "singleton-smoke-v0",
        defects: &[0],
        expect_blossom: false,
    },
    CorpusCase {
        name: "singleton-non-smoke-v432",
        defects: &[432],
        expect_blossom: false,
    },
    CorpusCase {
        name: "direct-pair-edge-1",
        defects: &[0, 3],
        expect_blossom: false,
    },
    CorpusCase {
        name: "four-defect-spread",
        defects: &[0, 147, 294, 432],
        expect_blossom: false,
    },
    CorpusCase {
        name: "tie-exercising-two-defect-peer",
        defects: &[0, 6],
        expect_blossom: false,
    },
];

pub(crate) fn corpus() -> &'static [CorpusCase] {
    match (graph::VERTEX_COUNT, graph::EDGE_COUNT) {
        (19, 39) => D3_CASES,
        (433, 1737) => D9_CASES,
        _ => panic!("callback oracle is defined only for frozen circuit d3/d9"),
    }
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

fn node(value: u16) -> Option<CompactNodeIndex> {
    CompactNodeIndex::new(value as CompactNodeNum).option()
}

fn vertex(value: u16) -> Option<CompactVertexIndex> {
    CompactVertexIndex::new(value as CompactNodeNum).option()
}

fn optional_node(value: micro_blossom_nostd::util::OptionCompactNodeIndex) -> u16 {
    value
        .option()
        .map(|value| value.get() as u16)
        .unwrap_or(u16::MAX)
}

pub(crate) struct SoftwareAccelerator {
    driver: DualModuleCombDriver,
    hardware_version: u32,
    hardware_vertex_bits: u8,
    hardware_flags: u16,
    hardware_num_layers: u8,
    /// The accelerator's maximum-growth register (16 bits, as the RTL holds it).
    maximum_growth: u16,
    /// The accumulated growth since the last clear (a reset keeps it), reported by each readout.
    accumulated_growth: u16,
    pending_readout: Option<(u64, u64)>,
    /// edges the model matched by itself before the last reset
    last_pre_matching: Vec<usize>,
    callback_calls: u32,
    fail_callback_at: Option<u32>,
    set_blossom_writes: u32,
    stuck_growth: bool,
    aperture: BTreeSet<u16>,
    /// growth reported over the model's lifetime, clears and resets included
    total_growth: u64,
    /// readout push: the sequence of the next record the model writes to the mailbox (never 0)
    #[cfg(feature = "readout-push")]
    record_sequence: u64,
}

impl SoftwareAccelerator {
    pub(crate) fn new() -> Self {
        let initializer = initializer();
        let positions = vec![VisualizePosition::new(0.0, 0.0, 0.0); graph::VERTEX_COUNT];
        let accelerator_graph = MicroBlossomSingle::new(&initializer, &positions);
        let mut config = DualCombConfig::default();
        config.log_instructions = true;
        config.sim_config.support_offloading = cfg!(feature = "offloading");
        config.sim_config.support_layer_fusion = false;
        Self {
            driver: DualModuleCombDriver::new(accelerator_graph, config),
            hardware_version: HARDWARE_VERSION,
            hardware_vertex_bits: graph::VERTEX_BITS as u8,
            hardware_flags: HARDWARE_FLAGS,
            hardware_num_layers: graph::NUM_LAYERS,
            maximum_growth: CompactWeight::MAX as u16,
            accumulated_growth: 0,
            pending_readout: None,
            last_pre_matching: Vec::new(),
            callback_calls: 0,
            fail_callback_at: None,
            set_blossom_writes: 0,
            stuck_growth: false,
            aperture: BTreeSet::new(),
            total_growth: 0,
            #[cfg(feature = "readout-push")]
            record_sequence: 1,
        }
    }

    fn begin_callback(&mut self, offset: u16) -> Result<(), ()> {
        self.callback_calls += 1;
        self.aperture.insert(offset);
        if self.fail_callback_at == Some(self.callback_calls) {
            return Err(());
        }
        Ok(())
    }

    fn encode_readout(&mut self) -> Result<(u64, u64), ()> {
        if self.stuck_growth {
            return Ok((0, (1u64 << 40) | (1u64 << 48)));
        }
        // The step budget is the register minus the growth accumulated since the last reset
        // or clear. A step never exceeds the largest edge weight, so the budget is capped at
        // CompactWeight::MAX without changing any step.
        let budget = self.maximum_growth.checked_sub(self.accumulated_growth).ok_or(())?;
        let budget = CompactWeight::try_from(budget).unwrap_or(CompactWeight::MAX);
        let (obstacle, grown) = DualTrackedDriver::find_conflict(&mut self.driver, budget);
        if grown < 0 {
            return Err(());
        }
        self.accumulated_growth = self.accumulated_growth.wrapping_add(grown as u16);
        self.total_growth += grown as u64;
        let mut node_1 = u16::MAX;
        let mut node_2 = u16::MAX;
        let mut touch_1 = u16::MAX;
        let mut touch_2 = u16::MAX;
        let mut vertex_1 = 0u16;
        let mut vertex_2 = 0u16;
        let (conflict_valid, max_growable) = match obstacle {
            CompactObstacle::None => (0u8, u8::MAX),
            CompactObstacle::GrowLength { length } => {
                if !(0..=u8::MAX as CompactWeight - 1).contains(&length) {
                    return Err(());
                }
                (0, length as u8)
            }
            CompactObstacle::Conflict {
                node_1: first_node,
                node_2: second_node,
                touch_1: first_touch,
                touch_2: second_touch,
                vertex_1: first_vertex,
                vertex_2: second_vertex,
            } => {
                node_1 = optional_node(first_node);
                node_2 = optional_node(second_node);
                touch_1 = optional_node(first_touch);
                touch_2 = optional_node(second_touch);
                vertex_1 = first_vertex.get() as u16;
                vertex_2 = second_vertex.get() as u16;
                (1, 0)
            }
            CompactObstacle::BlossomNeedExpand { .. } => return Err(()),
        };
        let low = node_1 as u64
            | ((node_2 as u64) << 16)
            | ((touch_1 as u64) << 32)
            | ((touch_2 as u64) << 48);
        let high = vertex_1 as u64
            | ((vertex_2 as u64) << 16)
            | ((conflict_valid as u64) << 32)
            | ((max_growable as u64) << 40)
            | ((self.accumulated_growth as u64) << 48);
        Ok((low, high))
    }

    fn hardware_info_word_1(&self) -> u64 {
        let weight_bits = graph::WEIGHTED_EDGES
            .iter()
            .map(|edge| edge.weight())
            .max()
            .unwrap()
            .ilog2()
            + 1;
        1u64 | ((self.hardware_vertex_bits as u64) << 8)
            | ((weight_bits as u64) << 16)
            | (4u64 << 24)
            | ((self.hardware_flags as u64) << 32)
            | ((self.hardware_num_layers as u64) << 48)
    }

    fn read64(&mut self, offset: u16) -> Result<u64, ()> {
        self.begin_callback(offset)?;
        match offset {
            0x000 => Ok(self.hardware_version as u64 | (1u64 << 32)),
            0x008 => Ok(self.hardware_info_word_1()),
            0x028 => {
                // A readout stays valid until an instruction or a maximum-growth change
                // invalidates it; reading again reports the same obstacle, as the RTL does.
                if let Some(readout) = self.pending_readout {
                    return Ok(readout.0);
                }
                let readout = self.encode_readout()?;
                self.pending_readout = Some(readout);
                Ok(readout.0)
            }
            0x030 => self.pending_readout.map(|readout| readout.1).ok_or(()),
            _ => Err(()),
        }
    }

    /// Readout push: a FindObstacle write runs the find now, as the RTL's find does, and writes its
    /// readout to the mailbox as a record (low, high, sequence, check). The sequence counts from 1.
    #[cfg(feature = "readout-push")]
    fn find_record(&mut self) -> Result<(), ()> {
        let readout = self.encode_readout()?;
        self.pending_readout = Some(readout);
        let mailbox = crate::decoder::readout_mailbox();
        if mailbox != 0 {
            let sequence = self.record_sequence;
            self.record_sequence += 1;
            let check = readout.0 ^ readout.1 ^ sequence ^ crate::decoder::READOUT_RECORD_CHECK_KEY;
            for (index, word) in [readout.0, readout.1, sequence, check].into_iter().enumerate() {
                unsafe { std::ptr::write_volatile((mailbox + 8 * index) as *mut u64, word) };
            }
        }
        Ok(())
    }

    fn write64(&mut self, offset: u16, value: u64, strobe: u8) -> Result<(), ()> {
        self.begin_callback(offset)?;
        match offset {
            // the record stream's enable (readout push): accepted, the model writes every find's record
            #[cfg(feature = "readout-push")]
            0x030 if strobe == 0xff && value == 1 => Ok(()),
            0x010 if strobe == 0xff && value >> 48 == 0 && (value >> 32) as u16 == 0 => {
                let instruction = value as u32;
                // an instruction invalidates the readout of the last find
                self.pending_readout = None;
                #[cfg(feature = "readout-push")]
                {
                    if instruction == Instruction32::find_obstacle().0 {
                        return self.find_record();
                    }
                }
                if instruction == 0x24 {
                    self.last_pre_matching = self.driver.pre_matching_edges();
                    DualStacklessDriver::reset(&mut self.driver);
                    // The RTL clears the accumulated growth when the reset is issued, but the
                    // reset's response writes back the value it was issued with
                    // (MicroBlossomBus: grown + tag.accumulatedGrown), so a reset keeps it.
                    // Only the clear register (0x018) zeroes it.
                    self.maximum_growth = CompactWeight::MAX as u16;
                    return Ok(());
                }
                match instruction & 0x3 {
                    0 if instruction & 0x4 == 0 => {
                        let node = node((instruction >> 17) as u16).ok_or(())?;
                        let speed = match (instruction >> 15) & 0x3 {
                            0 => CompactGrowState::Stay,
                            1 => CompactGrowState::Grow,
                            2 => CompactGrowState::Shrink,
                            _ => return Err(()),
                        };
                        DualStacklessDriver::set_speed(&mut self.driver, false, node, speed);
                    }
                    1 => {
                        let child = node((instruction >> 17) as u16).ok_or(())?;
                        let blossom = node(((instruction >> 2) & 0x7fff) as u16).ok_or(())?;
                        DualStacklessDriver::set_blossom(&mut self.driver, child, blossom);
                        self.set_blossom_writes += 1;
                    }
                    2 => {
                        let defect_vertex = vertex((instruction >> 17) as u16).ok_or(())?;
                        let defect_node = node(((instruction >> 2) & 0x7fff) as u16).ok_or(())?;
                        DualStacklessDriver::add_defect(
                            &mut self.driver,
                            defect_vertex,
                            defect_node,
                        );
                    }
                    _ => return Err(()),
                }
                Ok(())
            }
            0x018 if strobe == 0x03 && value == 0 => {
                self.accumulated_growth = 0;
                Ok(())
            }
            0x020 if strobe == 0x03 && value <= u16::MAX as u64 => {
                // a changed maximum growth invalidates the readout of the last find
                if value as u16 != self.maximum_growth {
                    self.pending_readout = None;
                }
                self.maximum_growth = value as u16;
                Ok(())
            }
            _ => Err(()),
        }
    }
}

unsafe extern "C" fn read_callback(context: *mut c_void, offset: u16, value: *mut u64) -> u16 {
    if context.is_null() || value.is_null() {
        return CALLBACK_FAILURE;
    }
    let accelerator = unsafe { &mut *context.cast::<SoftwareAccelerator>() };
    match accelerator.read64(offset) {
        Ok(result) => {
            unsafe { value.write(result) };
            0
        }
        Err(()) => CALLBACK_FAILURE,
    }
}

unsafe extern "C" fn write_callback(
    context: *mut c_void,
    offset: u16,
    value: u64,
    strobe: u8,
) -> u16 {
    if context.is_null() {
        return CALLBACK_FAILURE;
    }
    let accelerator = unsafe { &mut *context.cast::<SoftwareAccelerator>() };
    accelerator
        .write64(offset, value, strobe)
        .map_or(CALLBACK_FAILURE, |()| 0)
}

fn callbacks(accelerator: &mut SoftwareAccelerator) -> MicroblossomRustMmio {
    MicroblossomRustMmio {
        context: (accelerator as *mut SoftwareAccelerator).cast(),
        read64: Some(read_callback),
        write64: Some(write_callback),
    }
}

fn defects_le(defects: &[u16]) -> Vec<u8> {
    defects
        .iter()
        .flat_map(|defect| defect.to_le_bytes())
        .collect()
}

fn decode(accelerator: &mut SoftwareAccelerator, defects: &[u16]) -> (u16, Vec<u16>, u16) {
    let _guard = test_decode_guard();
    decode_locked(accelerator, defects)
}

/// Decodes and returns the pairs the decoder recovered, under one lock.
#[cfg(feature = "offloading")]
fn decode_prematched(
    accelerator: &mut SoftwareAccelerator,
    defects: &[u16],
) -> ((u16, Vec<u16>, u16), BTreeSet<(u16, u16, bool)>) {
    let _guard = test_decode_guard();
    let result = decode_locked(accelerator, defects);
    let recovered = crate::decoder::LAST_PREMATCHED
        .lock()
        .unwrap()
        .iter()
        .copied()
        .collect();
    (result, recovered)
}

pub(crate) fn decode_locked(
    accelerator: &mut SoftwareAccelerator,
    defects: &[u16],
) -> (u16, Vec<u16>, u16) {
    let encoded = defects_le(defects);
    let mut corrections = vec![0x55aa; graph::MAX_CORRECTION_EDGES];
    let mut correction_count = u16::MAX;
    let mut operations = u16::MAX;
    let mmio = callbacks(accelerator);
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
    corrections.truncate(correction_count as usize);
    (status, corrections, operations)
}

fn serial_minimum_weight(initializer: &SolverInitializer, defects: &[u16]) -> Weight {
    let syndrome = SyndromePattern::new_vertices(
        defects
            .iter()
            .map(|&vertex| vertex as VertexIndex)
            .collect(),
    );
    let mut solver = SolverSerial::new(initializer);
    solver.solve_visualizer(&syndrome, None);
    solver
        .subgraph_visualizer(None)
        .iter()
        .map(|&edge| initializer.weighted_edges[edge as usize].2)
        .sum()
}

fn assert_semantic_correction(
    initializer: &SolverInitializer,
    case: &CorpusCase,
    corrections: &[u16],
) {
    assert!(
        corrections.windows(2).all(|pair| pair[0] < pair[1]),
        "{}: correction is not sorted and unique",
        case.name
    );
    assert!(corrections
        .iter()
        .all(|&edge| (edge as usize) < graph::EDGE_COUNT));
    let typed_edges: Vec<EdgeIndex> = corrections.iter().map(|&edge| edge as EdgeIndex).collect();
    let reconstructed: Vec<u16> = initializer
        .syndrome_of(&typed_edges)
        .into_iter()
        .map(|vertex| vertex as u16)
        .collect();
    assert_eq!(
        reconstructed, case.defects,
        "{}: syndrome differs",
        case.name
    );
    let actual_weight: Weight = corrections
        .iter()
        .map(|&edge| initializer.weighted_edges[edge as usize].2)
        .sum();
    assert_eq!(
        actual_weight,
        serial_minimum_weight(initializer, case.defects),
        "{}: minimum weight differs from SolverSerial",
        case.name
    );
}

/// An accelerator whose accumulated growth is stale when a decode prepares it (with
/// offloading what earlier decodes left; without it the growth of a find an aborted decode
/// never read out) decodes like a clean one: a reset keeps the accumulator, so the
/// preparation clears it. Without that clear, a plain decode would take the stale growth as
/// its first find's, and fail closed once it passes CompactWeight::MAX.
#[test]
fn stale_accumulated_growth_does_not_change_a_prepared_decode() {
    let cases: Vec<_> = corpus().iter().filter(|case| !case.defects.is_empty()).collect();
    let mut checked = 0usize;
    for case in &cases {
        // One lock over each preparation and its decode: tests share the decoder workspace.
        let _guard = test_decode_guard();
        let mut clean = SoftwareAccelerator::new();
        assert!(crate::decoder::unprepare());
        let expected = decode_locked(&mut clean, case.defects);
        assert_eq!(expected.0, MICROBLOSSOM_DECODE_OK, "{}", case.name);
        for stale in [1u16, 12, 6000, 32767, 40000, 65500] {
            let mut accelerator = SoftwareAccelerator::new();
            accelerator.accumulated_growth = stale;
            assert!(crate::decoder::unprepare());
            let result = decode_locked(&mut accelerator, case.defects);
            assert_eq!(result, expected, "{} stale {stale}", case.name);
            checked += 1;
        }
    }
    println!(
        "MICROBLOSSOM_R5_STALE_GROWTH_PASS graph={} decodes={checked}",
        graph::GRAPH_ID
    );
}

/// One accelerator decodes the corpus over and over. A reset keeps the accumulated growth
/// (as the RTL does), so without its clears the decoder's growth total would pass
/// CompactWeight::MAX after enough decodes and the decode would fail closed; every round must
/// give the first round's results.
#[test]
fn repeated_decodes_keep_their_results() {
    let mut accelerator = SoftwareAccelerator::new();
    let cases: Vec<_> = corpus().iter().filter(|case| !case.defects.is_empty()).collect();
    let first: Vec<_> = cases.iter().map(|case| decode(&mut accelerator, case.defects)).collect();
    assert!(accelerator.total_growth > 0, "the corpus does not grow");
    let mut round = 1usize;
    // Until the lifetime growth is twice what a 16-bit accumulator kept across decodes
    // would allow.
    while accelerator.total_growth <= 2 * CompactWeight::MAX as u64 {
        for (case, expected) in cases.iter().zip(&first) {
            let result = decode(&mut accelerator, case.defects);
            assert_eq!(&result, expected, "{} round {round}", case.name);
        }
        round += 1;
    }
    println!(
        "MICROBLOSSOM_R5_REPEATED_DECODE_PASS graph={} rounds={round} growth={}",
        graph::GRAPH_ID,
        accelerator.total_growth
    );
}

#[test]
fn callback_accelerator_matches_solver_serial_corpus() {
    let initializer = initializer();
    let mut reference_blossom_cases = 0usize;
    for case in corpus() {
        let mut accelerator = SoftwareAccelerator::new();
        let (status, corrections, operations) = decode(&mut accelerator, case.defects);
        assert_eq!(status, MICROBLOSSOM_DECODE_OK, "{}", case.name);
        assert!(
            operations > 0 || case.defects.is_empty(),
            "{}: no MMIO operations",
            case.name
        );
        assert_semantic_correction(&initializer, case, &corrections);
        reference_blossom_cases += usize::from(case.expect_blossom);
        if !case.defects.is_empty() {
            // The clear (0x018) comes before the reset that prepares the accelerator, and
            // without offloading after every readout too.
            // With the record stream the readout is read from the mailbox, not the registers.
            // With the record stream the readout is read from the mailbox, and the enable write (0x030) is made
            // once at bind (the first decode of the accelerator).
            let expected_aperture = if cfg!(feature = "readout-push") {
                BTreeSet::from([0x000, 0x008, 0x010, 0x018, 0x020, 0x030])
            } else {
                BTreeSet::from([0x000, 0x008, 0x010, 0x018, 0x020, 0x028, 0x030])
            };
            assert_eq!(
                accelerator.aperture,
                expected_aperture,
                "{}: driver did not use the expected register aperture",
                case.name
            );
        }
    }
    assert_eq!(
        reference_blossom_cases,
        if graph::VERTEX_COUNT == 19 { 2 } else { 0 }
    );
    println!(
        "MICROBLOSSOM_R5_CALLBACK_ORACLE_PASS graph={} cases={}",
        graph::GRAPH_ID,
        corpus().len()
    );
}

#[test]
fn callback_driver_exercises_blossom_updates() {
    if graph::VERTEX_COUNT != 19 {
        return;
    }
    let initializer = initializer();
    let case = CorpusCase {
        name: "embedded-primal-blossom-update",
        defects: &[0, 3, 6, 10],
        expect_blossom: true,
    };
    let mut accelerator = SoftwareAccelerator::new();
    let (status, corrections, _) = decode(&mut accelerator, case.defects);
    assert_eq!(status, MICROBLOSSOM_DECODE_OK);
    assert_semantic_correction(&initializer, &case, &corrections);
    assert!(accelerator.set_blossom_writes > 0);
}

#[test]
fn hardware_identity_and_mmio_faults_fail_closed() {
    let actual_word = u64::from_str_radix(
        option_env!("MICROBLOSSOM_R5_ACTUAL_HARDWARE_INFO_WORD_1")
            .expect("actual generated hardware-info word 1 was not supplied"),
        16,
    )
    .expect("actual generated hardware-info word 1 is not hexadecimal");
    // The record-stream flag (bit 7 of the flags, word bit 39) is set by the readout-push RTL only.
    let actual_word = actual_word | if cfg!(feature = "readout-push") { 1u64 << 39 } else { 0 };
    let mut accelerator = SoftwareAccelerator::new();
    assert_eq!(accelerator.hardware_info_word_1(), actual_word);
    assert_eq!((actual_word >> 48) as u8, graph::NUM_LAYERS);
    assert_ne!(graph::NUM_LAYERS, 0);
    let (status, _, _) = decode(&mut accelerator, &[0]);
    assert_eq!(status, MICROBLOSSOM_DECODE_OK);

    for mutate in 0..5 {
        let mut accelerator = SoftwareAccelerator::new();
        match mutate {
            0 => accelerator.hardware_version ^= 1,
            1 => accelerator.hardware_vertex_bits ^= 1,
            2 => accelerator.hardware_flags ^= 1 << 1,
            3 => accelerator.hardware_num_layers ^= 1,
            4 => accelerator.hardware_num_layers = 0,
            _ => unreachable!(),
        }
        let (status, corrections, operations) = decode(&mut accelerator, &[0]);
        assert_eq!(status, MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE);
        assert!(corrections.is_empty());
        assert!(operations <= 2);
    }

    println!(
        "MICROBLOSSOM_R5_HARDWARE_IDENTITY_PASS graph={} word_1=0x{actual_word:016x} layers={}",
        graph::GRAPH_ID,
        graph::NUM_LAYERS
    );

    let mut accelerator = SoftwareAccelerator::new();
    accelerator.fail_callback_at = Some(5);
    let (status, corrections, _operations) = decode(&mut accelerator, &[0, 3]);
    assert_eq!(status, MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE);
    assert!(corrections.is_empty());
    assert_eq!(accelerator.callback_calls, 5, "fault was not sticky");
}

#[test]
fn malformed_inputs_and_nonconvergence_are_bounded() {
    let _guard = test_decode_guard();
    let mut accelerator = SoftwareAccelerator::new();
    let encoded = defects_le(&[3, 0]);
    let mut corrections = vec![0x55aa; graph::MAX_CORRECTION_EDGES];
    let mut correction_count = u16::MAX;
    let mut operations = u16::MAX;
    let mmio = callbacks(&mut accelerator);
    let status = unsafe {
        microblossom_rust_service_decode(
            &mmio,
            encoded.as_ptr(),
            2,
            corrections.as_mut_ptr(),
            corrections.len() as u16,
            &mut correction_count,
            &mut operations,
        )
    };
    assert_eq!(status, MICROBLOSSOM_DECODE_INVALID_SYNDROME);
    assert_eq!(correction_count, 0);
    assert_eq!(operations, 0);
    assert!(corrections.iter().all(|&edge| edge == 0));
    assert_eq!(accelerator.callback_calls, 0);

    drop(_guard);
    let mut accelerator = SoftwareAccelerator::new();
    accelerator.stuck_growth = true;
    let (status, corrections, operations) = decode(&mut accelerator, &[0]);
    assert_eq!(status, MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE);
    assert!(corrections.is_empty());
    assert_eq!(operations as u32, MAX_MMIO_OPERATIONS);
    // Four more calls verify the accelerator, clear its accumulated growth and reset it
    // before the decode (not counted).
    // With the record stream, the verify also writes the enable register once.
    let enable_write: u32 = u32::from(cfg!(feature = "readout-push"));
    assert_eq!(accelerator.callback_calls, MAX_MMIO_OPERATIONS + 4 + enable_write);
}

/// Pairs of pre-matched edges: (defect, peer defect or virtual vertex, peer is a defect).
#[cfg(feature = "offloading")]
fn pre_matched_pairs(edges: &[usize]) -> BTreeSet<(u16, u16, bool)> {
    edges
        .iter()
        .map(|&edge_index| {
            let edge = graph::WEIGHTED_EDGES[edge_index];
            let (left, right) = (edge.left(), edge.right());
            if graph::is_virtual(left) {
                (right, left, false)
            } else if graph::is_virtual(right) {
                (left, right, false)
            } else {
                (left.min(right), left.max(right), true)
            }
        })
        .collect()
}

#[cfg(feature = "offloading")]
fn pair_weight(pair: &(u16, u16, bool)) -> u32 {
    graph::WEIGHTED_EDGES
        .iter()
        .filter(|edge| {
            (edge.left(), edge.right()) == (pair.0, pair.1)
                || (edge.left(), edge.right()) == (pair.1, pair.0)
        })
        .map(|edge| edge.weight() as u32)
        .min()
        .expect("recovered pair is not a graph edge")
}

/// Syndromes of independent edge errors, `rate` per edge, from a fixed seed.
#[cfg(feature = "offloading")]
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

/// The recovered pairs of every decode equal the pairs the offloading model
/// matched by itself; decodes stay minimum-weight.
#[cfg(feature = "offloading")]
#[test]
fn offloading_recovers_the_accelerator_pre_matchings() {
    let initializer = initializer();
    let cases: usize = option_env!("MICROBLOSSOM_R5_RANDOM_CASES")
        .map(|value| value.parse().expect("MICROBLOSSOM_R5_RANDOM_CASES"))
        .unwrap_or(300);
    let rate: f64 = option_env!("MICROBLOSSOM_R5_RANDOM_RATE")
        .map(|value| value.parse().expect("MICROBLOSSOM_R5_RANDOM_RATE"))
        .unwrap_or(if graph::VERTEX_COUNT == 19 {
            0.03
        } else {
            0.003
        });
    let mut syndromes: Vec<(String, Vec<u16>)> = corpus()
        .iter()
        .map(|case| (case.name.to_string(), case.defects.to_vec()))
        .collect();
    for (index, defects) in random_syndromes(cases, rate, 0x5eed_0ff1_0ad5)
        .into_iter()
        .enumerate()
    {
        syndromes.push((format!("random-{index}"), defects));
    }
    let mut accelerator = SoftwareAccelerator::new();
    let (mut identical, mut equal_weight, mut with_prematch, mut prematched_defects) =
        (0usize, 0usize, 0usize, 0usize);
    for (name, defects) in &syndromes {
        let case = CorpusCase {
            name: Box::leak(name.clone().into_boxed_str()),
            defects: Box::leak(defects.clone().into_boxed_slice()),
            expect_blossom: false,
        };
        // an empty syndrome is decoded without the accelerator, which then reports nothing
        accelerator.last_pre_matching.clear();
        let ((status, corrections, _), recovered) =
            decode_prematched(&mut accelerator, case.defects);
        assert_eq!(status, MICROBLOSSOM_DECODE_OK, "{name}: {defects:?}");
        assert_semantic_correction(&initializer, &case, &corrections);
        let actual = pre_matched_pairs(&accelerator.last_pre_matching);
        if !actual.is_empty() {
            with_prematch += 1;
            prematched_defects += actual.iter().map(|pair| 1 + pair.2 as usize).sum::<usize>();
        }
        if recovered == actual {
            identical += 1;
            continue;
        }
        let covered = |pairs: &BTreeSet<(u16, u16, bool)>| -> BTreeSet<u16> {
            pairs
                .iter()
                .flat_map(|&(a, b, peer)| if peer { vec![a, b] } else { vec![a] })
                .collect()
        };
        let weight =
            |pairs: &BTreeSet<(u16, u16, bool)>| -> u32 { pairs.iter().map(pair_weight).sum() };
        assert!(
            covered(&recovered) == covered(&actual) && weight(&recovered) == weight(&actual),
            "{name}: recovered {recovered:?} differ from the model's pre-matchings {actual:?}"
        );
        equal_weight += 1;
    }
    assert!(with_prematch > 0, "no decode exercised pre-matching");
    println!(
        "MICROBLOSSOM_R5_PREMATCH_MODEL_PASS graph={} decodes={} with_prematch={with_prematch} \
         prematched_defects={prematched_defects} identical={identical} equal_weight={equal_weight}",
        graph::GRAPH_ID,
        syndromes.len()
    );
}

/// Readout push: the software model writes each find's record to the mailbox, and the decoder
/// reads it back. Run with a real mailbox, as the co-simulation does.
#[cfg(feature = "readout-push")]
#[test]
fn readout_push_model_matches_corpus() {
    let _guard = crate::decoder::READOUT_TEST_LOCK.lock().unwrap_or_else(|error| error.into_inner());
    let mut mailbox = Box::new([0u64; 4]);
    crate::decoder::set_readout_mailbox(mailbox.as_mut_ptr() as usize);
    let initializer = initializer();
    for case in corpus() {
        let mut accelerator = SoftwareAccelerator::new();
        let (status, corrections, _operations) = decode(&mut accelerator, case.defects);
        assert_eq!(status, MICROBLOSSOM_DECODE_OK, "{}", case.name);
        assert_semantic_correction(&initializer, case, &corrections);
    }
    crate::decoder::set_readout_mailbox(0);
}

/// Readout push fallback: an accelerator that does not report the record stream (flag bit 7 clear)
/// is read through the readout registers, as a build without the feature reads it, and writes no
/// record. The decode succeeds with the same corrections.
#[cfg(feature = "readout-push")]
#[test]
fn readout_push_falls_back_to_the_registers_without_the_record_stream() {
    let _guard = crate::decoder::READOUT_TEST_LOCK.lock().unwrap_or_else(|error| error.into_inner());
    let mut mailbox = Box::new([0u64; 4]);
    crate::decoder::set_readout_mailbox(mailbox.as_mut_ptr() as usize);
    let initializer = initializer();
    for case in corpus() {
        let mut accelerator = SoftwareAccelerator::new();
        accelerator.hardware_flags &= !(1u16 << 7);
        let (status, corrections, _operations) = decode(&mut accelerator, case.defects);
        assert_eq!(status, MICROBLOSSOM_DECODE_OK, "{}", case.name);
        assert_semantic_correction(&initializer, case, &corrections);
    }
    assert_eq!(*mailbox, [0u64; 4], "a fallback decode wrote a record");
    crate::decoder::set_readout_mailbox(0);
}

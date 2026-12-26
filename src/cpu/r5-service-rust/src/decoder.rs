use crate::graph;
use crate::materializer::{
    materialize_validated_correction, MatchingEndpoint, MaterializationError,
    MaterializerWorkspace,
};
#[cfg(feature = "offloading")]
use crate::prematch::{self, CompletionWorkspace};
use crate::{
    MicroblossomRustMmio, MAX_MMIO_OPERATIONS, MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE,
    MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE, MICROBLOSSOM_DECODE_INVALID_SYNDROME,
    MICROBLOSSOM_DECODE_OK,
};
use core::cell::UnsafeCell;
use core::mem::{self, MaybeUninit};
use core::ptr;
use core::sync::atomic::{AtomicBool, Ordering};
use micro_blossom_nostd::blossom_tracker::BlossomTracker;
use micro_blossom_nostd::dual_driver_tracked::{DualDriverTracked, DualTrackedDriver};
use micro_blossom_nostd::dual_module_stackless::{DualModuleStackless, DualStacklessDriver};
use micro_blossom_nostd::instruction::Instruction32;
use micro_blossom_nostd::interface::{CompactObstacle, DualInterface, PrimalInterface};
use micro_blossom_nostd::layer_fusion::LayerFusionData;
use micro_blossom_nostd::primal_module_embedded::PrimalModuleEmbedded;
use micro_blossom_nostd::primal_nodes::{PrimalNode, PrimalNodes};
use micro_blossom_nostd::util::{
    CompactGrowState, CompactMatchTarget, CompactNodeIndex, CompactNodeNum, CompactVertexIndex,
    CompactWeight,
};

const HARDWARE_VERSION: u32 = 0x2401_23c0;
const HARDWARE_CONTEXT_DEPTH: u32 = 1;
const HARDWARE_CONFLICT_CHANNELS: u8 = 1;
const HARDWARE_INSTRUCTION_BUFFER_DEPTH: u8 = 4;
/// add-defect-vertex, hard-coded weights and 64-bit bus, plus offloading
/// (pre-matching) exactly when the firmware recovers the pre-matched pairs.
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
/// Identity flag bit 7: the accelerator has the readout record stream.
const READOUT_PUSH_FLAG: u16 = 1 << 7;
const HARDWARE_NUM_LAYERS: u8 = graph::NUM_LAYERS;

/// The accelerator's accumulated growth is kept across readouts (offloading accelerator), so
/// a readout does not clear it. Without offloading, each readout clears it, as before.
const KEEP_ACCUMULATED_GROWTH: bool = cfg!(feature = "offloading");

/// A reset instruction does not clear the accumulated growth: the RTL clears it when the reset
/// is issued, but the reset's response writes back the value it was issued with
/// (`MicroBlossomBus.scala`, response state: `grown + tag.accumulatedGrown`). So with
/// `KEEP_ACCUMULATED_GROWTH` the growth of every decode adds up across decodes, and only the
/// clear register zeroes it. A readout reports the total, which the driver takes as this
/// decode's growth: correct, as the budget the accelerator applies (maximum growth minus the
/// total) is relative to the same total, but the total must stay within `CompactWeight::MAX`.
/// So the accumulator is cleared before a decode's final reset once the total reaches this
/// value, and before the reset that prepares the accelerator. The clear is not one of the
/// decode's operations, like the preparation: the response does not depend on the history.
const CLEAR_ACCUMULATED_AT: u16 = 0x1000;
const _: () = assert!((CLEAR_ACCUMULATED_AT as i32) < (CompactWeight::MAX as i32) / 2);

const MMIO_CLEAR_GROWN: u16 = 0x018;
const MMIO_HARDWARE_INFO_0: u16 = 0x000;
const MMIO_HARDWARE_INFO_1: u16 = 0x008;
const MMIO_INSTRUCTION: u16 = 0x010;
/// The accelerator's maximum growth while no tracked blossom limits the growth. A finite
/// growth step never exceeds the largest edge weight (below 16 for every graph of this
/// accelerator), so this budget never limits a step while the accumulated growth stays
/// within `CompactWeight::MAX`.
const UNBOUNDED_MAXIMUM_GROWTH: u16 = u16::MAX;
const MMIO_MAXIMUM_GROWTH: u16 = 0x020;
const MMIO_READOUT_LOW: u16 = 0x028;
const MMIO_READOUT_HIGH: u16 = 0x030;
/// Readout push: the record stream's enable register (bit 0). It is reset off; the accelerator writes a
/// record only for a find issued after this write, so the processor issues it once after the identity check.
#[cfg(feature = "readout-push")]
const MMIO_READOUT_ENABLE: u16 = 0x030;

/// Readout push: the record is four 64-bit words in the mailbox, the low readout word, the high
/// readout word, the sequence and the check, in this order. The sequence is zeroed before each
/// find and a record counts only when its sequence is non-zero and its check matches.
#[cfg(feature = "readout-push")]
const READOUT_RECORD_SEQUENCE_OFFSET: usize = 16;
#[cfg(feature = "readout-push")]
pub(crate) const READOUT_RECORD_CHECK_KEY: u64 = 0x9e37_79b9_7f4a_7c15;
/// The record the R5 takes from four words read in any order: its sequence is non-zero and its
/// check word equals the XOR of the others with the key. A torn record fails the check.
#[cfg(feature = "readout-push")]
pub(crate) fn accept_record(sequence: u64, low: u64, high: u64, check: u64) -> Option<(u64, u64)> {
    (sequence != 0 && check == low ^ high ^ sequence ^ READOUT_RECORD_CHECK_KEY).then_some((low, high))
}
/// Bound on the polls of one record; a record that never arrives is an accelerator failure.
#[cfg(feature = "readout-push")]
const READOUT_RECORD_POLLS: u32 = 1 << 20;
#[cfg(all(feature = "readout-push", feature = "offloading"))]
compile_error!("the readout push is not built with offloading");
#[cfg(feature = "readout-push")]
static READOUT_MAILBOX: core::sync::atomic::AtomicUsize = core::sync::atomic::AtomicUsize::new(0);
/// The R5's readout mailbox: 32 bytes in BTCM, placed by linker.ld (`__readout_mailbox`).
#[cfg(all(feature = "readout-push", target_arch = "arm"))]
extern "C" {
    static __readout_mailbox: u8;
}
/// The readout-push tests share the process-wide mailbox; each holds this lock while it uses one.
#[cfg(all(test, feature = "readout-push"))]
pub(crate) static READOUT_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

/// Sets the 32-byte, 8-byte aligned mailbox the readout records are read from. The platform
/// sets it when the accelerator is bound; the co-simulation sets it to a host buffer.
#[cfg(feature = "readout-push")]
pub(crate) fn set_readout_mailbox(address: usize) {
    READOUT_MAILBOX.store(address, Ordering::Release);
}

/// The mailbox the records are read from: the one `set_readout_mailbox` set, else (on the R5) the
/// BTCM mailbox that the linker script reserves. Zero off the R5 when unset.
#[cfg(feature = "readout-push")]
pub(crate) fn readout_mailbox() -> usize {
    let set = READOUT_MAILBOX.load(Ordering::Acquire);
    if set != 0 {
        return set;
    }
    unset_readout_mailbox()
}

#[cfg(all(feature = "readout-push", target_arch = "arm"))]
fn unset_readout_mailbox() -> usize {
    unsafe { core::ptr::addr_of!(__readout_mailbox) as usize }
}

/// Host tests that decode with no mailbox set share one, leaked for the process: the tests run
/// one at a time under the feature (the mailbox is process-wide).
#[cfg(all(feature = "readout-push", test, not(target_arch = "arm")))]
fn unset_readout_mailbox() -> usize {
    static TEST_MAILBOX: std::sync::OnceLock<usize> = std::sync::OnceLock::new();
    *TEST_MAILBOX.get_or_init(|| Box::leak(Box::new([0u64; 4])).as_mut_ptr() as usize)
}

#[cfg(all(feature = "readout-push", not(test), not(target_arch = "arm")))]
fn unset_readout_mailbox() -> usize {
    0
}

const MAX_PRIMAL_OBSTACLES: u32 = MAX_MMIO_OPERATIONS;

type Primal = PrimalModuleEmbedded<{ graph::NODE_CAPACITY }>;
type Dual = DualModuleStackless<DualDriverTracked<CallbackDriver, { graph::NODE_CAPACITY }>>;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum DriverFault {
    Accelerator,
    OperationCapacity,
}

impl DriverFault {
    fn status(self) -> u16 {
        match self {
            Self::Accelerator => MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE,
            Self::OperationCapacity => MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE,
        }
    }
}

struct CallbackDriver {
    mmio: MicroblossomRustMmio,
    /// Base address of a memory-mapped accelerator window, or 0 when the accelerator is
    /// reached through the `mmio` callbacks.
    window: usize,
    operations: u32,
    /// Operations this decode may still start up to: `MAX_MMIO_OPERATIONS`, or 0 once a fault
    /// is recorded, so one comparison refuses an access after a fault and at the capacity.
    limit: u32,
    fault: Option<DriverFault>,
    /// The maximum growth this decode last wrote, while the accelerator still holds it:
    /// a find with the same limit does not write it again. Cleared by a reset or a fault.
    maximum_growth: Option<u16>,
    /// Growth accumulated by the accelerator since its last reset (its 16-bit accumulator,
    /// unwrapped): a readout reports the accumulator, and the growth of one find is the change
    /// since the previous readout.
    grown_total: u32,
    /// The accumulator as the last readout reported it.
    grown_read: u16,
    /// Readout push: the accelerator reported its record stream in the identity flags, so each
    /// find's readout is read from the mailbox. Set by `verify_hardware` for each decode.
    #[cfg(feature = "readout-push")]
    readout_push: bool,
    /// Readout push: the record of the last find, until the next accelerator access.
    #[cfg(feature = "readout-push")]
    record_cache: Option<(u64, u64)>,
}

/// Accesses to a memory-mapped accelerator register window (device memory, one access per
/// register operation, in program order). A load reads one 64-bit register (LDRD); the
/// window does not serve longer load bursts.
mod window {
    /// One 64-bit load of an 8-byte aligned register.
    #[inline(always)]
    pub(super) unsafe fn read64(address: usize) -> u64 {
        unsafe { core::ptr::read_volatile(address as *const u64) }
    }

    #[inline(always)]
    pub(super) unsafe fn write32(address: usize, value: u32) {
        unsafe { core::ptr::write_volatile(address as *mut u32, value) }
    }

    #[inline(always)]
    pub(super) unsafe fn write16(address: usize, value: u16) {
        unsafe { core::ptr::write_volatile(address as *mut u16, value) }
    }
}

impl CallbackDriver {
    const fn new() -> Self {
        Self {
            mmio: MicroblossomRustMmio::empty(),
            window: 0,
            operations: 0,
            limit: MAX_MMIO_OPERATIONS,
            fault: None,
            maximum_growth: None,
            grown_total: 0,
            grown_read: 0,
            #[cfg(feature = "readout-push")]
            readout_push: false,
            #[cfg(feature = "readout-push")]
            record_cache: None,
        }
    }

    fn begin(&mut self, aperture: Aperture) {
        self.operations = 0;
        self.limit = MAX_MMIO_OPERATIONS;
        self.fault = None;
        self.maximum_growth = None;
        self.grown_total = 0;
        self.grown_read = 0;
        #[cfg(feature = "readout-push")]
        {
            self.record_cache = None;
        }
        match aperture {
            Aperture::Callbacks(mmio) => {
                self.mmio = mmio;
                self.window = 0;
                if self.mmio.context.is_null()
                    || self.mmio.read64.is_none()
                    || self.mmio.write64.is_none()
                {
                    self.fail(DriverFault::Accelerator);
                }
            }
            Aperture::Window(base) => {
                self.mmio = MicroblossomRustMmio::empty();
                self.window = base;
                if base == 0 || base % 8 != 0 {
                    self.fail(DriverFault::Accelerator);
                }
            }
        }
    }

    fn fail(&mut self, fault: DriverFault) {
        self.maximum_growth = None;
        self.limit = 0;
        if self.fault.is_none() {
            self.fault = Some(fault);
        }
    }

    #[inline(always)]
    fn account_operation(&mut self) -> bool {
        // `limit` is 0 after a fault, so a fault refuses the access here too.
        if self.operations >= self.limit {
            self.refuse_operation();
            return false;
        }
        self.operations += 1;
        true
    }

    /// An access past the limit: after a fault, nothing to record; otherwise the decode has
    /// used every operation it may.
    #[cold]
    #[inline(never)]
    fn refuse_operation(&mut self) {
        if self.fault.is_none() {
            self.fail(DriverFault::OperationCapacity);
        }
    }

    fn read64(&mut self, offset: u16) -> Option<u64> {
        // Readout push: the readout words of a find come from its record. The first readout word
        // after an accelerator access issues the find and reads its record; the second word is
        // read from that record. An accelerator without the record stream reads the registers.
        #[cfg(feature = "readout-push")]
        {
            if self.readout_push && (offset == MMIO_READOUT_LOW || offset == MMIO_READOUT_HIGH) {
                if self.record_cache.is_none() {
                    self.record_cache = Some(self.read_record()?);
                }
                let (low, high) = self.record_cache?;
                return Some(if offset == MMIO_READOUT_LOW { low } else { high });
            }
        }
        if !self.account_operation() {
            return None;
        }
        if self.window != 0 {
            return Some(unsafe { window::read64(self.window + offset as usize) });
        }
        self.read64_callback(offset)
    }

    /// The callback path of `read64`, out of line: the window path stays short where it is
    /// inlined.
    #[cold]
    #[inline(never)]
    fn read64_callback(&mut self, offset: u16) -> Option<u64> {
        let Some(callback) = self.mmio.read64 else {
            self.fail(DriverFault::Accelerator);
            return None;
        };
        let mut value = 0u64;
        let status = unsafe { callback(self.mmio.context, offset, &mut value) };
        if status != 0 {
            self.fail(DriverFault::Accelerator);
            None
        } else {
            Some(value)
        }
    }

    fn write64(&mut self, offset: u16, value: u64, strobe: u8) -> bool {
        #[cfg(feature = "readout-push")]
        {
            self.record_cache = None;
        }
        if !self.account_operation() {
            return false;
        }
        if self.window != 0 {
            // Each accelerator write is one store. Instruction words are below 2^32 and the
            // growth fields are 16 bits; the high word is never written.
            let address = self.window + offset as usize;
            if strobe == 0xff && value >> 32 == 0 {
                unsafe { window::write32(address, value as u32) };
            } else if strobe == 0x03 && value <= u16::MAX as u64 {
                unsafe { window::write16(address, value as u16) };
            } else {
                self.fail(DriverFault::Accelerator);
                return false;
            }
            return true;
        }
        self.write64_callback(offset, value, strobe)
    }

    /// The callback path of `write64`, out of line (see `read64_callback`).
    #[cold]
    #[inline(never)]
    fn write64_callback(&mut self, offset: u16, value: u64, strobe: u8) -> bool {
        let Some(callback) = self.mmio.write64 else {
            self.fail(DriverFault::Accelerator);
            return false;
        };
        let status = unsafe { callback(self.mmio.context, offset, value, strobe) };
        if status != 0 {
            self.fail(DriverFault::Accelerator);
            false
        } else {
            true
        }
    }

    /// Zeroes the accelerator's accumulated growth: one store of the clear register, issued
    /// before a reset, so the reset is issued with, and its response writes
    /// back, the cleared value. `counted`: an operation like the others (the preparation,
    /// whose operations a failed preparation reports); otherwise not one of the decode's
    /// operations.
    fn clear_accumulated_growth(&mut self, counted: bool) {
        if counted {
            if self.write64(MMIO_CLEAR_GROWN, 0, 0x03) {
                self.grown_total = 0;
                self.grown_read = 0;
            }
            return;
        }
        if self.fault.is_some() {
            return;
        }
        if self.window != 0 {
            unsafe { window::write16(self.window + MMIO_CLEAR_GROWN as usize, 0) };
        } else {
            let Some(callback) = self.mmio.write64 else {
                self.fail(DriverFault::Accelerator);
                return;
            };
            if unsafe { callback(self.mmio.context, MMIO_CLEAR_GROWN, 0, 0x03) } != 0 {
                self.fail(DriverFault::Accelerator);
                return;
            }
        }
        self.grown_total = 0;
        self.grown_read = 0;
    }

    fn verify_hardware(&mut self, expected_weight_bits: u8) -> bool {
        let Some(word_0) = self.read64(MMIO_HARDWARE_INFO_0) else {
            return false;
        };
        let Some(word_1) = self.read64(MMIO_HARDWARE_INFO_1) else {
            return false;
        };
        let version = word_0 as u32;
        let context_depth = (word_0 >> 32) as u32;
        let conflict_channels = word_1 as u8;
        let vertex_bits = (word_1 >> 8) as u8;
        let weight_bits = (word_1 >> 16) as u8;
        let instruction_buffer_depth = (word_1 >> 24) as u8;
        let flags = (word_1 >> 32) as u16;
        let num_layers = (word_1 >> 48) as u8;
        let reserved = (word_1 >> 56) as u8;
        // The record stream (bit 7) is optional: a build with the feature reads the readout from the
        // mailbox when the accelerator reports it, and from the registers when it does not. A build
        // without the feature refuses the bit, as it always has.
        let record_stream = flags & READOUT_PUSH_FLAG != 0;
        let valid = version == HARDWARE_VERSION
            && context_depth == HARDWARE_CONTEXT_DEPTH
            && conflict_channels == HARDWARE_CONFLICT_CHANNELS
            && vertex_bits as usize == graph::VERTEX_BITS
            && weight_bits == expected_weight_bits
            && instruction_buffer_depth == HARDWARE_INSTRUCTION_BUFFER_DEPTH
            && flags & !READOUT_PUSH_FLAG == HARDWARE_FLAGS & !READOUT_PUSH_FLAG
            && (!record_stream || cfg!(feature = "readout-push"))
            && num_layers == HARDWARE_NUM_LAYERS
            && reserved == 0;
        #[cfg(feature = "readout-push")]
        {
            self.readout_push = valid && record_stream;
            if self.readout_push && !self.write64(MMIO_READOUT_ENABLE, 1, 0xff) {
                return false;
            }
        }
        if !valid {
            self.fail(DriverFault::Accelerator);
        }
        valid
    }

    /// Issues a find and reads its record from the mailbox (readout push). The sequence word is
    /// zeroed first, so a non-zero sequence can only come from this find.
    #[cfg(feature = "readout-push")]
    fn read_record(&mut self) -> Option<(u64, u64)> {
        let mailbox = readout_mailbox();
        if mailbox == 0 || mailbox % 8 != 0 {
            self.fail(DriverFault::Accelerator);
            return None;
        }
        let sequence_word = mailbox + READOUT_RECORD_SEQUENCE_OFFSET;
        unsafe { core::ptr::write_volatile(sequence_word as *mut u64, 0) };
        // the zeroing is ordered before the find's store
        #[cfg(target_arch = "arm")]
        unsafe {
            core::arch::asm!("dmb sy", options(nostack, preserves_flags));
        }
        #[cfg(not(target_arch = "arm"))]
        core::sync::atomic::fence(Ordering::SeqCst);
        if !self.write64(
            MMIO_INSTRUCTION,
            Instruction32::find_obstacle().0 as u64,
            0xff,
        ) {
            return None;
        }
        let mut polls = 0u32;
        loop {
            let sequence = unsafe { core::ptr::read_volatile(sequence_word as *const u64) };
            if sequence != 0 {
                let low = unsafe { core::ptr::read_volatile(mailbox as *const u64) };
                let high = unsafe { core::ptr::read_volatile((mailbox + 8) as *const u64) };
                let check = unsafe { core::ptr::read_volatile((mailbox + 24) as *const u64) };
                if let Some(record) = accept_record(sequence, low, high, check) {
                    return Some(record);
                }
            }
            polls += 1;
            if polls >= READOUT_RECORD_POLLS {
                self.fail(DriverFault::Accelerator);
                return None;
            }
        }
    }

    fn read_obstacle(&mut self) -> (CompactObstacle, CompactWeight) {
        let Some(low) = self.read64(MMIO_READOUT_LOW) else {
            return (CompactObstacle::None, 0);
        };
        let Some(high) = self.read64(MMIO_READOUT_HIGH) else {
            return (CompactObstacle::None, 0);
        };
        let grown = if KEEP_ACCUMULATED_GROWTH {
            // The accumulator is not cleared by a readout: this find's growth is its change since
            // the previous readout. Its unwrapped total stays within CompactWeight::MAX, so the
            // budget of every find stays above the largest edge weight.
            let accumulated = (high >> 48) as u16;
            let grown = accumulated.wrapping_sub(self.grown_read);
            self.grown_read = accumulated;
            self.grown_total += u32::from(grown);
            if self.grown_total > CompactWeight::MAX as u32 {
                self.fail(DriverFault::Accelerator);
                return (CompactObstacle::None, 0);
            }
            grown
        } else {
            if !self.write64(MMIO_CLEAR_GROWN, 0, 0x03) {
                return (CompactObstacle::None, 0);
            }
            (high >> 48) as u16
        };
        let node_1 = low as u16;
        let node_2 = (low >> 16) as u16;
        let touch_1 = (low >> 32) as u16;
        let touch_2 = (low >> 48) as u16;
        let vertex_1 = high as u16;
        let vertex_2 = (high >> 16) as u16;
        let conflict_valid = (high >> 32) as u8;
        let max_growable = (high >> 40) as u8;
        if conflict_valid > 1 || grown > CompactWeight::MAX as u16 {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        }
        let grown = grown as CompactWeight;
        if max_growable == u8::MAX {
            if conflict_valid != 0 {
                self.fail(DriverFault::Accelerator);
                return (CompactObstacle::None, 0);
            }
            return (CompactObstacle::None, grown);
        }
        if max_growable != 0 {
            if conflict_valid != 0 {
                self.fail(DriverFault::Accelerator);
                return (CompactObstacle::None, 0);
            }
            return (
                CompactObstacle::GrowLength {
                    length: max_growable as CompactWeight,
                },
                grown,
            );
        }
        if conflict_valid == 0 {
            return (CompactObstacle::GrowLength { length: 0 }, grown);
        }

        let Some(node_1) = compact_node(node_1) else {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        };
        let Some(touch_1) = compact_node(touch_1) else {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        };
        let node_2 = if node_2 == u16::MAX {
            None.into()
        } else if let Some(node) = compact_node(node_2) {
            node.option()
        } else {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        };
        let touch_2 = if touch_2 == u16::MAX {
            None.into()
        } else if let Some(node) = compact_node(touch_2) {
            node.option()
        } else {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        };
        let Some(vertex_1) = compact_vertex(vertex_1) else {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        };
        let Some(vertex_2) = compact_vertex(vertex_2) else {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        };
        if node_2.is_none() != touch_2.is_none() {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        }
        (
            CompactObstacle::Conflict {
                node_1: node_1.option(),
                node_2,
                touch_1: touch_1.option(),
                touch_2,
                vertex_1,
                vertex_2,
            },
            grown,
        )
    }

    fn status(&self) -> Option<u16> {
        self.fault.map(DriverFault::status)
    }
}

impl DualStacklessDriver for CallbackDriver {
    /// Resets the accelerator. The reset also drops a pending readout, and the readout
    /// after a reset carries nothing the decoder uses, so none is read.
    fn reset(&mut self) {
        self.maximum_growth = None;
        let _ = self.write64(MMIO_INSTRUCTION, Instruction32::reset().0 as u64, 0xff);
        self.grown_total = 0;
        self.grown_read = 0;
    }

    fn set_speed(&mut self, _is_blossom: bool, node: CompactNodeIndex, speed: CompactGrowState) {
        let _ = self.write64(
            MMIO_INSTRUCTION,
            Instruction32::set_speed(node, speed).0 as u64,
            0xff,
        );
    }

    fn set_blossom(&mut self, node: CompactNodeIndex, blossom: CompactNodeIndex) {
        let _ = self.write64(
            MMIO_INSTRUCTION,
            Instruction32::set_blossom(node, blossom).0 as u64,
            0xff,
        );
    }

    fn find_obstacle(&mut self) -> (CompactObstacle, CompactWeight) {
        self.read_obstacle()
    }

    fn add_defect(&mut self, vertex: CompactVertexIndex, node: CompactNodeIndex) {
        let _ = self.write64(
            MMIO_INSTRUCTION,
            Instruction32::add_defect_vertex(vertex, node).0 as u64,
            0xff,
        );
    }
}

impl DualTrackedDriver for CallbackDriver {
    fn find_conflict(&mut self, maximum_growth: CompactWeight) -> (CompactObstacle, CompactWeight) {
        if maximum_growth < 0 {
            self.fail(DriverFault::Accelerator);
            return (CompactObstacle::None, 0);
        }
        // The accelerator subtracts the accumulated growth from the register for each find, so
        // the register holds the limit plus the growth already accumulated.
        let register = if !KEEP_ACCUMULATED_GROWTH {
            maximum_growth as u16
        } else if maximum_growth == CompactWeight::MAX {
            UNBOUNDED_MAXIMUM_GROWTH
        } else {
            (maximum_growth as u32 + self.grown_total) as u16
        };
        if self.maximum_growth != Some(register) {
            if !self.write64(MMIO_MAXIMUM_GROWTH, register as u64, 0x03) {
                return (CompactObstacle::None, 0);
            }
            self.maximum_growth = Some(register);
        }
        self.read_obstacle()
    }
}

fn compact_node(value: u16) -> Option<CompactNodeIndex> {
    CompactNodeIndex::new(value as CompactNodeNum).option()
}

fn compact_vertex(value: u16) -> Option<CompactVertexIndex> {
    if value as usize >= graph::VERTEX_COUNT {
        None
    } else {
        CompactVertexIndex::new(value as CompactNodeNum).option()
    }
}

/// Sets up the defect nodes of this decode in one pass. The primal module otherwise sets a defect
/// node up the first time an obstacle refers to it (`check_node_index`), to the same fresh state.
/// The perfect-matching readout skips a node that is not matched, and a fresh node is not matched,
/// so a defect that no obstacle refers to gives the same matching either way.
fn prepare_defect_nodes(primal: &mut Primal, defect_count: usize) {
    let nodes = &mut primal.nodes;
    for slot in &mut nodes.buffer[..defect_count] {
        *slot = Some(PrimalNode::new());
    }
    nodes.count_defects = defect_count;
}

fn expected_weight_bits() -> u8 {
    let mut maximum = 0u8;
    let mut index = 0usize;
    while index < graph::EDGE_COUNT {
        maximum = maximum.max(graph::WEIGHTED_EDGES[index].weight());
        index += 1;
    }
    (u8::BITS - maximum.leading_zeros()) as u8
}

struct ServiceWorkspace {
    primal: Primal,
    dual: Dual,
    materializer: MaterializerWorkspace,
    defects: [u16; graph::MAX_DEFECTS],
    matching: [MatchingEndpoint; graph::MAX_DEFECTS],
    /// The accelerator's weight width for this graph, fixed for the image: computed once at init.
    expected_weight_bits: u8,
    /// The accelerator (aperture key) that was verified and left reset, if any. A decode
    /// prepares (verifies and resets) an accelerator only when it is not this one; those
    /// operations are not counted in the decode's operations.
    prepared: Option<usize>,
    #[cfg(feature = "offloading")]
    completion: CompletionWorkspace,
}

pub(crate) const SERVICE_WORKSPACE_BYTES: usize = mem::size_of::<ServiceWorkspace>();
pub(crate) const SERVICE_WORKSPACE_ALIGNMENT: usize = mem::align_of::<ServiceWorkspace>();
pub(crate) const PRIMAL_WORKSPACE_BYTES: usize = mem::size_of::<Primal>();
pub(crate) const DUAL_WORKSPACE_BYTES: usize = mem::size_of::<Dual>();
pub(crate) const MATERIALIZER_WORKSPACE_BYTES: usize = mem::size_of::<MaterializerWorkspace>();
pub(crate) const DEFECT_WORKSPACE_BYTES: usize = mem::size_of::<[u16; graph::MAX_DEFECTS]>();
pub(crate) const MATCHING_WORKSPACE_BYTES: usize =
    mem::size_of::<[MatchingEndpoint; graph::MAX_DEFECTS]>();

impl ServiceWorkspace {
    /// Initializes every field directly in static storage so the graph-sized
    /// workspace is never materialized as a temporary R5 stack frame.
    ///
    /// # Safety
    ///
    /// `destination` must be aligned, writable, and valid for one `Self`.
    /// It must not point to a live value, and callers must not expose it until
    /// this function returns.
    unsafe fn initialize_in_place(destination: *mut Self) {
        unsafe {
            let primal = ptr::addr_of_mut!((*destination).primal);
            PrimalNodes::initialize_in_place(ptr::addr_of_mut!((*primal).nodes));
            LayerFusionData::initialize_in_place(ptr::addr_of_mut!((*primal).layer_fusion));

            let dual = ptr::addr_of_mut!((*destination).dual);
            let tracked = ptr::addr_of_mut!((*dual).driver);
            ptr::addr_of_mut!((*tracked).driver).write(CallbackDriver::new());
            BlossomTracker::initialize_in_place(ptr::addr_of_mut!((*tracked).blossom_tracker));

            MaterializerWorkspace::initialize_in_place(ptr::addr_of_mut!(
                (*destination).materializer
            ));
            ptr::write_bytes(ptr::addr_of_mut!((*destination).defects), 0, 1);
            #[cfg(feature = "offloading")]
            CompletionWorkspace::initialize_in_place(ptr::addr_of_mut!((*destination).completion));

            let matching = ptr::addr_of_mut!((*destination).matching).cast::<MatchingEndpoint>();
            let mut index = 0;
            while index < graph::MAX_DEFECTS {
                matching.add(index).write(MatchingEndpoint::peer(0, 0));
                index += 1;
            }
            ptr::addr_of_mut!((*destination).expected_weight_bits).write(expected_weight_bits());
            ptr::addr_of_mut!((*destination).prepared).write(None);
        }
    }
}

struct WorkspaceCell(UnsafeCell<MaybeUninit<ServiceWorkspace>>);

unsafe impl Sync for WorkspaceCell {}

static WORKSPACE: WorkspaceCell = WorkspaceCell(UnsafeCell::new(MaybeUninit::uninit()));
static WORKSPACE_INITIALIZED: AtomicBool = AtomicBool::new(false);
static WORKSPACE_BUSY: AtomicBool = AtomicBool::new(false);

struct WorkspaceGuard;

impl WorkspaceGuard {
    fn acquire() -> Option<Self> {
        WORKSPACE_BUSY
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .ok()
            .map(|_| Self)
    }
}

impl Drop for WorkspaceGuard {
    fn drop(&mut self) {
        WORKSPACE_BUSY.store(false, Ordering::Release);
    }
}

pub struct DecodeOutcome {
    pub status: u16,
    pub correction_count: usize,
    pub operations: u16,
}

/// How the decode reaches the accelerator.
#[derive(Clone, Copy)]
pub enum Aperture {
    /// Through the caller's register callbacks.
    Callbacks(MicroblossomRustMmio),
    /// Through a memory-mapped register window at this base address.
    Window(usize),
}

impl Aperture {
    /// Identifies the accelerator behind the aperture: the window base, or the callback
    /// context.
    fn key(self) -> usize {
        match self {
            Aperture::Callbacks(mmio) => mmio.context as usize,
            Aperture::Window(base) => base,
        }
    }
}

/// Forgets which accelerator was verified and reset, so the next decode prepares it again.
/// Returns false while a decode holds the workspace.
pub fn unprepare() -> bool {
    let Some(_guard) = WorkspaceGuard::acquire() else {
        return false;
    };
    unsafe { initialized_workspace() }.prepared = None;
    true
}

pub fn decode(
    aperture: Aperture,
    defects_le: &[u8],
    defect_count: usize,
    correction_edges: &mut [u16],
) -> DecodeOutcome {
    if defect_count > graph::MAX_DEFECTS || defects_le.len() != defect_count.saturating_mul(2) {
        return outcome(MICROBLOSSOM_DECODE_INVALID_SYNDROME, 0, 0);
    }
    let Some(_guard) = WorkspaceGuard::acquire() else {
        return outcome(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, 0, 0);
    };
    let workspace = unsafe { initialized_workspace() };
    if matches!(aperture, Aperture::Callbacks(_)) {
        // Callbacks name no fixed accelerator: each decode through them prepares it.
        workspace.prepared = None;
    }
    decode_with_workspace(workspace, aperture, defects_le, defect_count, correction_edges)
}

/// Initializes the decoder workspace if no decode has done so yet, so that the first
/// decode does not pay for it. Returns false while a decode holds the workspace.
pub fn prepare() -> bool {
    let Some(_guard) = WorkspaceGuard::acquire() else {
        return false;
    };
    let _ = unsafe { initialized_workspace() };
    true
}

/// # Safety
///
/// The caller must hold the `WorkspaceGuard`.
unsafe fn initialized_workspace() -> &'static mut ServiceWorkspace {
    unsafe {
        if !WORKSPACE_INITIALIZED.load(Ordering::Relaxed) {
            ServiceWorkspace::initialize_in_place((*WORKSPACE.0.get()).as_mut_ptr());
            WORKSPACE_INITIALIZED.store(true, Ordering::Release);
        }
        (&mut *WORKSPACE.0.get()).assume_init_mut()
    }
}

fn decode_with_workspace(
    workspace: &mut ServiceWorkspace,
    aperture: Aperture,
    defects_le: &[u8],
    defect_count: usize,
    correction_edges: &mut [u16],
) -> DecodeOutcome {
    if correction_edges.len() != graph::MAX_CORRECTION_EDGES {
        return outcome(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, 0, 0);
    }
    #[cfg(feature = "offloading")]
    record_prematched(&[], &[]);
    let mut previous = None;
    let mut index = 0usize;
    while index < defect_count {
        let defect = u16::from_le_bytes([defects_le[2 * index], defects_le[2 * index + 1]]);
        if defect as usize >= graph::VERTEX_COUNT
            || graph::is_virtual(defect)
            || previous.is_some_and(|value| value >= defect)
        {
            return outcome(MICROBLOSSOM_DECODE_INVALID_SYNDROME, 0, 0);
        }
        workspace.defects[index] = defect;
        previous = Some(defect);
        index += 1;
    }

    // An empty syndrome has the empty matching and the empty correction. The accelerator
    // is not used: it was left reset by the previous decode.
    if defect_count == 0 {
        return outcome(MICROBLOSSOM_DECODE_OK, 0, 0);
    }

    let expected_weight_bits = workspace.expected_weight_bits;
    let key = aperture.key();
    let driver = &mut workspace.dual.driver.driver;
    driver.begin(aperture);
    workspace.primal.reset();
    workspace.primal.nodes.blossom_begin = graph::DEFECT_NODE_CAPACITY;
    if workspace.prepared != Some(key) {
        // Verify the accelerator and reset it, once per accelerator: every decode ends
        // with a reset, so a prepared accelerator is reset when the next decode starts.
        workspace.prepared = None;
        if !driver.verify_hardware(expected_weight_bits) {
            return outcome(
                driver
                    .status()
                    .unwrap_or(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE),
                0,
                driver.operations as u16,
            );
        }
        // The accumulator holds whatever earlier decodes left (a reset keeps it): with
        // offloading their growth, and without it the growth of a find whose readout an
        // aborted decode never read (a readout would have cleared it). Without this clear, a
        // plain decode would take that growth as its first find's.
        workspace.dual.driver.driver.clear_accumulated_growth(true);
        workspace.dual.reset();
        if let Some(status) = workspace.dual.driver.driver.status() {
            return failed_cleanup(workspace, status, correction_edges);
        }
        workspace.prepared = Some(key);
        workspace.dual.driver.driver.operations = 0;
    } else {
        workspace.dual.driver.blossom_tracker.clear();
    }

    index = 0;
    while index < defect_count {
        // The defects were checked above (each below VERTEX_COUNT), and a defect's node is its
        // index (below MAX_DEFECTS): neither is the index type's maximum.
        let vertex =
            unsafe { CompactVertexIndex::new_unchecked(workspace.defects[index] as CompactNodeNum) };
        let node = unsafe { CompactNodeIndex::new_unchecked(index as CompactNodeNum) };
        workspace.dual.add_defect(vertex, node);
        index += 1;
    }
    // A fault is kept, and every access after it is refused without reaching the accelerator,
    // so one check after the loop gives the status the first failed add would have.
    if let Some(status) = workspace.dual.driver.driver.status() {
        return failed_cleanup(workspace, status, correction_edges);
    }
    prepare_defect_nodes(&mut workspace.primal, defect_count);

    let mut obstacle_count = 0u32;
    loop {
        let (obstacle, _) = workspace.dual.find_obstacle();
        if let Some(status) = workspace.dual.driver.driver.status() {
            return failed_cleanup(workspace, status, correction_edges);
        }
        if obstacle.is_none() {
            break;
        }
        if obstacle.is_finite_growth()
            || obstacle_count >= MAX_PRIMAL_OBSTACLES
            || !obstacle_is_safe(&workspace.primal, &obstacle, defect_count)
        {
            return failed_cleanup(
                workspace,
                MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE,
                correction_edges,
            );
        }
        if !workspace.primal.resolve(&mut workspace.dual, obstacle) {
            return failed_cleanup(
                workspace,
                MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE,
                correction_edges,
            );
        }
        // A fault in the resolve's writes is kept, and the next find is refused without an
        // access, so the status check after that find reports it.
        obstacle_count += 1;
    }

    let mut matching_count = 0usize;
    let mut matching_invalid = false;
    workspace
        .primal
        .iterate_perfect_matching(|_, source, target, _| {
            if matching_invalid || matching_count >= workspace.matching.len() {
                matching_invalid = true;
                return;
            }
            let source = source.get() as usize;
            if source >= defect_count {
                matching_invalid = true;
                return;
            }
            let endpoint = match target {
                CompactMatchTarget::Peer(peer) => {
                    let peer = peer.get() as usize;
                    if peer >= defect_count || peer == source {
                        matching_invalid = true;
                        return;
                    }
                    MatchingEndpoint::peer(source as u16, peer as u16)
                }
                CompactMatchTarget::VirtualVertex(vertex) => {
                    let vertex = vertex.get() as u16;
                    if !graph::is_virtual(vertex) {
                        matching_invalid = true;
                        return;
                    }
                    MatchingEndpoint::virtual_vertex(source as u16, vertex)
                }
            };
            workspace.matching[matching_count] = endpoint;
            matching_count += 1;
        });
    if matching_invalid {
        return failed_cleanup(
            workspace,
            MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE,
            correction_edges,
        );
    }
    #[cfg(feature = "offloading")]
    {
        let primal_count = matching_count;
        if prematch::complete(
            &mut workspace.completion,
            &workspace.defects[..defect_count],
            &mut workspace.matching,
            &mut matching_count,
        )
        .is_err()
        {
            return failed_cleanup(
                workspace,
                MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE,
                correction_edges,
            );
        }
        record_prematched(
            &workspace.defects[..defect_count],
            &workspace.matching[primal_count..matching_count],
        );
    }

    let materialization = materialize_validated_correction(
        &mut workspace.materializer,
        &workspace.defects[..defect_count],
        &workspace.matching[..matching_count],
        correction_edges,
    );
    let edge_count = match materialization {
        Ok(result) => result.edge_count,
        Err(error) => {
            return failed_cleanup(workspace, materialization_status(error), correction_edges);
        }
    };

    workspace.primal.reset();
    if KEEP_ACCUMULATED_GROWTH
        && workspace.dual.driver.driver.grown_read >= CLEAR_ACCUMULATED_AT
    {
        // The total this decode read last carries into the next one (a reset keeps it).
        workspace.dual.driver.driver.clear_accumulated_growth(false);
    }
    workspace.dual.reset();
    if let Some(status) = workspace.dual.driver.driver.status() {
        workspace.prepared = None;
        clear_edges(correction_edges);
        return outcome(status, 0, workspace.dual.driver.driver.operations as u16);
    }
    outcome(
        MICROBLOSSOM_DECODE_OK,
        edge_count,
        workspace.dual.driver.driver.operations as u16,
    )
}

/// Pairs the last successful offloading decode recovered, as
/// (defect vertex, peer defect or virtual vertex, peer is a defect).
#[cfg(all(feature = "offloading", any(test, feature = "service-model")))]
pub(crate) static LAST_PREMATCHED: std::sync::Mutex<Vec<(u16, u16, bool)>> =
    std::sync::Mutex::new(Vec::new());

#[cfg(all(feature = "offloading", any(test, feature = "service-model")))]
fn record_prematched(defects: &[u16], pairs: &[MatchingEndpoint]) {
    let pairs = pairs
        .iter()
        .map(|endpoint| {
            let source = defects[endpoint.source_node as usize];
            if endpoint.target_kind == crate::materializer::MATCH_TARGET_PEER_NODE {
                (source, defects[endpoint.target as usize], true)
            } else {
                (source, endpoint.target, false)
            }
        })
        .collect();
    *LAST_PREMATCHED
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner) = pairs;
}

#[cfg(all(feature = "offloading", not(any(test, feature = "service-model"))))]
fn record_prematched(_defects: &[u16], _pairs: &[MatchingEndpoint]) {}

fn failed_cleanup(
    workspace: &mut ServiceWorkspace,
    status: u16,
    correction_edges: &mut [u16],
) -> DecodeOutcome {
    workspace.prepared = None;
    clear_edges(correction_edges);
    workspace.primal.reset();
    workspace.dual.reset();
    let driver = &workspace.dual.driver.driver;
    outcome(
        driver.status().unwrap_or(status),
        0,
        driver.operations as u16,
    )
}

fn clear_edges(edges: &mut [u16]) {
    for edge in edges {
        *edge = 0;
    }
}

fn outcome(status: u16, correction_count: usize, operations: u16) -> DecodeOutcome {
    DecodeOutcome {
        status,
        correction_count,
        operations,
    }
}

fn materialization_status(error: MaterializationError) -> u16 {
    match error {
        MaterializationError::TooManyDefects
        | MaterializationError::DefectsNotStrictlyIncreasing
        | MaterializationError::InvalidDefectVertex => MICROBLOSSOM_DECODE_INVALID_SYNDROME,
        MaterializationError::TooManyMatchingEndpoints
        | MaterializationError::InvalidMatchingNode
        | MaterializationError::InvalidMatchingTarget
        | MaterializationError::MatchingDoesNotCoverDefects
        | MaterializationError::TargetUnreachable
        | MaterializationError::InvalidPredecessorChain => {
            MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE
        }
        MaterializationError::GraphInvariant
        | MaterializationError::DistanceOverflow
        | MaterializationError::OutputCapacity => MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE,
    }
}

fn obstacle_is_safe(primal: &Primal, obstacle: &CompactObstacle, defect_count: usize) -> bool {
    let CompactObstacle::Conflict {
        node_1,
        node_2,
        touch_1,
        touch_2,
        vertex_1,
        vertex_2,
    } = obstacle
    else {
        return matches!(obstacle, CompactObstacle::BlossomNeedExpand { blossom } if valid_node(primal, *blossom, defect_count));
    };
    let Some(node_1) = node_1.option() else {
        return false;
    };
    let Some(touch_1) = touch_1.option() else {
        return false;
    };
    // A conflict comes from `read_obstacle`, which only returns one whose vertices are below
    // VERTEX_COUNT.
    debug_assert!(
        (vertex_1.get() as usize) < graph::VERTEX_COUNT
            && (vertex_2.get() as usize) < graph::VERTEX_COUNT
    );
    if !valid_node(primal, node_1, defect_count) || !valid_node(primal, touch_1, defect_count) {
        return false;
    }
    match (node_2.option(), touch_2.option()) {
        (None, None) => graph::is_virtual(vertex_2.get() as u16),
        (Some(node_2), Some(touch_2)) => {
            node_1 != node_2
                && valid_node(primal, node_2, defect_count)
                && valid_node(primal, touch_2, defect_count)
        }
        _ => false,
    }
}

fn valid_node(primal: &Primal, node: CompactNodeIndex, defect_count: usize) -> bool {
    let node = node.get() as usize;
    if node < graph::DEFECT_NODE_CAPACITY {
        node < defect_count
    } else {
        node < graph::NODE_CAPACITY
            && node - graph::DEFECT_NODE_CAPACITY < primal.nodes.count_blossoms
    }
}

const _: () = assert!(graph::VERTEX_BITS <= 15);
const _: () = assert!(graph::NODE_CAPACITY == 1usize << graph::VERTEX_BITS);
const _: () = assert!(graph::DEFECT_NODE_CAPACITY == graph::NODE_CAPACITY / 2);
const _: () = assert!(graph::MAX_DEFECTS <= graph::DEFECT_NODE_CAPACITY);
const _: () = assert!(MAX_MMIO_OPERATIONS <= u16::MAX as u32);

/// Readout push: the R5 must never take a record that the PL has not fully written. The PL stores
/// low, high, sequence, check in that order, and the R5 zeroes the sequence before each find. For
/// every interleaving of the R5's four loads (sequence, low, high, check, in that order) with the
/// PL's four stores, a record the R5 takes is the new one.
#[cfg(all(test, feature = "readout-push"))]
mod record_race_tests {
    use super::{accept_record, READOUT_RECORD_CHECK_KEY};

    #[test]
    fn a_torn_record_is_never_taken() {
        let (old_low, old_high) = (0x1111u64, 0x2222u64);
        let old_sequence = 0u64; // zeroed by the R5 before this find
        let old_check = old_low ^ old_high ^ 7 ^ READOUT_RECORD_CHECK_KEY;
        let (new_low, new_high) = (0xabcdu64, 0x1234u64);
        let new_sequence = 8u64;
        let new_check = new_low ^ new_high ^ new_sequence ^ READOUT_RECORD_CHECK_KEY;
        let old = [old_low, old_high, old_sequence, old_check];
        let new = [new_low, new_high, new_sequence, new_check];
        // Word w (0 low, 1 high, 2 sequence, 3 check) holds `new[w]` once the PL's store w has
        // landed, which is at time w + 1; a load at time t sees the word's value at that time.
        let word = |w: usize, t: usize| if t > w { new[w] } else { old[w] };
        let mut takes = 0usize;
        for seq_time in 0..=4usize {
            for low_time in seq_time..=4 {
                for high_time in low_time..=4 {
                    for check_time in high_time..=4 {
                        let taken = accept_record(
                            word(2, seq_time),
                            word(0, low_time),
                            word(1, high_time),
                            word(3, check_time),
                        );
                        if let Some(record) = taken {
                            assert_eq!(record, (new_low, new_high), "torn record taken");
                            takes += 1;
                        }
                    }
                }
            }
        }
        assert!(takes > 0, "the complete record is never taken");
        assert_eq!(accept_record(0, new_low, new_high, new_check), None);
    }
}

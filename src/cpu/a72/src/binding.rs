//! Platform binding required by `embedded_blossom::binding::extern_c`,
//! implemented over the accelerator's 32-bit bus register map.
//!
//! The register layout follows `MicroBlossomBus` generated with a 32-bit data
//! bus: instructions carry the context in the address, 64-bit values occupy
//! two consecutive 32-bit words, and every readout field is word-addressable.

use crate::mmio::{AccessCounts, CountingWindow, Mmio32};
use cty::{c_char, c_float};
use embedded_blossom::extern_c::{
    MicroBlossomHardwareFlags, MicroBlossomHardwareInfo, MicroBlossomHardwareInfoUnion, SingleReadout,
};
use std::cell::{Cell, RefCell};
use std::io::Write;
use std::sync::atomic::{AtomicBool, Ordering};

pub const REG_TIMER: u32 = 0;
pub const REG_HARDWARE_INFO: u32 = 8;
pub const REG_INSTRUCTION_COUNTER: u32 = 24;
pub const REG_READOUT_COUNTER: u32 = 32;
pub const REG_TRANSACTION_COUNTER: u32 = 40;
pub const REG_ERROR_COUNTER: u32 = 48;
pub const INSTRUCTION_BASE: u32 = 0x2000;
pub const MAX_CONTEXTS: u16 = 1024;
/// Readout block offset of the accelerator's own register map. A shell whose
/// control window is smaller than the 256 KiB map can alias the readout block
/// lower in the window; see [`set_readout_base`].
pub const READOUT_BASE: u32 = 0x2_0000;
pub const CONTEXT_STRIDE: u32 = 128;

pub const CONTEXT_LOAD_TIME: u32 = 0; // read: 64-bit time; write: clear accumulated grown
pub const CONTEXT_FINISH_TIME: u32 = 8;
pub const CONTEXT_MAXIMUM_GROWTH: u32 = 16;
pub const CONTEXT_OBSTACLE: u32 = 32;
pub const CONTEXT_LOAD_STALL_START: u32 = 112;
pub const CONTEXT_LOAD_STALL_INTERVAL: u32 = 120;

const RESET_INSTRUCTION: u32 = 0x0000_0024;
const FIND_OBSTACLE_INSTRUCTION: u32 = 0x0000_0004;

thread_local! {
    static WINDOW: RefCell<Option<CountingWindow>> = RefCell::new(None);
    static MODELED_TIME: Cell<bool> = Cell::new(false);
    static TIMER_HZ: Cell<f64> = Cell::new(200e6);
    static READOUT: Cell<u32> = Cell::new(READOUT_BASE);
}

/// Offset of the per-context readout block in the mapped window.
pub fn set_readout_base(offset: u32) {
    READOUT.with(|base| base.set(offset));
}

pub fn readout_base() -> u32 {
    READOUT.with(|base| base.get())
}

pub fn install(mut window: CountingWindow, timer_hz: f64) {
    let modeled = window.modeled_time_ns().is_some();
    MODELED_TIME.with(|flag| flag.set(modeled));
    WINDOW.with(|slot| *slot.borrow_mut() = Some(window));
    TIMER_HZ.with(|hz| hz.set(timer_hz));
}

/// Whether the CPU's time comes from a simulation's modeled timeline
/// (see [`cpu_time`]).
pub fn time_is_modeled() -> bool {
    MODELED_TIME.with(|flag| flag.get())
}

/// CPU time and its frequency: the modeled timeline in ns when the window is a
/// simulation that models it, otherwise the CPU counter.
pub fn cpu_time() -> (u64, u64) {
    if time_is_modeled() {
        let now = with_window(|w| w.modeled_time_ns()).expect("modeled time disappeared");
        (now, 1_000_000_000)
    } else {
        cpu_counter()
    }
}

/// Wait for every posted write to complete.
pub fn drain_writes() {
    with_window(|w| w.drain())
}

pub fn access_counts() -> AccessCounts {
    WINDOW.with(|slot| slot.borrow().as_ref().expect("MMIO window not installed").counts)
}

#[inline]
fn with_window<R>(func: impl FnOnce(&mut CountingWindow) -> R) -> R {
    WINDOW.with(|slot| func(slot.borrow_mut().as_mut().expect("MMIO window not installed")))
}

#[inline]
fn context_base(context_id: u16) -> u32 {
    assert!(context_id < MAX_CONTEXTS, "context {context_id} out of range");
    readout_base() + CONTEXT_STRIDE * context_id as u32
}

fn timer_hz() -> f64 {
    TIMER_HZ.with(|hz| hz.get())
}

#[no_mangle]
pub extern "C" fn print_char(c: c_char) {
    let _ = std::io::stdout().write_all(&[c as u8]);
}

#[no_mangle]
pub extern "C" fn test_write32(bias: u32, value: u32) {
    with_window(|w| w.write32(bias, value))
}

#[no_mangle]
pub extern "C" fn test_read32(bias: u32) -> u32 {
    with_window(|w| w.read32(bias))
}

#[no_mangle]
pub extern "C" fn test_write64(bias: u32, value: u64) {
    with_window(|w| w.write64_words(bias, value))
}

#[no_mangle]
pub extern "C" fn test_read64(bias: u32) -> u64 {
    with_window(|w| w.read64_words(bias))
}

#[no_mangle]
pub extern "C" fn test_read128(bias: u32, values: &mut [u64; 2]) {
    with_window(|w| {
        for (index, value) in values.iter_mut().enumerate() {
            *value = w.read64_words(bias + 8 * index as u32);
        }
    })
}

#[no_mangle]
pub extern "C" fn test_read256(bias: u32, values: &mut [u64; 4]) {
    with_window(|w| {
        for (index, value) in values.iter_mut().enumerate() {
            *value = w.read64_words(bias + 8 * index as u32);
        }
    })
}

#[no_mangle]
pub extern "C" fn set_leds(mask: u32) {
    println!("[set_leds] mask = {mask:#b}");
}

#[no_mangle]
pub extern "C" fn get_native_time() -> u64 {
    with_window(|w| w.read64_counter(REG_TIMER))
}

#[no_mangle]
pub extern "C" fn get_native_frequency() -> c_float {
    timer_hz() as c_float
}

#[no_mangle]
pub extern "C" fn diff_native_time(start: u64, end: u64) -> c_float {
    (end.wrapping_sub(start) as f64 / timer_hz()) as c_float
}

#[cfg(target_arch = "aarch64")]
pub fn cpu_counter() -> (u64, u64) {
    let count: u64;
    let frequency: u64;
    // CNTVCT_EL0 is readable from EL0 under Linux; CNTPCT_EL0 may trap.
    unsafe {
        core::arch::asm!("mrs {}, cntvct_el0", out(reg) count, options(nomem, nostack));
        core::arch::asm!("mrs {}, cntfrq_el0", out(reg) frequency, options(nomem, nostack));
    }
    (count, frequency)
}

#[cfg(not(target_arch = "aarch64"))]
pub fn cpu_counter() -> (u64, u64) {
    use std::sync::OnceLock;
    use std::time::Instant;
    static START: OnceLock<Instant> = OnceLock::new();
    let start = START.get_or_init(Instant::now);
    (start.elapsed().as_nanos() as u64, 1_000_000_000)
}

#[no_mangle]
pub extern "C" fn get_fast_cpu_time() -> u64 {
    cpu_time().0
}

#[no_mangle]
pub extern "C" fn get_fast_cpu_duration_ns(start: u64) -> u64 {
    let (now, frequency) = cpu_time();
    (now.wrapping_sub(start) as f64 / frequency as f64 * 1e9) as u64
}

#[no_mangle]
pub extern "C" fn get_hardware_info() -> MicroBlossomHardwareInfo {
    with_window(|w| {
        let mut info = MicroBlossomHardwareInfoUnion { raw: [0, 0] };
        unsafe {
            info.raw[0] = w.read64_words(REG_HARDWARE_INFO);
            info.raw[1] = w.read64_words(REG_HARDWARE_INFO + 8);
            info.info
        }
    })
}

#[no_mangle]
pub extern "C" fn execute_instruction(instruction: u32, context_id: u16) {
    assert!(context_id < MAX_CONTEXTS, "context {context_id} out of range");
    with_window(|w| w.write32(INSTRUCTION_BASE + 4 * context_id as u32, instruction))
}

static SHORT_READOUT: AtomicBool = AtomicBool::new(false);

/// Read only the status word of an obstacle readout unless it is a conflict.
pub fn set_short_readout(enabled: bool) {
    SHORT_READOUT.store(enabled, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_single_readout(context_id: u16) -> SingleReadout {
    let base = context_base(context_id);
    with_window(|w| {
        let mut words = [0u32; 4];
        if SHORT_READOUT.load(Ordering::Relaxed) {
            // Every word of the readout returns the same buffered response, so
            // the status word (conflict valid, max growable, grown) is read
            // first and the conflict's node, touch and vertex words only when
            // the response is a conflict.
            words[3] = w.read32(base + CONTEXT_OBSTACLE + 12);
            let (conflict_valid, max_growable) = (words[3] as u8, (words[3] >> 8) as u8);
            if max_growable == 0 && conflict_valid != 0 {
                for (index, word) in words[..3].iter_mut().enumerate() {
                    *word = w.read32(base + CONTEXT_OBSTACLE + 4 * index as u32);
                }
            }
        } else {
            for (index, word) in words.iter_mut().enumerate() {
                *word = w.read32(base + CONTEXT_OBSTACLE + 4 * index as u32);
            }
        }
        // clear the accumulated grown value after consuming it
        w.write32(base + CONTEXT_LOAD_TIME, 0);
        SingleReadout {
            node_1: words[0] as u16,
            node_2: (words[0] >> 16) as u16,
            touch_1: words[1] as u16,
            touch_2: (words[1] >> 16) as u16,
            vertex_1: words[2] as u16,
            vertex_2: (words[2] >> 16) as u16,
            conflict_valid: words[3] as u8,
            max_growable: (words[3] >> 8) as u8,
            accumulated_grown: (words[3] >> 16) as u16,
        }
    })
}

#[no_mangle]
pub extern "C" fn set_maximum_growth(length: u16, context_id: u16) {
    let base = context_base(context_id);
    with_window(|w| w.write32(base + CONTEXT_MAXIMUM_GROWTH, length as u32))
}

#[no_mangle]
pub extern "C" fn get_maximum_growth(context_id: u16) -> u16 {
    let base = context_base(context_id);
    with_window(|w| w.read32(base + CONTEXT_MAXIMUM_GROWTH) as u16)
}

#[no_mangle]
pub extern "C" fn reset_context(context_id: u16) {
    execute_instruction(RESET_INSTRUCTION, context_id);
    // reading the obstacle guarantees that the reset instruction has been executed
    get_single_readout(context_id);
}

#[no_mangle]
pub extern "C" fn reset_all(context_depth: u16) {
    for context_id in 0..context_depth {
        execute_instruction(RESET_INSTRUCTION, context_id);
        execute_instruction(FIND_OBSTACLE_INSTRUCTION, context_id);
    }
    for context_id in 0..context_depth {
        get_single_readout(context_id);
    }
}

#[no_mangle]
pub extern "C" fn setup_load_stall_emulator(start_time: u64, interval: u32, context_id: u16) {
    let base = context_base(context_id);
    with_window(|w| {
        w.write64_words(base + CONTEXT_LOAD_STALL_START, start_time);
        w.write32(base + CONTEXT_LOAD_STALL_INTERVAL, interval);
    })
}

#[no_mangle]
pub extern "C" fn get_last_load_time(context_id: u16) -> u64 {
    let base = context_base(context_id);
    with_window(|w| w.read64_words(base + CONTEXT_LOAD_TIME))
}

#[no_mangle]
pub extern "C" fn get_last_finish_time(context_id: u16) -> u64 {
    let base = context_base(context_id);
    with_window(|w| w.read64_words(base + CONTEXT_FINISH_TIME))
}

macro_rules! counter_register {
    ($clear:ident, $get:ident, $address:expr) => {
        #[no_mangle]
        pub extern "C" fn $clear() {
            with_window(|w| w.write32($address, 0))
        }
        #[no_mangle]
        pub extern "C" fn $get() -> u32 {
            with_window(|w| w.read32($address))
        }
    };
}

counter_register!(clear_instruction_counter, get_instruction_counter, REG_INSTRUCTION_COUNTER);
counter_register!(clear_readout_counter, get_readout_counter, REG_READOUT_COUNTER);
counter_register!(clear_transaction_counter, get_transaction_counter, REG_TRANSACTION_COUNTER);
counter_register!(clear_error_counter, get_error_counter, REG_ERROR_COUNTER);

/// Reject accelerators whose register map is not word-addressable.
pub fn check_hardware(info: &MicroBlossomHardwareInfo) -> Result<(), String> {
    if info.flags.contains(MicroBlossomHardwareFlags::IS_64_BUS) {
        return Err(
            "accelerator reports a 64-bit bus register map; 32-bit-only MMIO requires the 32-bit bus build".to_string(),
        );
    }
    if info.conflict_channels != 1 {
        return Err(format!("unsupported conflict channel count {}", info.conflict_channels));
    }
    if info.context_depth == 0 {
        return Err("accelerator reports zero contexts".to_string());
    }
    Ok(())
}

/// The four 32-bit words of the hardware information registers (offsets 8..24),
/// which identify the accelerator build independently of its state.
pub fn hardware_info_words() -> [u32; 4] {
    with_window(|w| core::array::from_fn(|index| w.read32(REG_HARDWARE_INFO + 4 * index as u32)))
}

pub fn checked_hardware_info() -> Result<MicroBlossomHardwareInfo, String> {
    let info = get_hardware_info();
    check_hardware(&info)?;
    Ok(info)
}

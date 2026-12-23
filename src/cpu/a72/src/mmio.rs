//! 32-bit MMIO access to the MicroBlossom accelerator register window.
//!
//! Every access issued by this module is exactly one aligned 32-bit load or
//! store. Registers wider than 32 bits are accessed as consecutive 32-bit
//! words (low word first), matching the accelerator's 32-bit bus register map.
//! This is required on Versal paths that only forward 32-bit accesses (e.g.
//! the APU `M_AXI_FPD` port into the programmable logic).
//!
//! Two window implementations exist:
//! - [`DevMemWindow`]: a physical window mapped from a device node and accessed
//!   with volatile 32-bit loads/stores. This is the hardware path.
//! - [`SocketWindow`]: each access is forwarded over a stream socket to a
//!   host-side bridge that owns a simulated accelerator. This lets the exact
//!   same binary run under an instruction-set emulator against RTL simulation.
//!
//! # Strict and posted mappings
//!
//! On arm64 Linux, `/dev/mem` maps every address outside RAM as
//! Device-nGnRnE, with or without `O_SYNC`. No early write acknowledgement is
//! allowed: a store completes only when the accelerator's write response
//! returns. This is the *strict* mapping.
//!
//! A device-memory window node (`/dev/vfpga-user`, from the A72 kernel's
//! `coyote,mmio-window` driver) maps the same addresses as Device-nGnRE. The
//! accesses are the same, but a store is *posted*: the core continues once the
//! store is issued, later stores follow without waiting, and the interconnect
//! may acknowledge it early.
//!
//! The ordering MicroBlossom needs, and how the posted mapping keeps it:
//!
//! 1. **Write → write.** Instructions and control writes must reach the
//!    accelerator once each and in program order. Both Device types are
//!    non-Gathering, so every aligned 32-bit store is exactly one bus write.
//!    They are also non-Reordering, and the stores leave the core in program
//!    order on one AXI ID. AXI keeps same-ID writes in order through every
//!    interconnect, and the vFPGA bridge handles one write at a time. No
//!    barrier is needed.
//! 2. **Write → read.** A readout read (the obstacle, maximum growth,
//!    timestamps, counters) must observe every earlier write. The accelerator
//!    stalls an obstacle read until all of the context's instructions have
//!    executed, but only the instructions that reached it before the read.
//!    So the read must not overtake a write. The architecture's
//!    non-Reordering attribute orders arrival at one peripheral, with or
//!    without early acknowledgement. Linux relies on the same property for
//!    `writel()` then `readl()` on ioremap (also Device-nGnRE) mappings. But
//!    the peripheral size it covers is IMPLEMENTATION DEFINED, and the
//!    accelerator's instruction array (0x2000) and readout block (0x8000) are
//!    32 KiB apart. By default ([`ReadOrder::Barrier`]) the window therefore
//!    issues `DSB SY` before the first read that follows a write. The read
//!    leaves the core only after every earlier write has been acknowledged.
//!    On this path the acknowledgement comes from the vFPGA bridge, which
//!    returns it only after the accelerator accepted the write.
//!    [`ReadOrder::Device`] drops that DSB and relies on non-Reordering
//!    alone. Writes still overlap each other and the CPU's own work in both
//!    modes.
//! 3. **Completion.** [`Mmio32::drain`] (`DSB SY`) waits for every posted
//!    write. The decoder drains before taking a timestamp that must include
//!    its writes, and a window drains before it is unmapped.
//!
//! The window uses no normal-memory buffers, so no ordering between MMIO and
//! normal memory (DMB) is involved.

use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::os::unix::net::UnixStream;

/// vFPGA 0's user window in Coyote's shell control window as seen by the A72
/// (M_AXI_FPD; the host's BAR4 + 0x12_0000).
pub const SHELL_USER_WINDOW_BASE: u64 = 0x4_0012_0000;
/// vFPGA 0's user window in Coyote's direct A72 control window
/// (`EN_APU_DIRECT_CTRL`): one clock crossing instead of the shell's control
/// interconnect.
pub const DIRECT_USER_WINDOW_BASE: u64 = 0x4_1012_0000;
/// Distance between the user windows of consecutive vFPGAs in both windows.
pub const VFPGA_WINDOW_STRIDE: u64 = 0x4_0000;
/// vFPGAs a Coyote shell can have.
pub const MAX_VFPGAS: u64 = 16;
/// The direct window's port register: identity word (low: "APUC", high:
/// version), answered by the port in the static layer.
pub const DIRECT_PORT_IDENTITY: u64 = 0x4_1000_0000;

/// Whether `identity` (the 64-bit word at [`DIRECT_PORT_IDENTITY`]) is a
/// direct window this decoder knows: "APUC", version 1 or later.
pub fn is_direct_window_identity(identity: u64) -> bool {
    identity as u32 == 0x4150_5543 && (identity >> 32) >= 1
}

/// Read the direct window's identity word through the strict `/dev/mem`
/// mapping (two 32-bit reads, no writes). On an image without the direct
/// window the access is not answered and the A72 raises an external abort,
/// so call this only on images that may have the window.
pub fn direct_window_identity() -> io::Result<u64> {
    let mut port = DevMemWindow::open(STRICT_DEVICE, DIRECT_PORT_IDENTITY, 8, ReadOrder::Barrier)?;
    Ok(port.read64_words(0))
}
/// The accelerator decodes a 256 KiB register map: 128 KiB control block and
/// 128 KiB of per-context readout blocks.
pub const DEFAULT_MMIO_SIZE: usize = 0x4_0000;

pub trait Mmio32 {
    fn read32(&mut self, offset: u32) -> u32;
    fn write32(&mut self, offset: u32, value: u32);

    /// Wait until every earlier write has completed (posted mappings).
    fn drain(&mut self) {}

    /// Read a 64-bit register as two 32-bit words, low word first.
    fn read64_words(&mut self, offset: u32) -> u64 {
        let low = self.read32(offset) as u64;
        let high = self.read32(offset + 4) as u64;
        (high << 32) | low
    }

    /// Read a free-running 64-bit counter as 32-bit words without tearing:
    /// re-read when the high word changes across the low-word read.
    fn read64_counter(&mut self, offset: u32) -> u64 {
        loop {
            let high = self.read32(offset + 4);
            let low = self.read32(offset);
            if self.read32(offset + 4) == high {
                return ((high as u64) << 32) | low as u64;
            }
        }
    }

    /// Write a 64-bit register as two 32-bit words, low word first.
    fn write64_words(&mut self, offset: u32, value: u64) {
        self.write32(offset, value as u32);
        self.write32(offset + 4, (value >> 32) as u32);
    }

    /// Modeled CPU time in ns, when the window is a simulation that models the
    /// CPU's timeline (not an access; costs nothing). `None` on hardware.
    fn modeled_time_ns(&mut self) -> Option<u64> {
        None
    }
}

fn check_access(offset: u32, size: usize) {
    assert!(offset % 4 == 0, "unaligned 32-bit MMIO access at offset {offset:#x}");
    assert!(
        offset as usize + 4 <= size,
        "MMIO access at offset {offset:#x} exceeds the {size:#x}-byte window"
    );
}

/// `DSB SY`: completes every earlier memory access, device writes included.
#[inline(always)]
fn dsb() {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        core::arch::asm!("dsb sy", options(nostack, preserves_flags))
    };
    #[cfg(not(target_arch = "aarch64"))]
    core::sync::atomic::fence(core::sync::atomic::Ordering::SeqCst);
}

/// How a posted window orders a read after earlier writes.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReadOrder {
    /// `DSB SY` before the first read after a write
    Barrier,
    /// the Device non-Reordering attribute alone
    Device,
}

impl ReadOrder {
    pub fn parse(text: &str) -> Result<Self, String> {
        match text {
            "dsb" => Ok(Self::Barrier),
            "device" => Ok(Self::Device),
            other => Err(format!("unknown MMIO read order {other:?}; use dsb or device")),
        }
    }
    pub fn name(self) -> &'static str {
        match self {
            Self::Barrier => "dsb",
            Self::Device => "device",
        }
    }
}

/// The device node whose mapping is strict (Device-nGnRnE) on arm64 Linux.
pub const STRICT_DEVICE: &str = "/dev/mem";

/// Physical register window mapped through a device node.
pub struct DevMemWindow {
    mapping: *mut libc::c_void,
    mapping_len: usize,
    window: *mut u8,
    size: usize,
    /// writes may still be in flight after a store (any node but `/dev/mem`)
    posted: bool,
    order: ReadOrder,
    pending_writes: bool,
}

impl DevMemWindow {
    /// Map `size` bytes at `physical_base` through `device`. `/dev/mem` gives
    /// the strict mapping; any other node (a `coyote,mmio-window` device) is
    /// taken as posted and ordered by `order`.
    pub fn open(device: &str, physical_base: u64, size: usize, order: ReadOrder) -> io::Result<Self> {
        if size == 0 || size % 4 != 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "window size must be a non-zero multiple of 4",
            ));
        }
        let page = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
        if page <= 0 {
            return Err(io::Error::last_os_error());
        }
        let page = page as u64;
        let aligned_base = physical_base & !(page - 1);
        let delta = (physical_base - aligned_base) as usize;
        let mapping_len = ((delta + size) as u64).div_ceil(page) as usize * page as usize;
        let path = std::ffi::CString::new(device)
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "device path contains NUL"))?;
        let posted = device != STRICT_DEVICE;
        // O_SYNC keeps /dev/mem's long-standing flags; it does not change the
        // memory type of addresses outside RAM
        let sync = if posted { 0 } else { libc::O_SYNC };
        let fd = unsafe { libc::open(path.as_ptr(), libc::O_RDWR | sync | libc::O_CLOEXEC) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let mapping = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                mapping_len,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                fd,
                aligned_base as libc::off_t,
            )
        };
        let mmap_error = io::Error::last_os_error();
        unsafe { libc::close(fd) };
        if mapping == libc::MAP_FAILED {
            return Err(mmap_error);
        }
        Ok(Self {
            mapping,
            mapping_len,
            window: unsafe { (mapping as *mut u8).add(delta) },
            size,
            posted,
            order,
            pending_writes: false,
        })
    }

    pub fn is_posted(&self) -> bool {
        self.posted
    }
}

impl Mmio32 for DevMemWindow {
    #[inline]
    fn read32(&mut self, offset: u32) -> u32 {
        check_access(offset, self.size);
        if self.pending_writes && self.order == ReadOrder::Barrier {
            dsb();
        }
        self.pending_writes = false;
        unsafe { core::ptr::read_volatile(self.window.add(offset as usize) as *const u32) }
    }
    #[inline]
    fn write32(&mut self, offset: u32, value: u32) {
        check_access(offset, self.size);
        unsafe { core::ptr::write_volatile(self.window.add(offset as usize) as *mut u32, value) };
        self.pending_writes = self.posted;
    }
    #[inline]
    fn drain(&mut self) {
        if self.pending_writes {
            dsb();
            self.pending_writes = false;
        }
    }
}

impl Drop for DevMemWindow {
    fn drop(&mut self) {
        self.drain();
        unsafe { libc::munmap(self.mapping, self.mapping_len) };
    }
}

/// Wire format of the socket transport (all fields little-endian):
/// request = `opcode: u32, offset: u32, value: u32`; a read request is
/// answered with `value: u32`, a write request has no response (posted, but
/// ordered with respect to every later request on the same stream). A time
/// request is answered with `u64`.
pub mod wire {
    pub const OP_READ32: u32 = 0x3252_4d4d; // "MMR2"
    pub const OP_WRITE32: u32 = 0x3257_4d4d; // "MMW2"
    /// Modeled time request, answered with `u64` ns (`u64::MAX`: not modeled).
    pub const OP_TIME: u32 = 0x454d_4954; // "TIME"
    pub const REQUEST_BYTES: usize = 12;
    pub const RESPONSE_BYTES: usize = 4;
}

trait Stream: Read + Write {}
impl<T: Read + Write> Stream for T {}

/// Register window forwarded over a stream socket to a host-side bridge.
pub struct SocketWindow {
    stream: Box<dyn Stream>,
    size: usize,
}

impl SocketWindow {
    /// `endpoint` is `unix:PATH` or `tcp:HOST:PORT`.
    pub fn connect(endpoint: &str, size: usize) -> io::Result<Self> {
        let stream: Box<dyn Stream> = if let Some(path) = endpoint.strip_prefix("unix:") {
            Box::new(UnixStream::connect(path)?)
        } else if let Some(address) = endpoint.strip_prefix("tcp:") {
            let stream = TcpStream::connect(address)?;
            stream.set_nodelay(true)?;
            Box::new(stream)
        } else {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("unsupported MMIO socket endpoint {endpoint:?}; use unix:PATH or tcp:HOST:PORT"),
            ));
        };
        Ok(Self { stream, size })
    }

    fn send(&mut self, opcode: u32, offset: u32, value: u32) {
        let mut request = [0u8; wire::REQUEST_BYTES];
        request[0..4].copy_from_slice(&opcode.to_le_bytes());
        request[4..8].copy_from_slice(&offset.to_le_bytes());
        request[8..12].copy_from_slice(&value.to_le_bytes());
        self.stream.write_all(&request).expect("MMIO socket write failed");
    }
}

impl Mmio32 for SocketWindow {
    fn read32(&mut self, offset: u32) -> u32 {
        check_access(offset, self.size);
        self.send(wire::OP_READ32, offset, 0);
        let mut response = [0u8; wire::RESPONSE_BYTES];
        self.stream.read_exact(&mut response).expect("MMIO socket read failed");
        u32::from_le_bytes(response)
    }
    fn write32(&mut self, offset: u32, value: u32) {
        check_access(offset, self.size);
        self.send(wire::OP_WRITE32, offset, value);
    }
    fn modeled_time_ns(&mut self) -> Option<u64> {
        self.send(wire::OP_TIME, 0, 0);
        let mut response = [0u8; 8];
        self.stream.read_exact(&mut response).expect("MMIO socket read failed");
        Some(u64::from_le_bytes(response)).filter(|&time| time != u64::MAX)
    }
}

/// Number of 32-bit accesses issued through a [`CountingWindow`].
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct AccessCounts {
    pub reads: u64,
    pub writes: u64,
}

impl core::ops::Sub for AccessCounts {
    type Output = AccessCounts;
    fn sub(self, other: Self) -> Self {
        Self {
            reads: self.reads - other.reads,
            writes: self.writes - other.writes,
        }
    }
}

pub struct CountingWindow {
    inner: Box<dyn Mmio32>,
    pub counts: AccessCounts,
}

impl CountingWindow {
    pub fn new(inner: Box<dyn Mmio32>) -> Self {
        Self {
            inner,
            counts: AccessCounts::default(),
        }
    }
}

impl Mmio32 for CountingWindow {
    #[inline]
    fn read32(&mut self, offset: u32) -> u32 {
        self.counts.reads += 1;
        self.inner.read32(offset)
    }
    #[inline]
    fn write32(&mut self, offset: u32, value: u32) {
        self.counts.writes += 1;
        self.inner.write32(offset, value)
    }
    fn modeled_time_ns(&mut self) -> Option<u64> {
        self.inner.modeled_time_ns()
    }
    #[inline]
    fn drain(&mut self) {
        self.inner.drain()
    }
}

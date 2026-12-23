//! 32-bit MMIO access to the MicroBlossom accelerator register window.
//!
//! Every access issued by this module is exactly one aligned 32-bit load or
//! store. Registers wider than 32 bits are accessed as consecutive 32-bit
//! words (low word first), matching the accelerator's 32-bit bus register map.
//! This is required on Versal paths that only forward 32-bit accesses (e.g.
//! the APU `M_AXI_FPD` port into the programmable logic).
//!
//! Two window implementations exist:
//! - [`DevMemWindow`]: a physical window mapped from `/dev/mem` (or another
//!   mmap-able device node such as a UIO device) and accessed with volatile
//!   32-bit loads/stores. This is the hardware path.
//! - [`SocketWindow`]: each access is forwarded over a stream socket to a
//!   host-side bridge that owns a simulated accelerator. This lets the exact
//!   same binary run under an instruction-set emulator against RTL simulation.

use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::os::unix::net::UnixStream;

/// Default physical base of the accelerator window as seen by the A72.
pub const DEFAULT_MMIO_BASE: u64 = 0x4_0012_0000;
/// The accelerator decodes a 256 KiB register map: 128 KiB control block and
/// 128 KiB of per-context readout blocks.
pub const DEFAULT_MMIO_SIZE: usize = 0x4_0000;

pub trait Mmio32 {
    fn read32(&mut self, offset: u32) -> u32;
    fn write32(&mut self, offset: u32, value: u32);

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

/// Physical register window mapped through a device node.
pub struct DevMemWindow {
    mapping: *mut libc::c_void,
    mapping_len: usize,
    window: *mut u8,
    size: usize,
}

impl DevMemWindow {
    pub fn open(device: &str, physical_base: u64, size: usize) -> io::Result<Self> {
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
        let fd = unsafe { libc::open(path.as_ptr(), libc::O_RDWR | libc::O_SYNC | libc::O_CLOEXEC) };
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
        })
    }
}

impl Mmio32 for DevMemWindow {
    #[inline]
    fn read32(&mut self, offset: u32) -> u32 {
        check_access(offset, self.size);
        unsafe { core::ptr::read_volatile(self.window.add(offset as usize) as *const u32) }
    }
    #[inline]
    fn write32(&mut self, offset: u32, value: u32) {
        check_access(offset, self.size);
        unsafe { core::ptr::write_volatile(self.window.add(offset as usize) as *mut u32, value) }
    }
}

impl Drop for DevMemWindow {
    fn drop(&mut self) {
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
}

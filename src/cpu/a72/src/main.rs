//! MicroBlossom primal decoder for Linux userspace on a Versal Cortex-A72.
//!
//! The process maps the accelerator register window (by default through the
//! posted `/dev/vfpga-user`, else `/dev/mem`) and runs the embedded
//! MicroBlossom primal module against it using only 32-bit MMIO accesses. For
//! simulation, the window can instead be forwarded over a socket to a
//! host-side bridge.

mod binding;
mod decode;
mod mmio;
mod offload;

use mmio::{CountingWindow, DevMemWindow, Mmio32, ReadOrder, SocketWindow, DEFAULT_MMIO_SIZE, STRICT_DEVICE};
use std::process::ExitCode;

const USAGE: &str = "\
usage: microblossom-a72 [OPTIONS] COMMAND

Drive a MicroBlossom accelerator from Linux userspace with 32-bit MMIO.

commands:
  info                 print the accelerator hardware information
  contract             run the compiled-in embedded test main against the accelerator
  decode DEFECTS       decode every syndrome of an embedded-format defects file
                       (u32 little-endian vertex indices, each syndrome terminated by 0xffffffff)

options (environment variable in brackets):
  --mmio-dev PATH      device node mapped for MMIO [MICROBLOSSOM_MMIO_DEV] (default /dev/vfpga-user,
                       the posted Device-nGnRE window, if present and if it maps the window,
                       else the strict /dev/mem)
  --mmio-order ORDER   posted windows: `dsb` issues DSB SY before the first read after writes,
                       `device` relies on the Device non-Reordering attribute alone
                       [MICROBLOSSOM_MMIO_ORDER] (default dsb)
  --mmio-window PATH   Coyote control path to the vFPGA [MICROBLOSSOM_MMIO_WINDOW]: `shell` (default),
                       the shell control window at 0x4_0012_0000 + vFPGA * 0x4_0000; `direct`, the
                       direct A72 control window at 0x4_1012_0000 + vFPGA * 0x4_0000, used after its
                       identity word at 0x4_1000_0000 reads back, else the shell window. Only select
                       `direct` on images that may have it: other images do not answer there
  --vfpga N            vFPGA whose user window is used [MICROBLOSSOM_VFPGA] (default 0)
  --mmio-base ADDR     physical base of the register window, instead of --mmio-window
                       [MICROBLOSSOM_MMIO_BASE]
  --mmio-size BYTES    size of the register window [MICROBLOSSOM_MMIO_SIZE] (default 0x40000)
  --mmio-socket EP     forward MMIO to a bridge at unix:PATH or tcp:HOST:PORT instead of mapping
                       a device [MICROBLOSSOM_MMIO_SOCKET]
  --timer-hz HZ        accelerator timer frequency used for time conversion [MICROBLOSSOM_TIMER_HZ]
                       (default 200e6)
  --context ID         accelerator context used by `decode` (default 0)
  --max-cases N        stop `decode` after N syndromes (default 0 = all)
  --repeat N           decode the syndrome set N times for latency statistics; later passes
                       must reproduce the first pass exactly (default 1)
  --readout-base OFF   offset of the per-context readout block in the window
                       [MICROBLOSSOM_READOUT_BASE] (default 0x20000, the accelerator's own map)
  --layers PATH        layer table of the decoding graph (`num_layers N`, then `VERTEX LAYER` lines;
                       microblossom_a72_reference layers GRAPH.json PATH writes it)

layer fusion (`decode` on an accelerator built with layer fusion and the load-stall emulator):
  --layer-fusion       decode while the measurement rounds arrive: the accelerator releases round k
                       at arrival + k * interval and the decoder fuses and solves each round as it
                       arrives; reports MicroBlossom's latency (last round's arrival to the decode
                       result) and the total decode time (first round's arrival to the result)
  --round-interval-ns NS   time between two rounds (default 1000)
  --arrival-delay-ns NS    arrival of the first round after the decoder reads the accelerator time
                       (default 1000)
  --single-fusion      solve after every round instead of fusing every round that has already
                       arrived
  --short-readout      read an obstacle readout's status word first and its conflict words only
                       for a conflict (1 instead of 4 reads when there is no conflict)
  --graph GRAPH.json   decoding graph of the accelerator; `decode` needs it when the accelerator
                       pre-matches defects (offloading) [MICROBLOSSOM_GRAPH]
";

/// The posted window the A72 kernel's `coyote,mmio-window` driver creates for
/// the vFPGA user windows.
const POSTED_DEVICE: &str = "/dev/vfpga-user";

struct Options {
    /// `--mmio-dev`/`MICROBLOSSOM_MMIO_DEV`; None selects the posted window if present
    mmio_dev: Option<String>,
    mmio_window: ControlPath,
    vfpga: u64,
    mmio_order: ReadOrder,
    mmio_base: Option<u64>,
    mmio_size: usize,
    mmio_socket: Option<String>,
    timer_hz: f64,
    context_id: u16,
    max_cases: usize,
    repeat: usize,
    readout_base: u32,
    layers: Option<String>,
    layer_fusion: bool,
    round_interval_ns: u64,
    arrival_delay_ns: u64,
    multiple_fusion: bool,
    short_readout: bool,
    graph: Option<String>,
    command: Vec<String>,
}

fn parse_integer(text: &str) -> Result<u64, String> {
    let cleaned = text.replace('_', "");
    let result = if let Some(hex) = cleaned.strip_prefix("0x").or_else(|| cleaned.strip_prefix("0X")) {
        u64::from_str_radix(hex, 16)
    } else {
        cleaned.parse::<u64>()
    };
    result.map_err(|error| format!("invalid integer {text:?}: {error}"))
}

fn parse_options() -> Result<Options, String> {
    let env = |name: &str| std::env::var(name).ok().filter(|value| !value.is_empty());
    let mut options = Options {
        mmio_dev: env("MICROBLOSSOM_MMIO_DEV"),
        mmio_window: env("MICROBLOSSOM_MMIO_WINDOW")
            .map(|value| ControlPath::parse(&value))
            .transpose()?
            .unwrap_or(ControlPath::Shell),
        vfpga: env("MICROBLOSSOM_VFPGA")
            .map(|value| parse_integer(&value))
            .transpose()?
            .unwrap_or(0),
        mmio_order: env("MICROBLOSSOM_MMIO_ORDER")
            .map(|value| ReadOrder::parse(&value))
            .transpose()?
            .unwrap_or(ReadOrder::Barrier),
        mmio_base: env("MICROBLOSSOM_MMIO_BASE").map(|value| parse_integer(&value)).transpose()?,
        mmio_size: env("MICROBLOSSOM_MMIO_SIZE")
            .map(|value| parse_integer(&value))
            .transpose()?
            .map(|value| value as usize)
            .unwrap_or(DEFAULT_MMIO_SIZE),
        mmio_socket: env("MICROBLOSSOM_MMIO_SOCKET"),
        timer_hz: env("MICROBLOSSOM_TIMER_HZ")
            .map(|value| {
                value
                    .parse::<f64>()
                    .map_err(|error| format!("invalid timer frequency: {error}"))
            })
            .transpose()?
            .unwrap_or(200e6),
        context_id: 0,
        max_cases: 0,
        repeat: 1,
        readout_base: env("MICROBLOSSOM_READOUT_BASE")
            .map(|value| parse_integer(&value))
            .transpose()?
            .map(|value| value as u32)
            .unwrap_or(binding::READOUT_BASE),
        layers: None,
        layer_fusion: false,
        round_interval_ns: 1000,
        arrival_delay_ns: 1000,
        multiple_fusion: true,
        short_readout: false,
        graph: env("MICROBLOSSOM_GRAPH"),
        command: vec![],
    };
    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        let mut value = |name: &str| args.next().ok_or_else(|| format!("{name} requires a value"));
        match arg.as_str() {
            "-h" | "--help" => {
                print!("{USAGE}");
                std::process::exit(0);
            }
            "--mmio-dev" => options.mmio_dev = Some(value("--mmio-dev")?),
            "--mmio-window" => options.mmio_window = ControlPath::parse(&value("--mmio-window")?)?,
            "--vfpga" => options.vfpga = parse_integer(&value("--vfpga")?)?,
            "--mmio-order" => options.mmio_order = ReadOrder::parse(&value("--mmio-order")?)?,
            "--mmio-base" => options.mmio_base = Some(parse_integer(&value("--mmio-base")?)?),
            "--mmio-size" => options.mmio_size = parse_integer(&value("--mmio-size")?)? as usize,
            "--mmio-socket" => options.mmio_socket = Some(value("--mmio-socket")?),
            "--timer-hz" => {
                options.timer_hz = value("--timer-hz")?
                    .parse()
                    .map_err(|error| format!("invalid timer frequency: {error}"))?
            }
            "--context" => {
                options.context_id =
                    u16::try_from(parse_integer(&value("--context")?)?).map_err(|_| "context id out of range".to_string())?
            }
            "--max-cases" => options.max_cases = parse_integer(&value("--max-cases")?)? as usize,
            "--repeat" => options.repeat = parse_integer(&value("--repeat")?)? as usize,
            "--readout-base" => options.readout_base = parse_integer(&value("--readout-base")?)? as u32,
            "--layers" => options.layers = Some(value("--layers")?),
            "--layer-fusion" => options.layer_fusion = true,
            "--round-interval-ns" => options.round_interval_ns = parse_integer(&value("--round-interval-ns")?)?,
            "--arrival-delay-ns" => options.arrival_delay_ns = parse_integer(&value("--arrival-delay-ns")?)?,
            "--single-fusion" => options.multiple_fusion = false,
            "--short-readout" => options.short_readout = true,
            "--graph" => options.graph = Some(value("--graph")?),
            other if other.starts_with("--") => return Err(format!("unknown option {other}")),
            _ => {
                options.command.push(arg);
                options.command.extend(args.by_ref());
            }
        }
    }
    if options.vfpga >= mmio::MAX_VFPGAS {
        return Err(format!("vFPGA {} out of range (0..{})", options.vfpga, mmio::MAX_VFPGAS));
    }
    Ok(options)
}

/// Which Coyote control path reaches the vFPGA's user window.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ControlPath {
    Shell,
    Direct,
}

impl ControlPath {
    fn parse(text: &str) -> Result<Self, String> {
        match text {
            "shell" => Ok(Self::Shell),
            "direct" => Ok(Self::Direct),
            other => Err(format!("unknown MMIO window {other:?}; use shell or direct")),
        }
    }
}

/// The physical base of the register window: `--mmio-base`, or the vFPGA's
/// user window in the selected control path. The direct window is used only
/// once its identity word reads back; otherwise the shell window.
fn window_base(options: &Options) -> u64 {
    if let Some(base) = options.mmio_base {
        println!("A72_WINDOW path=custom base={base:#x}");
        return base;
    }
    let shell = mmio::SHELL_USER_WINDOW_BASE + options.vfpga * mmio::VFPGA_WINDOW_STRIDE;
    match options.mmio_window {
        ControlPath::Shell => {
            println!("A72_WINDOW path=shell base={shell:#x} vfpga={}", options.vfpga);
            shell
        }
        ControlPath::Direct => match mmio::direct_window_identity() {
            Ok(identity) if mmio::is_direct_window_identity(identity) => {
                let base = mmio::DIRECT_USER_WINDOW_BASE + options.vfpga * mmio::VFPGA_WINDOW_STRIDE;
                println!(
                    "A72_WINDOW path=direct base={base:#x} vfpga={} port_identity={identity:#018x}",
                    options.vfpga
                );
                base
            }
            Ok(identity) => {
                eprintln!("[mmio] direct window identity {identity:#018x} is not the expected one; using the shell window");
                println!(
                    "A72_WINDOW path=shell base={shell:#x} vfpga={} fallback=direct-identity:{identity:#018x}",
                    options.vfpga
                );
                shell
            }
            Err(error) => {
                eprintln!("[mmio] cannot read the direct window identity ({error}); using the shell window");
                println!(
                    "A72_WINDOW path=shell base={shell:#x} vfpga={} fallback=direct-unmapped",
                    options.vfpga
                );
                shell
            }
        },
    }
}

fn open_window(options: &Options) -> Result<Box<dyn Mmio32>, String> {
    if let Some(endpoint) = &options.mmio_socket {
        let window = SocketWindow::connect(endpoint, options.mmio_size)
            .map_err(|error| format!("cannot connect MMIO socket {endpoint}: {error}"))?;
        eprintln!(
            "[mmio] socket {endpoint}, window {:#x} bytes, 32-bit accesses",
            options.mmio_size
        );
        println!("A72_MAPPING kind=socket");
        Ok(Box::new(window))
    } else {
        let base = window_base(options);
        let open = |device: &str| {
            DevMemWindow::open(device, base, options.mmio_size, options.mmio_order).map_err(|error| {
                format!(
                    "cannot map {:#x} bytes at {base:#x} from {device}: {error}",
                    options.mmio_size
                )
            })
        };
        // an explicit device is used as given; by default the posted window,
        // if the kernel provides it and it maps this window, else /dev/mem
        let (device, window) = match &options.mmio_dev {
            Some(device) => (device.clone(), open(device)?),
            None if std::path::Path::new(POSTED_DEVICE).exists() => match open(POSTED_DEVICE) {
                Ok(window) => (POSTED_DEVICE.to_string(), window),
                Err(error) => {
                    eprintln!("[mmio] {error}; using {STRICT_DEVICE}");
                    println!("A72_MAPPING_FALLBACK from={POSTED_DEVICE} to={STRICT_DEVICE}");
                    (STRICT_DEVICE.to_string(), open(STRICT_DEVICE)?)
                }
            },
            None => (STRICT_DEVICE.to_string(), open(STRICT_DEVICE)?),
        };
        eprintln!(
            "[mmio] {device} base {base:#x}, window {:#x} bytes, 32-bit accesses",
            options.mmio_size
        );
        if window.is_posted() {
            println!("A72_MAPPING kind=posted device={device} order={}", options.mmio_order.name());
        } else {
            println!("A72_MAPPING kind=strict device={device}");
        }
        Ok(Box::new(window))
    }
}

fn read_defects(path: &str) -> Result<Vec<u32>, String> {
    let bytes = std::fs::read(path).map_err(|error| format!("cannot read {path}: {error}"))?;
    if bytes.len() % 4 != 0 || bytes.is_empty() {
        return Err(format!("{path} is not a non-empty sequence of u32 words"));
    }
    let words: Vec<u32> = bytes
        .chunks_exact(4)
        .map(|chunk| u32::from_le_bytes(chunk.try_into().unwrap()))
        .collect();
    if *words.last().unwrap() != u32::MAX {
        return Err(format!("{path} does not end with a syndrome terminator"));
    }
    Ok(words)
}

fn run() -> Result<(), String> {
    let options = parse_options()?;
    let command: Vec<&str> = options.command.iter().map(String::as_str).collect();
    if command.is_empty() {
        return Err(format!("missing command\n\n{USAGE}"));
    }
    let window = open_window(&options)?;
    if options.readout_base % 4 != 0 || options.readout_base as usize >= options.mmio_size {
        return Err(format!(
            "readout base {:#x} is not an aligned offset inside the {:#x}-byte window",
            options.readout_base, options.mmio_size
        ));
    }
    binding::install(CountingWindow::new(window), options.timer_hz);
    binding::set_readout_base(options.readout_base);
    binding::set_short_readout(options.short_readout);
    match command.as_slice() {
        ["info"] => {
            let info = binding::get_hardware_info();
            println!("{info:#?}");
            binding::check_hardware(&info)?;
        }
        ["contract"] => {
            binding::checked_hardware_info()?;
            println!("[contract] embedded main: {}", embedded_blossom::RUST_MAIN_NAME);
            embedded_blossom::rust_main_raw();
            let errors = binding::get_error_counter();
            let counts = binding::access_counts();
            println!(
                "A72_CONTRACT main={} reads={} writes={} accelerator_errors={errors}",
                embedded_blossom::RUST_MAIN_NAME,
                counts.reads,
                counts.writes
            );
            // the contract deliberately provokes no bus errors
            if errors != 0 {
                return Err(format!("accelerator error counter is {errors}"));
            }
        }
        ["decode", path] => {
            let defects = read_defects(path)?;
            let layers = options
                .layers
                .as_ref()
                .map(|path| {
                    std::fs::read_to_string(path)
                        .map_err(|error| format!("cannot read {path}: {error}"))
                        .and_then(|text| decode::LayerTable::parse(&text).map_err(|error| format!("{path}: {error}")))
                })
                .transpose()?;
            let decode_options = decode::DecodeOptions {
                context_id: options.context_id,
                max_cases: options.max_cases,
                repeat: options.repeat,
                layers,
                layer_fusion: options.layer_fusion.then_some(decode::LayerFusion {
                    interval_ns: options.round_interval_ns,
                    arrival_delay_ns: options.arrival_delay_ns,
                    multiple_fusion: options.multiple_fusion,
                }),
            };
            let graph = options
                .graph
                .as_deref()
                .map(|path| {
                    let text = std::fs::read_to_string(path).map_err(|error| format!("cannot read {path}: {error}"))?;
                    offload::DirectEdges::from_graph_json(&text).map_err(|error| format!("{path}: {error}"))
                })
                .transpose()?;
            if let Some(graph) = &graph {
                if let Some(&vertex) = defects.iter().find(|&&v| v != u32::MAX && v as usize >= graph.vertex_num()) {
                    return Err(format!("defect {vertex} is outside the {}-vertex graph", graph.vertex_num()));
                }
            }
            let cases = decode::run(&defects, &decode_options, graph.as_ref())?;
            if cases == 0 {
                return Err("no syndrome decoded".to_string());
            }
        }
        _ => return Err(format!("unknown command {:?}\n\n{USAGE}", options.command)),
    }
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("microblossom-a72: {message}");
            ExitCode::FAILURE
        }
    }
}

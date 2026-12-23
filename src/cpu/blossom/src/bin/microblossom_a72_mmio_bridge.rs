//! Serve a simulated MicroBlossom accelerator as a 32-bit MMIO window over a
//! Unix stream socket.
//!
//! The accelerator RTL is generated from the decoding graph and simulated by
//! the Scala/Verilator `MicroBlossomHost`. Each 32-bit request received on the
//! socket becomes exactly one 32-bit bus transaction on the simulated
//! accelerator, so the simulator must use a 32-bit data bus (`USE_32_BUS=1`).
//!
//! Wire format (little-endian): request = `opcode: u32, offset: u32,
//! value: u32`; read requests (`0x32524d4d`) are answered with `value: u32`,
//! write requests (`0x32574d4d`) are posted.
//!
//! `--window coyote-user-64k` serves the accelerator the way the Coyote vFPGA
//! wrapper (`microblossom_a72_vfpga_bridge.sv`) exposes it in a vFPGA's 64 KiB
//! user control window: offsets below 0x8000 pass through (registers and the
//! instruction array) and 0x8000..0xffff alias the readout block at 0x20000.
//!
//! `--cycle-trace PATH` writes one line per access, `R|W offset cycles`, with
//! the accelerator clock cycles the simulated bus transaction took (the
//! simulation does not advance between accesses unless time is modeled).
//!
//! `--model-time READ_NS,WRITE_NS,CYCLE_NS` runs the simulated accelerator on a
//! modeled CPU timeline, so that its own timer (and with it the load-stall
//! emulator and the load/finish timestamps) measures modeled time. Each read
//! costs the CPU `READ_NS` plus the simulated bus transaction, each write costs
//! `WRITE_NS` (posted: the CPU does not wait for the transaction), and the
//! simulation idles until the modeled time of the next access. One simulated
//! fast-clock cycle is `CYCLE_NS`. Time requests (`0x454d4954`) are answered
//! with the modeled time in ns as `u64` (`u64::MAX` when time is not modeled);
//! they are not accesses and cost nothing.
//!
//! `--pre-matchings PATH` writes, right before every reset instruction reaches
//! the accelerator, one JSON line with the pairs the accelerator has matched by
//! itself (offloading) at that moment, as the simulator reports them. A decoder
//! resets the context after each decode, so these are the pre-matchings of the
//! decode that just finished. They are not visible on the register map.

use micro_blossom::resources::MicroBlossomSingle;
use micro_blossom::simulation_tcp_client::{SimulationConfig, SimulationTcpClient};
use std::io::{BufReader, BufWriter, ErrorKind, Read, Write};
use std::os::unix::net::UnixListener;
use std::process::ExitCode;

const OP_READ32: u32 = 0x3252_4d4d;
const OP_WRITE32: u32 = 0x3257_4d4d;
const OP_TIME: u32 = 0x454d_4954; // "TIME"
const REG_TRANSACTION_COUNTER: u32 = 40;
const REG_ERROR_COUNTER: u32 = 48;
/// 32-bit instruction array (one word per context) and the reset instruction
const INSTRUCTION_BASE: u32 = 0x2000;
const INSTRUCTION_END: u32 = 0x3000;
const RESET_INSTRUCTION: u32 = 0x0000_0024;

fn read32(client: &SimulationTcpClient, offset: u32) -> std::io::Result<u32> {
    let line = client.read_line(format!("read(4, {offset})"))?;
    line.trim()
        .parse::<u32>()
        .map_err(|error| std::io::Error::new(ErrorKind::InvalidData, format!("bad read response {line:?}: {error}")))
}

/// CPU cost model of the modeled timeline (see the module documentation).
#[derive(Clone, Copy)]
struct TimeModel {
    read_ns: f64,
    write_ns: f64,
    cycle_ns: f64,
}

impl TimeModel {
    fn parse(text: &str) -> Result<Self, String> {
        let values: Vec<f64> = text
            .split(',')
            .map(|value| {
                value
                    .trim()
                    .parse::<f64>()
                    .map_err(|error| format!("bad --model-time {text:?}: {error}"))
            })
            .collect::<Result<_, _>>()?;
        match values.as_slice() {
            &[read_ns, write_ns, cycle_ns] if read_ns >= 0. && write_ns >= 0. && cycle_ns > 0. => Ok(Self {
                read_ns,
                write_ns,
                cycle_ns,
            }),
            _ => Err(format!("--model-time expects READ_NS,WRITE_NS,CYCLE_NS, got {text:?}")),
        }
    }
}

fn cycle(client: &SimulationTcpClient) -> std::io::Result<u64> {
    let line = client.read_line("cycle()".to_string())?;
    line.trim()
        .parse::<u64>()
        .map_err(|error| std::io::Error::new(ErrorKind::InvalidData, format!("bad cycle response {line:?}: {error}")))
}

/// Window offset to accelerator bus address, as decoded by the vFPGA wrapper.
fn coyote_user_64k(offset: u32) -> Result<u32, String> {
    match offset {
        0..=0x7fff => Ok(offset),
        0x8000..=0xffff => Ok(0x2_0000 + (offset - 0x8000)),
        _ => Err(format!("offset {offset:#x} is outside the 64 KiB vFPGA user window")),
    }
}

fn run() -> Result<(), String> {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let mut translate: fn(u32) -> Result<u32, String> = Ok;
    let mut cycle_trace = None;
    let mut pre_matchings = None;
    if let Some(index) = args.iter().position(|arg| arg == "--pre-matchings") {
        let path = args.get(index + 1).cloned().ok_or("--pre-matchings requires a value")?;
        let file = std::fs::File::create(&path).map_err(|error| format!("cannot create {path}: {error}"))?;
        pre_matchings = Some(BufWriter::new(file));
        args.drain(index..index + 2);
    }
    if let Some(index) = args.iter().position(|arg| arg == "--cycle-trace") {
        let path = args.get(index + 1).cloned().ok_or("--cycle-trace requires a value")?;
        let file = std::fs::File::create(&path).map_err(|error| format!("cannot create {path}: {error}"))?;
        cycle_trace = Some(BufWriter::new(file));
        args.drain(index..index + 2);
    }
    let mut model = None;
    if let Some(index) = args.iter().position(|arg| arg == "--model-time") {
        let text = args.get(index + 1).cloned().ok_or("--model-time requires a value")?;
        model = Some(TimeModel::parse(&text)?);
        args.drain(index..index + 2);
    }
    if let Some(index) = args.iter().position(|arg| arg == "--window") {
        let window = args.get(index + 1).cloned().ok_or("--window requires a value")?;
        translate = match window.as_str() {
            "direct" => Ok,
            "coyote-user-64k" => coyote_user_64k,
            other => return Err(format!("unknown window {other:?}; use direct or coyote-user-64k")),
        };
        args.drain(index..index + 2);
    }
    if args.len() != 2 {
        return Err(
            "usage: microblossom_a72_mmio_bridge GRAPH.json SOCKET_PATH [--window direct|coyote-user-64k] \
             [--cycle-trace PATH] [--model-time READ_NS,WRITE_NS,CYCLE_NS] [--pre-matchings PATH]"
                .to_string(),
        );
    }
    let graph_json = std::fs::read_to_string(&args[0]).map_err(|error| format!("cannot read {}: {error}", args[0]))?;
    let graph: MicroBlossomSingle =
        serde_json::from_str(&graph_json).map_err(|error| format!("cannot parse {}: {error}", args[0]))?;
    let socket_path = &args[1];

    let sim_config = SimulationConfig::default();
    if sim_config.use_64_bus {
        return Err("the 32-bit MMIO bridge requires a 32-bit accelerator bus; set USE_32_BUS=1".to_string());
    }
    let name = format!("a72_mmio_bridge_{}", std::process::id());
    let client = SimulationTcpClient::new("MicroBlossomHost", graph, name, sim_config)
        .map_err(|error| format!("cannot start the accelerator simulation: {error}"))?;
    eprintln!(
        "[bridge] simulation ready after {:.1}s",
        client.compile_wall_time.as_secs_f64()
    );

    let _ = std::fs::remove_file(socket_path);
    let listener = UnixListener::bind(socket_path).map_err(|error| format!("cannot bind {socket_path}: {error}"))?;
    println!("A72_BRIDGE ready socket={socket_path}");
    let (stream, _) = listener.accept().map_err(|error| format!("accept failed: {error}"))?;
    let mut reader = BufReader::new(stream.try_clone().map_err(|error| error.to_string())?);
    let mut writer = BufWriter::new(stream);

    let (mut reads, mut writes) = (0u64, 0u64);
    let mut last_cycle = match (&cycle_trace, model) {
        (None, None) => 0,
        _ => cycle(&client).map_err(|error| format!("simulated cycle query failed: {error}"))?,
    };
    // modeled CPU time (ns) at which the CPU issues its next access; the
    // simulation's clock is at `last_cycle` whenever time is modeled
    let mut cpu_ns = model.map(|model| last_cycle as f64 * model.cycle_ns).unwrap_or(0.);
    let mut idle_cycles = 0u64;
    let mut request = [0u8; 12];
    loop {
        match reader.read_exact(&mut request) {
            Ok(()) => {}
            Err(error) if error.kind() == ErrorKind::UnexpectedEof => break,
            Err(error) => return Err(format!("socket read failed: {error}")),
        }
        let word = |index: usize| u32::from_le_bytes(request[4 * index..4 * index + 4].try_into().unwrap());
        let (opcode, offset, value) = (word(0), word(1), word(2));
        if opcode == OP_TIME {
            let now = match model {
                Some(_) => cpu_ns.round() as u64,
                None => u64::MAX,
            };
            writer
                .write_all(&now.to_le_bytes())
                .and_then(|_| writer.flush())
                .map_err(|error| format!("socket write failed: {error}"))?;
            continue;
        }
        if let Some(model) = model {
            // the access reaches the accelerator at the modeled time it is issued,
            // or once the bus is free if an earlier transaction still occupies it
            let target = (cpu_ns / model.cycle_ns).ceil() as u64;
            if target > last_cycle {
                client
                    .write_line(format!("idle({})", target - last_cycle))
                    .map_err(|error| format!("simulated idle failed: {error}"))?;
                idle_cycles += target - last_cycle;
                last_cycle = target;
            }
        }
        if offset % 4 != 0 {
            return Err(format!("unaligned access at offset {offset:#x}"));
        }
        let offset = translate(offset)?;
        match opcode {
            OP_READ32 => {
                let data = read32(&client, offset).map_err(|error| format!("simulated read failed: {error}"))?;
                reads += 1;
                writer
                    .write_all(&data.to_le_bytes())
                    .and_then(|_| writer.flush())
                    .map_err(|error| format!("socket write failed: {error}"))?;
            }
            OP_WRITE32 => {
                if let Some(log) = pre_matchings.as_mut() {
                    if (INSTRUCTION_BASE..INSTRUCTION_END).contains(&offset) && value == RESET_INSTRUCTION {
                        let line = client
                            .read_line("pre_matchings()".to_string())
                            .map_err(|error| format!("simulated pre-matching query failed: {error}"))?;
                        writeln!(log, "{}", line.trim()).map_err(|error| error.to_string())?;
                        if cycle_trace.is_some() || model.is_some() {
                            // keep the query out of the reset's cycle count
                            last_cycle = cycle(&client).map_err(|error| format!("simulated cycle query failed: {error}"))?;
                        }
                    }
                }
                client
                    .write_line(format!("write(4, {offset}, {value})"))
                    .map_err(|error| format!("simulated write failed: {error}"))?;
                writes += 1;
            }
            other => return Err(format!("unknown opcode {other:#x}")),
        }
        if cycle_trace.is_some() || model.is_some() {
            let start = last_cycle;
            let now = cycle(&client).map_err(|error| format!("simulated cycle query failed: {error}"))?;
            last_cycle = now;
            if let Some(trace) = cycle_trace.as_mut() {
                let kind = if opcode == OP_READ32 { 'R' } else { 'W' };
                writeln!(trace, "{kind} {offset:#x} {}", now - start).map_err(|error| error.to_string())?;
            }
            if let Some(model) = model {
                let issued = cpu_ns.max(start as f64 * model.cycle_ns);
                cpu_ns = if opcode == OP_READ32 {
                    // the CPU waits for the data: bus transaction plus the read cost
                    now as f64 * model.cycle_ns + model.read_ns
                } else {
                    // posted write: the CPU continues after the write cost
                    issued + model.write_ns
                };
            }
        }
    }
    if let Some(mut trace) = cycle_trace.take() {
        trace.flush().map_err(|error| error.to_string())?;
    }
    if let Some(mut log) = pre_matchings.take() {
        log.flush().map_err(|error| error.to_string())?;
    }
    drop(writer);
    let _ = std::fs::remove_file(socket_path);

    let transactions = read32(&client, REG_TRANSACTION_COUNTER).map_err(|error| error.to_string())?;
    let errors = read32(&client, REG_ERROR_COUNTER).map_err(|error| error.to_string())?;
    println!("A72_BRIDGE reads={reads} writes={writes} accelerator_transactions={transactions} accelerator_errors={errors}");
    if let Some(model) = model {
        println!(
            "A72_BRIDGE_MODEL read_ns={} write_ns={} cycle_ns={} modeled_ns={:.0} idle_cycles={idle_cycles}",
            model.read_ns, model.write_ns, model.cycle_ns, cpu_ns
        );
    }
    drop(client);
    if errors != 0 {
        return Err(format!("accelerator error counter is {errors}"));
    }
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("microblossom_a72_mmio_bridge: {message}");
            ExitCode::FAILURE
        }
    }
}

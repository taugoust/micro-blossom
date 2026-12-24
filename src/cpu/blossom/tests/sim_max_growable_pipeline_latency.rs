//! The simulator must elaborate the same RTL as the image generator for a configuration with
//! `max_growable_pipeline_latency` 2. Both run from the same Scala jar and use the same timing
//! options; the generator run with latency 0 is the reference that the latency must change.

use micro_blossom::resources::MicroBlossomSingle;
use micro_blossom::simulation_tcp_client::{SimulationConfig, SimulationTcpClient};
use serde_json::json;

fn required(name: &str) -> String {
    std::env::var(name).unwrap_or_else(|_| panic!("{name} is required"))
}

// simulation-only `/* verilator public */` markers are not part of the generated design
fn normalized_rtl(text: &str) -> String {
    text.lines()
        .map(|line| match line.find(" /* verilator public") {
            Some(start) => match line[start..].find("*/") {
                Some(end) => format!("{}{}", &line[..start], line[start + end + 2..].trim_start()),
                None => line.to_string(),
            },
            None => line.to_string(),
        })
        .collect::<Vec<_>>()
        .join("\n")
}

fn find_file(root: &std::path::Path, name: &str) -> Option<std::path::PathBuf> {
    for entry in std::fs::read_dir(root).ok()? {
        let path = entry.ok()?.path();
        if path.is_dir() {
            if let Some(found) = find_file(&path, name) {
                return Some(found);
            }
        } else if path.file_name().is_some_and(|file| file == name) {
            return Some(path);
        }
    }
    None
}

fn generate_rtl(java: &str, jar: &str, graph: &str, latency: u32, out: &std::path::Path) -> String {
    std::fs::create_dir_all(out).unwrap();
    let status = std::process::Command::new(java)
        .args(["-Xmx4G", "-cp", jar, "microblossom.MicroBlossomBusGenerator", "--graph", graph, "--output-dir"])
        .arg(out)
        .args([
            "--bus-type",
            "Axi4",
            "--language-hdl",
            "verilog",
            "--base-address",
            "0",
            "--broadcast-delay",
            "0",
            "--convergecast-delay",
            "1",
            "--context-depth",
            "1",
            "--conflict-channels",
            "1",
            "--clock-divide-by",
            "2",
            "--max-growable-pipeline-latency",
        ])
        .arg(latency.to_string())
        .status()
        .unwrap();
    assert!(status.success(), "generator failed for latency {latency}");
    std::fs::read_to_string(out.join("MicroBlossomBus.v")).unwrap()
}

#[test]
fn simulator_elaborates_generator_rtl_for_latency_2() {
    let java = required("JAVA");
    let jar = required("MICROBLOSSOM_SCALA_JAR");
    let graph_path = required("MICROBLOSSOM_SIM_GRAPH");
    let work = std::path::PathBuf::from(required("MICROBLOSSOM_SIM_WORKDIR"));
    let graph: MicroBlossomSingle = serde_json::from_str(&std::fs::read_to_string(&graph_path).unwrap()).unwrap();

    let generated = generate_rtl(&java, &jar, &graph_path, 2, &work.join("generated-latency-2"));
    let baseline = generate_rtl(&java, &jar, &graph_path, 0, &work.join("generated-latency-0"));
    assert_ne!(
        normalized_rtl(&generated),
        normalized_rtl(&baseline),
        "latency 2 must change the generated RTL for this graph"
    );

    let sim_config: SimulationConfig = serde_json::from_value(json!({
        "with_waveform": false,
        "dump_debugger_files": false,
        "bus_type": "Axi4",
        "use_64_bus": true,
        "context_depth": 1,
        "broadcast_delay": 0,
        "convergecast_delay": 1,
        "conflict_channels": 1,
        "hard_code_weights": true,
        "support_add_defect_vertex": true,
        "support_offloading": false,
        "support_layer_fusion": false,
        "support_load_stall_emulator": false,
        "inject_registers": [],
        "clock_divide_by": 2.0,
        "max_growable_pipeline_latency": 2
    }))
    .unwrap();
    let name = format!("latency2-{}", std::process::id());
    let client = SimulationTcpClient::new("MicroBlossomHost", graph, name.clone(), sim_config).expect("simulator");
    let simulated_path = find_file(&work.join("simWorkspace/MicroBlossomHost").join(&name), "MicroBlossomBus.v")
        .expect("simulated MicroBlossomBus.v");
    let simulated = std::fs::read_to_string(&simulated_path).unwrap();
    drop(client);

    assert_eq!(
        normalized_rtl(&simulated),
        normalized_rtl(&generated),
        "simulated RTL differs from the generator at latency 2"
    );
    println!("SIM_MAX_GROWABLE_PIPELINE_LATENCY_RTL identical lines={}", simulated.lines().count());
}

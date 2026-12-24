// QShell service and route configuration for one MicroBlossom co-processor
// decoder, through QShell's resident control client.
//
// `configure` follows QShell's own control-plane driver
// (src/control_plane_driver.cpp: start_service, configure_scheduler,
// wait_for_healthy, install_route):
//   1. set the service unavailable; the binding must read back unavailable,
//      unquarantined and coupled
//   2. configure the scheduler policy; the policy must read back unchanged
//   3. set the service available; the binding must read back available
//   4. poll the binding until the service is healthy with its scheduler
//      configured
//   5. install the route; the returned route, the route read back and the
//      route binding (decoder endpoint, version, service generation) must match
//   6. read the service state and scheduler back once more
// Any mismatch removes the route (if installed) and sets the service
// unavailable before failing, so no traffic can use a half-configured route.
//
// `teardown` removes the route (absent is fine) and sets the service
// unavailable, with readback.
//
// The control plane is the device's resident control window, or with
// --mock-state FILE an in-process model of it whose state persists in FILE
// (device-free runs; the stand-in bridge enforces the same route from FILE).

#include <qshell/abi.hpp>
#include <qshell/control.hpp>
#include <qshell/qshell_abi_generated.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

namespace abi = ::qshell::abi;

constexpr std::uint8_t lifecycle_empty = 0;
constexpr std::uint8_t lifecycle_resetting = 2;
constexpr std::uint8_t lifecycle_healthy = 3;
constexpr std::uint8_t lifecycle_faulty = 5;

struct configuration {
  abi::install_route_body route;
  abi::service_scheduler_policy_body policy;
  std::size_t poll_limit = 1000;
};

bool same(const abi::install_route_body &a, const abi::install_route_body &b) {
  return a.capability_id == b.capability_id && a.context_id == b.context_id &&
         a.source_endpoint_id == b.source_endpoint_id &&
         a.decoder_endpoint_id == b.decoder_endpoint_id &&
         a.correction_endpoint_id == b.correction_endpoint_id &&
         a.syndrome_schema_id == b.syndrome_schema_id &&
         a.correction_schema_id == b.correction_schema_id &&
         a.initial_round_id == b.initial_round_id &&
         a.initial_route_version == b.initial_route_version &&
         a.output_window_rounds == b.output_window_rounds &&
         a.queue_limit_records == b.queue_limit_records;
}

bool same(const abi::service_scheduler_policy_body &a,
          const abi::service_scheduler_policy_body &b) {
  return a.endpoint_id == b.endpoint_id && a.mode == b.mode &&
         a.max_streams == b.max_streams &&
         a.max_records_per_stream == b.max_records_per_stream &&
         a.max_record_beats == b.max_record_beats &&
         a.service_interval_cycles == b.service_interval_cycles;
}

bool same(const abi::set_service_state_body &a,
          const abi::set_service_state_body &b) {
  return a.endpoint_id == b.endpoint_id && a.available == b.available &&
         a.quarantined == b.quarantined;
}

std::string describe(const abi::install_route_body &r) {
  std::ostringstream out;
  out << "capability=" << r.capability_id << " context=" << r.context_id
      << " source=" << r.source_endpoint_id
      << " decoder=" << r.decoder_endpoint_id
      << " correction=" << r.correction_endpoint_id << " syndrome_schema=0x"
      << std::hex << r.syndrome_schema_id << " correction_schema=0x"
      << r.correction_schema_id << std::dec
      << " initial_round=" << r.initial_round_id
      << " initial_version=" << r.initial_route_version
      << " output_window=" << r.output_window_rounds
      << " queue_limit=" << r.queue_limit_records;
  return out.str();
}

std::string describe(const abi::service_scheduler_policy_body &p) {
  std::ostringstream out;
  out << "endpoint=" << p.endpoint_id
      << " mode=" << static_cast<unsigned>(p.mode)
      << " max_streams=" << p.max_streams
      << " max_records_per_stream=" << p.max_records_per_stream
      << " max_record_beats=" << p.max_record_beats
      << " service_interval_cycles=" << p.service_interval_cycles;
  return out.str();
}

std::string describe(const ::qshell::service_binding &b) {
  std::ostringstream out;
  out << "endpoint=" << b.endpoint_id << " generation=" << b.service_generation
      << " slot=" << b.physical_slot
      << " lifecycle=" << static_cast<unsigned>(b.lifecycle)
      << " available=" << b.available << " quarantined=" << b.quarantined
      << " scheduler_configured=" << b.scheduler_configured
      << " decoupled=" << b.decoupled;
  return out.str();
}

class mismatch : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

void require(bool condition, const std::string &what) {
  if (!condition) {
    throw mismatch(what);
  }
}

// ------------------------------------------------------------ device-free model
// The resident control mailbox (control.hpp control_register) in front of a
// small model of QShell's service and route tables. Its state is kept as
// key=value lines so the stand-in bridge can enforce the configured route.
class mock_control_io final : public ::qshell::control_io {
public:
  struct service {
    bool valid = false;
    std::uint32_t endpoint = 0;
    std::uint32_t generation = 0;
    bool available = false;
    bool quarantined = false;
    std::uint8_t lifecycle = lifecycle_empty;
    std::uint32_t pending_healthy_polls = 0;
    std::optional<abi::service_scheduler_policy_body> scheduler;
  };

  std::string fault;  // injected disagreement, see the --mock-fault help
  service slot;
  std::optional<abi::install_route_body> route;
  std::uint32_t route_generation = 0;
  std::uint32_t next_generation = 1;
  std::uint32_t expected_round = 0;
  std::uint64_t commands = 0;

  void load(const std::string &path) {
    std::ifstream in(path);
    if (!in) {
      return;  // a fresh control plane after programming
    }
    std::map<std::string, std::uint64_t> v;
    std::string line;
    while (std::getline(in, line)) {
      const auto eq = line.find('=');
      if (eq != std::string::npos) {
        v[line.substr(0, eq)] = std::stoull(line.substr(eq + 1));
      }
    }
    const auto get = [&](const char *k) { return v.count(k) ? v.at(k) : 0; };
    const auto u32 = [&](const char *k) {
      return static_cast<std::uint32_t>(get(k));
    };
    next_generation = std::max<std::uint32_t>(1, u32("next_generation"));
    slot.valid = get("service_valid") != 0;
    slot.endpoint = u32("service_endpoint");
    slot.generation = u32("service_generation");
    slot.available = get("service_available") != 0;
    slot.quarantined = get("service_quarantined") != 0;
    slot.lifecycle = static_cast<std::uint8_t>(get("service_lifecycle"));
    if (get("scheduler_configured") != 0) {
      slot.scheduler = abi::service_scheduler_policy_body{
          slot.endpoint,
          static_cast<abi::scheduler_mode>(get("scheduler_mode")),
          u32("scheduler_max_streams"),
          u32("scheduler_max_records_per_stream"),
          u32("scheduler_max_record_beats"),
          u32("scheduler_service_interval_cycles")};
    }
    if (get("route_valid") != 0) {
      route = abi::install_route_body{
          u32("route_capability"),      u32("route_context"),
          u32("route_source"),          u32("route_decoder"),
          u32("route_correction"),      u32("route_syndrome_schema"),
          u32("route_correction_schema"), u32("route_initial_round"),
          u32("route_initial_version"), u32("route_output_window"),
          u32("route_queue_limit")};
      route_generation = u32("route_service_generation");
      expected_round = u32("route_expected_round");
    }
  }

  void save(const std::string &path) const {
    const auto temporary = path + ".tmp";
    {
      std::ofstream out(temporary, std::ios::trunc);
      const auto put = [&](const char *k, std::uint64_t value) {
        out << k << '=' << value << '\n';
      };
      put("next_generation", next_generation);
      put("service_valid", slot.valid);
      put("service_endpoint", slot.endpoint);
      put("service_generation", slot.generation);
      put("service_available", slot.available);
      put("service_quarantined", slot.quarantined);
      put("service_lifecycle", slot.lifecycle);
      put("scheduler_configured", slot.scheduler.has_value());
      if (slot.scheduler) {
        put("scheduler_mode", static_cast<unsigned>(slot.scheduler->mode));
        put("scheduler_max_streams", slot.scheduler->max_streams);
        put("scheduler_max_records_per_stream",
            slot.scheduler->max_records_per_stream);
        put("scheduler_max_record_beats", slot.scheduler->max_record_beats);
        put("scheduler_service_interval_cycles",
            slot.scheduler->service_interval_cycles);
      }
      put("route_valid", route.has_value());
      if (route) {
        put("route_capability", route->capability_id);
        put("route_context", route->context_id);
        put("route_source", route->source_endpoint_id);
        put("route_decoder", route->decoder_endpoint_id);
        put("route_correction", route->correction_endpoint_id);
        put("route_syndrome_schema", route->syndrome_schema_id);
        put("route_correction_schema", route->correction_schema_id);
        put("route_initial_round", route->initial_round_id);
        put("route_initial_version", route->initial_route_version);
        put("route_output_window", route->output_window_rounds);
        put("route_queue_limit", route->queue_limit_records);
        put("route_service_generation", route_generation);
        put("route_expected_round", expected_round);
      }
      if (!out) {
        throw std::runtime_error("cannot write the control-plane model state");
      }
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0) {
      throw std::runtime_error("cannot replace the control-plane model state");
    }
  }

  void transact(std::vector<::qshell::control_transfer> &transfers) override {
    for (auto &transfer : transfers) {
      if (transfer.kind == ::qshell::control_transfer_kind::read) {
        transfer.value = read(transfer.offset);
      } else {
        write(transfer.offset, transfer.value);
      }
    }
  }

private:
  std::array<std::uint8_t, ::qshell::control_command_bytes> command_{};
  std::array<std::uint8_t, ::qshell::control_response_bytes> response_{};
  std::uint16_t response_result_ = 0;
  std::uint16_t response_bytes_ = 0;
  std::uint32_t response_request_id_ = 0;
  std::uint8_t state_ = 0;

  std::uint64_t read(std::uint32_t offset) const {
    namespace reg = ::qshell::control_register;
    if (offset == reg::magic) {
      return ::qshell::control_magic;
    }
    if (offset == reg::version) {
      return (std::uint64_t{::qshell::control_response_bytes} << 32) |
             (std::uint64_t{::qshell::control_command_bytes} << 16) |
             ::qshell::control_abi_version;
    }
    if (offset == reg::status) {
      return state_ | (state_ == 2 ? (1ull << 2) : 0);
    }
    if (offset == reg::response_info) {
      return (std::uint64_t{response_request_id_} << 32) |
             (std::uint64_t{response_bytes_} << 16) | response_result_;
    }
    if (offset >= reg::response_base &&
        offset < reg::response_base + ::qshell::control_response_bytes) {
      std::uint64_t value = 0;
      for (std::size_t i = 0; i < 8; ++i) {
        value |= std::uint64_t{response_.at(offset - reg::response_base + i)}
                 << (8 * i);
      }
      return value;
    }
    throw std::runtime_error("model read from an unmapped control register");
  }

  void write(std::uint32_t offset, std::uint64_t value) {
    namespace reg = ::qshell::control_register;
    if (offset >= reg::command_base &&
        offset < reg::command_base + ::qshell::control_command_bytes) {
      for (std::size_t i = 0; i < 8; ++i) {
        command_.at(offset - reg::command_base + i) =
            static_cast<std::uint8_t>(value >> (8 * i));
      }
      return;
    }
    if (offset == reg::doorbell) {
      execute(static_cast<std::size_t>(value & 0xffffu));
      return;
    }
    if (offset == reg::acknowledge) {
      if (state_ != 2 || static_cast<std::uint32_t>(value) != response_request_id_) {
        throw std::runtime_error("model acknowledgement mismatch");
      }
      state_ = 0;
      response_.fill(0);
      return;
    }
    throw std::runtime_error("model write to an unmapped control register");
  }

  static std::uint32_t id_of(const std::vector<std::uint8_t> &body) {
    if (body.size() != 4) {
      throw abi::codec_error("identifier request has the wrong size");
    }
    return std::uint32_t{body[0]} | std::uint32_t{body[1]} << 8 |
           std::uint32_t{body[2]} << 16 | std::uint32_t{body[3]} << 24;
  }

  static void put32(std::vector<std::uint8_t> &bytes, std::size_t offset,
                    std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i) {
      bytes.at(offset + i) = static_cast<std::uint8_t>(value >> (8 * i));
    }
  }

  void respond(const abi::control_header &request,
               ::qshell::control_result result,
               const std::vector<std::uint8_t> &body) {
    abi::control_header header;
    header.opcode = request.opcode;
    header.flags = abi::control_flag_response;
    header.request_id = request.request_id;
    header.body_version = 1;
    header.body_bytes = static_cast<std::uint16_t>(body.size());
    const auto payload = abi::encode_control_payload(header, body);
    response_.fill(0);
    std::copy(payload.begin(), payload.end(), response_.begin());
    response_result_ = static_cast<std::uint16_t>(result);
    response_bytes_ = static_cast<std::uint16_t>(payload.size());
    response_request_id_ = request.request_id;
    state_ = 2;
  }

  void execute(std::size_t size) {
    ++commands;
    const std::vector<std::uint8_t> payload(command_.begin(),
                                            command_.begin() + size);
    const auto header = abi::decode_control_header(payload);
    const std::vector<std::uint8_t> body(
        payload.begin() + abi::control_header_bytes, payload.end());
    using op = abi::control_opcode;
    using res = ::qshell::control_result;
    const auto service_matches = [&](std::uint32_t endpoint) {
      return slot.valid && slot.endpoint == endpoint;
    };
    switch (header.opcode) {
    case op::set_service_state: {
      auto state = abi::decode_set_service_state_body(body);
      if (!slot.valid || slot.endpoint != state.endpoint_id) {
        slot = service{};
        slot.valid = true;
        slot.endpoint = state.endpoint_id;
        slot.generation = next_generation++;
      }
      slot.available = state.available;
      slot.quarantined = state.quarantined;
      if (state.quarantined) {
        slot.lifecycle = lifecycle_faulty;
      } else if (!state.available) {
        slot.lifecycle = lifecycle_empty;
      } else {
        slot.lifecycle = lifecycle_resetting;
        slot.pending_healthy_polls = fault == "service-unhealthy" ? ~0u : 2;
      }
      if (fault == "service-readback" && state.available) {
        state.quarantined = true;
        state.available = false;
      }
      respond(header, res::success, abi::encode_set_service_state_body(state));
      return;
    }
    case op::read_service_state: {
      const auto endpoint = id_of(body);
      if (!service_matches(endpoint)) {
        respond(header, res::not_found, {});
        return;
      }
      respond(header, res::success,
              abi::encode_set_service_state_body(
                  {slot.endpoint, slot.available, slot.quarantined}));
      return;
    }
    case op::configure_service_scheduler: {
      auto policy = abi::decode_service_scheduler_policy_body(body);
      if (!service_matches(policy.endpoint_id)) {
        respond(header, res::not_found, {});
        return;
      }
      slot.scheduler = policy;
      if (fault == "scheduler-readback") {
        policy.max_record_beats += 1;
      }
      respond(header, res::success,
              abi::encode_service_scheduler_policy_body(policy));
      return;
    }
    case op::read_service_scheduler: {
      const auto endpoint = id_of(body);
      if (!service_matches(endpoint) || !slot.scheduler) {
        respond(header, res::not_found, {});
        return;
      }
      respond(header, res::success,
              abi::encode_service_scheduler_policy_body(*slot.scheduler));
      return;
    }
    case op::read_service_binding: {
      const auto endpoint = id_of(body);
      if (!service_matches(endpoint)) {
        respond(header, res::not_found, {});
        return;
      }
      if (slot.lifecycle == lifecycle_resetting && slot.pending_healthy_polls != ~0u) {
        if (slot.pending_healthy_polls == 0) {
          slot.lifecycle = lifecycle_healthy;
        } else {
          --slot.pending_healthy_polls;
        }
      }
      std::vector<std::uint8_t> out(abi::service_binding_bytes, 0);
      put32(out, abi::service_binding_offset::endpoint_id, slot.endpoint);
      put32(out, abi::service_binding_offset::service_generation,
            slot.generation);
      out[abi::service_binding_offset::lifecycle] = slot.lifecycle;
      out[abi::service_binding_offset::available] = slot.available;
      out[abi::service_binding_offset::quarantined] = slot.quarantined;
      out[abi::service_binding_offset::scheduler_configured] =
          slot.scheduler.has_value();
      respond(header, res::success, out);
      return;
    }
    case op::install_route: {
      auto requested = abi::decode_install_route_body(body);
      if (requested.capability_id == 0 || requested.source_endpoint_id == 0 ||
          requested.decoder_endpoint_id == 0 ||
          requested.correction_endpoint_id == 0 ||
          requested.syndrome_schema_id == 0 ||
          requested.correction_schema_id == 0 ||
          requested.initial_route_version == 0 ||
          requested.queue_limit_records == 0) {
        respond(header, res::invalid_body, {});
        return;
      }
      if (!service_matches(requested.decoder_endpoint_id) || !slot.available) {
        respond(header, res::conflict, {});
        return;
      }
      route = requested;
      route_generation = slot.generation;
      expected_round = requested.initial_round_id;
      if (fault == "route-readback") {
        requested.context_id += 1;
      }
      respond(header, res::success, abi::encode_install_route_body(requested));
      return;
    }
    case op::read_route: {
      const auto capability = id_of(body);
      if (!route || route->capability_id != capability) {
        respond(header, res::not_found, {});
        return;
      }
      respond(header, res::success, abi::encode_install_route_body(*route));
      return;
    }
    case op::read_route_binding: {
      const auto capability = id_of(body);
      if (!route || route->capability_id != capability) {
        respond(header, res::not_found, {});
        return;
      }
      std::vector<std::uint8_t> out(abi::route_binding_bytes, 0);
      put32(out, abi::route_binding_offset::capability_id, capability);
      put32(out, abi::route_binding_offset::active_endpoint_id,
            route->decoder_endpoint_id);
      put32(out, abi::route_binding_offset::active_route_version,
            route->initial_route_version);
      put32(out, abi::route_binding_offset::active_service_generation,
            route_generation + (fault == "binding-generation" ? 1 : 0));
      respond(header, res::success, out);
      return;
    }
    case op::remove_route: {
      const auto removed = abi::decode_remove_route_body(body);
      if (!route || route->capability_id != removed.capability_id) {
        respond(header, res::not_found, {});
        return;
      }
      route.reset();
      respond(header, res::success, {});
      return;
    }
    default:
      respond(header, res::unsupported, {});
      return;
    }
  }
};

// ------------------------------------------------------------ the sequence
void say(std::ostream &out, const std::string &line) { out << line << '\n'; }

void rollback(::qshell::control_client &client, const configuration &config,
              bool route_may_exist, std::ostream &out) {
  if (route_may_exist) {
    try {
      client.remove_route(config.route.capability_id);
      say(out, "ROUTE_CONFIG_ROLLBACK route removed");
    } catch (const std::exception &error) {
      say(out, std::string("ROUTE_CONFIG_ROLLBACK route removal: ") + error.what());
    }
  }
  try {
    const auto state = client.set_service_state(
        {config.route.decoder_endpoint_id, false, false});
    say(out, std::string("ROUTE_CONFIG_ROLLBACK service unavailable=") +
                 (!state.available ? "1" : "0"));
  } catch (const std::exception &error) {
    say(out, std::string("ROUTE_CONFIG_ROLLBACK service: ") + error.what());
  }
}

int configure(::qshell::control_client &client, const configuration &config,
              std::ostream &out) {
  const auto endpoint = config.route.decoder_endpoint_id;
  bool route_may_exist = false;
  try {
    require(config.policy.endpoint_id == endpoint,
            "scheduler endpoint differs from the decoder endpoint");
    // 1. unavailable, coupled (control_plane_driver::start_service)
    const abi::set_service_state_body unavailable{endpoint, false, false};
    require(same(client.set_service_state(unavailable), unavailable),
            "unavailable service state readback");
    const auto stopped = client.read_service_binding(endpoint);
    say(out, "ROUTE_CONFIG_SERVICE_STOPPED " + describe(stopped));
    require(stopped.endpoint_id == endpoint && !stopped.available &&
                !stopped.quarantined && !stopped.decoupled &&
                stopped.service_generation != 0,
            "service did not bind unavailable and coupled");
    // 2. scheduler (configure_scheduler)
    const auto configured = client.configure_service_scheduler(config.policy);
    say(out, "ROUTE_CONFIG_SCHEDULER " + describe(configured));
    require(same(configured, config.policy), "scheduler policy readback");
    // 3. available
    const abi::set_service_state_body available{endpoint, true, false};
    require(same(client.set_service_state(available), available),
            "available service state readback");
    const auto transitioned = client.read_service_binding(endpoint);
    require(transitioned.endpoint_id == endpoint &&
                transitioned.physical_slot == stopped.physical_slot &&
                transitioned.service_generation != 0 && transitioned.available &&
                !transitioned.quarantined && !transitioned.decoupled,
            "available service transition readback");
    // 4. healthy (wait_for_healthy)
    std::optional<::qshell::service_binding> healthy;
    for (std::size_t poll = 0; poll < config.poll_limit && !healthy; ++poll) {
      const auto binding = client.read_service_binding(endpoint);
      require(binding.endpoint_id == endpoint &&
                  binding.service_generation == transitioned.service_generation,
              "service identity changed while becoming healthy");
      require(!binding.quarantined && !binding.decoupled &&
                  binding.lifecycle != lifecycle_faulty,
              "service faulted while becoming healthy");
      if (binding.available && binding.lifecycle == lifecycle_healthy) {
        healthy = binding;
      }
    }
    require(healthy.has_value(), "service did not become healthy within the poll bound");
    require(healthy->scheduler_configured, "healthy service lacks its scheduler");
    say(out, "ROUTE_CONFIG_SERVICE " + describe(*healthy));
    // 5. route (install_route)
    route_may_exist = true;
    const auto installed = client.install_route(config.route);
    say(out, "ROUTE_CONFIG_ROUTE " + describe(installed));
    require(same(installed, config.route), "installed route readback");
    require(same(client.read_route(config.route.capability_id), config.route),
            "route read back");
    const auto binding = client.read_route_binding(config.route.capability_id);
    require(binding.capability_id == config.route.capability_id &&
                binding.active_endpoint_id == endpoint &&
                binding.active_route_version == config.route.initial_route_version &&
                binding.active_service_generation == healthy->service_generation &&
                !binding.pending_valid && !binding.fallback_valid,
            "route binding (decoder, version, service generation)");
    // 6. final readback of the service state and scheduler
    require(same(client.read_service_state(endpoint), available),
            "service state read back");
    require(same(client.read_service_scheduler(endpoint), config.policy),
            "scheduler read back");
    out << "MICROBLOSSOM_QSHELL_ROUTE_CONFIG_PASS " << describe(config.route)
        << " service_generation=" << healthy->service_generation << ' '
        << describe(config.policy) << '\n';
    return 0;
  } catch (const std::exception &error) {
    say(out, std::string("MICROBLOSSOM_QSHELL_ROUTE_CONFIG_FAIL ") + error.what());
    rollback(client, config, route_may_exist, out);
    return 1;
  }
}

int teardown(::qshell::control_client &client, const configuration &config,
             std::ostream &out) {
  const auto endpoint = config.route.decoder_endpoint_id;
  bool ok = true;
  try {
    client.remove_route(config.route.capability_id);
    say(out, "ROUTE_TEARDOWN route removed");
  } catch (const ::qshell::control_error &error) {
    if (error.result() != ::qshell::control_result::not_found) {
      say(out, std::string("ROUTE_TEARDOWN route removal failed: ") + error.what());
      ok = false;
    } else {
      say(out, "ROUTE_TEARDOWN route absent");
    }
  } catch (const std::exception &error) {
    say(out, std::string("ROUTE_TEARDOWN route removal failed: ") + error.what());
    ok = false;
  }
  try {
    const abi::set_service_state_body unavailable{endpoint, false, false};
    const auto committed = client.set_service_state(unavailable);
    const auto binding = client.read_service_binding(endpoint);
    say(out, "ROUTE_TEARDOWN service " + describe(binding));
    ok = ok && same(committed, unavailable) && !binding.available;
  } catch (const std::exception &error) {
    say(out, std::string("ROUTE_TEARDOWN service failed: ") + error.what());
    ok = false;
  }
  say(out, ok ? "MICROBLOSSOM_QSHELL_ROUTE_TEARDOWN_PASS"
              : "MICROBLOSSOM_QSHELL_ROUTE_TEARDOWN_FAIL");
  return ok ? 0 : 1;
}

// ------------------------------------------------------------ self-test
bool self_test() {
  configuration config;
  config.route = {1, 1, 1, 1, 1, 0x00020003U, 0x00020004U, 1, 1, 0, 4};
  config.policy = {1, abi::scheduler_mode::exclusive, 1, 4, 13, 3330000};
  config.poll_limit = 16;
  const auto run = [&](const std::string &fault, auto operation,
                       mock_control_io &model) {
    model.fault = fault;
    ::qshell::control_client client(model, std::chrono::milliseconds(100));
    std::ostringstream out;
    const int rc = operation(client, config, out);
    return std::make_pair(rc, out.str());
  };
  const auto configure_op = [](auto &c, const auto &k, auto &o) {
    return configure(c, k, o);
  };
  const auto teardown_op = [](auto &c, const auto &k, auto &o) {
    return teardown(c, k, o);
  };

  mock_control_io model;
  const auto [rc, text] = run("", configure_op, model);
  if (rc != 0 || text.find("MICROBLOSSOM_QSHELL_ROUTE_CONFIG_PASS") == std::string::npos ||
      !model.route || !same(*model.route, config.route) || !model.slot.available ||
      model.slot.lifecycle != lifecycle_healthy || !model.slot.scheduler ||
      !same(*model.slot.scheduler, config.policy) || model.expected_round != 1) {
    return false;
  }
  // State survives a save/load cycle unchanged.
  const auto path = std::string("microblossom-route-config-self-test-") +
                    std::to_string(getpid()) + ".state";
  model.save(path);
  mock_control_io reloaded;
  reloaded.load(path);
  std::remove(path.c_str());
  if (!reloaded.route || !same(*reloaded.route, config.route) ||
      reloaded.slot.generation != model.slot.generation ||
      !reloaded.slot.scheduler || !same(*reloaded.slot.scheduler, config.policy)) {
    return false;
  }
  // Teardown removes the route and leaves the service unavailable; a second
  // teardown (route absent) still passes.
  if (run("", teardown_op, model).first != 0 || model.route || model.slot.available ||
      run("", teardown_op, model).first != 0) {
    return false;
  }
  // Every injected disagreement fails before traffic and rolls back.
  for (const std::string fault : {"service-readback", "scheduler-readback",
                                  "service-unhealthy", "route-readback",
                                  "binding-generation"}) {
    mock_control_io faulty;
    const auto [fault_rc, fault_text] = run(fault, configure_op, faulty);
    if (fault_rc == 0 ||
        fault_text.find("MICROBLOSSOM_QSHELL_ROUTE_CONFIG_FAIL") == std::string::npos ||
        faulty.route || faulty.slot.available) {
      return false;
    }
  }
  // A scheduler for another endpoint is refused without touching the model.
  configuration wrong = config;
  wrong.policy.endpoint_id = 2;
  mock_control_io untouched;
  ::qshell::control_client client(untouched, std::chrono::milliseconds(100));
  std::ostringstream ignored;
  if (configure(client, wrong, ignored) == 0 || untouched.route) {
    return false;
  }
  std::cout << "MICROBLOSSOM_QSHELL_ROUTE_CONFIG_SELFTEST_PASS sequence=qshell-control-plane-driver"
               " readback=exact faults=5 rollback=1 teardown=1\n";
  return true;
}

std::uint32_t number(const std::string &text) {
  std::size_t used = 0;
  const auto value = std::stoull(text, &used, 0);
  if (used != text.size() || value > 0xffffffffull) {
    throw std::invalid_argument("not a 32-bit number: " + text);
  }
  return static_cast<std::uint32_t>(value);
}

void usage(const char *program) {
  std::cerr
      << "usage: " << program << " --self-test\n"
      << "       " << program
      << " configure|teardown --endpoint E --capability C --context X"
         " --source S --correction K --syndrome-schema N --correction-schema N"
         " --initial-round R --route-version V --output-window W --queue-limit Q"
         " --max-streams N --max-records-per-stream N --max-record-beats N"
         " --service-interval-cycles N [--device D] [--timeout-ms MS]"
         " [--poll-limit N] [--mock-state FILE [--mock-fault F]]\n"
         "  --mock-fault: service-readback scheduler-readback service-unhealthy"
         " route-readback binding-generation\n";
}

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string(argv[1]) == "--self-test") {
    try {
      return self_test() ? 0 : 1;
    } catch (const std::exception &error) {
      std::cerr << "self-test: " << error.what() << '\n';
      return 1;
    }
  }
  if (argc < 2) {
    usage(argv[0]);
    return 2;
  }
  const std::string operation = argv[1];
  if (operation != "configure" && operation != "teardown") {
    usage(argv[0]);
    return 2;
  }
  std::map<std::string, std::string> options;
  for (int index = 2; index < argc; ++index) {
    const std::string key = argv[index];
    if (key.rfind("--", 0) != 0 || index + 1 >= argc) {
      usage(argv[0]);
      return 2;
    }
    options[key.substr(2)] = argv[++index];
  }
  try {
    const auto need = [&](const char *key) {
      const auto found = options.find(key);
      if (found == options.end()) {
        throw std::invalid_argument(std::string("missing --") + key);
      }
      return number(found->second);
    };
    const auto optional = [&](const char *key, std::uint32_t fallback) {
      const auto found = options.find(key);
      return found == options.end() ? fallback : number(found->second);
    };
    configuration config;
    config.route = {need("capability"),      need("context"),
                    need("source"),          need("endpoint"),
                    need("correction"),      need("syndrome-schema"),
                    need("correction-schema"), need("initial-round"),
                    need("route-version"),   need("output-window"),
                    need("queue-limit")};
    config.policy = {need("endpoint"),
                     abi::scheduler_mode::exclusive,
                     need("max-streams"),
                     need("max-records-per-stream"),
                     need("max-record-beats"),
                     need("service-interval-cycles")};
    config.poll_limit = optional("poll-limit", 1000);
    const auto timeout = std::chrono::milliseconds(optional("timeout-ms", 2000));
    const auto mock_state = options.count("mock-state") ? options.at("mock-state") : "";
    std::unique_ptr<::qshell::control_io> io;
    mock_control_io *model = nullptr;
    if (!mock_state.empty()) {
      auto owned = std::make_unique<mock_control_io>();
      owned->load(mock_state);
      owned->fault = options.count("mock-fault") ? options.at("mock-fault") : "";
      model = owned.get();
      io = std::move(owned);
    } else {
      if (options.count("mock-fault")) {
        throw std::invalid_argument("--mock-fault needs --mock-state");
      }
      io = std::make_unique<::qshell::coyote_control_io>(optional("device", 0));
    }
    ::qshell::control_client client(*io, timeout);
    const auto rc = operation == "configure" ? configure(client, config, std::cout)
                                             : teardown(client, config, std::cout);
    if (model != nullptr) {
      model->save(mock_state);
    }
    return rc;
  } catch (const std::exception &error) {
    std::cout << "MICROBLOSSOM_QSHELL_ROUTE_CONFIG_FAIL " << error.what() << '\n';
    return 1;
  }
}

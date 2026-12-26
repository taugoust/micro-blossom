#include <coyote/cRequestWindow.hpp>
#include <coyote/cResidentServiceControl.hpp>
#include <coyote/cThread.hpp>
#include <qshell/qshell_abi_generated.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

// MicroBlossom-owned decode-result schema (src/qshell/host/microblossom_schema.py
// SCHEMA_DECODE_RESULT). The QShell host header does not generate it.
constexpr std::uint32_t schema_microblossom_decode_result = 0x00020004U;

constexpr std::uint8_t request_write = 1;
constexpr std::uint8_t request_read = 2;
constexpr std::size_t beat_bytes = ::qshell::abi::beat_bytes;
constexpr std::size_t header_bytes = ::qshell::abi::header_bytes;
constexpr std::size_t packet_storage_bytes = 4096;
constexpr std::size_t max_packet_beats = packet_storage_bytes / beat_bytes;
constexpr std::size_t mbq_payload_bytes = 64;
constexpr std::size_t default_response_bytes = header_bytes + mbq_payload_bytes;
// Opt-in host request window (MICROBLOSSOM_REQUEST_WINDOW=1): a request of up to one window
// is posted to the R5 provider instead of one H2C read. The provider's feature word (0x158)
// sits at 0x2000 in the resident-service aperture; bit 4 is the request window.
constexpr std::size_t request_window_max_bytes = 1024;
constexpr std::uint32_t request_window_stream = 1;
constexpr std::uint64_t provider_features_offset = 0x2000 + 0x158;
constexpr std::uint64_t provider_feature_request_window = std::uint64_t{1} << 4;

static_assert(beat_bytes == 64);
static_assert(packet_storage_bytes == max_packet_beats * beat_bytes);

struct packet_shape {
  std::size_t bytes;
  std::size_t beats;
  std::size_t final_bytes;
};

std::uint16_t load_u16(const std::uint8_t *bytes) {
  std::uint16_t value = 0;
  std::memcpy(&value, bytes, sizeof(value));
  return value;
}

std::uint32_t load_u32(const std::uint8_t *bytes) {
  std::uint32_t value = 0;
  std::memcpy(&value, bytes, sizeof(value));
  return value;
}

std::uint64_t load_u64(std::istream &stream) {
  std::array<std::uint8_t, 8> bytes{};
  stream.read(reinterpret_cast<char *>(bytes.data()), bytes.size());
  std::uint64_t value = 0;
  std::memcpy(&value, bytes.data(), sizeof(value));
  return value;
}

void store_u16(std::uint8_t *bytes, std::uint16_t value) {
  std::memcpy(bytes, &value, sizeof(value));
}

void store_u32(std::uint8_t *bytes, std::uint32_t value) {
  std::memcpy(bytes, &value, sizeof(value));
}

void store_u64(std::ostream &stream, std::uint64_t value) {
  std::array<std::uint8_t, 8> bytes{};
  std::memcpy(bytes.data(), &value, sizeof(value));
  stream.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

std::uint64_t low_keep(std::size_t bytes) {
  return bytes == beat_bytes ? std::numeric_limits<std::uint64_t>::max()
                             : (std::uint64_t{1} << bytes) - 1;
}

std::size_t valid_bytes(std::uint64_t keep) {
  if (keep == std::numeric_limits<std::uint64_t>::max()) {
    return beat_bytes;
  }
  std::size_t count = 0;
  while ((keep & 1U) != 0) {
    ++count;
    keep >>= 1U;
  }
  if (keep != 0 || count == 0) {
    throw std::runtime_error("keep must be one non-empty contiguous low-lane mask");
  }
  return count;
}

// Diagnostic record log: when a path is given, append the accepted response record
// as one lowercase hex line. Nothing is written otherwise, and a failed write
// fails the response (the bridge poisons itself), so an unlogged record is never
// delivered.
void append_accepted_record(const std::uint8_t *record, std::size_t bytes,
                            const std::string &path) {
  if (path.empty()) {
    return;
  }
  std::ofstream log(path, std::ios::app);
  if (!log) {
    throw std::runtime_error("cannot open MICROBLOSSOM_RESPONSE_LOG");
  }
  static constexpr char digits[] = "0123456789abcdef";
  for (std::size_t index = 0; index < bytes; ++index) {
    log << digits[record[index] >> 4U] << digits[record[index] & 0xFU];
  }
  log << '\n';
  if (!log) {
    throw std::runtime_error("cannot write MICROBLOSSOM_RESPONSE_LOG");
  }
}

packet_shape shape_for_bytes(std::size_t bytes) {
  if (bytes <= header_bytes || bytes > packet_storage_bytes) {
    throw std::runtime_error("QShell packet exceeds the 4096-byte provider store");
  }
  const auto beats = (bytes + beat_bytes - 1) / beat_bytes;
  if (beats == 0 || beats > max_packet_beats) {
    throw std::runtime_error("QShell packet exceeds the 64-beat provider bound");
  }
  return {.bytes = bytes,
          .beats = beats,
          .final_bytes = bytes - (beats - 1) * beat_bytes};
}

packet_shape shape_from_header(const std::uint8_t *first,
                               std::size_t first_valid_bytes) {
  if (first_valid_bytes < header_bytes ||
      load_u32(first + ::qshell::abi::offset::magic) != ::qshell::abi::magic ||
      first[::qshell::abi::offset::abi_version] != ::qshell::abi::version ||
      load_u16(first + ::qshell::abi::offset::header_bytes) != header_bytes ||
      load_u16(first + ::qshell::abi::offset::reserved) != 0) {
    throw std::runtime_error("invalid current-QSH2 header");
  }
  const auto payload_bytes =
      load_u32(first + ::qshell::abi::offset::payload_bytes);
  if (payload_bytes > packet_storage_bytes - header_bytes) {
    throw std::runtime_error("QShell payload exceeds the provider packet store");
  }
  return shape_for_bytes(header_bytes + payload_bytes);
}

bool same_shape(const packet_shape &left, const packet_shape &right) {
  return left.bytes == right.bytes && left.beats == right.beats &&
         left.final_bytes == right.final_bytes;
}

packet_shape accepted_response_shape(const std::uint8_t *first,
                                     const packet_shape &normal) {
  const auto actual = shape_from_header(first, beat_bytes);
  const auto record_class = first[::qshell::abi::offset::record_class];
  if (record_class ==
          static_cast<std::uint8_t>(::qshell::abi::record_class::correction) &&
      same_shape(actual, normal)) {
    return actual;
  }
  throw std::runtime_error(
      "production bridge accepts only the fixed-length correction response");
}

template <typename Submit, typename AwaitCompletion>
packet_shape receive_fixed_response(std::uint8_t *staging,
                                    const packet_shape &normal, Submit submit,
                                    AwaitCompletion await_completion) {
  submit(staging, normal.bytes);
  await_completion();
  return accepted_response_shape(staging, normal);
}

class packet_assembler {
public:
  std::optional<std::vector<std::uint8_t>>
  push(const std::array<std::uint8_t, beat_bytes> &data, std::uint64_t keep,
       bool last) {
    if (poisoned_) {
      throw std::runtime_error(
          "QShell request assembler is poisoned; reconnect required");
    }
    ++beats_;
    if (beats_ > max_packet_beats) {
      poison("QShell request exceeded the 64-beat provider bound");
    }
    if (discarding_) {
      if (last) {
        const auto message = discard_error_;
        reset_record();
        throw std::runtime_error(message);
      }
      if (beats_ == max_packet_beats) {
        poison("malformed QShell request has no bounded tlast");
      }
      return std::nullopt;
    }

    std::size_t bytes = 0;
    try {
      bytes = valid_bytes(keep);
      if (!shape_valid_) {
        shape_ = shape_from_header(data.data(), bytes);
        shape_valid_ = true;
      }
    } catch (const std::runtime_error &error) {
      return reject(error.what(), last);
    }

    if (beats_ > shape_.beats) {
      return reject("QShell request exceeds its declared length", last);
    }
    const bool final = beats_ == shape_.beats;
    const auto expected_bytes = final ? shape_.final_bytes : beat_bytes;
    if (bytes != expected_bytes) {
      return reject("QShell request beat boundary mismatch", last);
    }
    if (last != final) {
      if (final) {
        poison("QShell request omitted its declared tlast");
      }
      return reject("QShell request beat boundary mismatch", last);
    }

    record_.insert(record_.end(), data.begin(), data.begin() + bytes);
    if (!final) {
      return std::nullopt;
    }
    if (record_.size() != shape_.bytes) {
      poison("QShell request ended before its declared length");
    }
    auto result = record_;
    reset_record();
    return result;
  }

  bool poisoned() const { return poisoned_; }
  bool empty() const { return record_.empty() && !shape_valid_ && beats_ == 0; }

private:
  packet_shape shape_{};
  std::size_t beats_ = 0;
  std::vector<std::uint8_t> record_;
  bool shape_valid_ = false;
  bool discarding_ = false;
  bool poisoned_ = false;
  std::string discard_error_;

  void reset_record() {
    shape_ = {};
    beats_ = 0;
    record_.clear();
    shape_valid_ = false;
    discarding_ = false;
    discard_error_.clear();
  }

  [[noreturn]] void poison(const std::string &message) {
    reset_record();
    poisoned_ = true;
    throw std::runtime_error(message + "; reconnect required");
  }

  std::optional<std::vector<std::uint8_t>> reject(const std::string &message,
                                                   bool last) {
    shape_ = {};
    shape_valid_ = false;
    record_.clear();
    if (last) {
      reset_record();
      throw std::runtime_error(message);
    }
    if (beats_ >= max_packet_beats) {
      poison("malformed QShell request exceeded bounded discard");
    }
    discarding_ = true;
    discard_error_ = message;
    return std::nullopt;
  }
};

// Round-trip latency measurement.
//
// One golden case is a host-form request record (destination endpoint and route
// version zero, as the host sends it; the QShell router stamps both) and the exact
// response record the service returns for it. The firmware echoes the request's
// round id into the response header, and QShell requires consecutive round ids on a
// route, so the n-th exchange of a measurement stamps round `initial + n` into both
// the request and the expected record. Every other byte of the expected record is
// the golden record unchanged; each response must equal it byte for byte.
struct latency_case {
  std::string id;
  std::vector<std::uint8_t> request;
  std::vector<std::uint8_t> expected;
};

struct latency_summary {
  std::size_t samples = 0;
  std::uint64_t p50 = 0;
  std::uint64_t p99 = 0;
  std::uint64_t max = 0;
  std::uint64_t min = 0;
};

// A received record: its first byte and its length, valid until the next exchange.
using record_view = std::pair<const std::uint8_t *, std::size_t>;

std::vector<std::uint8_t> parse_hex(const std::string &text) {
  const auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    return -1;
  };
  if (text.empty() || text.size() % 2 != 0) {
    throw std::runtime_error("hex record must have an even, nonzero length");
  }
  std::vector<std::uint8_t> bytes(text.size() / 2);
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    const auto high = nibble(text[2 * index]);
    const auto low = nibble(text[2 * index + 1]);
    if (high < 0 || low < 0) {
      throw std::runtime_error("hex record must be lowercase hexadecimal");
    }
    bytes[index] = static_cast<std::uint8_t>((high << 4) | low);
  }
  return bytes;
}

std::string to_hex(const std::uint8_t *bytes, std::size_t count) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(2 * count);
  for (std::size_t index = 0; index < count; ++index) {
    text.push_back(digits[bytes[index] >> 4U]);
    text.push_back(digits[bytes[index] & 0xFU]);
  }
  return text;
}

void stamp_round(std::vector<std::uint8_t> &record, std::uint32_t round) {
  store_u32(record.data() + ::qshell::abi::offset::round_id, round);
}

// Lines of "<case-id> <request-hex> <expected-response-hex>". Requests must be
// complete host-form end-of-round syndrome records; expected records must be the
// fixed-length correction the bridge accepts, for the same round.
std::vector<latency_case> load_latency_cases(std::istream &input,
                                             std::size_t response_bytes) {
  const auto normal = shape_for_bytes(response_bytes);
  std::vector<latency_case> cases;
  std::string line;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    latency_case entry;
    std::string request_hex;
    std::string expected_hex;
    std::string extra;
    if (!(fields >> entry.id)) {
      continue;
    }
    if (!(fields >> request_hex >> expected_hex) || (fields >> extra)) {
      throw std::runtime_error("latency case line needs: id request-hex expected-hex");
    }
    entry.request = parse_hex(request_hex);
    entry.expected = parse_hex(expected_hex);
    const auto *request = entry.request.data();
    if (entry.request.size() < beat_bytes ||
        shape_from_header(request, beat_bytes).bytes != entry.request.size() ||
        request[::qshell::abi::offset::record_class] !=
            static_cast<std::uint8_t>(::qshell::abi::record_class::syndrome) ||
        load_u16(request + ::qshell::abi::offset::flags) !=
            ::qshell::abi::flag_end_of_round ||
        load_u32(request + ::qshell::abi::offset::destination_endpoint_id) != 0 ||
        load_u32(request + ::qshell::abi::offset::route_version) != 0) {
      throw std::runtime_error("latency case " + entry.id +
                               ": request is not a host-form end-of-round syndrome");
    }
    if (entry.expected.size() != response_bytes) {
      throw std::runtime_error("latency case " + entry.id +
                               ": expected record has the wrong length");
    }
    (void)accepted_response_shape(entry.expected.data(), normal);
    if (load_u32(request + ::qshell::abi::offset::round_id) !=
        load_u32(entry.expected.data() + ::qshell::abi::offset::round_id)) {
      throw std::runtime_error("latency case " + entry.id +
                               ": request and expected record disagree on the round");
    }
    cases.push_back(std::move(entry));
  }
  if (cases.empty()) {
    throw std::runtime_error("no latency cases");
  }
  return cases;
}

// Nearest-rank percentile of sorted values: the smallest sample with at least
// percent% of all samples at or below it.
std::uint64_t nearest_rank(const std::vector<std::uint64_t> &sorted,
                           std::size_t percent) {
  const auto rank =
      std::max<std::size_t>(1, (percent * sorted.size() + 99) / 100);
  return sorted[rank - 1];
}

latency_summary summarize(std::vector<std::uint64_t> values) {
  latency_summary summary;
  summary.samples = values.size();
  if (values.empty()) {
    return summary;
  }
  std::sort(values.begin(), values.end());
  summary.p50 = nearest_rank(values, 50);
  summary.p99 = nearest_rank(values, 99);
  summary.min = values.front();
  summary.max = values.back();
  return summary;
}

void print_summary(std::ostream &out, const latency_summary &summary) {
  out << " samples=" << summary.samples << " p50_ns=" << summary.p50
      << " p99_ns=" << summary.p99 << " max_ns=" << summary.max
      << " min_ns=" << summary.min;
}

// Repetition-major: every case once per repetition, so slow drift affects all
// cases alike. Only the exchange (request submission to accepted response) is
// timed, on the monotonic clock. The first error or mismatch stops all traffic.
template <typename Exchange>
int run_latency(const std::string &graph, const std::vector<latency_case> &cases,
                std::size_t repetitions, std::uint32_t initial_round,
                std::uint32_t poll_us, Exchange &&exchange, std::ostream &csv,
                std::ostream &report) {
  csv << "graph,case,repetition,round,latency_ns,byte_exact\n";
  std::vector<std::vector<std::uint64_t>> per_case(cases.size());
  std::vector<std::uint64_t> all;
  all.reserve(cases.size() * repetitions);
  std::size_t attempted = 0;
  std::uint32_t round = initial_round;
  std::vector<std::uint8_t> request;
  std::vector<std::uint8_t> expected;
  const auto fail = [&](const latency_case &entry, std::size_t repetition,
                        const std::string &reason) {
    csv.flush();
    report << "R5_LATENCY_FAIL graph=" << graph << " case=" << entry.id
           << " repetition=" << repetition << " round=" << round << ' '
           << reason;
    print_summary(report, summarize(all));
    report << " byte_exact=" << all.size() << '/' << attempted
           << " poll_us=" << poll_us << '\n';
    report.flush();
    return 1;
  };
  for (std::size_t repetition = 0; repetition < repetitions; ++repetition) {
    for (std::size_t index = 0; index < cases.size(); ++index) {
      const auto &entry = cases[index];
      request = entry.request;
      expected = entry.expected;
      stamp_round(request, round);
      stamp_round(expected, round);
      ++attempted;
      record_view received{nullptr, 0};
      const auto start = std::chrono::steady_clock::now();
      try {
        received = exchange(request);
      } catch (const std::exception &error) {
        return fail(entry, repetition,
                    std::string("error=\"") + error.what() + '"');
      }
      const auto stop = std::chrono::steady_clock::now();
      const auto ns = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(stop - start)
              .count());
      const bool exact = received.first != nullptr &&
                         received.second == expected.size() &&
                         std::memcmp(received.first, expected.data(),
                                     expected.size()) == 0;
      csv << graph << ',' << entry.id << ',' << repetition << ',' << round
          << ',' << ns << ',' << (exact ? 1 : 0) << '\n';
      if (!exact) {
        std::size_t offset = 0;
        const auto common = std::min(received.second, expected.size());
        while (received.first != nullptr && offset < common &&
               received.first[offset] == expected[offset]) {
          ++offset;
        }
        report << "R5_LATENCY_MISMATCH_EXPECTED "
               << to_hex(expected.data(), expected.size()) << '\n'
               << "R5_LATENCY_MISMATCH_RECEIVED "
               << (received.first == nullptr
                       ? std::string()
                       : to_hex(received.first, received.second))
               << '\n';
        return fail(entry, repetition,
                    "mismatch first_offset=" + std::to_string(offset) +
                        " received_bytes=" + std::to_string(received.second) +
                        " expected_bytes=" + std::to_string(expected.size()));
      }
      per_case[index].push_back(ns);
      all.push_back(ns);
      ++round;
    }
  }
  csv.flush();
  if (!csv) {
    report << "R5_LATENCY_FAIL graph=" << graph << " reason=csv-write\n";
    return 1;
  }
  for (std::size_t index = 0; index < cases.size(); ++index) {
    report << "R5_LATENCY_CASE graph=" << graph << " case=" << cases[index].id;
    print_summary(report, summarize(per_case[index]));
    report << " byte_exact=" << per_case[index].size() << '/' << repetitions
           << '\n';
  }
  report << "R5_LATENCY graph=" << graph;
  print_summary(report, summarize(all));
  report << " byte_exact=" << all.size() << '/' << attempted
         << " poll_us=" << poll_us << " first_round=" << initial_round
         << " next_round=" << round << '\n';
  report.flush();
  return 0;
}

// The Coyote thread with the device descriptor, which the request window maps.
class device_thread : public coyote::cThread {
public:
  using coyote::cThread::cThread;
  int device_fd() const { return fd; }
};

// The request window of vFPGA device `device_fd`, or null when the option is off, the shell
// does not report the window, or the driver does not map it. Any error keeps the H2C path.
// Logs `REQUEST_WINDOW mapped=0|1 feature_bit4=0|1` to stderr (stdout carries the
// bridge protocol); the feature bit is read whether or not the option is on.
volatile std::uint8_t *open_request_window(int device_fd) {
  const char *flag = std::getenv("MICROBLOSSOM_REQUEST_WINDOW");
  bool feature = false;
  volatile std::uint8_t *window = nullptr;
  try {
    coyote::cResidentServiceControl control;
    feature = (control.read(provider_features_offset) & provider_feature_request_window) != 0;
    if (feature && flag != nullptr && std::string(flag) == "1") {
      window = coyote::mapRequestWindow(device_fd);
    }
  } catch (const std::exception &) {
    window = nullptr;
  }
  std::cerr << "REQUEST_WINDOW mapped=" << (window != nullptr ? 1 : 0)
            << " feature_bit4=" << (feature ? 1 : 0) << std::endl;
  return window;
}

class bridge {
public:
  bridge(std::int32_t vfpga_id, std::chrono::milliseconds timeout,
         std::size_t expected_response_bytes,
         std::chrono::microseconds poll_interval = std::chrono::microseconds(50))
      : thread_(vfpga_id, getpid()), timeout_(timeout),
        poll_interval_(poll_interval),
        normal_response_shape_(shape_for_bytes(expected_response_bytes)),
        memory_(nullptr), rx_shape_{}, rx_beat_(0), rx_cached_(false),
        poisoned_(false), request_window_(nullptr) {
    memory_ = reinterpret_cast<std::uint8_t *>(thread_.getMem(
        {coyote::CoyoteAllocType::HPF, 2 * packet_storage_bytes}));
    if (memory_ == nullptr) {
      throw std::runtime_error("failed to allocate Coyote huge-page buffer");
    }
    std::memset(memory_, 0, 2 * packet_storage_bytes);
    request_window_ = open_request_window(thread_.device_fd());
    if (const char *path = std::getenv("MICROBLOSSOM_HOP_CSV")) {
      hop_csv_path_ = path;
      hops_.reserve(1u << 16);
    }
  }

  // Per-exchange host timestamps (MICROBLOSSOM_HOP_CSV): nanoseconds from the
  // exchange start to the H2C completion, the C2H submission and the C2H
  // completion. Kept in memory and written when the bridge closes.
  ~bridge() {
    std::cerr << "requests_window=" << requests_window_ << " requests_h2c=" << requests_h2c_
              << std::endl;
    if (hop_csv_path_.empty()) {
      return;
    }
    std::ofstream out(hop_csv_path_);
    out << "exchange,h2c_done_ns,c2h_posted_ns,c2h_done_ns\n";
    for (std::size_t index = 0; index < hops_.size(); ++index) {
      out << index << ',' << hops_[index][0] << ',' << hops_[index][1] << ','
          << hops_[index][2] << '\n';
    }
  }

  void write_beat(const std::array<std::uint8_t, beat_bytes> &data,
                  std::uint64_t keep, bool last) {
    ensure_healthy();
    std::optional<std::vector<std::uint8_t>> record;
    try {
      record = tx_.push(data, keep, last);
      if (record) {
        send_record(*record);
      }
    } catch (...) {
      if (tx_.poisoned() || record) {
        poisoned_ = true;
      }
      throw;
    }
  }

  std::array<std::uint8_t, beat_bytes> read_beat(std::uint64_t &keep,
                                                 bool &last) {
    ensure_healthy();
    if (!rx_cached_) {
      try {
        receive_record();
      } catch (...) {
        poisoned_ = true;
        throw;
      }
    }
    if (rx_beat_ >= rx_shape_.beats) {
      poisoned_ = true;
      throw std::runtime_error(
          "cached response beat index overflow; reconnect required");
    }

    // Logical sidebands are derived from the completed fixed descriptor; they
    // are not observations of the FPGA source tkeep/tlast signals.
    const auto valid =
        rx_beat_ + 1 == rx_shape_.beats ? rx_shape_.final_bytes : beat_bytes;
    std::array<std::uint8_t, beat_bytes> result{};
    std::memcpy(result.data(), rx_memory() + rx_beat_ * beat_bytes, valid);
    keep = low_keep(valid);
    last = rx_beat_ + 1 == rx_shape_.beats;
    ++rx_beat_;
    if (last) {
      rx_shape_ = {};
      rx_cached_ = false;
      rx_beat_ = 0;
    }
    return result;
  }

  // One complete request record out, one accepted fixed-length response back,
  // with the same descriptors and validation as the beat interface. The view
  // stays valid until the next exchange.
  record_view exchange(const std::vector<std::uint8_t> &request) {
    ensure_healthy();
    if (!tx_.empty() || rx_cached_) {
      throw std::runtime_error("exchange while a beat-level record is in flight");
    }
    try {
      const auto start = std::chrono::steady_clock::now();
      if (send_request_window(request)) {
        ++requests_window_;
      } else {
        send_record(request);
      }
      const auto h2c_done = std::chrono::steady_clock::now();
      receive_record();
      const auto c2h_done = std::chrono::steady_clock::now();
      if (!hop_csv_path_.empty()) {
        const auto ns = [&](std::chrono::steady_clock::time_point at) {
          return static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(at - start).count());
        };
        hops_.push_back({ns(h2c_done), ns(c2h_posted_), ns(c2h_done)});
      }
    } catch (...) {
      poisoned_ = true;
      throw;
    }
    const record_view view{rx_memory(), rx_shape_.bytes};
    rx_shape_ = {};
    rx_cached_ = false;
    rx_beat_ = 0;
    return view;
  }

private:
  device_thread thread_;
  std::chrono::milliseconds timeout_;
  std::chrono::microseconds poll_interval_;
  packet_shape normal_response_shape_;
  std::uint8_t *memory_;
  packet_assembler tx_;
  packet_shape rx_shape_;
  std::size_t rx_beat_;
  bool rx_cached_;
  bool poisoned_;
  volatile std::uint8_t *request_window_;
  std::uint64_t requests_window_ = 0;
  std::uint64_t requests_h2c_ = 0;
  std::string hop_csv_path_;
  std::vector<std::array<std::uint64_t, 3>> hops_;
  std::chrono::steady_clock::time_point c2h_posted_{};

  std::uint8_t *rx_memory() { return memory_ + packet_storage_bytes; }

  void ensure_healthy() const {
    if (poisoned_ || tx_.poisoned()) {
      throw std::runtime_error("QShell bridge link is poisoned; reconnect required");
    }
  }

  // Posts a request of up to one window: its beats, then the doorbell. Returns false, with
  // nothing written, when the window is not open or the request does not fit; the caller
  // then reads the record over H2C.
  bool send_request_window(const std::vector<std::uint8_t> &record) {
    static_cast<void>(shape_for_bytes(record.size()));
    return request_window_ != nullptr && record.size() <= request_window_max_bytes &&
           coyote::sendRequestWindow(request_window_, record.data(), record.size(),
                                     request_window_stream);
  }

  void send_record(const std::vector<std::uint8_t> &record) {
    ++requests_h2c_;
    // Validates the record against the packet storage bound.
    static_cast<void>(shape_for_bytes(record.size()));
    std::memset(memory_, 0, packet_storage_bytes);
    std::memcpy(memory_, record.data(), record.size());
    thread_.clearCompleted();
    // One LOCAL_READ per record. The FPGA consumes a record only once it is
    // complete, and Coyote admits a bounded number of outstanding host reads
    // whose credits return only when their data leaves the shell. Splitting a
    // record into more reads than that bound deadlocks the transfer.
    coyote::localSg sg = {
        .addr = memory_,
        .len = static_cast<std::uint32_t>(record.size()),
        .stream = 1,
    };
    thread_.invoke(coyote::CoyoteOper::LOCAL_READ, sg, true);
    wait_for(coyote::CoyoteOper::LOCAL_READ);
  }

  void receive_record() {
    std::memset(rx_memory(), 0, packet_storage_bytes);
    thread_.clearCompleted();
    rx_shape_ = receive_fixed_response(
        rx_memory(), normal_response_shape_,
        [this](std::uint8_t *address, std::size_t bytes) {
          coyote::localSg sg = {
              .addr = address,
              .len = static_cast<std::uint32_t>(bytes),
              .stream = 1,
          };
          // LOCAL_WRITE copies one trusted, graph-sized correction record from
          // FPGA to host. Coyote reports only final descriptor completion.
          thread_.invoke(coyote::CoyoteOper::LOCAL_WRITE, sg, true);
          c2h_posted_ = std::chrono::steady_clock::now();
        },
        [this]() { wait_for(coyote::CoyoteOper::LOCAL_WRITE); });
    if (const char *log = std::getenv("MICROBLOSSOM_RESPONSE_LOG")) {
      append_accepted_record(rx_memory(), rx_shape_.bytes, log);
    }

    // The driver exposes neither source tkeep/tlast nor a completed byte count.
    // Reconstruct beat metadata only from the fixed descriptor after QShell's
    // store-and-forward validation and frame commit have released the record.
    rx_cached_ = true;
    rx_beat_ = 0;
  }

  void wait_for(coyote::CoyoteOper operation) {
    const auto start = std::chrono::steady_clock::now();
    while (thread_.checkCompleted(operation) != 1) {
      if (std::chrono::steady_clock::now() - start > timeout_) {
        throw std::runtime_error("timed out waiting for Coyote transfer completion");
      }
      if (poll_interval_.count() > 0) {
        std::this_thread::sleep_for(poll_interval_);
      }
    }
  }
};

void write_ok() {
  std::cout.put(0);
  std::cout.flush();
}

void write_error(const std::string &message) {
  std::cout.put(1);
  const auto size = static_cast<std::uint32_t>(message.size());
  std::cout.write(reinterpret_cast<const char *>(&size), sizeof(size));
  std::cout.write(message.data(), message.size());
  std::cout.flush();
}

// Device-free check of the latency measurement: case loading, round stamping,
// percentiles, byte-exact acceptance, and stop-on-first-fault.
bool latency_self_test() {
  const auto record = [](::qshell::abi::record_class record_class,
                         std::uint32_t payload_bytes, std::uint32_t schema_id,
                         std::uint32_t destination, std::uint32_t version) {
    std::vector<std::uint8_t> bytes(header_bytes + payload_bytes);
    store_u32(bytes.data() + ::qshell::abi::offset::magic, ::qshell::abi::magic);
    bytes[::qshell::abi::offset::abi_version] = ::qshell::abi::version;
    bytes[::qshell::abi::offset::record_class] =
        static_cast<std::uint8_t>(record_class);
    store_u16(bytes.data() + ::qshell::abi::offset::flags,
              ::qshell::abi::flag_end_of_round);
    store_u16(bytes.data() + ::qshell::abi::offset::header_bytes, header_bytes);
    store_u32(bytes.data() + ::qshell::abi::offset::payload_bytes, payload_bytes);
    store_u32(bytes.data() + ::qshell::abi::offset::round_id, 1);
    store_u32(bytes.data() + ::qshell::abi::offset::schema_id, schema_id);
    store_u32(bytes.data() + ::qshell::abi::offset::destination_endpoint_id,
              destination);
    store_u32(bytes.data() + ::qshell::abi::offset::route_version, version);
    for (std::size_t index = header_bytes; index < bytes.size(); ++index) {
      bytes[index] = static_cast<std::uint8_t>(index * 7U + payload_bytes);
    }
    return bytes;
  };
  // d3 shapes: 112-byte requests, 170-byte corrections.
  const auto request_a =
      record(::qshell::abi::record_class::syndrome, 64, 0x00020003U, 0, 0);
  auto request_b = request_a;
  request_b[60] ^= 0x5AU;
  const auto response_a = record(::qshell::abi::record_class::correction, 122,
                                 schema_microblossom_decode_result, 1, 1);
  auto response_b = response_a;
  response_b[100] ^= 0x33U;
  const auto line = [](const std::string &id, const std::vector<std::uint8_t> &a,
                       const std::vector<std::uint8_t> &b) {
    return id + ' ' + to_hex(a.data(), a.size()) + ' ' + to_hex(b.data(), b.size()) +
           '\n';
  };
  std::istringstream good(line("a", request_a, response_a) + "\n" +
                          line("b", request_b, response_b));
  const auto cases = load_latency_cases(good, 170);
  if (cases.size() != 2 || cases[1].id != "b" || cases[1].request != request_b) {
    return false;
  }

  const auto rejected = [](const std::string &text, std::size_t bytes) {
    try {
      std::istringstream input(text);
      (void)load_latency_cases(input, bytes);
      return false;
    } catch (const std::runtime_error &) {
      return true;
    }
  };
  auto stamped = request_a;
  store_u32(stamped.data() + ::qshell::abi::offset::route_version, 1);
  auto other_round = response_a;
  stamp_round(other_round, 2);
  auto error_record = response_a;
  error_record[::qshell::abi::offset::record_class] =
      static_cast<std::uint8_t>(::qshell::abi::record_class::error);
  if (!rejected("", 170) || !rejected(line("a", request_a, response_a), 171) ||
      !rejected(line("a", stamped, response_a), 170) ||
      !rejected(line("a", request_a, other_round), 170) ||
      !rejected(line("a", request_a, error_record), 170) ||
      !rejected("a 0g " + to_hex(response_a.data(), response_a.size()), 170) ||
      !rejected("a " + to_hex(request_a.data(), request_a.size()), 170)) {
    return false;
  }

  std::vector<std::uint64_t> hundred;
  for (std::uint64_t value = 1; value <= 100; ++value) {
    hundred.push_back(value);
  }
  const auto h = summarize(hundred);
  const auto six = summarize({60, 10, 50, 20, 40, 30});
  const auto one = summarize({7});
  if (h.p50 != 50 || h.p99 != 99 || h.min != 1 || h.max != 100 || six.p50 != 30 ||
      six.p99 != 60 || six.min != 10 || one.p50 != 7 || one.p99 != 7) {
    return false;
  }

  // A device stand-in that answers each request with the golden record for its
  // case and echoes the request's round, as the firmware does.
  std::vector<std::uint8_t> reply;
  std::vector<std::uint32_t> rounds;
  std::size_t calls = 0;
  std::size_t corrupt_at = 0;
  std::size_t throw_at = 0;
  const auto device = [&](const std::vector<std::uint8_t> &request) -> record_view {
    ++calls;
    if (calls == throw_at) {
      throw std::runtime_error("injected completion timeout");
    }
    rounds.push_back(load_u32(request.data() + ::qshell::abi::offset::round_id));
    reply = request[60] == request_a[60] ? response_a : response_b;
    stamp_round(reply, rounds.back());
    if (calls == corrupt_at) {
      reply[reply.size() - 1] ^= 1U;
    }
    return {reply.data(), reply.size()};
  };

  std::ostringstream csv;
  std::ostringstream report;
  const auto measured = run_latency("selftest", cases, 3, 40, 0, device, csv, report);
  const auto csv_text = csv.str();
  if (measured != 0 ||
      calls != 6 || rounds != std::vector<std::uint32_t>{40, 41, 42, 43, 44, 45} ||
      report.str().find("R5_LATENCY graph=selftest samples=6 ") == std::string::npos ||
      report.str().find(" byte_exact=6/6 poll_us=0 first_round=40 next_round=46") ==
          std::string::npos ||
      std::count(csv_text.begin(), csv_text.end(), '\n') != 7 ||
      csv_text.find("selftest,b,2,45,") == std::string::npos) {
    return false;
  }

  calls = 0;
  corrupt_at = 4;
  rounds.clear();
  std::ostringstream csv_bad;
  std::ostringstream report_bad;
  if (run_latency("selftest", cases, 3, 1, 0, device, csv_bad, report_bad) == 0 ||
      calls != 4 ||
      report_bad.str().find("R5_LATENCY_FAIL graph=selftest case=b repetition=1 "
                            "round=4 mismatch first_offset=169") ==
          std::string::npos ||
      report_bad.str().find(" byte_exact=3/4 ") == std::string::npos ||
      report_bad.str().find("R5_LATENCY graph=") != std::string::npos ||
      csv_bad.str().find("selftest,b,1,4,") == std::string::npos) {
    return false;
  }

  calls = 0;
  corrupt_at = 0;
  throw_at = 2;
  std::ostringstream csv_error;
  std::ostringstream report_error;
  if (run_latency("selftest", cases, 3, 1, 0, device, csv_error, report_error) == 0 ||
      calls != 2 ||
      report_error.str().find("R5_LATENCY_FAIL graph=selftest case=b repetition=0 "
                              "round=2 error=\"injected completion timeout\"") ==
          std::string::npos ||
      report_error.str().find("R5_LATENCY graph=") != std::string::npos) {
    return false;
  }
  return true;
}

int self_test() {
  {
    // The record log appends exactly the bytes it is given, one hex line each.
    const std::array<std::uint8_t, 4> record{0x00, 0x7f, 0xab, 0xff};
    const auto path = std::string("microblossom-response-log-self-test-") +
                      std::to_string(getpid()) + ".hex";
    std::remove(path.c_str());
    append_accepted_record(record.data(), record.size(), path);
    append_accepted_record(record.data(), 2, path);
    std::ifstream in(path);
    std::string first;
    std::string second;
    std::getline(in, first);
    std::getline(in, second);
    std::remove(path.c_str());
    if (first != "007fabff" || second != "007f") {
      return 1;
    }
    append_accepted_record(record.data(), record.size(), std::string());
  }
  if (valid_bytes(low_keep(48)) != 48 ||
      valid_bytes(~std::uint64_t{0}) != beat_bytes) {
    return 1;
  }
  try {
    (void)valid_bytes(0x5);
    return 1;
  } catch (const std::runtime_error &) {
  }

  const auto make_first = [](std::uint32_t payload_bytes,
                             ::qshell::abi::record_class record_class,
                             std::uint32_t schema_id) {
    std::array<std::uint8_t, beat_bytes> first{};
    store_u32(first.data() + ::qshell::abi::offset::magic,
              ::qshell::abi::magic);
    first[::qshell::abi::offset::abi_version] = ::qshell::abi::version;
    first[::qshell::abi::offset::record_class] =
        static_cast<std::uint8_t>(record_class);
    store_u16(first.data() + ::qshell::abi::offset::header_bytes,
              header_bytes);
    store_u32(first.data() + ::qshell::abi::offset::payload_bytes,
              payload_bytes);
    store_u32(first.data() + ::qshell::abi::offset::schema_id, schema_id);
    return first;
  };

  const auto d3_request = shape_for_bytes(112);
  const auto d3_response = shape_for_bytes(170);
  const auto d9_request = shape_for_bytes(808);
  const auto d9_response = shape_for_bytes(3566);
  if (d3_request.beats != 2 || d3_request.final_bytes != 48 ||
      d3_response.beats != 3 || d3_response.final_bytes != 42 ||
      d9_request.beats != 13 || d9_request.final_bytes != 40 ||
      d9_response.beats != 56 || d9_response.final_bytes != 46) {
    return 1;
  }

  auto first = make_first(760, ::qshell::abi::record_class::syndrome, 0);
  if (shape_from_header(first.data(), beat_bytes).beats != 13) {
    return 1;
  }
  const auto d3_first = make_first(
      122, ::qshell::abi::record_class::correction,
      schema_microblossom_decode_result);
  const auto d9_first = make_first(
      3518, ::qshell::abi::record_class::correction,
      schema_microblossom_decode_result);
  if (!same_shape(accepted_response_shape(d3_first.data(), d3_response),
                  d3_response) ||
      !same_shape(accepted_response_shape(d9_first.data(), d9_response),
                  d9_response)) {
    return 1;
  }
  const auto error_first = make_first(
      24, ::qshell::abi::record_class::error, ::qshell::abi::schema_error);
  try {
    (void)accepted_response_shape(error_first.data(), d3_response);
    return 1;
  } catch (const std::runtime_error &) {
  }

  std::array<std::uint8_t, packet_storage_bytes> staged{};
  std::size_t submitted_descriptors = 0;
  std::size_t submitted_bytes = 0;
  bool completion_observed = false;
  const auto completed_shape = receive_fixed_response(
      staged.data(), d3_response,
      [&](std::uint8_t *address, std::size_t bytes) {
        if (address != staged.data() || completion_observed) {
          throw std::runtime_error("invalid fixed response submission order");
        }
        ++submitted_descriptors;
        submitted_bytes = bytes;
      },
      [&]() {
        completion_observed = true;
        std::memcpy(staged.data(), d3_first.data(), beat_bytes);
      });
  if (submitted_descriptors != 1 || submitted_bytes != d3_response.bytes ||
      !completion_observed || !same_shape(completed_shape, d3_response)) {
    return 1;
  }

  submitted_descriptors = 0;
  submitted_bytes = 0;
  completion_observed = false;
  bool response_published = false;
  try {
    const auto ignored_shape = receive_fixed_response(
        staged.data(), d3_response,
        [&](std::uint8_t *address, std::size_t bytes) {
          if (address != staged.data()) {
            throw std::runtime_error("invalid fixed response address");
          }
          ++submitted_descriptors;
          submitted_bytes = bytes;
        },
        [&]() {
          completion_observed = true;
          throw std::runtime_error("injected descriptor completion failure");
        });
    (void)ignored_shape;
    response_published = true;
  } catch (const std::runtime_error &) {
  }
  if (submitted_descriptors != 1 || submitted_bytes != d3_response.bytes ||
      !completion_observed || response_published) {
    return 1;
  }

  staged.fill(0);
  submitted_descriptors = 0;
  submitted_bytes = 0;
  completion_observed = false;
  try {
    (void)receive_fixed_response(
        staged.data(), d3_response,
        [&](std::uint8_t *address, std::size_t bytes) {
          if (address != staged.data() || completion_observed) {
            throw std::runtime_error("invalid fixed response submission order");
          }
          ++submitted_descriptors;
          submitted_bytes = bytes;
        },
        [&]() {
          completion_observed = true;
          std::memcpy(staged.data(), error_first.data(), beat_bytes);
          std::memcpy(staged.data() + 72, d3_first.data(), beat_bytes);
        });
    return 1;
  } catch (const std::runtime_error &) {
  }
  if (submitted_descriptors != 1 || submitted_bytes != d3_response.bytes ||
      !completion_observed) {
    return 1;
  }

  packet_assembler assembler;
  try {
    (void)assembler.push(first, ~std::uint64_t{0}, true);
    return 1;
  } catch (const std::runtime_error &) {
  }
  if (!assembler.empty()) {
    return 1;
  }
  first[::qshell::abi::offset::magic] ^= 1;
  if (assembler.push(first, ~std::uint64_t{0}, false).has_value()) {
    return 1;
  }
  try {
    std::array<std::uint8_t, beat_bytes> terminator{};
    (void)assembler.push(terminator, low_keep(48), true);
    return 1;
  } catch (const std::runtime_error &) {
  }
  first = make_first(64, ::qshell::abi::record_class::syndrome, 0);
  if (assembler.push(first, ~std::uint64_t{0}, false).has_value()) {
    return 1;
  }
  std::array<std::uint8_t, beat_bytes> final{};
  const auto recovered = assembler.push(final, low_keep(48), true);
  if (!recovered || recovered->size() != d3_request.bytes) {
    return 1;
  }

  packet_assembler unterminated;
  first[::qshell::abi::offset::magic] ^= 1;
  (void)unterminated.push(first, ~std::uint64_t{0}, false);
  try {
    for (std::size_t beat = 1; beat < max_packet_beats; ++beat) {
      (void)unterminated.push(final, ~std::uint64_t{0}, false);
    }
    return 1;
  } catch (const std::runtime_error &) {
  }
  if (!unterminated.poisoned()) {
    return 1;
  }

  try {
    (void)shape_for_bytes(packet_storage_bytes + 1);
    return 1;
  } catch (const std::runtime_error &) {
  }
  try {
    if (!latency_self_test()) {
      return 1;
    }
  } catch (const std::exception &) {
    return 1;
  }
  std::cout << "MICROBLOSSOM_QSHELL_COYOTE_BRIDGE_PASS"
               " request_beats=13 response_beats=56 storage_bytes=4096"
               " receive_descriptors=1 completion_before_publish=1"
               " first_beat_poll=0 shell_error_72=rejected"
               " latency_byte_exact=1 latency_stop_on_fault=1\n";
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string(argv[1]) == "--self-test") {
    return self_test();
  }

  std::int32_t vfpga_id = 0;
  std::chrono::milliseconds timeout{1000};
  std::size_t response_bytes = default_response_bytes;
  bool response_bytes_set = false;
  bool continuation_bytes_set = false;
  std::optional<std::uint32_t> poll_us;
  std::string latency_cases_path;
  std::string latency_csv_path;
  std::string latency_graph;
  std::size_t latency_repetitions = 0;
  std::uint32_t latency_initial_round = 1;
  for (int index = 1; index < argc; ++index) {
    const std::string argument(argv[index]);
    if (argument == "--poll-us" && index + 1 < argc) {
      poll_us = static_cast<std::uint32_t>(std::stoul(argv[++index]));
    } else if (argument == "--latency" && index + 1 < argc) {
      latency_cases_path = argv[++index];
    } else if (argument == "--repetitions" && index + 1 < argc) {
      latency_repetitions = std::stoul(argv[++index]);
    } else if (argument == "--initial-round" && index + 1 < argc) {
      latency_initial_round = static_cast<std::uint32_t>(std::stoul(argv[++index]));
    } else if (argument == "--csv" && index + 1 < argc) {
      latency_csv_path = argv[++index];
    } else if (argument == "--graph" && index + 1 < argc) {
      latency_graph = argv[++index];
    } else if (argument == "--vfpga" && index + 1 < argc) {
      vfpga_id = std::stoi(argv[++index]);
    } else if (argument == "--timeout-ms" && index + 1 < argc) {
      timeout = std::chrono::milliseconds(std::stoul(argv[++index]));
    } else if (argument == "--response-bytes" && index + 1 < argc) {
      response_bytes = std::stoul(argv[++index]);
      response_bytes_set = true;
    } else if (argument == "--continuation-bytes" && index + 1 < argc) {
      const auto continuation = std::stoul(argv[++index]);
      if (continuation == 0 || continuation > beat_bytes) {
        std::cerr << "continuation must contain 1..64 bytes\n";
        return 2;
      }
      response_bytes = beat_bytes + continuation;
      continuation_bytes_set = true;
    } else {
      std::cerr << "usage: " << argv[0]
                << " [--vfpga ID] [--timeout-ms MS] [--poll-us US]"
                   " [--response-bytes BYTES | --continuation-bytes BYTES]"
                   " [--self-test]\n"
                << "       " << argv[0]
                << " --latency CASES --repetitions M --csv OUT --graph NAME"
                   " --response-bytes BYTES [--initial-round R] [--vfpga ID]"
                   " [--timeout-ms MS] [--poll-us US]\n";
      return 2;
    }
  }
  if (response_bytes_set && continuation_bytes_set) {
    std::cerr << "--response-bytes and --continuation-bytes are mutually exclusive\n";
    return 2;
  }
  if (response_bytes <= beat_bytes || response_bytes > packet_storage_bytes) {
    std::cerr << "response packet must contain 65..4096 bytes\n";
    return 2;
  }

  if (!latency_cases_path.empty()) {
    // Latency mode: one process, one device context, every golden case repeated.
    // Completion is polled without sleeping unless --poll-us says otherwise.
    if (!response_bytes_set || latency_repetitions == 0 ||
        latency_csv_path.empty() || latency_graph.empty()) {
      std::cerr << "--latency needs --response-bytes, --repetitions > 0, --csv"
                   " and --graph\n";
      return 2;
    }
    const auto interval = poll_us.value_or(0);
    try {
      std::ifstream cases_file(latency_cases_path);
      if (!cases_file) {
        throw std::runtime_error("cannot open " + latency_cases_path);
      }
      const auto cases = load_latency_cases(cases_file, response_bytes);
      std::ofstream csv(latency_csv_path, std::ios::trunc);
      if (!csv) {
        throw std::runtime_error("cannot write " + latency_csv_path);
      }
      bridge link(vfpga_id, timeout, response_bytes,
                  std::chrono::microseconds(interval));
      return run_latency(
          latency_graph, cases, latency_repetitions, latency_initial_round,
          interval,
          [&link](const std::vector<std::uint8_t> &request) {
            return link.exchange(request);
          },
          csv, std::cout);
    } catch (const std::exception &error) {
      std::cout << "R5_LATENCY_FAIL graph=" << latency_graph
                << " reason=setup error=\"" << error.what() << "\"\n";
      return 1;
    }
  }

  try {
    bridge link(vfpga_id, timeout, response_bytes,
                std::chrono::microseconds(poll_us.value_or(50)));
    while (true) {
      const auto request = std::cin.get();
      if (request == std::char_traits<char>::eof()) {
        return 0;
      }
      try {
        if (request == request_write) {
          const auto last_value = std::cin.get();
          if (last_value == std::char_traits<char>::eof()) {
            throw std::runtime_error("truncated write request");
          }
          const bool last = last_value != 0;
          const auto keep = load_u64(std::cin);
          std::array<std::uint8_t, beat_bytes> data{};
          std::cin.read(reinterpret_cast<char *>(data.data()), data.size());
          if (!std::cin) {
            throw std::runtime_error("truncated write request");
          }
          link.write_beat(data, keep, last);
          write_ok();
        } else if (request == request_read) {
          std::uint64_t keep = 0;
          bool last = false;
          const auto data = link.read_beat(keep, last);
          write_ok();
          std::cout.put(last ? 1 : 0);
          store_u64(std::cout, keep);
          std::cout.write(reinterpret_cast<const char *>(data.data()), data.size());
          std::cout.flush();
        } else {
          throw std::runtime_error("unknown bridge request");
        }
      } catch (const std::exception &error) {
        write_error(error.what());
      }
    }
  } catch (const std::exception &error) {
    std::cerr << "microblossom QShell Coyote bridge: " << error.what() << '\n';
    return 1;
  }
}

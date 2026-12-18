#include "rules_forge.h"

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {
constexpr std::size_t max_frame_size = 1024 * 1024;
constexpr std::size_t max_name_size = 128;
constexpr std::size_t max_body_size = 16 * 1024;
constexpr std::size_t max_pending_results = 32;

using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
using Result = std::unique_ptr<ruleforge_continuous_result_handle_s,
                               decltype(&ruleforge_continuous_result_destroy)>;

// Separate the protocol pipe from all diagnostics, including dependency logs.
File protocol_output() {
#ifdef _WIN32
  int descriptor = _dup(_fileno(stdout));
  if (descriptor < 0) throw std::runtime_error("duplicate protocol pipe");
  File out(_fdopen(descriptor, "wb"), std::fclose);
  if (!out) {
    _close(descriptor);
    throw std::runtime_error("open protocol stream");
  }
  if (_dup2(_fileno(stderr), _fileno(stdout)) < 0 ||
      _setmode(descriptor, _O_BINARY) < 0 || _setmode(_fileno(stdin), _O_BINARY) < 0)
    throw std::runtime_error("configure standard streams");
#else
  int descriptor = dup(STDOUT_FILENO);
  if (descriptor < 0) throw std::runtime_error("duplicate protocol pipe");
  File out(fdopen(descriptor, "wb"), std::fclose);
  if (!out) {
    close(descriptor);
    throw std::runtime_error("open protocol stream");
  }
  if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
    throw std::runtime_error("configure standard streams");
#endif
  return out;
}

std::string_view take(std::string_view &input, std::size_t size) {
  if (input.size() < size) throw std::runtime_error("truncated protocol field");
  auto field = input.substr(0, size);
  input.remove_prefix(size);
  return field;
}

template <class Unsigned>
Unsigned decode(std::string_view &input) {
  Unsigned value = 0;
  for (char byte : take(input, sizeof(Unsigned)))
    value = static_cast<Unsigned>((value << 8) | static_cast<unsigned char>(byte));
  return value;
}

template <class Unsigned>
void encode(std::string &output, Unsigned value) {
  for (std::size_t i = sizeof(Unsigned); i > 0; --i)
    output.push_back(static_cast<char>((value >> ((i - 1) * 8)) & 0xffu));
}

bool read_frame(std::string &frame) {
  std::array<char, 4> header{};
  auto read = std::fread(header.data(), 1, header.size(), stdin);
  if (read == 0 && std::feof(stdin)) return false;
  if (read != header.size()) throw std::runtime_error("read protocol header");
  std::string_view bytes(header.data(), header.size());
  auto size = decode<std::uint32_t>(bytes);
  if (size == 0 || size > max_frame_size) throw std::runtime_error("invalid request size");
  frame.resize(size);
  if (std::fread(frame.data(), 1, size, stdin) != size) throw std::runtime_error("read request");
  return true;
}

void write_frame(std::FILE *out, std::string_view frame) {
  if (frame.empty() || frame.size() > max_frame_size)
    throw std::runtime_error("invalid response size");
  std::string header;
  encode(header, static_cast<std::uint32_t>(frame.size()));
  if (std::fwrite(header.data(), 1, header.size(), out) != header.size() ||
      std::fwrite(frame.data(), 1, frame.size(), out) != frame.size() ||
      std::fflush(out) != 0)
    throw std::runtime_error("write response");
}

std::string read_name(std::string_view &input) {
  auto length = decode<std::uint16_t>(input);
  if (length == 0 || length > max_name_size) throw std::runtime_error("invalid request name size");
  auto name = take(input, length);
  if (name.find('\0') != name.npos) throw std::runtime_error("NUL in request name");
  return std::string(name);
}

void require_empty(std::string_view input) {
  if (!input.empty()) throw std::runtime_error("unexpected request data");
}

void write_error(std::FILE *out, ruleforge_status_t status) {
  std::string frame(1, 'E');
  encode(frame, static_cast<std::uint32_t>(status));
  write_frame(out, frame);
}

void require(ruleforge_status_t status, const char *operation) {
  if (status != RULES_FORGE_OK) throw std::runtime_error(operation);
}

std::string_view read_cmeta_string(ruleforge_fact_t fact, char const *field,
                                   size_t max_bytes, char const *operation) {
  cmeta_data_desc const *desc = nullptr;
  void const *data = nullptr;
  size_t size = 0;
  require(ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size), operation);
  if (!desc || desc->kind != CMETA_DATA_STRING || !data)
    throw std::runtime_error(operation);
  unsigned char const *bytes = nullptr;
  size_t len = 0;
  if (cmeta_data_buffer_read(desc, data, max_bytes, &bytes, &len) != CMETA_OK)
    throw std::runtime_error(operation);
  return {bytes ? reinterpret_cast<char const *>(bytes) : "", len};
}

std::string batch_response(ruleforge_continuous_result_t result) {
  auto count = ruleforge_continuous_result_get_output_count(result);
  if (count < 0 || static_cast<std::size_t>(count) > max_pending_results)
    throw std::runtime_error("invalid output count");
  std::string response(1, 'B');
  encode(response, ruleforge_continuous_result_get_batch_id(result));
  response.push_back(static_cast<char>(ruleforge_continuous_result_get_status(result)));
  encode(response, static_cast<std::uint64_t>(ruleforge_continuous_result_get_events_expired(result)));
  encode(response, static_cast<std::uint16_t>(count));
  for (int i = 0; i < count; ++i) {
    ruleforge_fact_t fact = nullptr;
    require(ruleforge_continuous_result_get_output(result, i, &fact), "read output fact");
    auto sink = read_cmeta_string(fact, "sink", max_name_size, "read bounded output sink");
    auto body = read_cmeta_string(fact, "body", max_body_size, "read bounded output body");
    if (sink.empty() || sink.find('\0') != std::string_view::npos)
      throw std::runtime_error("invalid output sink");
    encode(response, static_cast<std::uint16_t>(sink.size()));
    response.append(sink.data(), sink.size());
    encode(response, static_cast<std::uint16_t>(body.size()));
    response.append(body.data(), body.size());
  }
  return response;
}

void execute(ruleforge_continuous_session_t session, std::FILE *out, std::string_view request,
             bool &drain_required) {
  auto command = take(request, 1).front();
  ruleforge_continuous_result_t raw = nullptr;
  ruleforge_status_t status;
  switch (command) {
  case 'V': {
    auto entry_point = read_name(request);
    auto fact_type = read_name(request);
    require_empty(request);
    status = ruleforge_continuous_validate_route(session, entry_point.c_str(), fact_type.c_str());
    if (status == RULES_FORGE_OK)
      write_frame(out, "K");
    else
      write_error(out, status);
    return;
  }
  case 'P': {
    auto time = std::bit_cast<std::int64_t>(decode<std::uint64_t>(request));
    auto event_id = read_name(request);
    auto entry_point = read_name(request);
    auto fact_type = read_name(request);
    if (request.empty() || request.find('\0') != request.npos) {
      write_error(out, RULES_FORGE_ERROR_INVALID_ARGUMENT);
      return;
    }
    status = ruleforge_continuous_push_encoded(
        session, fact_type.c_str(), RULES_FORGE_FORMAT_JSON,
        request.data(), request.size(), event_id.c_str(),
        entry_point.c_str(), time, &raw);
    break;
  }
  case 'W': {
    auto time = std::bit_cast<std::int64_t>(decode<std::uint64_t>(request));
    require_empty(request);
    status = ruleforge_continuous_advance_watermark(session, time, &raw);
    break;
  }
  case 'D':
    require_empty(request);
    status = ruleforge_continuous_drain(session, &raw);
    break;
  case 'A': {
    auto batch = decode<std::uint64_t>(request);
    require_empty(request);
    status = ruleforge_continuous_acknowledge(session, batch);
    if (status == RULES_FORGE_OK)
      write_frame(out, "K");
    else
      write_error(out, status);
    return;
  }
  default:
    throw std::runtime_error("unknown request opcode");
  }
  Result result(raw, ruleforge_continuous_result_destroy);
  if (status == RULES_FORGE_OK) {
    drain_required = ruleforge_continuous_result_get_status(result.get()) ==
                     RULES_FORGE_CONTINUOUS_DRAIN_REQUIRED;
    write_frame(out, batch_response(result.get()));
  } else {
    write_error(out, status);
  }
}

void close_program(ruleforge_program_t program) {
  if (ruleforge_program_close(program) == RULES_FORGE_OK)
    ruleforge_program_destroy(program);
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: rulesforge_stream_worker <trusted-program-bundle.json>\n");
    return 2;
  }
  try {
    auto out = protocol_output();
    constexpr const char *outputs[] = {"Delivery"};
    ruleforge_continuous_config_t config{};
    require(ruleforge_continuous_config_init(&config), "initialize session configuration");
    config.max_pending_results = max_pending_results;
    config.output_fact_types = outputs;
    config.output_fact_type_count = 1;
    ruleforge_program_t program_handle = nullptr;
    auto status = ruleforge_program_create(argv[1], &program_handle);
    if (status != RULES_FORGE_OK) {
      write_error(out.get(), status);
      return 1;
    }
    std::unique_ptr<ruleforge_program_handle_s, decltype(&close_program)>
        program(program_handle, close_program);
    ruleforge_continuous_session_t session_handle = nullptr;
    status = ruleforge_program_create_continuous_session(program.get(), &config, &session_handle);
    if (status != RULES_FORGE_OK) {
      write_error(out.get(), status);
      return 1;
    }
    std::unique_ptr<ruleforge_continuous_session_handle_s,
                    decltype(&ruleforge_continuous_session_destroy)>
        session(session_handle, ruleforge_continuous_session_destroy);
    write_frame(out.get(), "R");
    std::string frame;
    bool drain_required = false;
    while (read_frame(frame))
      execute(session.get(), out.get(), frame, drain_required);
    ruleforge_continuous_metrics_t metrics{};
    require(ruleforge_continuous_get_metrics(session.get(), &metrics), "read shutdown metrics");
    if (metrics.pending_result_batches != 0)
      throw std::runtime_error("unacknowledged batches at shutdown");
    if (drain_required)
      throw std::runtime_error("undrained rule work at shutdown");
    require(ruleforge_continuous_session_destroy(session.release()), "destroy session");
    require(ruleforge_program_close(program.get()), "close Program");
    require(ruleforge_program_destroy(program.release()), "destroy Program");
    return 0;
  } catch (std::exception const &error) {
    std::fprintf(stderr, "RulesForge stream worker: %s\n", error.what());
    return 1;
  }
}

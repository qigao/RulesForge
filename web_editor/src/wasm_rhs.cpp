#include "wasm_rhs.hpp"

#include "execution/rhs_backend_plan.hpp"
#include <turbowasm.h>

#include <array>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace rulesforge::web_editor {
namespace {

constexpr std::size_t kMaxModuleBytes = 4 * 1024 * 1024;
constexpr turbowasm_execution_options kExecutionLimit{1'000'000, true, nullptr, nullptr};

void checked(turbowasm_status status, char const* operation) {
    if (status == TURBOWASM_OK) return;
    std::string message = std::string(operation) + ": " + turbowasm_status_string(status);
    if (status == TURBOWASM_FUEL_EXHAUSTED) throw std::length_error(message);
    throw std::runtime_error(message);
}

turbowasm_name name(std::string_view text) {
    return {reinterpret_cast<uint8_t const*>(text.data()), static_cast<uint32_t>(text.size())};
}

bool is_name(turbowasm_name text, std::string_view expected) {
    return text.size == expected.size() &&
           std::string_view(reinterpret_cast<char const*>(text.bytes), text.size) == expected;
}

uint32_t find_export(turbowasm_module const& module, std::string_view expected,
                     std::span<cmeta_type_desc const* const> params, cmeta_type_desc const& result) {
    for (std::size_t i = 0; i < turbowasm_module_export_count(&module); ++i) {
        auto const& item = *turbowasm_module_export_at(&module, i);
        if (!is_name(item.name, expected)) continue;
        turbowasm_function_signature sig{};
        if (item.kind != TURBOWASM_EXTERN_FUNCTION ||
            !turbowasm_module_function_signature_get(&module, item.item_index, &sig) ||
            sig.param_count != params.size() || sig.result_count != 1 ||
            !cmeta_type_equal(turbowasm_module_function_result_type(&module, item.item_index, 0), &result)) {
            break;
        }
        for (uint32_t p = 0; p < sig.param_count; ++p) {
            if (!cmeta_type_equal(turbowasm_module_function_param_type(&module, item.item_index, p), params[p]))
                throw std::invalid_argument("Invalid RHS Wasm export parameters: " + std::string(expected));
        }
        return item.item_index;
    }
    throw std::invalid_argument("Invalid or missing RHS Wasm export: " + std::string(expected));
}

std::vector<uint8_t> read_module(std::string const& path) {
    std::filesystem::path file(std::u8string(path.begin(), path.end()));
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    auto size = in.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(kMaxModuleBytes))
        throw std::invalid_argument("RHS Wasm must be a readable nonempty module within 4 MiB: " + path);
    std::vector<uint8_t> bytes(static_cast<std::size_t>(size));
    in.exceptions(std::ios::badbit | std::ios::failbit);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

class Runner final : public RhsRunner {
public:
    Runner(turbowasm_module const& module, uint32_t execute_index) : execute_index_(execute_index) {
        checked(turbowasm_linker_init(&linker_.data), "Initialize RHS Wasm imports");
        constexpr static turbowasm_value_kind params[] = {TURBOWASM_VALUE_I32, TURBOWASM_VALUE_I32};
        constexpr static turbowasm_value_kind results[] = {TURBOWASM_VALUE_I32};
        constexpr static turbowasm_host_function_type type{params, 2, results, 1};
        checked(turbowasm_linker_define_host_function(&linker_.data, name("rulesforge"), name("request"),
              &type, host_request, this), "Bind RHS Wasm request import");
        checked(turbowasm_instance_create_linked(&instance_.data, &module, &linker_.data),
                "Instantiate RHS Wasm module");
    }

    void execute(std::size_t rule, RhsRequestHandler const& request) override {
        if (rule > std::numeric_limits<int32_t>::max()) throw std::length_error("RHS rule index overflow");
        struct Lease {
            Runner& runner;
            ~Lease() { runner.request_ = nullptr; runner.failure_ = nullptr; }
        } lease{*this};
        request_ = &request;
        turbowasm_value argument{};
        argument.kind = TURBOWASM_VALUE_I32;
        argument.as.i32 = static_cast<int32_t>(rule);
        auto result = invoke(execute_index_, {&argument, 1});
        if (result.kind != TURBOWASM_VALUE_I32 || result.as.i32 != 0)
            throw std::runtime_error("RHS Wasm rejected rule index or execution state");
    }

    uint64_t fingerprint(uint32_t index) {
        auto result = invoke(index, {});
        if (result.kind != TURBOWASM_VALUE_I64) throw std::runtime_error("Invalid RHS Wasm plan identifier");
        return static_cast<uint64_t>(result.as.i64);
    }

private:
    static turbowasm_status host_request(void* context, turbowasm_host_call*,
                                         turbowasm_value const* args, std::size_t,
                                         turbowasm_value* results, std::size_t,
                                         std::size_t* result_count, turbowasm_trap*) noexcept {
        auto& runner = *static_cast<Runner*>(context);
        try {
            if (!runner.request_) throw std::runtime_error("RHS Wasm requested a host action during admission");
            results[0].as.i32 = runner.failure_ ? -1 : (*runner.request_)(
                static_cast<RhsHostRequest>(args[0].as.i32), args[1].as.i32);
        } catch (...) {
            runner.failure_ = std::current_exception();
            results[0].as.i32 = -1;
        }
        results[0].kind = TURBOWASM_VALUE_I32;
        *result_count = 1;
        return TURBOWASM_OK;
    }

    turbowasm_value invoke(uint32_t index, std::span<turbowasm_value const> arguments) {
        turbowasm_value result{};
        std::size_t count = 0;
        turbowasm_trap trap{};
        auto status = turbowasm_instance_invoke_with_options(&instance_.data, index,
            arguments.data(), arguments.size(), &result, 1, &count, &trap, &kExecutionLimit);
        if (failure_) std::rethrow_exception(failure_);
        if (status == TURBOWASM_TRAPPED) {
            throw std::runtime_error(std::string("RHS Wasm trapped: ") + turbowasm_trap_string(trap));
        }
        checked(status, "Execute RHS Wasm");
        if (count != 1) throw std::runtime_error("RHS Wasm returned an invalid result count");
        return result;
    }

    struct Linker {
        turbowasm_linker data{};
        ~Linker() { if (data.impl) turbowasm_linker_destroy(&data); }
    } linker_;
    struct Instance {
        turbowasm_instance data{};
        ~Instance() { if (data.impl) turbowasm_instance_destroy(&data); }
    } instance_;
    uint32_t execute_index_;
    RhsRequestHandler const* request_ = nullptr;
    std::exception_ptr failure_;
};

} // namespace

struct WasmRhsModule::State {
    explicit State(std::string const& path) : bytes(read_module(path)) {}
    ~State() { if (module.impl) turbowasm_module_destroy(&module); }

    std::vector<uint8_t> const bytes;
    turbowasm_module module{};
    uint32_t execute_index = 0;
    uint32_t fingerprint_index = 0;
};

WasmRhsModule::WasmRhsModule(std::string const& path) : state_(std::make_unique<State>(path)) {
    auto& module = state_->module;
    turbowasm_runtime_config config{};
    config.limits = {kMaxModuleBytes, 32 * 1024 * 1024, 2 * 1024 * 1024, 1024};
    checked(turbowasm_module_load_borrowed_with_config(&module, state_->bytes.data(), state_->bytes.size(), &config),
            "Load RHS Wasm module");
    turbowasm_module_summary summary{};
    turbowasm_module_summary_get(&module, &summary);
    if (summary.has_start || turbowasm_module_import_count(&module) != 1)
        throw std::invalid_argument("RHS Wasm requires exactly one imported request function and no start function");
    auto const& import = *turbowasm_module_import_at(&module, 0);
    if (import.kind != TURBOWASM_EXTERN_FUNCTION || !is_name(import.module_name, "rulesforge") ||
        !is_name(import.name, "request")) throw std::invalid_argument("Invalid RHS Wasm host import");

    std::array const params{&cmeta_type_int32};
    state_->execute_index = find_export(module, "rulesforge_rhs_execute", params, cmeta_type_int32);
    state_->fingerprint_index = find_export(module, "rulesforge_rhs_plan_id", {}, cmeta_type_int64);
}

WasmRhsModule::~WasmRhsModule() = default;

void WasmRhsModule::verify(uint64_t plan_fingerprint) const {
    Runner runner(state_->module, state_->execute_index);
    if (runner.fingerprint(state_->fingerprint_index) != plan_fingerprint)
        throw std::invalid_argument("RHS Wasm plan does not match the Program bundle");
}

std::unique_ptr<RhsRunner> WasmRhsModule::create_runner() const {
    return std::make_unique<Runner>(state_->module, state_->execute_index);
}

} // namespace rulesforge::web_editor

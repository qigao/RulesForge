#include "script/script_provider.hpp"
#include <bindings/quickjs.hpp>

#include <algorithm>
#include <deque>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
struct QuickJsSession {
  struct Module { std::string name, source; };
  struct Export { size_t module, arity; std::string name; };
  std::vector<Module> modules;
  std::vector<Export> exports;
  rf_script_limits limits;
  std::thread::id owner = std::this_thread::get_id();
  bool active = false;
};

using Salts::QuickJS::Value;

struct Failure : std::runtime_error {
  int status;
  Failure(int status, std::string const& message) : std::runtime_error(message), status(status) {}
};

std::string copy_text(rf_script_text text) {
  if (!text.data) throw Failure(RF_SCRIPT_INVALID_ARGUMENT, "Missing QuickJS source or name");
  return std::string(text.data, text.size);
}

class Vm {
public:
  explicit Vm(rf_script_limits const& limits)
      : runtime_(JS_NewRuntime(), JS_FreeRuntime),
        limits_{limits.value_depth, limits.value_nodes, limits.value_bytes},
        remaining_polls_(std::min(limits.steps, limits.loops)) {
    if (!runtime_) throw std::bad_alloc();
    JS_SetMemoryLimit(runtime_.get(), limits.retained_bytes);
    JS_SetMaxStackSize(runtime_.get(), limits.stack_bytes);
    JS_SetCanBlock(runtime_.get(), false);
    JS_SetModuleLoaderFunc(runtime_.get(), nullptr,
        [](JSContext* ctx, const char* name, void*) -> JSModuleDef* {
          JS_ThrowReferenceError(ctx, "Module imports are unavailable: %s", name);
          return nullptr;
        }, nullptr);
    JS_SetInterruptHandler(runtime_.get(), [](JSRuntime*, void* opaque) -> int {
      auto& vm = *static_cast<Vm*>(opaque);
      if (vm.remaining_polls_ == 0) {
        vm.interrupted_ = true;
        return 1;
      }
      --vm.remaining_polls_;
      return 0;
    }, this);
    context_.reset(JS_NewContext(runtime_.get()));
    if (!context_) throw std::bad_alloc();
    auto object = checked(JS_NewObject(ctx()));
    object_class_ = JS_GetClassID(object.get());
    object_prototype_ = checked(JS_GetPrototype(ctx(), object.get()));
  }

  JSContext* ctx() const { return context_.get(); }
  salts_quickjs_limits limits() const { return limits_; }

  void require_no_jobs() const {
    if (JS_IsJobPending(runtime_.get()))
      throw Failure(RF_SCRIPT_UNSUPPORTED, "QuickJS CALL cannot schedule asynchronous jobs");
  }

  [[noreturn]] void fail(int status = RF_SCRIPT_RUNTIME_ERROR) const {
    if (interrupted_) throw Failure(RF_SCRIPT_LIMIT_EXCEEDED, "QuickJS interrupt budget exhausted");
    Value error(ctx(), JS_GetException(ctx()));
    size_t size = 0;
    auto* message = JS_ToCStringLen(ctx(), &size, error.get());
    if (!message) throw Failure(status, "QuickJS operation failed");
    struct TextLease {
      JSContext* context;
      const char* text;
      ~TextLease() { JS_FreeCString(context, text); }
    } lease{ctx(), message};
    throw Failure(status, "QuickJS: " + std::string(message, std::min(size, size_t{900})));
  }

  Value checked(JSValue raw, int status = RF_SCRIPT_RUNTIME_ERROR) const {
    Value value(ctx(), raw);
    if (value.is_exception()) fail(status);
    return value;
  }

  Value load(QuickJsSession::Module const& module) const {
    auto compiled = checked(JS_Eval(ctx(), module.source.c_str(), module.source.size(),
                                   module.name.c_str(), JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY),
                            RF_SCRIPT_COMPILE_ERROR);
    auto* definition = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(compiled.get()));
    auto evaluated = checked(JS_EvalFunction(ctx(), compiled.release()), RF_SCRIPT_COMPILE_ERROR);
    auto state = JS_PromiseState(ctx(), evaluated.get());
    if (state == JS_PROMISE_PENDING)
      throw Failure(RF_SCRIPT_UNSUPPORTED, "QuickJS module must initialize synchronously");
    if (state == JS_PROMISE_REJECTED) {
      JS_Throw(ctx(), JS_PromiseResult(ctx(), evaluated.get()));
      fail(RF_SCRIPT_COMPILE_ERROR);
    }
    require_no_jobs();
    return checked(JS_GetModuleNamespace(ctx(), definition));
  }

  Value function(JSValueConst module, QuickJsSession::Export const& spec) const {
    auto value = checked(JS_GetPropertyStr(ctx(), module, spec.name.c_str()));
    if (!JS_IsFunction(ctx(), value.get()) || JS_IsProxy(value.get()))
      throw Failure(RF_SCRIPT_VALIDATION_ERROR, "Missing QuickJS function export: " + spec.name);
    auto length = checked(JS_GetPropertyStr(ctx(), value.get(), "length"));
    double arity = 0;
    if (!JS_IsNumber(length.get()) || JS_ToFloat64(ctx(), &arity, length.get()) < 0 || arity != spec.arity)
      throw Failure(RF_SCRIPT_VALIDATION_ERROR, "QuickJS export arity mismatch: " + spec.name);
    return value;
  }

  bool plain_object(JSValueConst value) const {
    if (!JS_IsObject(value) || JS_GetClassID(value) != object_class_) return false;
    auto prototype = checked(JS_GetPrototype(ctx(), value));
    return JS_IsNull(prototype.get()) || JS_IsStrictEqual(ctx(), prototype.get(), object_prototype_.get());
  }

private:
  std::unique_ptr<JSRuntime, decltype(&JS_FreeRuntime)> runtime_;
  std::unique_ptr<JSContext, decltype(&JS_FreeContext)> context_{nullptr, JS_FreeContext};
  Value object_prototype_;
  JSClassID object_class_ = 0;
  salts_quickjs_limits limits_;
  uint32_t remaining_polls_;
  bool interrupted_ = false;
};

class Atom {
public:
  Atom(Vm const& vm, JSAtom atom) : ctx_(vm.ctx()), atom_(atom) {
    if (atom_ == JS_ATOM_NULL) vm.fail();
  }
  ~Atom() { JS_FreeAtom(ctx_, atom_); }
  Atom(Atom const&) = delete;
  JSAtom get() const { return atom_; }
private:
  JSContext* ctx_;
  JSAtom atom_;
};

class Values {
public:
  explicit Values(Vm const& vm) : vm_(vm) {}

  Value push(rf_script_value_view const& value, size_t depth = 1) {
    charge(sizeof(value), depth);
    auto* ctx = vm_.ctx();
    switch (value.kind) {
      case RF_SCRIPT_VALUE_NULL: return Value(ctx, JS_NULL);
      case RF_SCRIPT_VALUE_BOOL: {
        bool flag = value.as.boolean != 0;
        return push_scalar(cmeta_data_bool, &flag);
      }
      case RF_SCRIPT_VALUE_INT64: return push_scalar(cmeta_data_int64, &value.as.integer);
      case RF_SCRIPT_VALUE_NUMBER: return push_scalar(cmeta_data_double, &value.as.number);
      case RF_SCRIPT_VALUE_STRING:
        if (!value.as.string.data && value.as.string.size) invalid();
        charge_bytes(value.as.string.size);
        return vm_.checked(JS_NewStringLen(ctx, value.as.string.data ? value.as.string.data : "",
                                           value.as.string.size));
      case RF_SCRIPT_VALUE_ARRAY: {
        check_count(value.as.array.count);
        if (value.as.array.count && !value.as.array.items) invalid();
        auto array = vm_.checked(JS_NewArray(ctx));
        for (uint32_t i = 0; i < value.as.array.count; ++i) {
          auto item = push(value.as.array.items[i], depth + 1);
          if (JS_DefinePropertyValueUint32(ctx, array.get(), i, item.release(), JS_PROP_C_W_E) < 0)
            vm_.fail();
        }
        return array;
      }
      case RF_SCRIPT_VALUE_RECORD: {
        check_count(value.as.record.count);
        if (value.as.record.count && !value.as.record.entries) invalid();
        auto record = vm_.checked(JS_NewObjectProto(ctx, JS_NULL));
        for (size_t i = 0; i < value.as.record.count; ++i) {
          auto const& entry = value.as.record.entries[i];
          charge_bytes(entry.key.size);
          Atom key(vm_, JS_NewAtomLen(ctx, entry.key.data, entry.key.size));
          auto item = push(entry.value, depth + 1);
          if (JS_DefinePropertyValue(ctx, record.get(), key.get(), item.release(), JS_PROP_C_W_E) < 0)
            vm_.fail();
        }
        return record;
      }
    }
    invalid();
  }

  rf_script_value_view read(JSValueConst value, size_t depth = 1) {
    rf_script_value_view output{};
    charge(sizeof(output), depth);
    auto* ctx = vm_.ctx();
    if (JS_IsNull(value)) return output;
    if (JS_IsBool(value)) {
      bool flag = false;
      read_scalar(value, cmeta_data_bool, &flag);
      output.kind = RF_SCRIPT_VALUE_BOOL;
      output.as.boolean = flag;
    } else if (JS_IsNumber(value)) {
      output.kind = RF_SCRIPT_VALUE_NUMBER;
      read_scalar(value, cmeta_data_double, &output.as.number);
    } else if (JS_IsBigInt(value)) {
      output.kind = RF_SCRIPT_VALUE_INT64;
      read_scalar(value, cmeta_data_int64, &output.as.integer);
      auto exact = vm_.checked(JS_NewBigInt64(ctx, output.as.integer));
      if (!JS_IsStrictEqual(ctx, value, exact.get())) invalid();
    } else if (JS_IsString(value)) {
      output.kind = RF_SCRIPT_VALUE_STRING;
      output.as.string = text(value);
    } else if (JS_IsArray(value)) {
      int64_t length = 0;
      if (JS_GetLength(ctx, value, &length) < 0) vm_.fail();
      if (length < 0 || static_cast<uint64_t>(length) > std::numeric_limits<uint32_t>::max()) invalid();
      check_count(static_cast<size_t>(length));
      auto& items = arrays_.emplace_back(static_cast<size_t>(length));
      for (uint32_t i = 0; i < items.size(); ++i) {
        Atom key(vm_, JS_NewAtomUInt32(ctx, i));
        items[i] = read(property(value, key.get()).get(), depth + 1);
      }
      output.kind = RF_SCRIPT_VALUE_ARRAY;
      output.as.array = {items.data(), items.size()};
    } else if (vm_.plain_object(value)) {
      struct Properties {
        JSContext* context;
        JSPropertyEnum* items = nullptr;
        uint32_t count = 0;
        ~Properties() { if (items) JS_FreePropertyEnum(context, items, count); }
      } properties{ctx};
      if (JS_GetOwnPropertyNames(ctx, &properties.items, &properties.count, value,
                                 JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0) vm_.fail();
      check_count(properties.count);
      charge_bytes(properties.count * sizeof(rf_script_text));
      auto& entries = records_.emplace_back(properties.count);
      for (size_t i = 0; i < entries.size(); ++i) {
        auto key = properties.items[i].atom;
        auto name = vm_.checked(JS_AtomToValue(ctx, key));
        if (!JS_IsString(name.get())) invalid();
        entries[i] = {text(name.get()), read(property(value, key).get(), depth + 1)};
      }
      output.kind = RF_SCRIPT_VALUE_RECORD;
      output.as.record = {entries.data(), entries.size()};
    } else {
      invalid();
    }
    return output;
  }

private:
  Value push_scalar(cmeta_data_desc const& data, const void* value) const {
    JSValue output = JS_UNDEFINED;
    if (salts_quickjs_push_cmeta(vm_.ctx(), &data, value, vm_.limits(), &output) != CMETA_OK) vm_.fail();
    return Value(vm_.ctx(), output);
  }

  void read_scalar(JSValueConst value, cmeta_data_desc const& data, void* output) const {
    if (salts_quickjs_read_cmeta(vm_.ctx(), value, &data, output, vm_.limits()) != CMETA_OK) invalid();
  }

  Value property(JSValueConst object, JSAtom key) const {
    auto* ctx = vm_.ctx();
    JSPropertyDescriptor desc{};
    int found = JS_GetOwnProperty(ctx, &desc, object, key);
    if (found < 0) vm_.fail();
    if (!found) invalid();
    Value value(ctx, desc.value), getter(ctx, desc.getter), setter(ctx, desc.setter);
    if (desc.flags & JS_PROP_GETSET) invalid();
    return value;
  }

  rf_script_text text(JSValueConst value) {
    auto* ctx = vm_.ctx();
    size_t size = 0;
    auto* data = JS_ToCStringLen(ctx, &size, value);
    if (!data) vm_.fail();
    struct Lease {
      JSContext* ctx;
      const char* data;
      ~Lease() { JS_FreeCString(ctx, data); }
    } lease{ctx, data};
    charge_bytes(size);
    auto& text = strings_.emplace_back(data, size);
    return {text.data(), text.size()};
  }

  [[noreturn]] static void invalid() {
    throw Failure(RF_SCRIPT_VALIDATION_ERROR, "Unsupported QuickJS value for a typed CALL");
  }

  [[noreturn]] static void limit() {
    throw Failure(RF_SCRIPT_LIMIT_EXCEEDED, "QuickJS value resource limit exceeded");
  }

  void check_count(size_t count) const {
    if (count > vm_.limits().max_items - nodes_ || count > std::numeric_limits<uint32_t>::max() ||
        count > (vm_.limits().max_bytes - bytes_) / sizeof(rf_script_value_view)) limit();
  }

  void charge_bytes(size_t size) {
    if (size > vm_.limits().max_bytes - bytes_) limit();
    bytes_ += size;
  }

  void charge(size_t size, size_t depth) {
    if (depth > vm_.limits().max_depth || nodes_ == vm_.limits().max_items) limit();
    ++nodes_;
    charge_bytes(size);
  }

  Vm const& vm_;
  size_t bytes_ = 0, nodes_ = 0;
  std::deque<std::string> strings_;
  std::deque<std::vector<rf_script_value_view>> arrays_;
  std::deque<std::vector<rf_script_record_entry_view>> records_;
};

int open_impl(void*, rf_script_open* request) {
  if (!request || request->struct_size != sizeof(*request)) return RF_SCRIPT_INVALID_ARGUMENT;
  request->session = nullptr;
  if (request->native_plugin_count || request->require_replayable)
    return rf_script_failure(request->diagnostic, RF_SCRIPT_UNSUPPORTED,
                             "QuickJS supports synchronous sessions without native modules or replay");
  if (!request->modules || !request->module_count || !request->exports || !request->export_count)
    return rf_script_failure(request->diagnostic, RF_SCRIPT_INVALID_ARGUMENT, "Empty QuickJS deployment");
  try {
    auto session = std::make_unique<QuickJsSession>();
    session->limits = request->limits;
    session->modules.reserve(request->module_count);
    for (size_t i = 0; i < request->module_count; ++i) {
      auto const& module = request->modules[i];
      if (module.source.size > session->limits.source_bytes)
        throw Failure(RF_SCRIPT_LIMIT_EXCEEDED, "QuickJS source limit exceeded");
      session->modules.push_back({copy_text(module.name), copy_text(module.source)});
    }
    session->exports.reserve(request->export_count);
    for (size_t i = 0; i < request->export_count; ++i) {
      auto const& spec = request->exports[i];
      if (spec.module_index >= session->modules.size())
        throw Failure(RF_SCRIPT_INVALID_ARGUMENT, "Invalid QuickJS module index");
      auto name = copy_text(spec.name);
      if (name.find('\0') != std::string::npos || spec.arity > std::numeric_limits<int>::max())
        throw Failure(RF_SCRIPT_INVALID_ARGUMENT, "Invalid QuickJS export name or arity");
      session->exports.push_back({spec.module_index, spec.arity, std::move(name)});
    }
    for (size_t i = 0; i < session->modules.size(); ++i) {
      Vm vm(session->limits);
      auto module = vm.load(session->modules[i]);
      for (auto const& spec : session->exports) {
        if (spec.module == i) vm.function(module.get(), spec);
      }
    }
    request->session = reinterpret_cast<rf_script_session*>(session.release());
    return RF_SCRIPT_OK;
  } catch (Failure const& e) {
    return rf_script_failure(request->diagnostic, e.status, e.what());
  } catch (std::bad_alloc const&) {
    return rf_script_failure(request->diagnostic, RF_SCRIPT_OUT_OF_MEMORY, "QuickJS session allocation failed");
  } catch (std::exception const& e) {
    return rf_script_failure(request->diagnostic, RF_SCRIPT_RUNTIME_ERROR, e.what());
  }
}

int invoke_impl(void*, rf_script_call* request) {
  if (!request || request->struct_size != sizeof(*request) || !request->session || !request->sink)
    return RF_SCRIPT_INVALID_ARGUMENT;
  auto& session = *reinterpret_cast<QuickJsSession*>(request->session);
  if (session.owner != std::this_thread::get_id())
    return rf_script_failure(request->diagnostic, RF_SCRIPT_WRONG_THREAD, "QuickJS session owner thread mismatch");
  if (session.active)
    return rf_script_failure(request->diagnostic, RF_SCRIPT_REENTRANT_CALL, "Reentrant QuickJS call");
  if (request->binding >= session.exports.size() ||
      request->argument_count != session.exports[request->binding].arity ||
      (request->argument_count && !request->arguments))
    return rf_script_failure(request->diagnostic, RF_SCRIPT_INVALID_ARGUMENT, "Invalid QuickJS binding arguments");
  session.active = true;
  struct Active { bool& value; ~Active() { value = false; } } active{session.active};
  try {
    auto const& spec = session.exports[request->binding];
    Vm vm(session.limits);
    auto module = vm.load(session.modules[spec.module]);
    auto function = vm.function(module.get(), spec);
    Values input(vm);
    std::vector<Value> owned;
    std::vector<JSValueConst> arguments;
    owned.reserve(request->argument_count);
    arguments.reserve(request->argument_count);
    for (size_t i = 0; i < request->argument_count; ++i) {
      owned.push_back(input.push(request->arguments[i]));
      arguments.push_back(owned.back().get());
    }
    auto value = vm.checked(JS_Call(vm.ctx(), function.get(), JS_UNDEFINED,
                                    static_cast<int>(arguments.size()), arguments.data()));
    if (JS_IsPromise(value.get()))
      throw Failure(RF_SCRIPT_UNSUPPORTED, "QuickJS CALL must return synchronously");
    vm.require_no_jobs();
    Values output(vm);
    auto result = output.read(value.get());
    int status = request->sink(request->sink_context, &result);
    if (status) rf_script_failure(request->diagnostic, status, "Script result rejected by host");
    return status;
  } catch (Failure const& e) {
    return rf_script_failure(request->diagnostic, e.status, e.what());
  } catch (std::bad_alloc const&) {
    return rf_script_failure(request->diagnostic, RF_SCRIPT_OUT_OF_MEMORY, "QuickJS call allocation failed");
  } catch (std::exception const& e) {
    return rf_script_failure(request->diagnostic, RF_SCRIPT_RUNTIME_ERROR, e.what());
  }
}

int close_impl(void*, rf_script_close* request) {
  if (!request || request->struct_size != sizeof(*request) || !request->session)
    return RF_SCRIPT_INVALID_ARGUMENT;
  auto* session = reinterpret_cast<QuickJsSession*>(request->session);
  if (session->owner != std::this_thread::get_id())
    return rf_script_failure(request->diagnostic, RF_SCRIPT_WRONG_THREAD, "QuickJS session owner thread mismatch");
  if (session->active)
    return rf_script_failure(request->diagnostic, RF_SCRIPT_REENTRANT_CALL, "QuickJS call is active");
  delete session;
  request->session = nullptr;
  return RF_SCRIPT_OK;
}
} // namespace

RF_SCRIPT_PLUGIN(rulesforge_quickjs, "rulesforge.quickjs", RulesForgeQuickJs);

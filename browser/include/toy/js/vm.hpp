// Phase 8 — JavaScript VM: heap, precise safe-point mark-sweep GC, conversions,
// property access, calls/constructs, promises, microtasks & virtual-clock timers.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "toy/js/parser.hpp"
#include "toy/js/value.hpp"

namespace toy::js {

struct VmLimits {
    uint64_t max_steps = 5'000'000;
    uint32_t max_call_depth = 128;
    size_t max_string_bytes = 16u * 1024u * 1024u;
    uint32_t max_array_length = 1'000'000;
    size_t gc_threshold_bytes = 4u * 1024u * 1024u;
    uint64_t rng_seed = 0x9E3779B97F4A7C15ull;
};

enum class CompletionKind : uint8_t { kNormal, kReturn, kThrow, kBreak, kContinue };

struct Completion {
    CompletionKind kind = CompletionKind::kNormal;
    Value value;
    std::string label;

    static Completion normal(Value v = {}) { return {CompletionKind::kNormal, v, {}}; }
    static Completion ret(Value v) { return {CompletionKind::kReturn, v, {}}; }
    static Completion thrown(Value v) { return {CompletionKind::kThrow, v, {}}; }
    bool is_abrupt() const { return kind != CompletionKind::kNormal; }
};

struct EvalResult {
    bool ok = false;
    Value value;
    Value exception;
    std::string error;
};

struct StackFrame {
    std::string name;
    std::string file;
    uint32_t line = 0;
};

struct TimerTask {
    uint32_t id = 0;
    double due_ms = 0;
    uint64_t seq = 0;
    Value callback;
    std::vector<Value> args;
    double repeat_ms = 0;  // 0 => one-shot setTimeout
    bool cancelled = false;
};

// Microtask / macrotask job: native thunk whose captured Values live in `closure`.
struct Job {
    Object* closure = nullptr;
    NativeFn fn = nullptr;
    std::string label;
};

class Vm {
public:
    using LogSink = std::function<void(std::string_view level, const std::string& line)>;

    explicit Vm(VmLimits limits = {});
    ~Vm();
    Vm(const Vm&) = delete;
    Vm& operator=(const Vm&) = delete;

    // ---- Heap allocation (all tracked for precise safe-point GC) ----
    Object* new_object(Object* proto = nullptr, ObjKind kind = ObjKind::kOrdinary);
    Object* new_array(std::vector<Value> elems = {});
    GcString* new_string(std::string utf8);
    GcString* intern(std::string_view utf8);
    EnvObj* new_env(EnvObj* parent, bool function_scope = false);
    Value str(std::string_view utf8) { return Value::from_string(intern(utf8)); }
    Value str_owned(std::string utf8) { return Value::from_string(new_string(std::move(utf8))); }
    Object* new_native(std::string name, NativeFn fn, int length = 0, Object* closure = nullptr,
                       bool constructable = false);
    Object* make_function(const Node* node, EnvObj* env, Value lexical_this = {},
                          bool has_lexical_this = false);

    void retain_arena(AstArena arena);
    void add_root_object(Object* obj) { extra_roots_.push_back(obj); }
    void remove_root_object(Object* obj) { std::erase(extra_roots_, obj); }
    void add_root_env(EnvObj* env) { extra_env_roots_.push_back(env); }
    void clear_extra_roots() {
        extra_roots_.clear();
        extra_env_roots_.clear();
    }
    void collect_garbage();
    size_t heap_object_count() const { return objects_.size(); }
    size_t heap_bytes() const { return allocated_bytes_; }
    uint64_t gc_cycles() const { return gc_cycles_; }
    double gc_last_pause_ms() const { return gc_last_pause_ms_; }
    double gc_max_pause_ms() const { return gc_max_pause_ms_; }
    double gc_total_pause_ms() const { return gc_total_pause_ms_; }

    // ---- Global environment & script evaluation ----
    Object* global_object() const { return global_object_; }
    EnvObj* global_env() const { return global_env_; }
    void set_global(std::string_view name, Value v, bool deletable = false);
    std::optional<Value> get_global(std::string_view name) const;

    EvalResult execute(std::string_view source, std::string filename = "<script>");
    EvalResult execute_in_env(std::string_view source, EnvObj* env,
                              std::string filename = "<inline>");
    EvalResult eval_expression(std::string_view source, EnvObj* env = nullptr);

    Value call(Value fn, Value this_val, const std::vector<Value>& args, Completion& out);
    Value call_from_host(Value fn, Value this_val, const std::vector<Value>& args, Completion& out);
    Value construct(Value fn, const std::vector<Value>& args, Value new_target, Completion& out);

    // ---- Conversions (ECMAScript §7.1) ----
    bool to_boolean(Value v) const;
    Value to_primitive(Value v, bool prefer_string, Completion& out);
    double to_number(Value v, Completion& out);
    std::string to_utf8(Value v, Completion& out);
    Value to_js_string(Value v, Completion& out);
    Object* to_object(Value v, Completion& out);
    int32_t to_int32(Value v, Completion& out);
    uint32_t to_uint32(Value v, Completion& out);
    double to_integer_or_infinity(Value v, Completion& out);
    bool loose_equals(Value a, Value b, Completion& out);

    // ---- Properties ----
    Value get_prop(Value base, std::string_view key, Completion& out);
    Value get_prop_v(Value base, Value key, Completion& out);
    bool set_prop(Value base, std::string key, Value val, bool strict, Completion& out);
    bool set_prop_v(Value base, Value key, Value val, bool strict, Completion& out);
    bool delete_prop(Value base, std::string_view key, Completion& out);
    bool has_prop(Value base, std::string_view key, Completion& out);
    void define_own(Object* obj, std::string key, Property prop);
    void define_method(Object* obj, std::string_view name, NativeFn fn, int length = 0,
                       Object* closure = nullptr);

    // ---- Errors & stack ----
    Value make_error(std::string_view name, std::string_view message);
    Completion throw_error(std::string_view name, std::string_view message);
    Value raise(std::string_view name, std::string_view message) {
        throw_error(name, message);
        return {};
    }
    bool has_exception() const { return pending_exception_.has_value(); }
    Value rethrow(const Completion& c) {
        if (c.kind == CompletionKind::kThrow && !pending_exception_) pending_exception_ = c.value;
        return {};
    }
    Value take_exception() {
        if (!pending_exception_) return {};
        Value v = *pending_exception_;
        pending_exception_.reset();
        return v;
    }
    std::string format_exception(Value exc);
    const std::vector<StackFrame>& call_stack() const { return stack_; }
    std::string current_file() const { return current_file_; }
    void set_current_file(std::string f) { current_file_ = std::move(f); }

    // ---- Promises, microtasks & virtual timers ----
    Object* new_promise();
    Value promise_resolve_value(Value v);
    void settle_promise(Object* promise, bool fulfilled, Value result);
    Object* promise_then(Object* promise, Value on_ok, Value on_err);
    Object* make_promise_capability(Object* promise, bool is_resolve);
    void enqueue_job(Object* closure, NativeFn fn, std::string label = "microtask");
    size_t drain_microtasks(uint64_t max_jobs = 100000);

    uint32_t set_timer(Value callback, double delay_ms, std::vector<Value> args, bool interval);
    void clear_timer(uint32_t id);
    double now_ms() const { return now_ms_; }
    size_t pending_timer_count() const;
    // Runs ready microtasks + timers up to `advance_ms` of virtual time.
    // Returns true if quiescent (no pending microtasks or timers).
    bool run_event_loop(double advance_ms = 1e9, uint64_t max_turns = 10000);
    void enqueue_macrotask(Object* closure, NativeFn fn, double delay_ms = 0.0,
                           std::string label = "task");

    // Named-property hooks for host objects (CSSStyleDeclaration, dataset, DOMTokenList, ...).
    // Return true from host_get_hook if `key` was handled (setting *out).
    std::function<bool(Vm&, Object*, std::string_view key, Value* out)> host_get_hook;
    std::function<bool(Vm&, Object*, const std::string& key, Value val)> host_set_hook;
    // Additional virtual own keys on host objects (dataset.*, classList[0..n], style.*).
    std::function<std::vector<std::string>(Vm&, Object*, bool enumerable_only)> host_keys_hook;
    LogSink log_sink;
    std::vector<std::string> unhandled_rejections;
    Object* suspended_sentinel() const { return suspended_sentinel_; }

    // ---- Well-known prototypes / constructors (populated by install_builtins) ----
    struct Builtins {
        Object* object_proto = nullptr;
        Object* function_proto = nullptr;
        Object* array_proto = nullptr;
        Object* string_proto = nullptr;
        Object* number_proto = nullptr;
        Object* boolean_proto = nullptr;
        Object* error_proto = nullptr;
        Object* promise_proto = nullptr;
        Object* regexp_proto = nullptr;
        Object* iterator_proto = nullptr;
        Object* array_iterator_proto = nullptr;
        Object* set_proto = nullptr;
        Object* map_proto = nullptr;

        Object* object_ctor = nullptr;
        Object* array_ctor = nullptr;
        Object* function_ctor = nullptr;
        Object* promise_ctor = nullptr;
        Object* string_ctor = nullptr;
        Object* regexp_ctor = nullptr;
        std::unordered_map<std::string, Object*, util::TransparentStringHash, std::equal_to<>>
            error_ctors;
    } builtins;

    const VmLimits& limits() const { return limits_; }
    uint64_t steps_used() const { return steps_used_; }
    void reset_fuel() { steps_used_ = 0; }
    bool consume_step();
    int depth() const { return depth_; }
    double next_random();
    Object* make_array_iterator(std::vector<Value> items, int kind = 0);
    static const std::vector<Value>& empty_args();

    // Interpreter internals (used by src/js/interp.cpp).
    struct DepthGuard {
        Vm& vm;
        explicit DepthGuard(Vm& v) : vm(v) { ++vm.depth_; }
        ~DepthGuard() {
            if (--vm.depth_ == 0 && vm.allocated_bytes_ >= vm.next_gc_bytes_) {
                vm.collect_garbage();
            }
        }
    };

    void enqueue_promise_reactions(Object* promise);
    void perform_then(Object* promise, Value on_ok, Value on_err, Object* cap_promise,
                      Object* cap_resolve, Object* cap_reject);
    void check_unhandled_rejections();

    // Host hooks invoked synchronously when `__toyAwait` yields or settles.
    Value call_internal(Value fn, Value this_val, const std::vector<Value>& args,
                        Value new_target, bool is_construct, Completion& out);
    void push_frame(std::string name, uint32_t line) {
        stack_.push_back(StackFrame{std::move(name), current_file_, line});
    }
    void pop_frame() {
        if (!stack_.empty()) stack_.pop_back();
    }

    // Synchronous `for-in` / `for-of` materializers shared with CPS lowering.
    std::vector<Value> iter_values(Value iterable, Completion& out);
    std::vector<Value> iter_keys(Value obj, Completion& out);

    void install_intrinsics();
    void install_toy_helpers();

private:
    void mark_value(const Value& v, std::vector<GcHeader*>& worklist);
    void mark_header(GcHeader* h, std::vector<GcHeader*>& worklist);
    void trace_object(Object* o, std::vector<GcHeader*>& worklist);
    void trace_env(EnvObj* e, std::vector<GcHeader*>& worklist);
    std::string capture_stack() const;
    Value get_own_or_proto(Object* obj, std::string_view key, Value receiver, Completion& out);

    VmLimits limits_;
    std::vector<std::unique_ptr<Object>> objects_;
    std::vector<std::unique_ptr<EnvObj>> envs_;
    std::vector<std::unique_ptr<GcString>> strings_;
    std::unordered_map<std::string, GcString*, util::TransparentStringHash, std::equal_to<>>
        interned_;
    std::vector<GcHeader*> gc_worklist_;  // reused across GC cycles (capacity retained)
    std::vector<std::shared_ptr<AstArena>> arenas_;

    std::vector<Object*> extra_roots_;
    std::vector<EnvObj*> extra_env_roots_;
    std::vector<GcString*> pinned_strings_;

    uint64_t mark_epoch_ = 0;
    uint64_t gc_cycles_ = 0;
    double gc_last_pause_ms_ = 0.0;
    double gc_max_pause_ms_ = 0.0;
    double gc_total_pause_ms_ = 0.0;
    size_t allocated_bytes_ = 0;
    size_t next_gc_bytes_ = 4u * 1024u * 1024u;
    uint64_t steps_used_ = 0;
    int depth_ = 0;

    Object* global_object_ = nullptr;
    EnvObj* global_env_ = nullptr;
    Object* suspended_sentinel_ = nullptr;

    std::deque<Job> microtasks_;
    std::vector<TimerTask> timers_;
    uint32_t next_timer_id_ = 1;
    uint64_t next_timer_seq_ = 1;
    double now_ms_ = 0.0;
    uint64_t rng_state_ = 0;

    std::vector<StackFrame> stack_;
    std::string current_file_ = "<script>";
    bool in_thenable_job_ = false;
    std::optional<Value> pending_exception_;

    friend class Interpreter;
};

void install_builtins(Vm& vm);
std::shared_ptr<void> compile_regexp(std::string_view pattern, std::string_view flags,
                                     std::string& error);
struct RegexMatch {
    bool matched = false;
    size_t start = 0;  // UTF-16 code-unit index into input
    size_t end = 0;    // UTF-16 code-unit index (exclusive)
    std::vector<std::optional<std::u16string>> captures;  // [0] = whole match
};
RegexMatch regexp_exec(const void* compiled, std::string_view pattern, std::string_view flags,
                       std::string_view input, size_t start_byte);

}  // namespace toy::js

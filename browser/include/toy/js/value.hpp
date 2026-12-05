// Phase 8 — JavaScript values, property tables, and garbage-collected heap objects.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "toy/util/string.hpp"

#include "toy/js/ast.hpp"

namespace toy::js {

struct Object;
struct EnvObj;
struct GcString;
struct GcNode;
class Vm;

enum class ValueTag : uint8_t { kUndefined, kNull, kBool, kNumber, kString, kObject };

struct UndefinedT {};
inline constexpr UndefinedT kUndefined{};

struct Value {
    ValueTag tag = ValueTag::kUndefined;
    union Payload {
        bool boolean;
        double number;
        GcString* string;
        GcNode* gc;
        constexpr Payload() : gc(nullptr) {}
    } u{};

    constexpr Value() = default;
    constexpr Value(UndefinedT) : tag(ValueTag::kUndefined), u{} {}
    constexpr Value(std::nullptr_t) : tag(ValueTag::kNull), u{} {}
    constexpr Value(bool b) : tag(ValueTag::kBool) { u.boolean = b; }
    Value(double n) : tag(ValueTag::kNumber) { u.number = n; }
    Value(int n) : tag(ValueTag::kNumber) { u.number = static_cast<double>(n); }
    Value(GcString* s) : tag(ValueTag::kString) { u.string = s; }
    Value(Object* o) : tag(o ? ValueTag::kObject : ValueTag::kNull) { u.gc = reinterpret_cast<GcNode*>(o); }

    static Value from_string(GcString* s) {
        Value v;
        v.tag = ValueTag::kString;
        v.u.string = s;
        return v;
    }

    bool is_undefined() const { return tag == ValueTag::kUndefined; }
    bool is_null() const { return tag == ValueTag::kNull; }
    bool is_nullish() const { return is_undefined() || is_null(); }
    bool is_bool() const { return tag == ValueTag::kBool; }
    bool is_number() const { return tag == ValueTag::kNumber; }
    bool is_string() const { return tag == ValueTag::kString; }
    bool is_object() const { return tag == ValueTag::kObject; }
    bool as_bool() const { return u.boolean; }
    double as_number() const { return u.number; }
    GcString* as_string() const { return u.string; }
    Object* as_object() const { return reinterpret_cast<Object*>(u.gc); }

    bool same_value(const Value& other) const;
    bool strict_equals(const Value& other) const;
};

enum PropAttr : uint8_t {
    kWritable = 1,
    kEnumerable = 2,
    kConfigurable = 4,
    kDefaultAttrs = kWritable | kEnumerable | kConfigurable,
    kBuiltinAttrs = kWritable | kConfigurable,
};

struct Property {
    Value value;
    Object* getter = nullptr;
    Object* setter = nullptr;
    uint8_t attrs = kDefaultAttrs;
    bool accessor = false;

    bool writable() const { return (attrs & kWritable) != 0; }
    bool enumerable() const { return (attrs & kEnumerable) != 0; }
    bool configurable() const { return (attrs & kConfigurable) != 0; }
};

// Insertion-ordered property table; array-index keys are enumerated first in ascending order.
class PropertyTable {
public:
    Property* find(std::string_view key);
    const Property* find(std::string_view key) const;
    Property& set(std::string key, Property prop);
    bool erase(std::string_view key);
    void clear() {
        slots_.clear();
        index_.clear();
        indexed_ = false;
    }
    size_t size() const { return slots_.size(); }
    std::vector<std::string> own_keys(bool enumerable_only) const;

    struct Slot {
        std::string key;
        Property prop;
    };
    const std::vector<Slot>& slots() const { return slots_; }

private:
    // Objects with <= 8 properties scan `slots_` linearly in cache-friendly order with
    // ZERO hash-table allocation and ZERO duplicate key strings. `index_` is materialized
    // lazily on the 9th property and uses heterogeneous string_view lookup.
    static constexpr size_t kLinearMax = 8;
    void build_index();

    std::vector<Slot> slots_;
    std::unordered_map<std::string, size_t, util::TransparentStringHash, std::equal_to<>> index_;
    bool indexed_ = false;
};

bool parse_array_index(std::string_view key, uint32_t& out);

enum class GcTag : uint8_t { kString = 1, kEnv = 2, kObject = 3 };

struct GcHeader {
    uint64_t mark_epoch = 0;
    GcTag gc_tag = GcTag::kObject;
};

struct GcString : GcHeader {
    GcString() { gc_tag = GcTag::kString; }
    std::string utf8;
    mutable int64_t cached_u16_len = -1;
    size_t u16_length() const;
};

enum class ObjKind : uint8_t {
    kOrdinary,
    kArray,
    kFunction,
    kNativeFunction,
    kBoundFunction,
    kPromise,
    kError,
    kRegExp,
    kBoxedPrimitive,
    kIterator,
    kSet,
    kMap,
};

struct CallContext {
    Value this_val;
    const std::vector<Value>& args;
    Object* callee = nullptr;       // function object (native closure slots live on it)
    Object* closure_obj = nullptr;  // captured GC object for native closures
    Value new_target;
    Vm& vm;

    Value arg(size_t i) const { return i < args.size() ? args[i] : Value(); }
};

using NativeFn = Value (*)(CallContext&);

struct EnvObj : GcHeader {
    EnvObj() { gc_tag = GcTag::kEnv; }
    struct Binding {
        Value value;
        bool is_const = false;
        bool initialized = true;
        bool deletable = false;
    };
    EnvObj* parent = nullptr;
    std::unordered_map<std::string, Binding, util::TransparentStringHash, std::equal_to<>> vars;
    Value this_value;
    Object* with_object = nullptr;  // object environment record (inline handlers / `with`)
    bool has_this = false;
    bool function_scope = false;
};

struct ArrayData {
    std::vector<Value> elems;
    std::vector<bool> present;  // sparse array holes (parallel to elems)
};

struct FunctionData {
    const Node* node = nullptr;  // NodeKind::kFunction (owned by Vm-retained AstArena)
    EnvObj* env = nullptr;
    Value lexical_this;          // captured this for arrow functions
    bool has_lexical_this = false;
    bool is_async = false;
    bool is_arrow = false;
};

struct NativeData {
    NativeFn fn = nullptr;
    Object* closure_obj = nullptr;
    int length = 0;
    bool constructable = false;
};

struct BoundData {
    Value target;
    Value bound_this;
    std::vector<Value> bound_args;
};

enum class PromiseState : uint8_t { kPending, kFulfilled, kRejected };

struct PromiseReaction {
    Value on_fulfilled;
    Value on_rejected;
    Object* next_promise = nullptr;
    Object* next_resolve = nullptr;
    Object* next_reject = nullptr;
};

struct PromiseData {
    PromiseState state = PromiseState::kPending;
    Value result;
    std::vector<PromiseReaction> reactions;
    bool handled = false;
    bool reported_unhandled = false;
};

struct ErrorData {
    std::string name;
    std::string stack;
};

struct RegExpData {
    std::string pattern;
    std::string flags;
    // Compiled program lives in src/js/regexp.cpp.
    std::shared_ptr<void> compiled;
};

struct BoxedData {
    Value primitive;
};

struct IteratorData {
    Value target;       // array / string / entries array
    std::vector<Value> items;
    size_t pos = 0;
    int kind = 0;       // 0=values, 1=keys, 2=entries
};

struct SetData {
    std::vector<Value> items;
    std::vector<bool> alive;
};

struct MapData {
    std::vector<std::pair<Value, Value>> entries;
    std::vector<bool> alive;
};

struct Object : GcHeader {
    Object() { gc_tag = GcTag::kObject; }
    ObjKind kind = ObjKind::kOrdinary;
    Object* prototype = nullptr;
    PropertyTable props;
    bool extensible = true;
    uint8_t host_kind = 0;  // 0=none; >=1 dispatched via Vm::host_get_hook / host_set_hook
    void* host_ptr = nullptr;  // non-owning host context (never traced by GC)
    std::string class_name = "Object";

    std::variant<std::monostate, ArrayData, FunctionData, NativeData, BoundData, PromiseData,
                 ErrorData, RegExpData, BoxedData, IteratorData, SetData, MapData>
        data;

    ArrayData* as_array() { return std::get_if<ArrayData>(&data); }
    const ArrayData* as_array() const { return std::get_if<ArrayData>(&data); }
    FunctionData* as_function() { return std::get_if<FunctionData>(&data); }
    NativeData* as_native() { return std::get_if<NativeData>(&data); }
    BoundData* as_bound() { return std::get_if<BoundData>(&data); }
    PromiseData* as_promise() { return std::get_if<PromiseData>(&data); }
    ErrorData* as_error() { return std::get_if<ErrorData>(&data); }
    RegExpData* as_regexp() { return std::get_if<RegExpData>(&data); }
    IteratorData* as_iterator() { return std::get_if<IteratorData>(&data); }
    SetData* as_set() { return std::get_if<SetData>(&data); }
    MapData* as_map() { return std::get_if<MapData>(&data); }
    bool callable() const {
        return kind == ObjKind::kFunction || kind == ObjKind::kNativeFunction ||
               kind == ObjKind::kBoundFunction;
    }
};

// ECMAScript number -> string (shortest round-trip with JS fixed/exponential cutoffs).
std::string number_to_string(double d);

// UTF-16 code-unit conversions (WTF-8 preserves lone surrogates losslessly).
std::u16string utf8_to_u16(std::string_view utf8);
std::string u16_to_utf8(std::u16string_view u16);

}  // namespace toy::js

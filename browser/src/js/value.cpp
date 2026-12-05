#include "toy/js/value.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>

namespace toy::js {

bool Value::same_value(const Value& other) const {
    if (tag != other.tag) return false;
    if (tag == ValueTag::kNumber) {
        const double a = u.number, b = other.u.number;
        if (std::isnan(a) && std::isnan(b)) return true;
        if (a == 0.0 && b == 0.0) return std::signbit(a) == std::signbit(b);
        return a == b;
    }
    return strict_equals(other);
}

bool Value::strict_equals(const Value& other) const {
    if (tag != other.tag) return false;
    switch (tag) {
        case ValueTag::kUndefined:
        case ValueTag::kNull:
            return true;
        case ValueTag::kBool:
            return u.boolean == other.u.boolean;
        case ValueTag::kNumber:
            return u.number == other.u.number;
        case ValueTag::kString:
            return u.string == other.u.string || u.string->utf8 == other.u.string->utf8;
        case ValueTag::kObject:
            return u.gc == other.u.gc;
    }
    return false;
}

bool parse_array_index(std::string_view key, uint32_t& out) {
    if (key.empty() || key.size() > 10) return false;
    if (key.size() > 1 && key[0] == '0') return false;
    uint64_t v = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v >= 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

void PropertyTable::build_index() {
    index_.clear();
    index_.reserve(slots_.size() * 2);
    for (size_t i = 0; i < slots_.size(); ++i) index_.emplace(slots_[i].key, i);
    indexed_ = true;
}

Property* PropertyTable::find(std::string_view key) {
    if (!indexed_) {
        for (auto& s : slots_) {
            if (s.key == key) return &s.prop;
        }
        return nullptr;
    }
    auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    return &slots_[it->second].prop;
}

const Property* PropertyTable::find(std::string_view key) const {
    if (!indexed_) {
        for (const auto& s : slots_) {
            if (s.key == key) return &s.prop;
        }
        return nullptr;
    }
    auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    return &slots_[it->second].prop;
}

Property& PropertyTable::set(std::string key, Property prop) {
    if (!indexed_) {
        for (auto& s : slots_) {
            if (s.key == key) {
                s.prop = prop;
                return s.prop;
            }
        }
        slots_.push_back(Slot{std::move(key), prop});
        if (slots_.size() > kLinearMax) build_index();
        return slots_.back().prop;
    }
    if (auto it = index_.find(key); it != index_.end()) {
        slots_[it->second].prop = prop;
        return slots_[it->second].prop;
    }
    const size_t idx = slots_.size();
    slots_.push_back(Slot{std::move(key), prop});
    index_.emplace(slots_.back().key, idx);
    return slots_.back().prop;
}

bool PropertyTable::erase(std::string_view key) {
    if (!indexed_) {
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].key == key) {
                slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(i));
                return true;
            }
        }
        return false;
    }
    auto it = index_.find(key);
    if (it == index_.end()) return false;
    const size_t pos = it->second;
    index_.erase(it);
    slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(pos));
    if (slots_.size() <= kLinearMax / 2) {
        index_.clear();
        indexed_ = false;
        return true;
    }
    for (auto& [k, v] : index_) {
        if (v > pos) --v;
    }
    return true;
}

std::vector<std::string> PropertyTable::own_keys(bool enumerable_only) const {
    std::vector<std::pair<uint32_t, const Slot*>> indices;
    std::vector<const Slot*> names;
    for (const auto& s : slots_) {
        if (enumerable_only && !s.prop.enumerable()) continue;
        uint32_t idx = 0;
        if (parse_array_index(s.key, idx)) indices.emplace_back(idx, &s);
        else names.push_back(&s);
    }
    std::sort(indices.begin(), indices.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::string> out;
    out.reserve(indices.size() + names.size());
    for (const auto& p : indices) out.push_back(p.second->key);
    for (const Slot* s : names) out.push_back(s->key);
    return out;
}

size_t GcString::u16_length() const {
    if (cached_u16_len >= 0) return static_cast<size_t>(cached_u16_len);
    size_t n = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(utf8.data());
    const size_t len = utf8.size();
    for (size_t i = 0; i < len;) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            i += 1;
            n += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
            i += 2;
            n += 1;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
            i += 3;
            n += 1;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
            i += 4;
            n += 2;  // UTF-16 surrogate pair
        } else {
            i += 1;
            n += 1;
        }
    }
    cached_u16_len = static_cast<int64_t>(n);
    return n;
}

std::string number_to_string(double d) {
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d < 0 ? "-Infinity" : "Infinity";
    if (d == 0.0) return "0";

    std::string sign;
    if (d < 0) {
        sign = "-";
        d = -d;
    }
    char buf[64];
    auto res = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::general);
    std::string raw(buf, res.ptr);

    // Decompose raw into significant digits `digits` and decimal point position `n`
    // such that value = 0.<digits> * 10^n.
    int exp = 0;
    if (auto epos = raw.find_first_of("eE"); epos != std::string::npos) {
        exp = std::stoi(raw.substr(epos + 1));
        raw.resize(epos);
    }
    std::string digits;
    int n = 0;
    if (auto dot = raw.find('.'); dot != std::string::npos) {
        n = static_cast<int>(dot);
        digits = raw.substr(0, dot) + raw.substr(dot + 1);
    } else {
        n = static_cast<int>(raw.size());
        digits = raw;
    }
    // Strip leading zeros (adjusting n) and trailing zeros (n unchanged).
    size_t lead = 0;
    while (lead + 1 < digits.size() && digits[lead] == '0') ++lead;
    digits.erase(0, lead);
    n -= static_cast<int>(lead);
    n += exp;
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    const int k = static_cast<int>(digits.size());

    if (n >= 1 && n <= 21) {
        if (n >= k) return sign + digits + std::string(static_cast<size_t>(n - k), '0');
        return sign + digits.substr(0, static_cast<size_t>(n)) + "." +
               digits.substr(static_cast<size_t>(n));
    }
    if (n > -6 && n <= 0) {
        return sign + "0." + std::string(static_cast<size_t>(-n), '0') + digits;
    }
    std::string out = sign + digits.substr(0, 1);
    if (k > 1) out += "." + digits.substr(1);
    const int e = n - 1;
    out += "e";
    out += e >= 0 ? "+" : "-";
    out += std::to_string(e >= 0 ? e : -e);
    return out;
}

}  // namespace toy::js

namespace toy::js {

std::u16string utf8_to_u16(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = p[i];
        uint32_t cp = 0xFFFD;
        size_t adv = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n && (p[i + 1] & 0xC0) == 0x80) {
            cp = ((c & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
            adv = cp >= 0x80 ? 2 : 1;
            if (adv == 1) cp = 0xFFFD;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n && (p[i + 1] & 0xC0) == 0x80 &&
                   (p[i + 2] & 0xC0) == 0x80) {
            cp = ((c & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
            adv = cp >= 0x800 ? 3 : 1;
            if (adv == 1) cp = 0xFFFD;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n && (p[i + 1] & 0xC0) == 0x80 &&
                   (p[i + 2] & 0xC0) == 0x80 && (p[i + 3] & 0xC0) == 0x80) {
            cp = ((c & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) |
                 ((p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
            adv = (cp >= 0x10000 && cp <= 0x10FFFF) ? 4 : 1;
            if (adv == 1) cp = 0xFFFD;
        }
        i += adv;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string u16_to_utf8(std::u16string_view s) {
    std::string out;
    out.reserve(s.size());
    auto emit = [&out](uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    for (size_t i = 0; i < s.size(); ++i) {
        const uint32_t u = s[i];
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s.size()) {
            const uint32_t lo = s[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                emit(0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
                ++i;
                continue;
            }
        }
        emit(u);  // includes lone surrogates as WTF-8
    }
    return out;
}

}  // namespace toy::js

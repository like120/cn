// HTML5 character references (WHATWG HTML §13.2.5.72–80).
// Supports numeric character references (decimal & hex, optional semicolon,
// Windows-1252 C1 replacement table) and common named character references.
#pragma once

#include <string>
#include <string_view>

namespace toy::html {

struct NamedEntity {
    std::string_view name;         // without leading '&' or trailing ';'
    std::string_view utf8;         // decoded UTF-8 bytes (may be 2 code points)
    bool legacy_no_semicolon;      // may omit ';' outside attributes
};

// Attempts to consume a character reference starting immediately AFTER '&'.
// `input` is the text following '&'. `in_attribute` enables the HTML attribute
// restriction (legacy semicolon-less refs are ignored before alnum or '=').
// Returns decoded UTF-8 string (empty if not a character reference) and sets
// `consumed` to the number of bytes eaten from `input`.
std::string consume_character_reference(std::string_view input, bool in_attribute, size_t& consumed);

}  // namespace toy::html

// Lo justo para leer las respuestas de Apple, que llegan como texto (plist XML).
//
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace plist_text {

/// El valor que sigue a una clave: <key>clave</key><tipo>valor</tipo>. Vacío si no está.
inline std::string value(std::string_view xml, std::string_view key, std::string_view type) {
    const auto name = "<key>" + std::string(key) + "</key>";
    const auto found = xml.find(name);
    if (found == std::string_view::npos) return {};
    auto at = xml.find_first_not_of(" \t\r\n", found + name.size());
    const auto open = "<" + std::string(type) + ">";
    if (at == std::string_view::npos || xml.substr(at, open.size()) != open) return {};
    at += open.size();
    const auto end = xml.find("</" + std::string(type) + ">", at);
    return end == std::string_view::npos ? std::string{} : std::string(xml.substr(at, end - at));
}

inline std::string from_base64(std::string_view text) {
    std::string out;
    std::uint32_t bits = 0;
    int count = 0;
    for (const char c : text) {
        int digit = -1;
        if (c >= 'A' && c <= 'Z') digit = c - 'A';
        else if (c >= 'a' && c <= 'z') digit = c - 'a' + 26;
        else if (c >= '0' && c <= '9') digit = c - '0' + 52;
        else if (c == '+') digit = 62;
        else if (c == '/') digit = 63;
        if (digit < 0) continue;
        bits = bits << 6 | static_cast<std::uint32_t>(digit);
        if ((count += 6) >= 8) out += static_cast<char>(bits >> (count -= 8) & 0xFF);
    }
    return out;
}

}  // namespace plist_text

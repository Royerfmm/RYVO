// Pregunta al iPad o iPhone si confía en esta PC, sin que muestre ningún aviso.
//
// El motor da por listo un aparato en cuanto dice su nombre, y eso lo dice aunque no confíe. Si entonces se le pide
// la pantalla, se reconecta, no envía nada y vuelve a preguntar «¿Confiar?», una y otra vez.
//
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <winsock2.h>
#include <windows.h>
#include <aclapi.h>

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <string>

#include "../comun/usbmux.h"

namespace trust {

enum class Answer { Trusted, Untrusted, Locked, Unknown };

constexpr std::uint16_t LockdownPort = 62078;

inline Answer ask(std::uint16_t port, std::uint32_t device, const std::wstring& udid) {
    using namespace usbmux;
    std::string id;
    for (const wchar_t c : udid) {
        if (c > 127 || (!std::iswalnum(c) && c != L'-')) return Answer::Unknown;
        id += static_cast<char>(c);
    }
    const auto record_of = [&](const std::string& name) {
        return plist_text::from_base64(plist_text::value(
            Line(port).ask_service(document(text("MessageType", "ReadPairRecord") + text("ProgName", "RYVO") + text("PairRecordID", name))),
            "PairRecordData", "data"));
    };
    auto record = record_of(id);
    if (record.empty()) {
        std::erase(id, '-');
        record = record_of(id);
    }
    if (record.empty()) return Answer::Untrusted;
    const auto host = plist_text::value(record, "HostID", "string");
    const auto system = plist_text::value(record, "SystemBUID", "string");
    if (host.empty()) return Answer::Unknown;  // Guardado en otro formato.

    Line line(port);
    const auto opened = line.ask_service(document(text("MessageType", "Connect") + text("ProgName", "RYVO") + number("DeviceID", device) +
        number("PortNumber", htons(LockdownPort))));
    if (plist_text::value(opened, "Number", "integer") != "0") return Answer::Unknown;
    const auto reply = line.ask_device(document(text("Label", "RYVO") + text("Request", "StartSession") + text("HostID", host) + text("SystemBUID", system)));
    const auto error = plist_text::value(reply, "Error", "string");
    if (error == "PasswordProtected") return Answer::Locked;
    if (!error.empty()) return Answer::Untrusted;
    return plist_text::value(reply, "SessionID", "string").empty() ? Answer::Unknown : Answer::Trusted;
}

/// El servicio de Apple corre con una cuenta sin privilegios. ¿Puede reemplazar este archivo?
inline bool service_can_replace(const std::wstring& path) {
    PACL list = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &list, nullptr, &descriptor) != ERROR_SUCCESS) return true;
    bool can = list == nullptr;
    for (DWORD i = 0; list && i < list->AceCount; ++i) {
        void* entry = nullptr;
        if (!GetAce(list, i, &entry)) break;
        auto& rule = *static_cast<ACCESS_ALLOWED_ACE*>(entry);
        if (rule.Header.AceType != ACCESS_ALLOWED_ACE_TYPE || rule.Header.AceFlags & INHERIT_ONLY_ACE || !(rule.Mask & (DELETE | GENERIC_ALL))) continue;
        for (const auto who : {WinLocalServiceSid, WinBuiltinUsersSid, WinAuthenticatedUserSid, WinWorldSid})
            can |= IsWellKnownSid(&rule.SidStart, who) != FALSE;
    }
    LocalFree(descriptor);
    return can;
}

/// Apple guarda el permiso en un archivo aparte y luego reemplaza el anterior. Si no puede, lo olvida y vuelve a preguntar.
inline bool cannot_be_saved(std::wstring udid) {
    wchar_t folder[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"ProgramData", folder, MAX_PATH)) return false;
    for (int form = 0; form < 2; ++form, std::erase(udid, L'-')) {
        const auto saved = std::filesystem::path(folder) / L"Apple" / L"Lockdown" / (udid + L".plist");
        std::error_code failed;
        const auto old = std::filesystem::last_write_time(saved, failed);
        if (failed) continue;
        const auto pending = std::filesystem::last_write_time(saved.wstring() + L".tmp", failed);
        if (!failed && pending > old && !service_can_replace(saved)) return true;
    }
    return false;
}

}  // namespace trust

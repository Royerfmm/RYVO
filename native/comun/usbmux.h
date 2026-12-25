// Conversación con el servicio de Apple de esta PC (usbmux) y, por medio de él, con el aparato.
//
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <string>

#include "plist_text.h"

namespace usbmux {

constexpr DWORD TimeoutMs = 1500;
constexpr std::uint32_t MaxReply = 1 << 20;

/// Una conversación con el servicio de Apple de esta PC y, por medio de él, con el aparato.
class Line {
public:
    explicit Line(std::uint16_t port) : socket_(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        if (socket_ == INVALID_SOCKET) return;
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&TimeoutMs), sizeof(TimeoutMs));
        setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&TimeoutMs), sizeof(TimeoutMs));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        open_ = connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    }
    ~Line() {
        if (socket_ != INVALID_SOCKET) closesocket(socket_);
    }
    Line(const Line&) = delete;
    Line& operator=(const Line&) = delete;

    /// Al servicio: cabecera de 16 bytes, con el largo total primero.
    std::string ask_service(const std::string& xml) {
        std::uint32_t header[4]{0, 1, 8, 1};
        header[0] = static_cast<std::uint32_t>(sizeof(header) + xml.size());
        std::uint32_t reply[4]{};
        if (!open_ || !send_all(header, sizeof(header)) || !send_all(xml.data(), xml.size()) || !receive_all(reply, sizeof(reply))) return {};
        return reply[0] > sizeof(reply) ? receive_text(reply[0] - sizeof(reply)) : std::string{};
    }

    /// Al aparato: solo el largo, con el byte mayor primero.
    std::string ask_device(const std::string& xml) {
        const std::uint32_t size = htonl(static_cast<std::uint32_t>(xml.size()));
        std::uint32_t reply = 0;
        if (!send_all(&size, sizeof(size)) || !send_all(xml.data(), xml.size()) || !receive_all(&reply, sizeof(reply))) return {};
        return receive_text(ntohl(reply));
    }

private:
    bool send_all(const void* data, std::size_t size) {
        for (auto at = static_cast<const char*>(data); size > 0;) {
            const int sent = send(socket_, at, static_cast<int>(size), 0);
            if (sent <= 0) return false;
            at += sent;
            size -= static_cast<std::size_t>(sent);
        }
        return true;
    }
    bool receive_all(void* data, std::size_t size) {
        for (auto at = static_cast<char*>(data); size > 0;) {
            const int got = recv(socket_, at, static_cast<int>(size), 0);
            if (got <= 0) return false;
            at += got;
            size -= static_cast<std::size_t>(got);
        }
        return true;
    }
    std::string receive_text(std::uint32_t size) {
        std::string text(size <= MaxReply ? size : 0, '\0');
        return !text.empty() && receive_all(text.data(), text.size()) ? text : std::string{};
    }

    SOCKET socket_;
    bool open_ = false;
};

inline std::string document(const std::string& body) {
    return R"(<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict>)" + body + "</dict></plist>";
}
inline std::string text(const char* key, const std::string& value) { return "<key>" + std::string(key) + "</key><string>" + value + "</string>"; }
inline std::string number(const char* key, std::uint32_t value) { return "<key>" + std::string(key) + "</key><integer>" + std::to_string(value) + "</integer>"; }

}  // namespace usbmux

#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/communication.hpp>

#include <span>
#include <stdexcept>

namespace visionpro::test::loopback {
using namespace core;
using namespace infrastructure;

inline void check(bool condition, const char* message)
{ if (!condition) { throw std::runtime_error(message); } }

template<class T> T take(Result<T> value)
{
    if (const auto* failure = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(value));
}

struct Socket {
    SOCKET value;
    explicit Socket(SOCKET handle) : value(handle) { check(value != INVALID_SOCKET, "Loopback fixture could not open a socket."); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { closesocket(value); }
};

struct Listener {
    Socket socket{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in address{};
    explicit Listener(bool listening = true)
    {
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(bind(socket.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0, "Loopback bind failed.");
        int length = sizeof(address);
        check(getsockname(socket.value, reinterpret_cast<sockaddr*>(&address), &length) == 0, "No bound loopback port.");
        if (listening) { check(listen(socket.value, 2) == 0, "Loopback listen failed."); }
    }
    bool has_client(std::chrono::milliseconds timeout = {}) const
    {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(socket.value, &ready);
        const timeval wait{static_cast<long>(timeout.count() / 1000), static_cast<long>(timeout.count() % 1000 * 1000)};
        const int result = select(0, &ready, nullptr, nullptr, &wait);
        check(result >= 0, "Could not inspect pending loopback connections.");
        return result == 1;
    }
    Socket accept_client(std::chrono::milliseconds timeout = std::chrono::seconds(2))
    {
        check(has_client(timeout), "The communication client did not connect.");
        const auto handle = accept(socket.value, nullptr, nullptr);
        const DWORD receive_timeout = 2000;
        if (handle != INVALID_SOCKET && setsockopt(handle, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*>(&receive_timeout), sizeof(receive_timeout)) == SOCKET_ERROR) {
            closesocket(handle);
            throw std::runtime_error("Could not set fixture deadline.");
        }
        return Socket{handle};
    }
    ResourceDefinition resource(std::string_view adapter, std::optional<CommunicationSettings> settings = CommunicationSettings{}) const
    {
        return {take(IdFactory::generate<ResourceId>()), "local peer", ResourceKind::Device,
            DeviceResource{take(SchemaIdFactory::parse<SchemaId>(adapter)), take(communication_config("127.0.0.1", ntohs(address.sin_port), 255, settings, {}, {}, {},
                adapter=="visionpro.tcp"?TcpReceiveMode::ReadChunk:TcpReceiveMode::Unspecified))}};
    }
};

inline void receive(const Socket& peer, std::span<std::uint8_t> bytes)
{
    while (!bytes.empty()) {
        const int count = recv(peer.value, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
        check(count > 0, "The loopback peer did not receive a complete request.");
        bytes = bytes.subspan(count);
    }
}

} // namespace visionpro::test::loopback

#pragma once
#include <optional>
#include <span>
#include <vector>

#include <coop/generator.hpp>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

struct UDPEndpoint {
    sockaddr_in addr;

    static auto from_ipv4(uint32_t ip, uint16_t port) -> UDPEndpoint;
    static auto resolve(const char* host, uint16_t port) -> std::optional<UDPEndpoint>;
};

struct UDPSocket {
    int fd = -1;

    std::vector<mmsghdr> scratch_msgs;

    auto bind(uint16_t port) -> bool;
    auto open() -> bool;
    auto local_port() const -> std::optional<uint16_t>;

    auto send_to(std::span<const std::byte> data, const UDPEndpoint& dest) -> coop::Async<std::optional<size_t>>;
    auto send_iovs(std::span<const iovec> iovs, size_t iovs_per_msg, const UDPEndpoint& dest) -> coop::Async<bool>;
    auto recv_from(std::span<std::byte> buf, UDPEndpoint* src) -> coop::Async<std::optional<size_t>>;

    auto close() -> void;

    UDPSocket()                            = default;
    UDPSocket(const UDPSocket&)            = delete;
    UDPSocket& operator=(const UDPSocket&) = delete;
    UDPSocket(UDPSocket&& o) noexcept;
    UDPSocket& operator=(UDPSocket&& o) noexcept;
    ~UDPSocket();
};

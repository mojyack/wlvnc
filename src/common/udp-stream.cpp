#include <cerrno>
#include <cstring>
#include <utility>

#include <arpa/inet.h>
#include <coop/io.hpp>
#include <coop/promise.hpp>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../macros/autoptr.hpp"
#include "../macros/logger.hpp"
#include "udp-stream.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/coop-assert.hpp"

namespace {
declare_autoptr(AddrInfo, addrinfo, freeaddrinfo);

auto logger = Logger("WLVNC_UDP");
} // namespace

auto UDPEndpoint::from_ipv4(const uint32_t addr, const uint16_t port) -> UDPEndpoint {
    auto ep = UDPEndpoint();
    ep.addr = {
        .sin_family = AF_INET,
        .sin_port   = htons(port),
        .sin_addr   = {
            .s_addr = htonl(addr),
        },
    };
    return ep;
}

auto UDPEndpoint::resolve(const char* const host, const uint16_t port) -> std::optional<UDPEndpoint> {
    auto hints = addrinfo{
        .ai_family   = AF_INET,
        .ai_socktype = SOCK_DGRAM,
    };

    auto       res = AutoAddrInfo();
    const auto rc  = getaddrinfo(host, nullptr, &hints, std::inout_ptr(res));
    ensure(rc == 0 && res != nullptr, "getaddrinfo({}): {}", host, gai_strerror(rc));
    auto ep = UDPEndpoint();
    std::memcpy(&ep.addr, res->ai_addr, sizeof(sockaddr_in));
    ep.addr.sin_port = htons(port);
    return ep;
}

auto UDPSocket::bind(const uint16_t port) -> bool {
    ensure(fd >= 0 || open());
    const auto rcvbuf = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    auto addr            = sockaddr_in();
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    ensure(::bind(fd, std::bit_cast<sockaddr*>(&addr), sizeof(addr)) >= 0, "bind({}): {}", port, std::strerror(errno));
    return true;
}

auto UDPSocket::open() -> bool {
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    ensure(fd >= 0, "socket: {}", std::strerror(errno));
    return true;
}

auto UDPSocket::local_port() const -> std::optional<uint16_t> {
    auto addr = sockaddr_in();
    auto len  = socklen_t(sizeof(addr));
    ensure(getsockname(fd, std::bit_cast<sockaddr*>(&addr), &len) >= 0);
    return ntohs(addr.sin_port);
}

auto UDPSocket::send_to(const std::span<const std::byte> data, const UDPEndpoint& dest) -> coop::Async<std::optional<size_t>> {
loop:
    const auto n = sendto(fd, data.data(), data.size(), MSG_NOSIGNAL, std::bit_cast<sockaddr*>(&dest.addr), sizeof(dest.addr));
    if(n >= 0) {
        co_return size_t(n);
    }
    coop_ensure(errno == EAGAIN || errno == EWOULDBLOCK, "sendto: {}", std::strerror(errno));
    coop_ensure(!(co_await coop::IOAWaiter(fd, false, true)).error);
    goto loop;
}

auto UDPSocket::send_iovs(const std::span<const iovec> iovs, const size_t iovs_per_msg, const UDPEndpoint& dest) -> coop::Async<bool> {
    coop_ensure(iovs_per_msg > 0 && iovs.size() % iovs_per_msg == 0);
    if(iovs.empty()) {
        co_return true;
    }

    const auto total = iovs.size() / iovs_per_msg;
    scratch_msgs.resize(total);
    for(auto i = 0uz; i < total; i += 1) {
        scratch_msgs[i] = {
            .msg_hdr = {
                .msg_name       = const_cast<sockaddr_in*>(&dest.addr),
                .msg_namelen    = sizeof(dest.addr),
                .msg_iov        = const_cast<iovec*>(iovs.data() + i * iovs_per_msg),
                .msg_iovlen     = decltype(msghdr::msg_iovlen)(iovs_per_msg),
                .msg_controllen = 0,
                .msg_flags      = 0,
            },
            .msg_len = 0,
        };
    }

    auto sent = 0uz;
    while(sent < total) {
        const auto n = sendmmsg(fd, scratch_msgs.data() + sent, total - sent, MSG_NOSIGNAL);
        if(n > 0) {
            sent += size_t(n);
            continue;
        }
        coop_ensure(errno == EAGAIN || errno == EWOULDBLOCK, "sendmmsg: {}", std::strerror(errno));
        coop_ensure(!(co_await coop::IOAWaiter(fd, false, true)).error);
    }
    co_return true;
}

auto UDPSocket::recv_from(const std::span<std::byte> buf, UDPEndpoint* const src) -> coop::Async<std::optional<size_t>> {
loop:
    auto       addr = sockaddr_in();
    auto       len  = socklen_t(sizeof(addr));
    const auto n    = recvfrom(fd, buf.data(), buf.size(), 0, std::bit_cast<sockaddr*>(&addr), &len);
    if(n >= 0) {
        if(src != nullptr) {
            src->addr = addr;
        }
        co_return size_t(n);
    }
    coop_ensure(errno == EAGAIN || errno == EWOULDBLOCK, "recvfrom: {}", std::strerror(errno));
    coop_ensure(!(co_await coop::IOAWaiter(fd, true, false)).error);
    goto loop;
}

auto UDPSocket::close() -> void {
    if(fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

UDPSocket::UDPSocket(UDPSocket&& o) noexcept {
    *this = std::move(o);
}

auto UDPSocket::operator=(UDPSocket&& o) noexcept -> UDPSocket& {
    if(this != &o) {
        close();
        fd           = std::exchange(o.fd, -1);
        scratch_msgs = std::exchange(o.scratch_msgs, {});
    }
    return *this;
}

UDPSocket::~UDPSocket() {
    close();
}

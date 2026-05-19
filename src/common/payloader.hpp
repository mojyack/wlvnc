#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <sys/uio.h>

constexpr auto mtu = 1200uz;

enum class StreamId : uint8_t {
    Video = 0,
    Audio = 1,
};

struct FragmentFlags {
    static constexpr auto KeyFrame = 1 << 0;
};

using FragmentPts = uint64_t;

struct FragmentHeader {
    uint8_t     stream_id : 1;
    uint8_t     flags : 7;
    uint8_t     seq;
    uint16_t    index;
    uint16_t    index_end;
    FragmentPts pts; /* sent only when index==0 */
} __attribute__((packed));
static_assert(sizeof(FragmentHeader) == 6 + sizeof(FragmentPts));

struct Payloader {
    static constexpr size_t iovs_per_datagram = 2;

    std::vector<FragmentHeader>   headers;
    std::vector<iovec>            iovs;
    decltype(FragmentHeader::seq) seq = 0;

    auto fragment(StreamId sid, uint8_t flags, uint64_t pts_us, std::span<const std::byte> data) -> std::optional<std::span<const iovec>>;
};

struct Depayloader {
    FragmentHeader         building;
    std::vector<std::byte> buf;
    std::vector<bool>      received_flags;
    uint16_t               received_count;
    bool                   clean = true; /* we have data in building */

    struct Completed {
        std::vector<std::byte> data;
        uint8_t                flags;
        FragmentPts            pts; /* sent only when index==0 */
    };

    auto feed(std::span<const std::byte> datagram) -> std::optional<Completed>;
};

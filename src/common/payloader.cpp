#include <algorithm>
#include <cstring>
#include <utility>

#include "../macros/assert.hpp"
#include "payloader.hpp"

namespace {
constexpr auto header_size(decltype(FragmentHeader::index) index) -> size_t {
    /* pts is omitted for index>0 packets */
    return index == 0 ? sizeof(FragmentHeader) : sizeof(FragmentHeader) - sizeof(FragmentPts);
}

constexpr auto payload_size(decltype(FragmentHeader::index) index) -> size_t {
    return mtu - header_size(index);
}

template <std::integral T>
constexpr auto div_ceil(const T a, const T b) -> T {
    return (a + b - 1) / b;
}

auto seq_newer(const uint8_t a, const uint8_t b) -> bool {
    return int8_t(a - b) > 0;
}
} // namespace

auto Payloader::fragment(const StreamId sid, const uint8_t flags, const uint64_t pts_us, std::span<const std::byte> data) -> std::optional<std::span<const iovec>> {
    ensure(!data.empty());
    const auto packets = 1 /* first */ + (data.size() > payload_size(0) /* need second and later ? */ ? div_ceil(data.size() - payload_size(0), payload_size(1)) : 0);
    ensure(packets == uint16_t(packets), "too large for payloading");

    headers.resize(packets);
    iovs.resize(size_t(packets) * iovs_per_datagram);

    for(auto i = 0uz; i < packets; i += 1) {
        const auto len = std::min(data.size(), payload_size(i));
        headers[i]     = FragmentHeader{
            .stream_id = uint8_t(sid),
            .flags     = flags,
            .seq       = seq,
            .index     = uint16_t(i),
            .index_end = uint16_t(packets),
            .pts       = pts_us,
        };
        iovs[i * 2 + 0] = iovec{
            .iov_base = &headers[i],
            .iov_len  = header_size(i),
        };
        iovs[i * 2 + 1] = iovec{
            .iov_base = len > 0 ? (void*)data.data() : NULL,
            .iov_len  = len,
        };
        data = data.subspan(len);
    }
    seq += 1;
    return iovs;
}

auto Depayloader::feed(const std::span<const std::byte> datagram) -> std::optional<Completed> {
    ensure(datagram.size() >= header_size(1), "datagram too short: {} bytes", datagram.size());

    const auto& header = *std::bit_cast<FragmentHeader*>(datagram.data());
    ensure(header.index < header.index_end);
    ensure(datagram.size() >= header_size(header.index), "datagram too short: {} bytes", datagram.size());

    const auto body = datagram.subspan(header_size(header.index));
    ensure(body.size() <= payload_size(header.index), "body too large: {} bytes", body.size());

    if(clean || header.seq != building.seq) {
        ensure(clean || seq_newer(header.seq, building.seq), "late datagram: {}.{}", header.seq, header.index);
        if(!clean) {
            WARN("dropping building packet: seq={}", building.seq);
        }
        clean = false;

        std::memcpy(&building, &header, header_size(1));
        buf.resize(payload_size(0) + (header.index_end - 1) * payload_size(1));
        received_flags.assign(header.index_end, false);
        received_count = 0;
    }

    ensure(!received_flags[header.index], "duplicated packet: index={}", header.index);
    received_flags[header.index] = true;
    received_count += 1;
    std::memcpy(buf.data() + (header.index == 0 ? 0 : payload_size(0) + (header.index - 1) * payload_size(1)), body.data(), body.size());

    if(header.index == 0) {
        building.pts = header.pts;
    }
    if(header.index == header.index_end - 1) {
        buf.resize(buf.size() - (payload_size(header.index) - body.size())); /* strip tail */
    }

    if(received_count == building.index_end) {
        auto ret = Completed{
            .data  = std::exchange(buf, {}),
            .flags = building.flags,
            .pts   = building.pts,
        };
        building.seq += 1;
        clean = true;
        return ret;
    } else {
        return std::nullopt;
    }
}

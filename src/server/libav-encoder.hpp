#pragma once
#include <cstdint>
#include <memory>
#include <span>

#include "../common/codec.hpp"

struct EncodedPacket {
    std::span<const std::byte> nal; // one access unit, valid until the next receive()
    uint64_t                   pts_us;
    bool                       keyframe;
};

struct VideoEncoder {
    struct Config {
        VideoCodec  codec;
        uint32_t    width;
        uint32_t    height;
        uint32_t    fps          = 30;
        uint32_t    bitrate_kbps = 4000;
        uint32_t    gop          = 60;
        const char* vaapi_node   = nullptr;
    };

    struct Impl;
    std::unique_ptr<Impl> impl;

    auto init(const Config& config) -> bool;
    auto feed(const std::byte* data, uint32_t stride, uint32_t wl_format, bool y_invert, uint64_t pts_us) -> bool; // input_format: WL_SHM_FORMAT_*
    auto feed_dmabuf(int fd, uint32_t drm_fourcc, uint64_t modifier,
                     uint32_t width, uint32_t height,
                     uint32_t offset, uint32_t stride,
                     bool y_invert, uint64_t pts_us) -> bool;
    // fetch the next encoded packet. call repeatedly until it returns false after each feed
    auto receive(EncodedPacket& packet) -> bool;
    auto request_keyframe() -> void;
    // signal end of stream. remaining packets are fetched with receive()
    auto flush() -> bool;

    VideoEncoder();
    ~VideoEncoder();
};

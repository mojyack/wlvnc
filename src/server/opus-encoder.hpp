#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

struct OpusEncoder {
    struct Config {
        uint32_t sample_rate = 48000; // 8000/12000/16000/24000/48000
        uint32_t channels    = 2;     // 1 or 2
        uint32_t bitrate_bps = 96000;
        uint32_t frame_ms    = 20;   // 2.5/5/10/20/40/60
        bool     low_latency = true; // application=RESTRICTED_LOWDELAY if true, else AUDIO
    };

    using OnPacket = std::function<void(std::span<const std::byte> opus, uint64_t pts_us)>;

    struct Impl;
    std::unique_ptr<Impl> impl;

    auto init(const Config& config, OnPacket on_packet) -> bool;
    auto feed(std::span<const std::byte> pcm, uint64_t pts_us) -> void;

    OpusEncoder();
    ~OpusEncoder();
};

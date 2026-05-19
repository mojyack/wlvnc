#pragma once
#include <memory>
#include <optional>
#include <span>

struct OpusDecoder {
    struct Config {
        uint32_t sample_rate = 48000;
        uint32_t channels    = 2;
    };

    struct Impl;
    std::unique_ptr<Impl> impl;

    auto init(const Config& cfg) -> bool;

    // returns a span into internal buffer which is valid until the next decode()
    auto decode(std::span<const std::byte> data) -> std::optional<std::span<const std::byte>>;

    OpusDecoder();
    ~OpusDecoder();
};

#pragma once
#include <memory>
#include <span>

struct PipeWireOutput {
    struct Config {
        uint32_t sample_rate = 48000;
        uint32_t channels    = 2;
    };

    struct Impl;
    std::unique_ptr<Impl> impl;

    auto init(const Config& config) -> bool;
    auto push(std::span<const std::byte> pcm) -> void;

    PipeWireOutput();
    ~PipeWireOutput();
};

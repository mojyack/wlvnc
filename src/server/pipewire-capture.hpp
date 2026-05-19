#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

struct PipeWireCapture {
    struct Config {
        uint32_t sample_rate = 48000;
        uint32_t channels    = 2;
    };

    using OnSamples = std::function<void(std::span<const std::byte>)>;

    struct Impl;
    std::unique_ptr<Impl> impl;

    auto init(const Config& config, OnSamples on_samples) -> bool;
    auto set_active(bool on) -> void;

    PipeWireCapture();
    ~PipeWireCapture();
};

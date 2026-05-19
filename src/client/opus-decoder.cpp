#include <vector>

#include <opus/opus.h>

#include "../macros/autoptr.hpp"
#include "../macros/logger.hpp"
#include "opus-decoder.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/assert.hpp"

namespace {
declare_autoptr(OpusDecoder, ::OpusDecoder, opus_decoder_destroy);
auto logger = Logger("WLVNC_OPUS_DEC");

constexpr auto max_samples_per_channel = 120 /* largest opus frame in ms */ * 48000 /* Hz */;
} // namespace

struct OpusDecoder::Impl {
    OpusDecoder::Config  config;
    AutoOpusDecoder      dec;
    std::vector<int16_t> buf;
};

auto OpusDecoder::init(const Config& config) -> bool {
    impl->config = config;

    auto err = 0;
    impl->dec.reset(opus_decoder_create(int(config.sample_rate), int(config.channels), &err));
    ensure(err == OPUS_OK && impl->dec, "opus_decoder_create: {}", opus_strerror(err));
    impl->buf.resize(max_samples_per_channel * config.channels);
    LOG_INFO(logger, "opus decoder ready: {}Hz x{}", config.sample_rate, config.channels);
    return true;
}

auto OpusDecoder::decode(std::span<const std::byte> data) -> std::optional<std::span<const std::byte>> {
    const auto rc = opus_decode(impl->dec.get(),
                                data.empty() ? nullptr : std::bit_cast<const unsigned char*>(data.data()),
                                data.size(),
                                impl->buf.data(),
                                max_samples_per_channel,
                                0);
    ensure(rc >= 0, "opus_decode: {}", opus_strerror(rc));
    const auto bytes = size_t(rc) * impl->config.channels * sizeof(int16_t);
    return std::span(std::bit_cast<const std::byte*>(impl->buf.data()), bytes);
}

OpusDecoder::OpusDecoder()
    : impl(std::make_unique<Impl>()) {
}

OpusDecoder::~OpusDecoder() {
}

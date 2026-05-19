#include <vector>

#include <opus/opus.h>

#include "../macros/autoptr.hpp"
#include "../macros/logger.hpp"
#include "opus-encoder.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/assert.hpp"

namespace {
declare_autoptr(OpusEncoder, ::OpusEncoder, opus_encoder_destroy);

auto logger = Logger("WLVNC_OPUS_ENC");
} // namespace

struct OpusEncoder::Impl {
    OpusEncoder::Config  config;
    OnPacket             on_packet;
    AutoOpusEncoder      enc;
    std::vector<int16_t> sample_buf;            // pending interleaved samples
    std::vector<uint8_t> packet_buf;            // opus output scratch
    uint32_t             samples_per_frame = 0; // per channel
    uint64_t             buf_start_pts_us  = 0; // pts of sample_buf[0]
};

auto OpusEncoder::init(const Config& config, OnPacket on_packet) -> bool {
    impl->config    = config;
    impl->on_packet = std::move(on_packet);

    const auto application = config.low_latency ? OPUS_APPLICATION_RESTRICTED_LOWDELAY : OPUS_APPLICATION_AUDIO;

    auto err = 0;
    impl->enc.reset(opus_encoder_create(config.sample_rate, config.channels, application, &err));
    ensure(err == OPUS_OK && impl->enc, "opus_encoder_create: {}", opus_strerror(err));

    opus_encoder_ctl(impl->enc.get(), OPUS_SET_BITRATE(int(config.bitrate_bps)));
    opus_encoder_ctl(impl->enc.get(), OPUS_SET_VBR(1));
    opus_encoder_ctl(impl->enc.get(), OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    opus_encoder_ctl(impl->enc.get(), OPUS_SET_INBAND_FEC(0));

    impl->samples_per_frame = config.sample_rate * config.frame_ms / 1000;
    impl->sample_buf.reserve(impl->samples_per_frame * config.channels * 4);
    impl->packet_buf.resize(4000); // opus max recommended

    LOG_INFO(logger, "opus encoder ready: {}Hz x{} {}kbps, {}ms frames ({} samples/ch)",
             config.sample_rate, config.channels, config.bitrate_bps / 1000,
             config.frame_ms, impl->samples_per_frame);
    return true;
}

auto OpusEncoder::feed(const std::span<const std::byte> pcm, const uint64_t pts_us) -> void {
    if(pcm.empty()) {
        return;
    }

    const auto nsamples = pcm.size() / sizeof(int16_t);
    const auto src      = std::bit_cast<const int16_t*>(pcm.data());

    if(impl->sample_buf.empty()) {
        impl->buf_start_pts_us = pts_us;
    }
    impl->sample_buf.insert(impl->sample_buf.end(), src, src + nsamples);

    const auto frame_interleaved = impl->samples_per_frame * impl->config.channels;
    const auto us_per_frame      = uint64_t(impl->config.frame_ms) * 1000;
    auto       consumed          = 0uz;
    while(impl->sample_buf.size() - consumed >= frame_interleaved) {
        const auto rc = opus_encode(impl->enc.get(),
                                    impl->sample_buf.data() + consumed,
                                    impl->samples_per_frame,
                                    impl->packet_buf.data(),
                                    impl->packet_buf.size());
        if(rc < 0) {
            LOG_WARN(logger, "opus_encode: {}", opus_strerror(rc));
        } else if(impl->on_packet) {
            const auto frame_pts = impl->buf_start_pts_us + us_per_frame * (consumed / frame_interleaved);
            impl->on_packet(std::span(std::bit_cast<const std::byte*>(impl->packet_buf.data()), size_t(rc)), frame_pts);
        }
        consumed += frame_interleaved;
    }
    if(consumed > 0) {
        impl->sample_buf.erase(impl->sample_buf.begin(), impl->sample_buf.begin() + consumed);
        impl->buf_start_pts_us += us_per_frame * (consumed / frame_interleaved);
    }
}

OpusEncoder::OpusEncoder()
    : impl(std::make_unique<Impl>()) {
}

OpusEncoder::~OpusEncoder() {
}

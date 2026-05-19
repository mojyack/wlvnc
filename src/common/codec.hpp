#pragma once
#include <cstdint>
#include <string_view>

#include "../util/pair-table.hpp"

enum class VideoCodec : uint8_t {
    H264,
    H265,
    AV1,
    VP9,
};

enum class AudioCodec : uint8_t {
    None,
    Raw,
    Opus,
};

inline const auto video_codec_str = make_pair_table<VideoCodec, std::string_view>({
    {VideoCodec::H264, "h264"},
    {VideoCodec::H265, "h265"},
    {VideoCodec::AV1, "av1"},
    {VideoCodec::VP9, "vp9"},
});

inline const auto audio_codec_str = make_pair_table<AudioCodec, std::string_view>({
    {AudioCodec::None, "none"},
    {AudioCodec::Raw, "raw"},
    {AudioCodec::Opus, "opus"},
});

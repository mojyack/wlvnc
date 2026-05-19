#pragma once
#include <string>

#include "../net/common.hpp"
#include "../serde/serde.hpp"
#include "codec.hpp"

enum class PT : net::PacketType {
    Hello = 1,
    HelloResp,
    Ping,
    Pong,
    KeyEvent,
    PointerMotion,
    PointerButton,
    PointerScroll,
    RequestKeyframe,
    SetFramerate,
};

struct Hello {
    static constexpr auto pt = std::to_underlying(PT::Hello);

    SerdeFieldsBegin;
    uint32_t    SerdeField(version);
    uint16_t    SerdeField(udp_port);
    std::string SerdeField(client_name);
    SerdeFieldsEnd;
};

struct HelloResp {
    static constexpr auto pt = std::to_underlying(PT::HelloResp);

    SerdeFieldsBegin;
    uint16_t   SerdeField(video_w);
    uint16_t   SerdeField(video_h);
    uint32_t   SerdeField(refresh_mhz);
    int32_t    SerdeField(transform);
    VideoCodec SerdeField(video_codec);
    AudioCodec SerdeField(audio_codec);
    uint32_t   SerdeField(audio_rate);
    uint32_t   SerdeField(audio_channels);
    SerdeFieldsEnd;
};

struct Ping {
    static constexpr auto pt = std::to_underlying(PT::Ping);
};

struct Pong {
    static constexpr auto pt = std::to_underlying(PT::Pong);
};

struct KeyEvent {
    static constexpr auto pt = std::to_underlying(PT::KeyEvent);

    SerdeFieldsBegin;
    uint32_t SerdeField(keycode); // linux evdev code
    uint8_t  SerdeField(state);   // 0=release, 1=press, 2=repeat
    SerdeFieldsEnd;
};

struct PointerMotion {
    static constexpr auto pt = std::to_underlying(PT::PointerMotion);

    SerdeFieldsBegin;
    int32_t SerdeField(x); // absolute, remote-pixels
    int32_t SerdeField(y);
    SerdeFieldsEnd;
};

struct PointerButton {
    static constexpr auto pt = std::to_underlying(PT::PointerButton);

    SerdeFieldsBegin;
    uint32_t SerdeField(button); // linux BTN_* code
    uint8_t  SerdeField(state);  // 0=release, 1=press
    SerdeFieldsEnd;
};

struct PointerScroll {
    static constexpr auto pt = std::to_underlying(PT::PointerScroll);

    SerdeFieldsBegin;
    uint8_t SerdeField(axis); // 0=vertical, 1=horizontal
    double  SerdeField(value);
    SerdeFieldsEnd;
};

struct RequestKeyframe {
    static constexpr auto pt = std::to_underlying(PT::RequestKeyframe);
};

struct SetFramerate {
    static constexpr auto pt = std::to_underlying(PT::SetFramerate);

    SerdeFieldsBegin;
    uint32_t SerdeField(fps); // 0=no limit
    SerdeFieldsEnd;
};

#pragma once
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "../common/codec.hpp"
#include "../util/variant.hpp"

struct AVBufferRef;

struct Yuv420pFrameData {
    std::vector<std::byte> y; // y_stride * height
    std::vector<std::byte> u;
    std::vector<std::byte> v;
    uint32_t               y_stride  = 0;
    uint32_t               uv_stride = 0;
    uint8_t                ppc_x     = 2;
    uint8_t                ppc_y     = 2;
};

struct Nv12FrameData {
    std::vector<std::byte> y; // y_stride * height
    std::vector<std::byte> uv;
    uint32_t               y_stride  = 0;
    uint32_t               uv_stride = 0;
    uint8_t                ppc_x     = 2;
    uint8_t                ppc_y     = 2;
};

struct DmaBufFrameData {
    struct Plane {
        int      fd; // borrowed; lifetime tied to DmaBufFrame::hw_buf
        uint32_t offset;
        uint32_t pitch;
        uint32_t fourcc; // DRM_FORMAT_*
        uint64_t modifier;
        uint32_t width;
        uint32_t height;
    };

    AVBufferRef*       hw_buf = nullptr;
    std::vector<Plane> planes;

    auto operator=(DmaBufFrameData&& o) -> DmaBufFrameData&;
    DmaBufFrameData() = default;
    DmaBufFrameData(DmaBufFrameData&& o);
    ~DmaBufFrameData();
};

using DecodedFrameData = Variant<Yuv420pFrameData, Nv12FrameData, DmaBufFrameData>;

struct DecodedFrame {
    uint32_t width;
    uint32_t height;
    uint64_t pts_us;

    DecodedFrameData data;
};

struct VideoDecoder {
    struct Impl;
    std::unique_ptr<Impl> impl;

    auto init(VideoCodec codec, const char* vaapi_node, bool use_dmabuf) -> bool;
    auto feed(std::span<const std::byte> nal) -> std::optional<std::vector<DecodedFrame>>;
    auto flush() -> void;

    VideoDecoder();
    ~VideoDecoder();
};

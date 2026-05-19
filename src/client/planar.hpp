#pragma once
#include "libav-decoder.hpp"
#include "multitex.hpp"

auto init_planar_shaders() -> bool;

struct PlanarGraphic : MultiTex {
    auto init() -> void;

    auto update_yuv(int width, int height, int y_stride, int uv_stride, int ppc_x, int ppc_y, const std::byte* y, const std::byte* u, const std::byte* v) -> void;
};

struct NV12Graphic : MultiTex {
    auto init() -> void;

    auto update_nv12(int width, int height, int y_stride, int uv_stride, const std::byte* y, const std::byte* uv) -> void;
};

struct NV12DmaBufGraphic : MultiTex {
    auto init() -> void;

    auto update_from_dmabuf(uint32_t width, uint32_t height, std::span<const DmaBufFrameData::Plane> planes) -> bool;
};

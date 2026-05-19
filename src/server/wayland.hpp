#pragma once
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <span>
#include <string>

#include <coop/generator.hpp>

#include "../util/variant.hpp"

struct wl_output;

struct DamageRect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

struct ShmFrameData {
    const std::byte* data;
    uint32_t         wl_format;
    uint32_t         stride;
};

struct DmaFrameData {
    int      dmabuf_fd;
    uint32_t dmabuf_drm_fmt;
    uint64_t dmabuf_modifier;
    uint32_t dmabuf_offset;
    uint32_t dmabuf_stride;
};

using CapturedFrameData = Variant<ShmFrameData, DmaFrameData>;

struct CapturedFrame {
    uint32_t                    width;
    uint32_t                    height;
    bool                        y_invert;
    int32_t                     transform;
    uint64_t                    pts_us;
    std::span<const DamageRect> damage;
    CapturedFrameData           data;
};

struct OutputInfo {
    wl_output*  output;
    std::string name;
    int32_t     width       = 0;
    int32_t     height      = 0;
    int32_t     refresh_mhz = 60000;
    int32_t     transform   = 0;
};

// have to be initialized by this order:
// connect() -> select_output() -> init_virtual_input()
struct WaylandCapture {
    struct Impl;
    std::unique_ptr<Impl> impl;

    std::function<coop::Async<void>(const CapturedFrame&)> on_frame;

    auto connect(const char* drm_node = nullptr) -> bool; // also prepare dmabuf if drm_node is set
    auto outputs() const -> const std::list<OutputInfo>&; // returns the list of outputs
    auto select_output(const OutputInfo& info) -> void;
    auto run() -> coop::Async<void>;
    auto force_full_next_frame() -> bool;
    auto set_streaming(bool on) -> void;

    auto init_virtual_input() -> bool;
    auto key(uint32_t evdev_keycode, uint8_t state) -> void;
    auto pointer_motion(int32_t x, int32_t y) -> void;
    auto pointer_button(uint32_t button, uint8_t state) -> void;
    auto pointer_scroll(uint8_t axis, double value) -> void;

    WaylandCapture();
    ~WaylandCapture();
};

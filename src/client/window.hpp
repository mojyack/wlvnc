#pragma once
#include "../gawl/wayland/window.hpp"
#include "../net/packet-parser.hpp"
#include "keyboard-grab.hpp"
#include "libav-decoder.hpp"
#include "planar.hpp"

class WindowCallbacks : public gawl::WindowCallbacks {
  public:
    net::PacketParser*                     parser;     // init
    std::array<uint16_t, 2>                server_res; // init
    int32_t                                transform;  // init
    towl::KeyboardShortcutsInhibitManager* grab_manager = nullptr;
    gawl::WaylandWindow*                   wl_window    = nullptr;
    gawl::Rectangle                        displayed_rect;

    PlanarGraphic     planar_graphic;
    NV12Graphic       nv12_graphic;
    NV12DmaBufGraphic nv12_dmabuf_graphic;

    std::optional<DecodedFrame> pending[2];

    bool grabbed         = false;
    bool frame_submitted = false;
    bool pending_front   = false;

    // gawl::WindowCallbacks
    auto refresh() -> void override;
    auto close() -> void override;
    auto on_created(gawl::Window* window) -> coop::Async<bool> override;
    auto on_keycode(uint32_t keycode, gawl::ButtonState state) -> coop::Async<bool> override;
    auto on_pointer(gawl::Point pos) -> coop::Async<bool> override;
    auto on_click(uint32_t button, gawl::ButtonState state) -> coop::Async<bool> override;
    auto on_scroll(gawl::WheelAxis axis, double value) -> coop::Async<bool> override;

    auto init() -> bool;
    auto submit_frame(DecodedFrame frame) -> void;
};

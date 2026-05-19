#include <algorithm>

#include <coop/promise.hpp>
#include <linux/input-event-codes.h>

#include "../common/protocol.hpp"
#include "../gawl/application.hpp"
#include "../gawl/misc.hpp"
#include "../gawl/wayland/application.hpp"
#include "../gawl/wayland/window.hpp"
#include "../gawl/window.hpp"
#include "../macros/logger.hpp"
#include "libav-decoder.hpp"
#include "window.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/assert.hpp"

namespace {
auto logger = Logger("WLVNC_WINDOW");

auto button_state(const gawl::ButtonState s) -> int {
    switch(s) {
    case gawl::ButtonState::Press:
        return 1;
    case gawl::ButtonState::Repeat:
        return -1;
    case gawl::ButtonState::Enter:
        return -1;
    default:
        return 0;
    }
}
} // namespace

namespace {
auto corners_for_transform(const gawl::Rectangle& dst, int32_t transform) -> std::array<gawl::Point, 4> {
    const auto tl = gawl::Point{dst.a.x, dst.a.y};
    const auto tr = gawl::Point{dst.b.x, dst.a.y};
    const auto br = gawl::Point{dst.b.x, dst.b.y};
    const auto bl = gawl::Point{dst.a.x, dst.b.y};
    switch(transform) {
    case WL_OUTPUT_TRANSFORM_NORMAL:
        return {tl, tr, br, bl};
    case WL_OUTPUT_TRANSFORM_90:
        return {tr, br, bl, tl};
    case WL_OUTPUT_TRANSFORM_180:
        return {br, bl, tl, tr};
    case WL_OUTPUT_TRANSFORM_270:
        return {bl, tl, tr, br};
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        return {tr, tl, bl, br};
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        return {br, tr, tl, bl};
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        return {bl, br, tr, tl};
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        return {tl, bl, br, tr};
    }
    return {tl, tr, br, bl};
}
} // namespace

auto WindowCallbacks::on_created(gawl::Window* window) -> coop::Async<bool> {
    this->wl_window = std::bit_cast<gawl::WaylandWindow*>(window);
    co_return true;
}

auto WindowCallbacks::refresh() -> void {
    gawl::clear_screen({0, 0, 0, 1});

    if(frame_submitted) {
        frame_submitted = false;
        pending[pending_front].reset();
        pending_front = !pending_front;

        auto& frame = *pending[pending_front];
        switch(frame.data.get_index()) {
        case DecodedFrameData::index_of<Yuv420pFrameData>: {
            const auto& data = frame.data.as<Yuv420pFrameData>();
            planar_graphic.update_yuv(frame.width, frame.height, data.y_stride, data.uv_stride, data.ppc_x, data.ppc_y, data.y.data(), data.u.data(), data.v.data());
        } break;
        case DecodedFrameData::index_of<Nv12FrameData>: {
            const auto& data = frame.data.as<Nv12FrameData>();
            nv12_graphic.update_nv12(frame.width, frame.height, data.y_stride, data.uv_stride, data.y.data(), data.uv.data());
        } break;
        case DecodedFrameData::index_of<DmaBufFrameData>: {
            const auto& data = frame.data.as<DmaBufFrameData>();
            nv12_dmabuf_graphic.update_from_dmabuf(frame.width, frame.height, data.planes);
        } break;
        }
    }

    if(!pending[pending_front]) {
        return;
    }
    auto& frame = *pending[pending_front];
    if(frame.width == 0 || frame.height == 0) {
        return;
    }

    auto frame_res = std::array{frame.width, frame.height};
    if(transform & 1) {
        std::swap(frame_res[0], frame_res[1]);
    }

    const auto screen = gawl::Rectangle{{0, 0}, {double(window->window_size[0]), double(window->window_size[1])}};
    displayed_rect    = gawl::calc_fit_rect(screen, double(frame_res[0]), double(frame_res[1]));
    const auto verts  = corners_for_transform(displayed_rect, transform);
    switch(frame.data.get_index()) {
    case DecodedFrameData::index_of<Yuv420pFrameData>:
        planar_graphic.draw_transformed(*window, verts);
        break;
    case DecodedFrameData::index_of<Nv12FrameData>:
        nv12_graphic.draw_transformed(*window, verts);
        break;
    case DecodedFrameData::index_of<DmaBufFrameData>:
        nv12_dmabuf_graphic.draw_transformed(*window, verts);
        break;
    }
}

auto WindowCallbacks::close() -> void {
    LOG_INFO(logger, "window closed, exitting");
    std::quick_exit(0);
}

auto WindowCallbacks::on_keycode(const uint32_t keycode, const gawl::ButtonState state) -> coop::Async<bool> {
    constexpr auto dead_key = KEY_RIGHTALT;
    if(keycode == dead_key) {
        if(state == gawl::ButtonState::Press) {
            if(!grabbed) {
                auto& wl = *std::bit_cast<gawl::WaylandApplication*>(application)->wl;
                if(!grab_manager || wl.seat_binder.interfaces.empty()) {
                    LOG_WARN(logger, "keyboard grab not supported");
                    co_return true;
                }
                auto& seat = *std::bit_cast<towl::Seat*>(wl.seat_binder.interfaces[0].get());
                grab_manager->activate(wl.display, wl_window->wayland_surface, seat);
                grabbed = true;
            } else {
                grab_manager->deactivate();
                grabbed = false;
            }
        }
        co_return true;
    }

    const auto is = button_state(state);
    if(is >= 0) {
        co_await parser->send_packet(KeyEvent{.keycode = keycode, .state = uint8_t(is)});
    }
    co_return true;
}

auto WindowCallbacks::on_pointer(gawl::Point pos) -> coop::Async<bool> {
    if(displayed_rect.width() == 0 || displayed_rect.height() == 0) {
        co_return true;
    }

    // clip to displayed-frame
    pos.x -= displayed_rect.a.x;
    pos.y -= displayed_rect.a.y;
    if(pos.x < 0 || pos.x >= displayed_rect.width() ||
       pos.y < 0 || pos.y >= displayed_rect.height()) {
        // out of rect
        co_return true;
    }

    // scale to server coords
    pos.x *= 1. * (transform & 1 ? server_res[1] : server_res[0]) / displayed_rect.width();
    pos.y *= 1. * (transform & 1 ? server_res[0] : server_res[1]) / displayed_rect.height();

    // rotation
    auto res = gawl::Point();
    switch(transform) {
    case WL_OUTPUT_TRANSFORM_NORMAL:
        res = pos;
        break;
    case WL_OUTPUT_TRANSFORM_90:
        res.x = pos.y;
        res.y = server_res[1] - 1 - pos.x;
        break;
    case WL_OUTPUT_TRANSFORM_180:
        res.x = server_res[0] - 1 - pos.x;
        res.y = server_res[1] - 1 - pos.y;
        break;
    case WL_OUTPUT_TRANSFORM_270:
        res.x = server_res[0] - 1 - pos.y;
        res.y = pos.x;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        res.x = server_res[0] - 1 - pos.x;
        res.y = pos.y;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        res.x = pos.y;
        res.y = pos.x;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        res.x = pos.x;
        res.y = server_res[1] - 1 - pos.y;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        res.x = server_res[0] - 1 - res.y;
        res.y = server_res[1] - 1 - res.x;
        break;
    }
    co_await parser->send_packet(PointerMotion{
        .x = int32_t(res.x),
        .y = int32_t(res.y),
    });
    co_return true;
}

auto WindowCallbacks::on_click(const uint32_t button, const gawl::ButtonState state) -> coop::Async<bool> {
    const auto is = button_state(state);
    if(is >= 0) {
        co_await parser->send_packet(PointerButton{.button = button, .state = uint8_t(is)});
    }
    co_return true;
}

auto WindowCallbacks::on_scroll(const gawl::WheelAxis axis, const double value) -> coop::Async<bool> {
    co_await parser->send_packet(PointerScroll{.axis = uint8_t(axis == gawl::WheelAxis::Horizontal ? 1 : 0), .value = value});
    co_return true;
}

auto WindowCallbacks::init() -> bool {
    ensure(init_planar_shaders());

    planar_graphic = PlanarGraphic();
    planar_graphic.init();
    nv12_graphic = NV12Graphic();
    nv12_graphic.init();
    nv12_dmabuf_graphic = NV12DmaBufGraphic();
    nv12_dmabuf_graphic.init();

    return true;
}

auto WindowCallbacks::submit_frame(DecodedFrame frame) -> void {
    if(pending[!pending_front]) {
        LOG_DEBUG(logger, "last frame is not displayed");
    }
    pending[!pending_front] = std::move(frame);
    frame_submitted         = true;
    window->refresh();
}

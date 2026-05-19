#include <chrono>

#include <coop/io.hpp>
#include <fcntl.h>
#include <sys/mman.h>

#include "../macros/logger.hpp"
#include "../towl/display.hpp"
#include "../towl/output.hpp"
#include "../towl/registry.hpp"
#include "../towl/seat.hpp"
#include "../util/fd.hpp"
#include "wayland-towl-exts.hpp"
#include "wayland.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/coop-unwrap.hpp"

namespace {
auto logger = Logger("WLVNC_WAYLAND");

constexpr auto buffer_pool_size = 3uz;

struct OutputTracker : towl::OutputCallbacks {
    std::list<OutputInfo>* infos;

    auto find(wl_output* const o) const -> OutputInfo* {
        for(auto& info : *infos) {
            if(info.output == o) {
                return &info;
            }
        }
        return nullptr;
    }

    auto on_wl_output_created(wl_output* const o) -> void override {
        auto& info  = infos->emplace_back();
        info.output = o;
    }

    auto on_wl_output_removed(wl_output* const o) -> void override {
        infos->remove_if([o](const OutputInfo& i) { return i.output == o; });
    }

    auto on_wl_output_geometry(wl_output* const o, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, const int32_t transform) -> void override {
        if(const auto info = find(o)) {
            info->transform = transform;
        }
    }

    auto on_wl_output_mode(wl_output* const o, const uint32_t flags, const int32_t w, const int32_t h, const int32_t refresh) -> void override {
        if(const auto info = find(o); info && (flags & WL_OUTPUT_MODE_CURRENT)) {
            info->width       = w;
            info->height      = h;
            info->refresh_mhz = refresh;
        }
    }
    auto on_wl_output_name(wl_output* const o, const char* const n) -> void override {
        if(const auto info = find(o)) {
            info->name = n;
        }
    }

    OutputTracker(std::list<OutputInfo>* const infos)
        : infos(infos) {
    }
};

template <class T>
auto first_of(towl::impl::InterfaceBinder& binder) -> T* {
    return static_cast<T*>(binder.interfaces.front().get());
}

auto create_shm_fd(const size_t size) -> std::optional<FileDescriptor> {
    auto fd = FileDescriptor(memfd_create("wlvnc-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    ensure(fd.as_handle() >= 0, "memfd_create: {}", std::strerror(errno));
    ensure(ftruncate(fd.as_handle(), off_t(size)) >= 0, "ftruncate: {}", std::strerror(errno));
    return fd;
}

// linux-dmabuf buffer-params listener context
struct ParamsCtx {
    towl::impl::AutoNativeWlBuffer buffer;
    bool                           done = false;
    bool                           fail = false;

    static auto created(void* const data, zwp_linux_buffer_params_v1*, wl_buffer* const buffer) -> void {
        auto& self = *static_cast<ParamsCtx*>(data);
        self.buffer.reset(buffer);
        self.done = true;
    }

    static auto failed(void* data, zwp_linux_buffer_params_v1*) -> void {
        auto& self = *static_cast<ParamsCtx*>(data);
        self.fail  = true;
        self.done  = true;
    }

    inline static const auto listener = zwp_linux_buffer_params_v1_listener{created, failed};
};

// buffer entries

struct ShmBuffer {
    FileDescriptor              fd;
    void*                       mmap = nullptr;
    size_t                      mmap_size;
    std::optional<towl::Buffer> buffer;
    uint32_t                    width;
    uint32_t                    height;
    uint32_t                    stride;
    uint32_t                    format;

    ~ShmBuffer() {
        if(mmap) {
            munmap(mmap, mmap_size);
        }
    }
};

struct DmabufBuffer {
    towl::impl::AutoGbmBo          bo;
    towl::impl::AutoNativeWlBuffer buffer;
    FileDescriptor                 fd;
    uint32_t                       width;
    uint32_t                       height;
    uint32_t                       stride;
    uint32_t                       offset;
    uint32_t                       format;
    uint64_t                       modifier;
};

struct ShmFrame {
    uint32_t   wl_format = 0;
    uint32_t   stride    = 0;
    ShmBuffer* buffer    = nullptr;
};

struct DmaFrame {
    uint32_t      drm_format = 0;
    uint32_t      width      = 0;
    uint32_t      height     = 0;
    DmabufBuffer* buffer     = nullptr;
};

using FrameMode = Variant<ShmFrame, DmaFrame>;
} // namespace

// impl

struct WaylandCapture::Impl {
    // declare display first so it outlives every wl resource below
    std::optional<towl::Display>  display;
    std::optional<towl::Registry> registry;

    // screen capture

    towl::ShmBinder             shm_binder          = {1};
    towl::SeatBinder            seat_binder         = {7, nullptr, nullptr, nullptr};
    towl::ScreencopyBinder      screencopy_binder   = {3};
    towl::LinuxDmabufBinder     linux_dmabuf_binder = {3};
    towl::VirtualKeyboardBinder vk_binder           = {1};
    towl::VirtualPointerBinder  vp_binder           = {2};
    std::list<OutputInfo>       output_infos;
    OutputTracker               output_tracker = {&output_infos};
    towl::OutputBinder          output_binder  = {4, &output_tracker};
    const OutputInfo*           selected       = nullptr;
    bool                        first_frame    = true;
    bool                        streaming      = false;

    // dmabuf path
    FileDescriptor            drm_fd;
    towl::impl::AutoGbmDevice gbm;

    // pools must be destroyed before display (wl_buffer) and before gbm (gbm_bo)
    std::vector<std::unique_ptr<ShmBuffer>>    shm_pool;
    std::vector<std::unique_ptr<DmabufBuffer>> dma_pool;

    // current in-flight frame
    towl::impl::AutoNativeScreencopyFrame current_frame;
    FrameMode                             mode;
    uint32_t                              frame_width  = 0;
    uint32_t                              frame_height = 0;
    bool                                  y_invert     = false;
    bool                                  frame_ready  = false;
    bool                                  frame_failed = false;
    uint64_t                              frame_pts_us = 0;
    std::vector<DamageRect>               damage;

    auto obtain_shm_buffer(uint32_t width, uint32_t height, uint32_t stride, uint32_t format) -> ShmBuffer*;
    auto obtain_dma_buffer(uint32_t width, uint32_t height, uint32_t drm_format) -> DmabufBuffer*;
    auto request_next_frame() -> bool;

    // virtual input

    towl::impl::AutoNativeVirtualKeyboard keyboard;
    towl::impl::AutoNativeVirtualPointer  pointer;
    towl::impl::AutoXkbContext            xkb_ctx;
    towl::impl::AutoXkbKeymap             keymap;
    towl::impl::AutoXkbState              xkb_state;
    uint32_t                              remote_w = 0;
    uint32_t                              remote_h = 0;

    auto upload_keymap() -> bool;
    auto sync_modifiers() -> void;
};

namespace {
auto issue_copy(WaylandCapture::Impl& impl, zwlr_screencopy_frame_v1* frame, wl_buffer* buffer) -> void {
    if(impl.first_frame) {
        zwlr_screencopy_frame_v1_copy(frame, buffer);
    } else {
        zwlr_screencopy_frame_v1_copy_with_damage(frame, buffer);
    }
}

auto frame_buffer(void* data, zwlr_screencopy_frame_v1*, uint32_t format, uint32_t width, uint32_t height, uint32_t stride) -> void {
    auto& impl        = *static_cast<WaylandCapture::Impl*>(data);
    impl.frame_width  = width;
    impl.frame_height = height;
    impl.mode.emplace<ShmFrame>(ShmFrame{.wl_format = format, .stride = stride});
}

auto frame_flags(void* data, zwlr_screencopy_frame_v1*, uint32_t flags) -> void {
    auto& impl    = *static_cast<WaylandCapture::Impl*>(data);
    impl.y_invert = (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
}

auto frame_ready(void* data, zwlr_screencopy_frame_v1*, uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) -> void {
    auto& impl        = *static_cast<WaylandCapture::Impl*>(data);
    impl.frame_ready  = true;
    impl.frame_pts_us = (uint64_t(tv_sec_hi) << 32 | uint64_t(tv_sec_lo)) * 1000000 + tv_nsec / 1000;
}

auto frame_failed(void* data, zwlr_screencopy_frame_v1*) -> void {
    auto& impl        = *static_cast<WaylandCapture::Impl*>(data);
    impl.frame_failed = true;
}

auto frame_damage(void* data, zwlr_screencopy_frame_v1*, uint32_t x, uint32_t y, uint32_t w, uint32_t h) -> void {
    auto& impl = *static_cast<WaylandCapture::Impl*>(data);
    impl.damage.push_back({x, y, w, h});
}

auto frame_linux_dmabuf(void* data, zwlr_screencopy_frame_v1*, uint32_t drm_format, uint32_t width, uint32_t height) -> void {
    auto& impl = *static_cast<WaylandCapture::Impl*>(data);
    if(impl.gbm) {
        impl.mode.emplace<DmaFrame>(DmaFrame{.drm_format = drm_format, .width = width, .height = height});
    }
}

auto frame_buffer_done(void* data, zwlr_screencopy_frame_v1* frame) -> void {
    auto& impl = *static_cast<WaylandCapture::Impl*>(data);

    impl.frame_failed = true;
    switch(impl.mode.get_index()) {
    case FrameMode::index_of<DmaFrame>: {
        auto& mode = impl.mode.as<DmaFrame>();
        unwrap_mut(buf, impl.obtain_dma_buffer(mode.width, mode.height, mode.drm_format), "dmabuf alloc failed");
        mode.buffer       = &buf;
        impl.frame_width  = mode.width;
        impl.frame_height = mode.height;
        issue_copy(impl, frame, buf.buffer.get());
    } break;
    case FrameMode::index_of<ShmFrame>: {
        ensure(!impl.gbm, "dmabuf enabled but got no dma frame");
        auto& mode = impl.mode.as<ShmFrame>();
        unwrap_mut(buf, impl.obtain_shm_buffer(impl.frame_width, impl.frame_height, mode.stride, mode.wl_format));
        mode.buffer = &buf;
        issue_copy(impl, frame, buf.buffer->native());
    } break;
    }
    impl.frame_failed = false;
}

const zwlr_screencopy_frame_v1_listener frame_listener = {
    frame_buffer,
    frame_flags,
    frame_ready,
    frame_failed,
    frame_damage,
    frame_linux_dmabuf,
    frame_buffer_done,
};
} // namespace

auto WaylandCapture::Impl::obtain_shm_buffer(const uint32_t width, const uint32_t height, const uint32_t stride, const uint32_t format) -> ShmBuffer* {
    for(auto& buf : shm_pool) {
        if(buf->width == width && buf->height == height && buf->stride == stride && buf->format == format) {
            return buf.get();
        }
    }
    if(shm_pool.size() >= buffer_pool_size) {
        shm_pool.erase(shm_pool.begin());
    }

    LOG_DEBUG(logger, "creating new shm buffer width={} height={}", width, height);

    auto buf = std::make_unique<ShmBuffer>();

    unwrap_mut(fd, create_shm_fd(size_t(stride) * height));
    buf->fd = std::move(fd);

    buf->mmap_size    = size_t(stride) * height;
    const auto mapped = ::mmap(nullptr, buf->mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, buf->fd.as_handle(), 0);
    ensure(buf->mmap != MAP_FAILED, "mmap: {}", std::strerror(errno));
    buf->mmap = mapped;

    auto pool   = first_of<towl::Shm>(shm_binder)->create_shm_pool(buf->fd.as_handle(), buf->mmap_size);
    buf->buffer = pool.create_buffer(0, width, height, stride, format);
    buf->width  = width;
    buf->height = height;
    buf->stride = stride;
    buf->format = format;
    shm_pool.push_back(std::move(buf));
    return shm_pool.back().get();
}

auto WaylandCapture::Impl::obtain_dma_buffer(const uint32_t width, const uint32_t height, const uint32_t drm_format) -> DmabufBuffer* {
    for(auto& buf : dma_pool) {
        if(buf->width == width && buf->height == height && buf->format == drm_format) {
            return buf.get();
        }
    }
    if(dma_pool.size() >= buffer_pool_size) {
        dma_pool.erase(dma_pool.begin());
    }

    LOG_DEBUG(logger, "creating new dma buffer width={} height={} format=0x{:08X}", width, height, drm_format);

    auto buf    = std::make_unique<DmabufBuffer>();
    buf->width  = width;
    buf->height = height;
    buf->format = drm_format;
    buf->bo.reset(gbm_bo_create(gbm.get(), width, height, drm_format, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR));
    ensure(buf->bo, "gbm_bo_create failed (format=0x{:08X} {}x{})", drm_format, width, height);
    buf->modifier = gbm_bo_get_modifier(buf->bo.get());
    buf->offset   = gbm_bo_get_offset(buf->bo.get(), 0);
    buf->stride   = gbm_bo_get_stride(buf->bo.get());
    buf->fd       = gbm_bo_get_fd(buf->bo.get());
    ensure(buf->fd.as_handle() >= 0);

    auto params = towl::impl::AutoNativeLinuxBufferParams(zwp_linux_dmabuf_v1_create_params(first_of<towl::LinuxDmabuf>(linux_dmabuf_binder)->manager.get()));
    zwp_linux_buffer_params_v1_add(params.get(), buf->fd.as_handle(), 0, buf->offset, buf->stride, buf->modifier >> 32, buf->modifier & 0xFFFFFFFF);
    auto ctx = ParamsCtx();
    zwp_linux_buffer_params_v1_add_listener(params.get(), &ParamsCtx::listener, &ctx);
    zwp_linux_buffer_params_v1_create(params.get(), int32_t(width), int32_t(height), drm_format, 0);
    while(!ctx.done) {
        if(!display->roundtrip()) {
            ctx.fail = true;
            break;
        }
    }
    ensure(!ctx.fail && ctx.buffer);

    buf->buffer = std::move(ctx.buffer);
    dma_pool.push_back(std::move(buf));
    return dma_pool.back().get();
}

auto WaylandCapture::Impl::request_next_frame() -> bool {
    current_frame.reset();
    mode.reset();
    frame_ready  = false;
    frame_failed = false;
    damage.clear();

    current_frame.reset(zwlr_screencopy_manager_v1_capture_output(first_of<towl::Screencopy>(screencopy_binder)->manager.get(), 0, selected->output));
    ensure(current_frame);
    zwlr_screencopy_frame_v1_add_listener(current_frame.get(), &frame_listener, this);
    return true;
}

auto WaylandCapture::connect(const char* const drm_node) -> bool {
    impl->display.emplace();
    impl->registry.emplace(impl->display->get_registry());

    auto binders = std::vector<towl::impl::InterfaceBinder*>{
        &impl->shm_binder,
        &impl->seat_binder,
        &impl->screencopy_binder,
        &impl->linux_dmabuf_binder,
        &impl->vk_binder,
        &impl->vp_binder,
        &impl->output_binder,
    };
    impl->registry->set_binders(std::move(binders));
    impl->display->roundtrip();
    impl->display->roundtrip(); // pick up wl_output mode/name/geometry events

    ensure(!impl->shm_binder.interfaces.empty());
    ensure(!impl->screencopy_binder.interfaces.empty());
    ensure(!impl->screencopy_binder.interfaces.empty());

    if(drm_node != nullptr) {
        ensure(!impl->linux_dmabuf_binder.interfaces.empty());
        impl->drm_fd = ::open(drm_node, O_RDWR | O_CLOEXEC);
        ensure(impl->drm_fd.as_handle() >= 0, "open({}): {}", drm_node, std::strerror(errno));
        impl->gbm.reset(gbm_create_device(impl->drm_fd.as_handle()));
        ensure(impl->gbm);
    }
    return true;
}

auto WaylandCapture::outputs() const -> const std::list<OutputInfo>& {
    return impl->output_infos;
}

auto WaylandCapture::set_streaming(const bool on) -> void {
    if(impl->streaming == on) {
        return;
    }
    impl->streaming = on;

    if(on) {
        LOG_INFO(logger, "capture resumed");
        force_full_next_frame();
    } else {
        impl->current_frame.reset();
        impl->mode.reset();
        impl->frame_ready  = false;
        impl->frame_failed = false;
        LOG_INFO(logger, "capture suspended");
    }
}

auto WaylandCapture::force_full_next_frame() -> bool {
    impl->first_frame = true;
    ensure(impl->request_next_frame());
    impl->display->flush();
    return true;
}

auto WaylandCapture::select_output(const OutputInfo& info) -> void {
    impl->selected = &info;
    impl->remote_w = info.width;
    impl->remote_h = info.height;
}

auto WaylandCapture::run() -> coop::Async<void> {
    const auto fd = impl->display->get_fd();
loop:
    auto read_intent = impl->display->obtain_read_intent();
    impl->display->flush();
    coop_ensure(!(co_await coop::IOAWaiter(fd, true, false)).error);
    read_intent.read();
    impl->display->dispatch_pending();

    if(impl->frame_failed) {
        LOG_WARN(logger, "frame failed");
        if(impl->streaming) {
            coop_ensure(impl->request_next_frame());
            impl->display->flush();
        }
        goto loop;
    }
    if(!impl->frame_ready) {
        goto loop;
    }

    auto frame = CapturedFrame{
        .width     = impl->frame_width,
        .height    = impl->frame_height,
        .y_invert  = impl->y_invert,
        .transform = impl->selected->transform,
        .pts_us    = impl->frame_pts_us,
        .damage    = impl->damage,
    };
    switch(impl->mode.get_index()) {
    case FrameMode::index_of<DmaFrame>: {
        auto& mode = impl->mode.as<DmaFrame>();
        coop_unwrap(buf, mode.buffer);
        frame.data.emplace<DmaFrameData>(DmaFrameData{
            .dmabuf_fd       = buf.fd.as_handle(),
            .dmabuf_drm_fmt  = buf.format,
            .dmabuf_modifier = buf.modifier,
            .dmabuf_offset   = buf.offset,
            .dmabuf_stride   = buf.stride,
        });
    } break;
    case FrameMode::index_of<ShmFrame>: {
        auto& mode = impl->mode.as<ShmFrame>();
        coop_unwrap(buf, mode.buffer);
        frame.data.emplace<ShmFrameData>(ShmFrameData{
            .data      = static_cast<const std::byte*>(buf.mmap),
            .wl_format = mode.wl_format,
            .stride    = mode.stride,
        });
    } break;
    }
    impl->first_frame = false;

    if(on_frame) {
        co_await on_frame(frame);
    }
    if(impl->streaming) {
        coop_ensure(impl->request_next_frame());
    }
    goto loop;
}

// virtual input

namespace {
auto now_ms() -> uint32_t {
    using namespace std::chrono;
    return uint32_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}
} // namespace

auto WaylandCapture::Impl::upload_keymap() -> bool {
    const auto str = xkb_keymap_get_as_string(keymap.get(), XKB_KEYMAP_FORMAT_TEXT_V1);
    ensure(str, "xkb_keymap_get_as_string failed");
    const auto free_str = std::unique_ptr<char, decltype(&std::free)>(str, std::free);

    const auto size = std::strlen(str) + 1;
    auto       fd   = FileDescriptor(memfd_create("wlvnc-keymap", MFD_CLOEXEC));
    ensure(fd.as_handle() >= 0, "memfd_create: {}", std::strerror(errno));
    ensure(ftruncate(fd.as_handle(), off_t(size)) >= 0, "ftruncate: {}", std::strerror(errno));

    const auto mapped = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.as_handle(), 0);
    ensure(mapped != MAP_FAILED, "mmap: {}", std::strerror(errno));
    std::memcpy(mapped, str, size);
    munmap(mapped, size);

    zwp_virtual_keyboard_v1_keymap(keyboard.get(), WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd.as_handle(), uint32_t(size));
    display->flush();
    return true;
}

auto WaylandCapture::Impl::sync_modifiers() -> void {
    const auto depressed = xkb_state_serialize_mods(xkb_state.get(), XKB_STATE_MODS_DEPRESSED);
    const auto latched   = xkb_state_serialize_mods(xkb_state.get(), XKB_STATE_MODS_LATCHED);
    const auto locked    = xkb_state_serialize_mods(xkb_state.get(), XKB_STATE_MODS_LOCKED);
    const auto group     = xkb_state_serialize_layout(xkb_state.get(), XKB_STATE_LAYOUT_EFFECTIVE);
    zwp_virtual_keyboard_v1_modifiers(keyboard.get(), depressed, latched, locked, group);
}

auto WaylandCapture::init_virtual_input() -> bool {
    const auto seat = first_of<towl::Seat>(impl->seat_binder)->native();
    const auto vkm  = first_of<towl::VirtualKeyboardManager>(impl->vk_binder)->manager.get();
    const auto vpm  = first_of<towl::VirtualPointerManager>(impl->vp_binder)->manager.get();

    if(vkm && seat) {
        impl->keyboard.reset(zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkm, seat));
        impl->xkb_ctx.reset(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
        ensure(impl->xkb_ctx, "xkb_context_new failed");
        const auto rmlvo = xkb_rule_names{
            .rules   = nullptr,
            .model   = nullptr,
            .layout  = "us",
            .variant = nullptr,
            .options = nullptr,
        };
        impl->keymap.reset(xkb_keymap_new_from_names(impl->xkb_ctx.get(), &rmlvo, XKB_KEYMAP_COMPILE_NO_FLAGS));
        ensure(impl->keymap, "xkb_keymap_new_from_names failed");
        impl->xkb_state.reset(xkb_state_new(impl->keymap.get()));
        ensure(impl->xkb_state);
        ensure(impl->upload_keymap());
        LOG_INFO(logger, "virtual keyboard ready");
    } else {
        LOG_WARN(logger, "virtual keyboard not available");
    }

    if(vpm && seat) {
        if(impl->selected && zwlr_virtual_pointer_manager_v1_get_version(vpm) >= 2) {
            impl->pointer.reset(zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(vpm, seat, impl->selected->output));
            LOG_INFO(logger, "virtual pointer ready (bound to output)");
        } else {
            impl->pointer.reset(zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vpm, seat));
            LOG_INFO(logger, "virtual pointer ready (global)");
        }
    } else {
        LOG_WARN(logger, "virtual pointer manager not available");
    }
    return impl->keyboard != nullptr || impl->pointer != nullptr;
}

auto WaylandCapture::key(const uint32_t evdev_keycode, const uint8_t state) -> void {
    if(!impl->keyboard) {
        return;
    }
    // xkb keycode = linux keycode + 8
    xkb_state_update_key(impl->xkb_state.get(), evdev_keycode + 8, state ? XKB_KEY_DOWN : XKB_KEY_UP);
    zwp_virtual_keyboard_v1_key(impl->keyboard.get(), now_ms(), evdev_keycode,
                                state ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    impl->sync_modifiers();
    impl->display->flush();
}

auto WaylandCapture::pointer_motion(const int32_t x, const int32_t y) -> void {
    if(!impl->pointer) {
        return;
    }
    const auto cx = uint32_t(x < 0 ? 0 : x);
    const auto cy = uint32_t(y < 0 ? 0 : y);
    zwlr_virtual_pointer_v1_motion_absolute(impl->pointer.get(), now_ms(), cx, cy, impl->remote_w, impl->remote_h);
    zwlr_virtual_pointer_v1_frame(impl->pointer.get());
    impl->display->flush();
}

auto WaylandCapture::pointer_button(const uint32_t button, const uint8_t state) -> void {
    if(!impl->pointer) {
        return;
    }
    zwlr_virtual_pointer_v1_button(impl->pointer.get(), now_ms(), button,
                                   state ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(impl->pointer.get());
    impl->display->flush();
}

auto WaylandCapture::pointer_scroll(const uint8_t axis, const double value) -> void {
    if(!impl->pointer) {
        return;
    }
    const auto wl_axis = axis == 1 ? WL_POINTER_AXIS_HORIZONTAL_SCROLL : WL_POINTER_AXIS_VERTICAL_SCROLL;
    zwlr_virtual_pointer_v1_axis(impl->pointer.get(), now_ms(), wl_axis, wl_fixed_from_double(value));
    zwlr_virtual_pointer_v1_frame(impl->pointer.get());
    impl->display->flush();
}

WaylandCapture::WaylandCapture()
    : impl(std::make_unique<Impl>()) {
}

WaylandCapture::~WaylandCapture() {
}

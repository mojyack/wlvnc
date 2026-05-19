#pragma once
#include <gbm.h>
#include <xkbcommon/xkbcommon.h>

#include <linux-dmabuf-unstable-v1-client-protocol.h>
#include <virtual-keyboard-unstable-v1-client-protocol.h>
#include <wlr-screencopy-unstable-v1-client-protocol.h>
#include <wlr-virtual-pointer-unstable-v1-client-protocol.h>

#include "../macros/autoptr.hpp"
#include "../towl/interface.hpp"
#include "../towl/shm.hpp"

namespace towl::impl {
declare_autoptr(NativeScreencopyManager, zwlr_screencopy_manager_v1, zwlr_screencopy_manager_v1_destroy);
declare_autoptr(NativeScreencopyFrame, zwlr_screencopy_frame_v1, zwlr_screencopy_frame_v1_destroy);
declare_autoptr(NativeLinuxDmabuf, zwp_linux_dmabuf_v1, zwp_linux_dmabuf_v1_destroy);
declare_autoptr(NativeLinuxBufferParams, zwp_linux_buffer_params_v1, zwp_linux_buffer_params_v1_destroy);
declare_autoptr(NativeVirtualKeyboardManager, zwp_virtual_keyboard_manager_v1, zwp_virtual_keyboard_manager_v1_destroy);
declare_autoptr(NativeVirtualPointerManager, zwlr_virtual_pointer_manager_v1, zwlr_virtual_pointer_manager_v1_destroy);
declare_autoptr(NativeWlBuffer, wl_buffer, wl_buffer_destroy);
declare_autoptr(GbmBo, gbm_bo, gbm_bo_destroy);
declare_autoptr(GbmDevice, gbm_device, gbm_device_destroy);
declare_autoptr(NativeVirtualKeyboard, zwp_virtual_keyboard_v1, zwp_virtual_keyboard_v1_destroy);
declare_autoptr(NativeVirtualPointer, zwlr_virtual_pointer_v1, zwlr_virtual_pointer_v1_destroy);
declare_autoptr(XkbContext, xkb_context, xkb_context_unref);
declare_autoptr(XkbKeymap, xkb_keymap, xkb_keymap_unref);
declare_autoptr(XkbState, xkb_state, xkb_state_unref);
} // namespace towl::impl

namespace towl {
struct Screencopy : impl::Interface {
    impl::AutoNativeScreencopyManager manager;

    Screencopy(void* const data)
        : manager(std::bit_cast<zwlr_screencopy_manager_v1*>(data)) {
    }
};

struct LinuxDmabuf : impl::Interface {
    impl::AutoNativeLinuxDmabuf manager;

    LinuxDmabuf(void* const data)
        : manager(std::bit_cast<zwp_linux_dmabuf_v1*>(data)) {
    }
};

struct VirtualKeyboardManager : impl::Interface {
    impl::AutoNativeVirtualKeyboardManager manager;

    VirtualKeyboardManager(void* const data)
        : manager(std::bit_cast<zwp_virtual_keyboard_manager_v1*>(data)) {
    }
};

struct VirtualPointerManager : impl::Interface {
    impl::AutoNativeVirtualPointerManager manager;

    VirtualPointerManager(void* const data)
        : manager(std::bit_cast<zwlr_virtual_pointer_manager_v1*>(data)) {
    }
};

template <const wl_interface* Iface, class T>
struct SingletonBinder : impl::InterfaceBinder {
    auto get_interface_description() -> const wl_interface* override {
        return Iface;
    }

    auto create_interface(void* const data) -> std::unique_ptr<impl::Interface> override {
        return std::unique_ptr<impl::Interface>(new T(data));
    }
    using InterfaceBinder::InterfaceBinder;
};

using ScreencopyBinder      = SingletonBinder<&zwlr_screencopy_manager_v1_interface, Screencopy>;
using LinuxDmabufBinder     = SingletonBinder<&zwp_linux_dmabuf_v1_interface, LinuxDmabuf>;
using VirtualKeyboardBinder = SingletonBinder<&zwp_virtual_keyboard_manager_v1_interface, VirtualKeyboardManager>;
using VirtualPointerBinder  = SingletonBinder<&zwlr_virtual_pointer_manager_v1_interface, VirtualPointerManager>;
} // namespace towl

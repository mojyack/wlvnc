#pragma once
#include <keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h>

#include "../macros/autoptr.hpp"
#include "../towl/compositor.hpp"
#include "../towl/display.hpp"
#include "../towl/interface.hpp"
#include "../towl/seat.hpp"

namespace towl::impl {
declare_autoptr(NativeKeyboardShortcutsInhibitManager, zwp_keyboard_shortcuts_inhibit_manager_v1, zwp_keyboard_shortcuts_inhibit_manager_v1_destroy);
declare_autoptr(NativeKeyboardShortcutsInhibitor, zwp_keyboard_shortcuts_inhibitor_v1, zwp_keyboard_shortcuts_inhibitor_v1_destroy);
} // namespace towl::impl

namespace towl {
struct KeyboardShortcutsInhibitManager : impl::Interface {
    impl::AutoNativeKeyboardShortcutsInhibitManager manager;
    impl::AutoNativeKeyboardShortcutsInhibitor      inhibitor;

    auto activate(towl::Display& display, towl::Surface& surface, towl::Seat& seat) -> void;
    auto deactivate() -> void;

    KeyboardShortcutsInhibitManager(void* data);
};

struct KeyboardShortcutsInhibitManagerBinder : impl::InterfaceBinder {
    auto get_interface_description() -> const wl_interface* override;
    auto create_interface(void* data) -> std::unique_ptr<impl::Interface> override;

    KeyboardShortcutsInhibitManagerBinder(const uint32_t version)
        : InterfaceBinder(version) {}
};
} // namespace towl

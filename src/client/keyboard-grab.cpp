#include "keyboard-grab.hpp"

namespace towl {
auto KeyboardShortcutsInhibitManager::activate(towl::Display& display, towl::Surface& surface, towl::Seat& seat) -> void {
    inhibitor.reset(zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(manager.get(), surface.native(), seat.native()));
    display.flush();
}
auto KeyboardShortcutsInhibitManager::deactivate() -> void {
    inhibitor.reset();
}

KeyboardShortcutsInhibitManager::KeyboardShortcutsInhibitManager(void* const data)
    : manager(std::bit_cast<zwp_keyboard_shortcuts_inhibit_manager_v1*>(data)) {
}

auto KeyboardShortcutsInhibitManagerBinder::get_interface_description() -> const wl_interface* {
    return &zwp_keyboard_shortcuts_inhibit_manager_v1_interface;
}

auto KeyboardShortcutsInhibitManagerBinder::create_interface(void* data) -> std::unique_ptr<impl::Interface> {
    return std::unique_ptr<impl::Interface>(new KeyboardShortcutsInhibitManager(data));
}
} // namespace towl

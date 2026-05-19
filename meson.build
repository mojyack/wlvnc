project(
    'wlvnc',
    ['cpp', 'c'],
    version: '1.0.0',
    default_options: ['warning_level=3', 'werror=false', 'cpp_std=c++23'],
    meson_version: '>=1.1',
)

add_project_arguments('-Wfatal-errors', language: 'cpp')
add_project_arguments('-Wno-missing-field-initializers', language: 'cpp')

subdir('src/net')  # netprotocol_{files,deps}
subdir('src/net/tcp')  # netprotocol_tcp_{server,client}_files,netprotocol_tcp_deps

common_lib = static_library(
    'wlvnc-common',
    files(
        'src/common/payloader.cpp',
        'src/common/udp-stream.cpp',
        'src/common/libav-utils.cpp',
    ) + netprotocol_files,
    dependencies: netprotocol_deps + netprotocol_tcp_deps,
)

common_dep = declare_dependency(
    link_with: common_lib,
    dependencies: netprotocol_deps + netprotocol_tcp_deps,
)

wayland_scanner_d = dependency('wayland-scanner', native: true)
wayland_scanner = find_program(
    wayland_scanner_d.get_variable(pkgconfig: 'wayland_scanner'),
    native: true,
)

# server
server_protocols = [
    'proto/wlr-screencopy-unstable-v1.xml',
    'proto/virtual-keyboard-unstable-v1.xml',
    'proto/wlr-virtual-pointer-unstable-v1.xml',
    'proto/linux-dmabuf-unstable-v1.xml',
]
server_proto_files = []
foreach xml : server_protocols
    server_proto_files += custom_target(
        xml.underscorify() + '_sc',
        input: xml,
        output: '@BASENAME@-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
    )
    server_proto_files += custom_target(
        xml.underscorify() + '_sh',
        input: xml,
        output: '@BASENAME@-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
    )
endforeach

executable(
    'wlvnc-server',
    files(
        'src/server/main.cpp',
        'src/server/wayland.cpp',
        'src/server/libav-encoder.cpp',
        'src/server/opus-encoder.cpp',
        'src/server/pipewire-capture.cpp',
        'src/towl/display.cpp',
        'src/towl/output.cpp',
        'src/towl/interface.cpp',
        'src/towl/registry.cpp',
        'src/towl/compositor.cpp',
        'src/towl/shm.cpp',
        'src/towl/seat.cpp',
        'src/towl/keyboard.cpp',
        'src/towl/pointer.cpp',
        'src/towl/touch.cpp',
    ) + server_proto_files + netprotocol_tcp_server_files,
    dependencies: [
        common_dep,
        dependency('wayland-client'),
        dependency('libavcodec'),
        dependency('libavfilter'),
        dependency('libavutil'),
        dependency('libswscale'),
        dependency('xkbcommon'),
        dependency('libpipewire-0.3'),
        dependency('libdrm'),
        dependency('gbm'),
        dependency('opus'),
    ],
    install: true,
)

# client
client_protocols = [
    'proto/keyboard-shortcuts-inhibit-unstable-v1.xml',
]
client_proto_files = []
foreach xml : client_protocols
    client_proto_files += custom_target(
        xml.underscorify() + '_cc',
        input: xml,
        output: '@BASENAME@-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
    )
    client_proto_files += custom_target(
        xml.underscorify() + '_ch',
        input: xml,
        output: '@BASENAME@-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
    )
endforeach

subdir('src/gawl')  # gawl_core_files
client_gawl_files = gawl_core_files + files('submodules/gawl/src/graphic.cpp')

executable(
    'wlvnc-client',
    files(
        'src/client/main.cpp',
        'src/client/libav-decoder.cpp',
        'src/client/keyboard-grab.cpp',
        'src/client/multitex.cpp',
        'src/client/opus-decoder.cpp',
        'src/client/pipewire-output.cpp',
        'src/client/planar.cpp',
        'src/client/window.cpp',
    ) + client_proto_files + netprotocol_tcp_client_files + client_gawl_files,
    dependencies: [
        common_dep,
        dependency('libavcodec'),
        dependency('libavutil'),
        dependency('wayland-client'),
        dependency('libpipewire-0.3'),
        dependency('opus'),
        dependency('egl'),
        dependency('libdrm'),
    ] + gawl_core_deps,
    install: true,
)

#include <array>

extern "C" {
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
}

#include "../macros/logger.hpp"
#include "../util/cleaner.hpp"
#include "pipewire-capture.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/unwrap.hpp"

namespace {
auto logger = Logger("WLVNC_PW_CAP");
} // namespace

struct PipeWireCapture::Impl {
    PipeWireCapture::Config config;
    OnSamples               on_samples;
    pw_thread_loop*         thread_loop = nullptr;
    pw_context*             context     = nullptr;
    pw_core*                core        = nullptr;
    pw_stream*              stream      = nullptr;
    spa_hook                stream_listener{};

    ~Impl() {
        if(!thread_loop) {
            return;
        }

        pw_thread_loop_lock(thread_loop);
        if(stream) {
            spa_hook_remove(&stream_listener);
            if(pw_stream_get_state(stream, nullptr) != PW_STREAM_STATE_UNCONNECTED) {
                pw_stream_disconnect(stream);
            }
            pw_stream_destroy(stream);
        }
        pw_thread_loop_unlock(thread_loop);
        pw_thread_loop_stop(thread_loop);

        if(core) {
            pw_core_disconnect(core);
        }
        if(context) {
            pw_context_destroy(context);
        }
        pw_thread_loop_destroy(thread_loop);
        pw_deinit();
    }
};

static auto on_process(void* const self_p) -> void {
    auto& self = *static_cast<PipeWireCapture::Impl*>(self_p);

    unwrap_mut(buf, pw_stream_dequeue_buffer(self.stream));
    const auto cleaner = Cleaner{[&] { pw_stream_queue_buffer(self.stream, &buf); }};

    for(auto i = 0u; i < buf.buffer->n_datas; i += 1) {
        const auto& d = buf.buffer->datas[i];
        if(!d.data || !d.chunk || d.chunk->size == 0) {
            continue;
        }
        if(self.on_samples) {
            self.on_samples(std::span(std::bit_cast<const std::byte*>(d.data), d.chunk->size));
        }
    }
}

auto PipeWireCapture::set_active(const bool on) -> void {
    if(!impl->stream || !impl->thread_loop) {
        return;
    }
    pw_thread_loop_lock(impl->thread_loop);
    pw_stream_set_active(impl->stream, on);
    pw_thread_loop_unlock(impl->thread_loop);
}

auto PipeWireCapture::init(const Config& config, OnSamples on_samples) -> bool {
    impl->config     = config;
    impl->on_samples = std::move(on_samples);

    auto argc = 0;
    pw_init(&argc, nullptr);

    impl->thread_loop = pw_thread_loop_new("wlvnc-audio-cap", nullptr);
    ensure(impl->thread_loop);
    impl->context = pw_context_new(pw_thread_loop_get_loop(impl->thread_loop), nullptr, 0);
    ensure(impl->context);

    pw_thread_loop_lock(impl->thread_loop);
    const auto cleaner = Cleaner{[&] { pw_thread_loop_unlock(impl->thread_loop); }};
    ensure(pw_thread_loop_start(impl->thread_loop) >= 0);
    impl->core = pw_context_connect(impl->context, nullptr, 0);
    ensure(impl->core);

    const auto props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Screen",
        PW_KEY_STREAM_CAPTURE_SINK, "true",
        PW_KEY_NODE_NAME, "wlvnc-audio-cap",
        nullptr);

    impl->stream = pw_stream_new(impl->core, "wlvnc-audio-cap", props);
    ensure(impl->stream);

    static const auto stream_events = pw_stream_events{
        .version = PW_VERSION_STREAM_EVENTS,
        .process = on_process,
    };
    pw_stream_add_listener(impl->stream, &impl->stream_listener, &stream_events, impl.get());

    const auto info = spa_audio_info_raw{
        .format   = SPA_AUDIO_FORMAT_S16_LE,
        .rate     = config.sample_rate,
        .channels = config.channels,
    };

    alignas(8) auto pod_builder_buffer = std::array<std::byte, 1024>();
    auto            pod_builder        = spa_pod_builder{.data = pod_builder_buffer.data(), .size = pod_builder_buffer.size()};

    const auto params = std::array{
        spa_format_audio_raw_build(&pod_builder, SPA_PARAM_EnumFormat, &info),
    };

    ensure(pw_stream_connect(impl->stream,
                             PW_DIRECTION_INPUT,
                             PW_ID_ANY,
                             pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT |
                                             PW_STREAM_FLAG_MAP_BUFFERS),
                             (const spa_pod**)params.data(), params.size()) >= 0);
    pw_stream_set_active(impl->stream, false);

    LOG_INFO(logger, "audio capture {}Hz x{} S16LE", config.sample_rate, config.channels);
    return true;
}

PipeWireCapture::PipeWireCapture()
    : impl(std::make_unique<Impl>()) {
}

PipeWireCapture::~PipeWireCapture() {
}

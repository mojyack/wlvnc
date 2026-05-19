#include <algorithm>
#include <cstring>
#include <vector>

extern "C" {
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
}

#include "../macros/logger.hpp"
#include "../util/cleaner.hpp"
#include "../util/critical.hpp"
#include "pipewire-output.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/unwrap.hpp"

namespace {
auto logger = Logger("WLVNC_PW_OUT");

constexpr size_t max_queue_bytes = 1 * 1024 * 1024; // ~5s of stereo S16 @48k

struct RingBuffer {
    std::vector<std::byte> buf;
    size_t                 head = 0; // read offset
    size_t                 size = 0; // bytes available
};
} // namespace

struct PipeWireOutput::Impl {
    PipeWireOutput::Config config;
    pw_thread_loop*        thread_loop = nullptr;
    pw_context*            context     = nullptr;
    pw_core*               core        = nullptr;
    pw_stream*             stream      = nullptr;
    spa_hook               stream_listener{};
    Critical<RingBuffer>   critical_ring;
    uint32_t               bytes_per_frame = 0;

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
    auto& self = *static_cast<PipeWireOutput::Impl*>(self_p);

    unwrap_mut(buf, pw_stream_dequeue_buffer(self.stream));
    const auto cleaner = Cleaner{[&] { pw_stream_queue_buffer(self.stream, &buf); }};

    auto&      data = buf.buffer->datas[0];
    const auto dst  = std::bit_cast<uint8_t*>(data.data);
    ensure(dst);

    auto written = size_t(0);
    {
        auto [lock, ring] = self.critical_ring.access();
        const auto cap    = ring.buf.size();
        const auto take   = std::min<size_t>(data.maxsize, ring.size);
        const auto run1   = std::min(take, cap - ring.head);
        std::memcpy(dst, ring.buf.data() + ring.head, run1);
        if(run1 < take) {
            std::memcpy(dst + run1, ring.buf.data(), take - run1);
        }
        ring.head = (ring.head + take) % cap;
        ring.size -= take;
        written = take;
    }
    // Fill the rest with silence if underrun.
    if(written < data.maxsize) {
        std::memset(dst + written, 0, data.maxsize - written);
    }
    data.chunk->offset = 0;
    data.chunk->size   = uint32_t(data.maxsize);
    data.chunk->stride = int32_t(self.bytes_per_frame);
}

PipeWireOutput::PipeWireOutput()
    : impl(std::make_unique<Impl>()) {
}

PipeWireOutput::~PipeWireOutput() {
}

auto PipeWireOutput::init(const PipeWireOutput::Config& config) -> bool {
    impl->config          = config;
    impl->bytes_per_frame = config.channels * 2; // S16LE
    impl->critical_ring.unsafe_access().buf.resize(max_queue_bytes);

    auto argc = 0;
    pw_init(&argc, nullptr);

    impl->thread_loop = pw_thread_loop_new("wlvnc-audio-out", nullptr);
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
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Movie",
        PW_KEY_NODE_NAME, "wlvnc-audio-out",
        nullptr);

    impl->stream = pw_stream_new(impl->core, "wlvnc-audio-out", props);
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
                             PW_DIRECTION_OUTPUT,
                             PW_ID_ANY,
                             pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT |
                                             PW_STREAM_FLAG_MAP_BUFFERS |
                                             PW_STREAM_FLAG_RT_PROCESS),
                             (const spa_pod**)params.data(), params.size()) >= 0);

    LOG_INFO(logger, "audio output {}Hz x{} S16LE", config.sample_rate, config.channels);
    return true;
}

auto PipeWireOutput::push(std::span<const std::byte> pcm) -> void {
    auto [lock, ring] = impl->critical_ring.access();
    const auto cap    = ring.buf.size();
    // if pcm is larger than the whole ring, only keep its tail
    if(pcm.size() >= cap) {
        pcm = pcm.subspan(pcm.size() - cap);
    }
    // drop oldest to make room (bounds latency)
    if(ring.size + pcm.size() > cap) {
        const auto drop = ring.size + pcm.size() - cap;
        ring.head       = (ring.head + drop) % cap;
        ring.size -= drop;
    }
    const auto tail = (ring.head + ring.size) % cap;
    const auto run1 = std::min(pcm.size(), cap - tail);
    std::memcpy(ring.buf.data() + tail, pcm.data(), run1);
    if(run1 < pcm.size()) {
        std::memcpy(ring.buf.data(), pcm.data() + run1, pcm.size() - run1);
    }
    ring.size += pcm.size();
}

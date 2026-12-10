#include <coop/exit-hook.hpp>
#include <coop/lock-guard.hpp>
#include <coop/promise.hpp>
#include <coop/runner.hpp>
#include <coop/task-handle.hpp>
#include <coop/thread-event.hpp>

#include "../common/payloader.hpp"
#include "../common/protocol.hpp"
#include "../common/udp-stream.hpp"
#include "../macros/logger.hpp"
#include "../net/packet-parser.hpp"
#include "../net/tcp/server.hpp"
#include "../util/argument-parser.hpp"
#include "../util/critical.hpp"
#include "libav-encoder.hpp"
#include "opus-encoder.hpp"
#include "pipewire-capture.hpp"
#include "wayland.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/coop-unwrap.hpp"

namespace {
auto logger = Logger("WLVNC_SERVER");

// args
auto tcp_port      = uint16_t(5900);
auto vaapi_node    = (const char*)nullptr;
auto use_dmabuf    = false;
auto video_codec   = VideoCodec::H264;
auto video_bitrate = uint32_t(4000); // kbps
auto keyframe_ms   = uint32_t(1000);
auto audio_codec   = AudioCodec::None;
auto audio_bitrate = uint32_t(96); // kbps

// coroutine runtime
auto runner = coop::Runner();

// video
auto output          = (const OutputInfo*)nullptr;
auto video_capture   = WaylandCapture();
auto video_encoder   = VideoEncoder();
auto video_payloader = Payloader();
auto target_fps      = uint16_t(0);

// audio
constexpr auto audio_rate     = 48000;
constexpr auto audio_channels = 2;

struct AudioChunk {
    std::vector<std::byte> data;
    uint64_t               pts_us = 0;
};

auto audio_capture   = PipeWireCapture();
auto audio_encoder   = OpusEncoder();
auto audio_payloader = Payloader();

struct Client {
    net::PacketParser parser;
    UDPSocket         udp;      // our socket
    UDPEndpoint       endpoint; // peer address

    auto on_received(PrependableBuffer buffer) -> coop::Async<bool>;
};

auto Client::on_received(PrependableBuffer buffer) -> coop::Async<bool> {
    coop_unwrap(parsed, net::split_header(buffer.body()));
    const auto [header, payload] = parsed;

    switch(header.type) {
    case Hello::pt: {
        coop_unwrap(req, (serde::load<net::BinaryFormat, Hello>(payload)));
        LOG_INFO(logger, "client connected: name={} version={}", req.client_name, req.version);
        const auto resp = HelloResp{
            .video_w        = uint16_t(output->width),
            .video_h        = uint16_t(output->height),
            .refresh_mhz    = uint32_t(output->refresh_mhz),
            .transform      = output->transform,
            .video_codec    = video_codec,
            .audio_codec    = audio_codec,
            .audio_rate     = audio_rate,
            .audio_channels = audio_channels,
        };
        coop_ensure(co_await parser.send_packet(resp, header.id));

        coop_ensure(udp.open());
        endpoint = UDPEndpoint::from_ipv4(endpoint.addr.sin_addr.s_addr, req.udp_port);

        video_encoder.request_keyframe();
        video_capture.set_streaming(true);
        if(audio_codec != AudioCodec::None) {
            audio_capture.set_active(true);
        }
    } break;
    case KeyEvent::pt: {
        coop_unwrap(req, (serde::load<net::BinaryFormat, KeyEvent>(payload)));
        video_capture.key(req.keycode, req.state);
    } break;
    case PointerMotion::pt: {
        coop_unwrap(req, (serde::load<net::BinaryFormat, PointerMotion>(payload)));
        video_capture.pointer_motion(req.x, req.y);
    } break;
    case PointerButton::pt: {
        coop_unwrap(req, (serde::load<net::BinaryFormat, PointerButton>(payload)));
        video_capture.pointer_button(req.button, req.state);
    } break;
    case PointerScroll::pt: {
        coop_unwrap(req, (serde::load<net::BinaryFormat, PointerScroll>(payload)));
        video_capture.pointer_scroll(req.axis, req.value);
    } break;
    case SetFramerate::pt: {
        coop_unwrap(req, (serde::load<net::BinaryFormat, SetFramerate>(payload)));
        LOG_INFO(logger, "client requested target fps: {}", req.fps);
        target_fps = req.fps;
    } break;
    case RequestKeyframe::pt: {
        video_encoder.request_keyframe();
        video_capture.force_full_next_frame();
    } break;
    }
    co_return true;
}

// tcp connection
auto tcp         = net::tcp::TCPServerBackend();
auto client_data = (net::ClientData*)nullptr;

// serializes stream sends, since video and audio share the payloader and the udp socket scratch buffers
auto send_mutex = coop::Mutex();

auto send_stream(const StreamId stream, const uint8_t flags, const uint64_t pts_us, const std::span<const std::byte> data) -> coop::Async<bool> {
    auto lock = co_await coop::LockGuard::lock(send_mutex);
    coop_ensure(client_data != nullptr, "no peer");
    auto& client = *std::bit_cast<Client*>(client_data->data);
    coop_unwrap(iovs, video_payloader.fragment(stream, flags, pts_us, data));
    co_await client.udp.send_iovs(iovs, Payloader::iovs_per_datagram, client.endpoint);
    co_return true;
}

auto audio_task_main() -> coop::Async<void> {
    auto audio_raw_queue     = Critical<std::vector<AudioChunk>>();
    auto audio_encoded_queue = std::vector<AudioChunk>();
    auto audio_event         = coop::ThreadEvent();

    coop_ensure(audio_capture.init(
        {
            .sample_rate = audio_rate,
            .channels    = audio_channels,
        },
        [&audio_raw_queue, &audio_event](const std::span<const std::byte> pcm) {
            {
                auto [lock, queue] = audio_raw_queue.access();
                queue.push_back(AudioChunk{
                    .data   = std::vector<std::byte>(pcm.begin(), pcm.end()),
                    .pts_us = 0,
                });
            }
            audio_event.notify();
        }));

    if(audio_codec == AudioCodec::Opus) {
        coop_ensure(audio_encoder.init(
            {
                .sample_rate = audio_rate,
                .channels    = audio_channels,
                .bitrate_bps = audio_bitrate * 1000,
            },
            [&audio_encoded_queue](const std::span<const std::byte> pkt, uint64_t pts) {
                audio_encoded_queue.push_back(AudioChunk{
                    .data   = std::vector<std::byte>(pkt.begin(), pkt.end()),
                    .pts_us = pts,
                });
            }));
    }

loop:
    co_await audio_event;
    auto raw = std::vector<AudioChunk>();
    {
        auto [lock, queue] = audio_raw_queue.access();
        raw                = std::exchange(queue, {});
    }
    if(audio_codec == AudioCodec::Opus) {
        for(auto& c : raw) {
            audio_encoder.feed(c.data, c.pts_us);
        }
        for(auto& p : audio_encoded_queue) {
            if(!co_await send_stream(StreamId::Audio, 0, p.pts_us, p.data)) {
                break;
            }
        }
        audio_encoded_queue.clear();
    }
    goto loop;
}

auto run_server() -> coop::Async<void> {
    tcp.alloc_client = [](net::ClientData& data) -> coop::Async<void> {
        if(client_data != nullptr) {
            LOG_WARN(logger, "rejecting second client");
            co_await tcp.disconnect(data);
            co_return;
        }
        auto& client = *new Client();
        data.data    = &client;
        client_data  = &data;

        // save peer address
        coop_unwrap(client_addr, net::tcp::TCPServerBackend::get_peer_addr_ipv4(data));
        client.endpoint.addr.sin_addr.s_addr = client_addr; // wrong endian for now, fixed on Hello

        client.parser.send_data = [&data](PrependableBuffer buf) -> coop::Async<bool> {
            return tcp.send(data, std::move(buf));
        };
    };
    tcp.free_client = [](void* const ptr) -> coop::Async<void> {
        if(ptr == nullptr) {
            co_return;
        }
        // wait for the ongoing send, which refers to the client
        auto lock   = co_await coop::LockGuard::lock(send_mutex);
        client_data = nullptr;

        auto& client = *std::bit_cast<Client*>(ptr);
        delete &client;

        video_capture.set_streaming(false);
        if(audio_codec != AudioCodec::None) {
            audio_capture.set_active(false);
        }
    };
    tcp.on_received = [](const net::ClientData& data, PrependableBuffer buffer) -> coop::Async<void> {
        if(data.data == nullptr) {
            co_return;
        }

        auto& client = *std::bit_cast<Client*>(data.data);
        co_await client.on_received(std::move(buffer));
    };
    coop_ensure(co_await tcp.start(tcp_port));
    co_await coop::on_exit([]() -> coop::Async<void> {
        co_await tcp.shutdown();
    });

    if(!video_capture.init_virtual_input()) {
        LOG_WARN(logger, "no virtual input devices available");
    }

    coop_ensure(video_encoder.init(
        {
            .codec        = video_codec,
            .width        = uint32_t(output->width),
            .height       = uint32_t(output->height),
            .fps          = uint32_t(output->refresh_mhz / 1000),
            .bitrate_kbps = video_bitrate,
            .gop          = output->refresh_mhz / keyframe_ms, // 1sec
            .vaapi_node   = vaapi_node,
        }));

    auto last_keyframe_us = uint64_t(0);
    auto last_emitted_pts = uint64_t(0);

    video_capture.on_frame = [&last_keyframe_us, &last_emitted_pts](const CapturedFrame& frame) -> coop::Async<void> {
        const auto keyframe_us = uint64_t(keyframe_ms) * 1000;
        if(target_fps > 0) {
            const auto min_interval_us = uint64_t(1'000'000) / target_fps;
            if(last_emitted_pts != 0 && frame.pts_us - last_emitted_pts < min_interval_us) {
                co_return;
            }
        }
        last_emitted_pts = frame.pts_us;

        if(keyframe_us > 0 && (last_keyframe_us == 0 || frame.pts_us - last_keyframe_us >= keyframe_us)) {
            video_encoder.request_keyframe();
            last_keyframe_us = frame.pts_us;
        }
        switch(frame.data.get_index()) {
        case CapturedFrameData::index_of<ShmFrameData>: {
            const auto& data = frame.data.as<ShmFrameData>();
            video_encoder.feed(data.data, data.stride, data.wl_format, frame.y_invert, frame.pts_us);
        } break;
        case CapturedFrameData::index_of<DmaFrameData>: {
            const auto& data = frame.data.as<DmaFrameData>();
            video_encoder.feed_dmabuf(data.dmabuf_fd, data.dmabuf_drm_fmt, data.dmabuf_modifier,
                                      frame.width, frame.height,
                                      data.dmabuf_offset, data.dmabuf_stride,
                                      frame.y_invert, frame.pts_us);
        } break;
        }
        auto pkt = EncodedPacket();
        while(video_encoder.receive(pkt)) {
            const auto flags = uint8_t(pkt.keyframe ? FragmentFlags::KeyFrame : 0);
            if(!co_await send_stream(StreamId::Video, flags, pkt.pts_us, pkt.nal)) {
                // drop the remaining packets
                while(video_encoder.receive(pkt)) {
                }
                break;
            }
        }
        co_return;
    };

    if(audio_codec != AudioCodec::None) {
        runner.push_task(audio_task_main());
    }
    co_await video_capture.run();
}
} // namespace

namespace args {
template <>
auto from_string<VideoCodec>(const char* str) -> std::optional<VideoCodec> {
    unwrap(num, video_codec_str.find(str));
    return num;
}

template <>
auto to_string<VideoCodec>(const VideoCodec& data) -> std::string {
    return std::string(*video_codec_str.find(data));
}

template <>
auto from_string<AudioCodec>(const char* str) -> std::optional<AudioCodec> {
    unwrap(num, audio_codec_str.find(str));
    return num;
}

template <>
auto to_string<AudioCodec>(const AudioCodec& data) -> std::string {
    return std::string(*audio_codec_str.find(data));
}
} // namespace args

auto main(const int argc, const char* const* argv) -> int {
    auto output_name  = (const char*)nullptr;
    auto list_outputs = false;
    auto help         = false;

    auto parser = args::Parser<uint32_t, uint16_t, VideoCodec, AudioCodec>();
    parser.kwarg(&output_name, {"-o", "--output"}, "NAME", "output to capture (see -L)", {.state = args::State::Initialized});
    parser.kwarg(&tcp_port, {"-p", "--port"}, "PORT", "port number to listen", {.state = args::State::Initialized});
    parser.kwarg(&video_bitrate, {"-b", "--bitrate"}, "KBPS", "video bitrate in kbps", {.state = args::State::Initialized});
    parser.kwarg(&vaapi_node, {"--vaapi"}, "PATH", "vaapi render node (e.g. /dev/dri/renderD128)", {.state = args::State::Initialized});
    parser.kwflag(&use_dmabuf, {"--dmabuf"}, "use dmabuf capture (requires --vaapi)");
    parser.kwarg(&video_codec, {"--vcodec"}, "NAME", "video codec: h264 (default), h265, av1, vp9", {.state = args::State::DefaultValue});
    parser.kwarg(&audio_codec, {"--acodec"}, "NAME", "enable audio with the codec: raw, opus", {.state = args::State::Initialized});
    parser.kwarg(&keyframe_ms, {"--keyframe-ms"}, "MS", "max wall-clock interval between IDRs", {.state = args::State::Initialized});
    parser.kwarg(&audio_bitrate, {"--opus-bitrate"}, "KBPS", "opus target bitrate in kbps", {.state = args::State::Initialized});
    parser.kwflag(&list_outputs, {"-L", "--list"}, "list outputs and exit");
    parser.kwflag(&help, {"-h", "--help"}, "print this help message");
    if(!parser.parse(argc, argv) || help) {
        std::println("usage: wlvnc-server {}", parser.get_help());
        return help ? 0 : 1;
    }

    ensure(!use_dmabuf || vaapi_node != nullptr, "vaapi must be enabled to use dmabuf");

    ensure(video_capture.connect(vaapi_node));

    if(list_outputs) {
        std::println("outputs:");
        for(const auto& o : video_capture.outputs()) {
            std::println("  {} ({}x{} @ {} mHz)", o.name, o.width, o.height, o.refresh_mhz);
        }
        return 0;
    }

    // pick output up
    for(const auto& o : video_capture.outputs()) {
        if(output_name == nullptr || o.name == output_name) {
            output = &o;
            break;
        }
    }
    ensure(output != nullptr, "no matching output");
    video_capture.select_output(*output);

    runner.push_task(run_server());
    runner.run();
    return 0;
}

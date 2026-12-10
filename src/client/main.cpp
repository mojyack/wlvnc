#include <chrono>
#include <cstring>
#include <iostream>
#include <print>
#include <vector>

#include <coop/io.hpp>
#include <coop/promise.hpp>
#include <coop/runner.hpp>
#include <coop/single-event.hpp>
#include <coop/task-handle.hpp>
#include <coop/task-injector.hpp>

#include "../common/payloader.hpp"
#include "../common/protocol.hpp"
#include "../common/udp-stream.hpp"
#include "../gawl/wayland/application.hpp"
#include "../macros/logger.hpp"
#include "../net/packet-parser.hpp"
#include "../net/tcp/client.hpp"
#include "../util/argument-parser.hpp"
#include "../util/critical.hpp"
#include "../util/event.hpp"
#include "../util/split.hpp"
#include "libav-decoder.hpp"
#include "opus-decoder.hpp"
#include "pipewire-output.hpp"
#include "window.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/coop-unwrap.hpp"

namespace {
auto logger = Logger("WLVNC_CLIENT");

// args
auto host       = "127.0.0.1";
auto tcp_port   = uint16_t(5900);
auto udp_port   = uint16_t(5901);
auto vaapi_node = (const char*)nullptr;
auto use_dmabuf = false;
auto init_fps   = uint32_t(0);

// coroutine runtime
auto runner   = coop::Runner();
auto injector = coop::TaskInjector(runner);

// tcp connection
auto conn   = net::tcp::TCPClientBackend();
auto parser = net::PacketParser();

// decoders
auto critical_encoded = Critical<std::vector<std::byte>>();
auto decode_event     = Event();

auto decode_thread_main(VideoDecoder* dec, std::shared_ptr<WindowCallbacks> cbs) -> void {
    auto last_keyframe_request = std::chrono::steady_clock::time_point{};
loop:
    auto data = std::vector<std::byte>();
    {
        auto [lock, encoded] = critical_encoded.access();
        data                 = std::move(encoded);
    }
    if(data.empty()) {
        decode_event.wait();
        goto loop;
    }

    auto frames = dec->feed(data);
    if(frames) {
        injector.inject_task([cbs, &frames = *frames] -> coop::Async<void> {
            for(auto& f : frames) {
                cbs->submit_frame(std::move(f));
            }
            co_return;
        }());
    } else {
        // Throttle keyframe requests to once per 500ms so we don't spam the server
        // while waiting for the IDR fragments.
        const auto now = std::chrono::steady_clock::now();
        if(now - last_keyframe_request > std::chrono::milliseconds(500)) {
            last_keyframe_request = now;
            injector.inject_task(parser.send_packet(RequestKeyframe{}));
        }
    }
    goto loop;
}

auto udp_receive_loop(UDPSocket* udp, PipeWireOutput* audio_out, OpusDecoder* opus_dec) -> coop::Async<void> {
    auto video_depay = Depayloader();
    auto audio_depay = Depayloader();
    auto buf         = std::vector<std::byte>(mtu);

loop:
    coop_unwrap(got, co_await udp->recv_from(buf, nullptr));
    coop_ensure(got >= (sizeof(FragmentHeader) - sizeof(FragmentPts)));
    const auto& header   = *std::bit_cast<FragmentHeader*>(buf.data());
    const auto  datagram = std::span<const std::byte>(buf.data(), got);
    switch(StreamId(header.stream_id)) {
    case StreamId::Video:
        if(auto completed = video_depay.feed(datagram)) {
            auto [lock, encoded] = critical_encoded.access();
            if(!encoded.empty()) {
                LOG_WARN(logger, "decoder is slow, discarding {} bytes", encoded.size());
            }
            encoded = std::move(completed->data);
            decode_event.notify();
        }
        break;
    case StreamId::Audio:
        if(auto completed = audio_depay.feed(datagram)) {
            if(opus_dec) {
                const auto pcm = opus_dec->decode(completed->data);
                if(pcm) {
                    audio_out->push(*pcm);
                }
            } else {
                audio_out->push(completed->data);
            }
        }
        break;
    }
    goto loop;
}

auto handle_command(const std::string_view input) -> coop::Async<bool> {
    if(input.empty()) {
        co_return true;
    }
    const auto elms = split_like_shell(input);
    if(elms[0] == "fps") {
        coop_ensure(elms.size() == 2);
        coop_unwrap(num, from_chars<uint32_t>(elms[1]));
        coop_ensure(co_await parser.send_packet(SetFramerate{num}));
    } else if(elms[0] == "exit") {
        std::quick_exit(0);
    } else {
        coop_bail("unknown command: {}", elms[0]);
    }
    co_return true;
}

auto async_main() -> coop::Async<void> {
    // wire pipeline and connect to server
    parser.send_data = [](PrependableBuffer buf) -> coop::Async<bool> {
        return conn.send(std::move(buf));
    };
    conn.on_received = [](PrependableBuffer buf) -> coop::Async<void> {
        co_await parser.callbacks.invoke(std::move(buf));
    };
    conn.on_closed = []() -> coop::Async<void> {
        LOG_WARN(logger, "disconnected");
        std::quick_exit(0);
    };
    coop_ensure(co_await conn.connect(host, tcp_port), "tcp connect to {}:{} failed", host, tcp_port);

    // send hello
    coop_unwrap(info, co_await parser.receive_response<HelloResp>(Hello{
                          .version     = 1,
                          .udp_port    = udp_port,
                          .client_name = "wlvnc-client",
                      }));
    coop_unwrap(vcodec_str, video_codec_str.find(info.video_codec));
    coop_unwrap(acodec_str, audio_codec_str.find(info.audio_codec));
    LOG_INFO(logger, "server: {}({}x{}@{}) {}({}ch@{})", vcodec_str, info.video_w, info.video_h, info.refresh_mhz, acodec_str, info.audio_channels, info.audio_rate);

    auto udp = UDPSocket();
    coop_ensure(udp.bind(udp_port));

    auto dec = VideoDecoder();
    coop_ensure(dec.init(info.video_codec, vaapi_node, use_dmabuf));

    auto decoder = std::make_unique<VideoDecoder>();
    if(!decoder->init(info.video_codec, vaapi_node, use_dmabuf)) co_return;

    auto audio_out = std::unique_ptr<PipeWireOutput>();
    auto opus_dec  = std::unique_ptr<OpusDecoder>();
    if(info.audio_codec != AudioCodec::None) {
        audio_out = std::make_unique<PipeWireOutput>();
        coop_ensure(audio_out->init({.sample_rate = info.audio_rate, .channels = info.audio_channels}));
        if(info.audio_codec == AudioCodec::Opus) {
            opus_dec = std::make_unique<OpusDecoder>();
            coop_ensure(opus_dec->init({.sample_rate = info.audio_rate, .channels = info.audio_channels}));
        }
    }

    // wayland setup
    auto grab_manager_binder = towl::KeyboardShortcutsInhibitManagerBinder(1);
    auto app                 = gawl::WaylandApplication({&grab_manager_binder});
    auto cbs                 = std::make_shared<WindowCallbacks>();
    cbs->parser              = &parser;
    cbs->server_res          = {info.video_w, info.video_h};
    cbs->transform           = info.transform;
    if(!grab_manager_binder.interfaces.empty()) {
        cbs->grab_manager = std::bit_cast<towl::KeyboardShortcutsInhibitManager*>(grab_manager_binder.interfaces[0].get());
    }
    coop_ensure(cbs->init());

    runner.push_task(app.run());
    runner.push_task(app.open_window({
                                         .width          = std::min<size_t>(info.video_w, 1280),
                                         .height         = std::min<size_t>(info.video_h, 720),
                                         .title          = "wlvnc",
                                         .manual_refresh = true,
                                     },
                                     cbs));
    runner.push_task(udp_receive_loop(&udp, audio_out.get(), opus_dec.get()));

    auto decode_thread = std::thread(decode_thread_main, decoder.get(), cbs);
    coop_ensure(co_await parser.send_packet(SetFramerate{init_fps}));
    coop_ensure(co_await parser.send_packet(RequestKeyframe{})); // TODO: needed?

    std::print("> ");
    std::flush(std::cout);
    auto input = std::string();
loop:
    {
        // error (POLLHUP) can be reported along with remaining data, let read() tell eof and errors
        co_await coop::IOAWaiter(fileno(stdin), true, false);
        auto buf = std::array<char, 32>();
        auto len = read(fileno(stdin), buf.data(), buf.size());
        if(len < 0) {
            LOG_WARN(logger, "failed to read stdin, command input disabled: {}", std::strerror(errno));
            goto no_input;
        }
        if(len == 0) {
            LOG_INFO(logger, "stdin closed, command input disabled");
            goto no_input;
        }
        input += std::string_view(buf.data(), len);
        if(input.back() == '\n') {
            input.pop_back();
            co_await handle_command(input);
            input.clear();
            std::print("> ");
            std::flush(std::cout);
        }
    }
    goto loop;

no_input:
    // keep the locals alive, the other tasks refer to them
    auto never = coop::SingleEvent();
    co_await never;
}
} // namespace

auto main(const int argc, const char* const* argv) -> int {
    auto parser = args::Parser<uint16_t, uint32_t>();
    auto help   = false;
    parser.kwarg(&host, {"--host"}, "HOST", "server hostname", {.state = args::State::Initialized});
    parser.kwarg(&tcp_port, {"--tcp"}, "PORT", "server tcp port", {.state = args::State::Initialized});
    parser.kwarg(&udp_port, {"--udp"}, "PORT", "local udp port to bind", {.state = args::State::Initialized});
    parser.kwarg(&init_fps, {"--fps"}, "FPS", "initial fps (0 for host default)", {.state = args::State::Initialized});
    parser.kwarg(&vaapi_node, {"--vaapi"}, "PATH", "vaapi render node (e.g. /dev/dri/renderD128)", {.state = args::State::Initialized});
    parser.kwflag(&use_dmabuf, {"--dmabuf"}, "import VAAPI surfaces via EGL dma-buf (requires --vaapi)");
    parser.kwflag(&help, {"-h", "--help"}, "print this help message");
    if(!parser.parse(argc, argv) || help) {
        std::println("usage: wlvnc-client {}", parser.get_help());
        return help ? 0 : 1;
    }
    ensure(!use_dmabuf || vaapi_node, "vaapi must be enabled to use dmabuf");
    runner.push_task(async_main());
    runner.run();
    return 0;
}

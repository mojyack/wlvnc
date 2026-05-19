#include <cstring>

extern "C" {
#include <drm_fourcc.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
#include <wayland-client-protocol.h>
}

#include "../common/libav-utils.hpp"
#include "../macros/logger.hpp"
#include "libav-encoder.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/unwrap.hpp"

namespace {
auto logger = Logger("WLVNC_LIBAV_ENC");

auto wl_to_av_format(const uint32_t wl_fmt) -> AVPixelFormat {
    switch(wl_fmt) {
    case WL_SHM_FORMAT_XRGB8888:
        return AV_PIX_FMT_BGR0;
    case WL_SHM_FORMAT_ARGB8888:
        return AV_PIX_FMT_BGRA;
    case WL_SHM_FORMAT_XBGR8888:
        return AV_PIX_FMT_RGB0;
    case WL_SHM_FORMAT_ABGR8888:
        return AV_PIX_FMT_RGBA;
    default:
        return AV_PIX_FMT_BGR0;
    }
}

struct CodecBackend {
    const char* vaapi;
    const char* sw;
};

auto codec_backend(const VideoCodec codec) -> CodecBackend {
    switch(codec) {
    case VideoCodec::H264:
        return {"h264_vaapi", "libx264"};
    case VideoCodec::H265:
        return {"hevc_vaapi", "libx265"};
    case VideoCodec::AV1:
        return {"av1_vaapi", "libsvtav1"};
    case VideoCodec::VP9:
        return {"vp9_vaapi", "libvpx-vp9"};
    }
    PANIC("invalid codec: {}", std::to_underlying(codec));
}

auto apply_sw_tuning(AVCodecContext* const ctx, const VideoCodec codec) -> void {
    switch(codec) {
    case VideoCodec::H264:
        av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(ctx->priv_data, "profile", "baseline", 0);
        break;
    case VideoCodec::H265:
        av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        break;
    case VideoCodec::AV1:
        av_opt_set(ctx->priv_data, "preset", "10", 0);
        av_opt_set(ctx->priv_data, "svtav1-params", "lp=1:tune=0:rc=2:enable-tf=0", 0);
        break;
    case VideoCodec::VP9:
        av_opt_set(ctx->priv_data, "deadline", "realtime", 0);
        av_opt_set_int(ctx->priv_data, "cpu-used", 8, 0);
        av_opt_set_int(ctx->priv_data, "lag-in-frames", 0, 0);
        break;
    }
}

auto drm_to_av_fmt(const uint32_t fourcc) -> AVPixelFormat {
    switch(fourcc) {
    case DRM_FORMAT_XRGB8888:
        return AV_PIX_FMT_BGR0;
    case DRM_FORMAT_ARGB8888:
        return AV_PIX_FMT_BGRA;
    case DRM_FORMAT_XBGR8888:
        return AV_PIX_FMT_RGB0;
    case DRM_FORMAT_ABGR8888:
        return AV_PIX_FMT_RGBA;
    default:
        return AV_PIX_FMT_NONE;
    }
}
} // namespace

// encode chains:
//   software       : feed() -> sws (src fmt -> YUV420P, into sw_frame) -> encoder
//   vaapi + shm    : feed() -> sws (src fmt -> NV12, into sw_frame) -> av_hwframe_transfer_data -> hw_frame (VAAPI NV12) -> encoder
//   vaapi + dmabuf : feed_dmabuf() -> drm_in (DRM_PRIME) -> av_hwframe_map -> vaapi_mapped (VAAPI BGR0) -> scale_vaapi filter graph -> filtered (VAAPI NV12) -> encoder
struct VideoEncoder::Impl {
    // common for all paths
    Config             config;
    OnPacket           on_packet;
    VideoCodec         codec_kind;
    const AVCodec*     codec;
    bool               use_vaapi;
    bool               force_keyframe = false;
    AutoAVCodecContext ctx;
    AutoAVPacket       pkt;
    AutoAVFrame        sw_frame; // YUV420P (sw) or NV12 staging (vaapi). Unused if dmabuf

    // for software path
    AutoSwsContext sws;
    AVPixelFormat  sws_in_fmt    = AV_PIX_FMT_NONE;
    int            sws_in_stride = 0;

    // for vaapi path
    AutoAVBufferRef hw_device_ctx;
    AutoAVBufferRef hw_frames_ctx;
    AutoAVFrame     hw_frame; // NV12 upload target for the shm feed() path

    // for vaapi + dmabuf path
    AutoAVBufferRef   drm_device_ctx;
    AutoAVBufferRef   drm_frames_ctx;
    AutoAVBufferRef   import_frames_ctx; // VAAPI(BGR0), derived from drm_frames_ctx
    AutoAVFrame       drm_in;            // DRM_PRIME wrapper around the caller's dmabuf fd; source of av_hwframe_map
    AutoAVFrame       vaapi_mapped;      // VAAPI(BGR0), the dmabuf imported as a VAAPI surface
    AutoAVFrame       filtered;          // VAAPI(NV12) out of scale_vaapi
    AutoAVFilterGraph fg;
    AVFilterContext*  fg_src     = nullptr; // owned by fg
    AVFilterContext*  fg_sink    = nullptr; // owned by fg
    AVPixelFormat     drm_sw_fmt = AV_PIX_FMT_NONE;
    int               drm_w      = 0;
    int               drm_h      = 0;

    auto init_sw(const Config& config) -> bool;
    auto init_vaapi(const Config& config) -> bool;
    auto build_filter_graph(int w, int h) -> bool;
    auto drain_packets(uint64_t fallback_pts_us) -> bool;
};

auto VideoEncoder::Impl::init_sw(const Config& config) -> bool {
    const auto name = codec_backend(codec_kind).sw;
    codec           = avcodec_find_encoder_by_name(name);
    ensure(codec, "sw encoder '{}' not found", name);

    ctx.reset(avcodec_alloc_context3(codec));
    ensure(ctx);
    ctx->width        = config.width;
    ctx->height       = config.height;
    ctx->time_base    = {1, 1000000};
    ctx->framerate    = {int(config.fps), 1};
    ctx->pkt_timebase = ctx->time_base;
    ctx->gop_size     = config.gop;
    ctx->max_b_frames = 0;
    ctx->bit_rate     = int64_t(config.bitrate_kbps) * 1000;
    ctx->pix_fmt      = AV_PIX_FMT_YUV420P;
    apply_sw_tuning(ctx.get(), codec_kind);

    const auto rc = avcodec_open2(ctx.get(), codec, nullptr);
    ensure(rc >= 0, "avcodec_open2({}): {}", name, av_err_str(rc));

    sw_frame.reset(av_frame_alloc());
    ensure(sw_frame);
    sw_frame->format = AV_PIX_FMT_YUV420P;
    sw_frame->width  = int(config.width);
    sw_frame->height = int(config.height);
    ensure(av_frame_get_buffer(sw_frame.get(), 32) >= 0);
    return true;
}

auto VideoEncoder::Impl::init_vaapi(const Config& config) -> bool {
    const auto name = codec_backend(codec_kind).vaapi;
    codec           = avcodec_find_encoder_by_name(name);
    ensure(codec, "vaapi encoder '{}' not found", name);

    {
        const auto rc = av_hwdevice_ctx_create(std::inout_ptr(hw_device_ctx), AV_HWDEVICE_TYPE_VAAPI, config.vaapi_node, nullptr, 0);
        ensure(rc >= 0, "av_hwdevice_ctx_create({}): {}", config.vaapi_node, av_err_str(rc));
    }

    hw_frames_ctx.reset(av_hwframe_ctx_alloc(hw_device_ctx.get()));
    ensure(hw_frames_ctx);
    const auto fctx         = std::bit_cast<AVHWFramesContext*>(hw_frames_ctx->data);
    fctx->format            = AV_PIX_FMT_VAAPI;
    fctx->sw_format         = AV_PIX_FMT_NV12;
    fctx->width             = config.width;
    fctx->height            = config.height;
    fctx->initial_pool_size = 4;
    {
        const auto rc = av_hwframe_ctx_init(hw_frames_ctx.get());
        ensure(rc >= 0, "av_hwframe_ctx_init: {}", av_err_str(rc));
    }

    ctx.reset(avcodec_alloc_context3(codec));
    ensure(ctx);
    ctx->width         = config.width;
    ctx->height        = config.height;
    ctx->time_base     = {1, 1000000};
    ctx->framerate     = {int(config.fps), 1};
    ctx->pkt_timebase  = ctx->time_base;
    ctx->gop_size      = config.gop;
    ctx->max_b_frames  = 0;
    ctx->bit_rate      = config.bitrate_kbps * 1000;
    ctx->pix_fmt       = AV_PIX_FMT_VAAPI;
    ctx->hw_frames_ctx = av_buffer_ref(hw_frames_ctx.get());

    {
        const auto rc = avcodec_open2(ctx.get(), codec, nullptr);
        ensure(rc >= 0, "avcodec_open2({}): {}", name, av_err_str(rc));
    }

    // sw_frame holds NV12 staging that we upload to VAAPI each frame
    sw_frame.reset(av_frame_alloc());
    ensure(sw_frame);
    sw_frame->format = AV_PIX_FMT_NV12;
    sw_frame->width  = config.width;
    sw_frame->height = config.height;
    ensure(av_frame_get_buffer(sw_frame.get(), 32) >= 0);

    hw_frame.reset(av_frame_alloc());
    ensure(hw_frame);
    {
        const auto rc = av_hwframe_get_buffer(hw_frames_ctx.get(), hw_frame.get(), 0);
        ensure(rc >= 0, "av_hwframe_get_buffer: {}", av_err_str(rc));
    }
    return true;
}

// Build a filter graph: buffer(VAAPI/sw_fmt) -> scale_vaapi=format=nv12 -> buffersink.
auto VideoEncoder::Impl::build_filter_graph(const int w, const int h) -> bool {
    fg.reset(avfilter_graph_alloc());
    ensure(fg);

    unwrap(src_filter, avfilter_get_by_name("buffer"));
    unwrap(sink_filter, avfilter_get_by_name("buffersink"));

    fg_src = avfilter_graph_alloc_filter(fg.get(), &src_filter, "in");
    ensure(fg_src, "graph_alloc_filter(in) failed");
    {
        const auto par     = av_buffersrc_parameters_alloc();
        par->format        = AV_PIX_FMT_VAAPI;
        par->width         = w;
        par->height        = h;
        par->time_base     = AVRational{1, 1000000};
        par->hw_frames_ctx = av_buffer_ref(import_frames_ctx.get());
        const auto rc      = av_buffersrc_parameters_set(fg_src, par);
        av_free(par);
        ensure(rc >= 0, "buffersrc_parameters_set: {}", av_err_str(rc));
    }
    {
        const auto rc = avfilter_init_str(fg_src, nullptr);
        ensure(rc >= 0, "avfilter_init_str(in): {}", av_err_str(rc));
    }

    fg_sink = avfilter_graph_alloc_filter(fg.get(), &sink_filter, "out");
    ensure(fg_sink, "graph_alloc_filter(out) failed");
    {
        const auto rc = avfilter_init_str(fg_sink, nullptr);
        ensure(rc >= 0, "avfilter_init_str(out): {}", av_err_str(rc));
    }

    auto outputs        = avfilter_inout_alloc();
    outputs->name       = av_strdup("in");
    outputs->filter_ctx = fg_src;
    outputs->pad_idx    = 0;
    outputs->next       = nullptr;
    auto inputs         = avfilter_inout_alloc();
    inputs->name        = av_strdup("out");
    inputs->filter_ctx  = fg_sink;
    inputs->pad_idx     = 0;
    inputs->next        = nullptr;

    {
        const auto rc = avfilter_graph_parse_ptr(fg.get(), "scale_vaapi=format=nv12", &inputs, &outputs, nullptr);
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
        ensure(rc >= 0, "graph_parse: {}", av_err_str(rc));
    }
    // make sure scale_vaapi uses the same VAAPI device.
    for(auto i = 0u; i < fg->nb_filters; i += 1) {
        fg->filters[i]->hw_device_ctx = av_buffer_ref(hw_device_ctx.get());
    }
    {
        const auto rc = avfilter_graph_config(fg.get(), nullptr);
        ensure(rc >= 0, "graph_config: {}", av_err_str(rc));
    }
    return true;
}

auto VideoEncoder::Impl::drain_packets(const uint64_t fallback_pts_us) -> bool {
    while(true) {
        const auto rc = avcodec_receive_packet(ctx.get(), pkt.get());
        if(rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            break;
        }
        ensure(rc >= 0, "avcodec_receive_packet: {}", av_err_str(rc));
        const auto out = EncodedPacket{
            .nal      = std::span<const std::byte>(reinterpret_cast<const std::byte*>(pkt->data), size_t(pkt->size)),
            .pts_us   = pkt->pts >= 0 ? uint64_t(pkt->pts) : fallback_pts_us,
            .keyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0,
        };
        if(on_packet) {
            on_packet(out);
        }
        av_packet_unref(pkt.get());
    }
    return true;
}

auto VideoEncoder::init(const Config& config, OnPacket on_packet) -> bool {
    impl->config     = config;
    impl->on_packet  = std::move(on_packet);
    impl->codec_kind = config.codec;
    impl->use_vaapi  = config.vaapi_node != nullptr;

    ensure(impl->use_vaapi ? impl->init_vaapi(config) : impl->init_sw(config));

    impl->pkt.reset(av_packet_alloc());
    ensure(impl->pkt);

    const auto bk = codec_backend(config.codec);
    LOG_INFO(logger, "encoder ready: {} {}x{}@{} bitrate={}kbps",
             impl->use_vaapi ? bk.vaapi : bk.sw,
             config.width, config.height, config.fps, config.bitrate_kbps);
    return true;
}

auto VideoEncoder::feed(const std::byte* const data, const uint32_t stride, const uint32_t wl_format, const bool y_invert, const uint64_t pts_us) -> bool {
    const auto av_fmt     = wl_to_av_format(wl_format);
    const auto target_fmt = impl->use_vaapi ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    if(!impl->sws || impl->sws_in_fmt != av_fmt || impl->sws_in_stride != int(stride)) {
        impl->sws.reset(sws_getContext(
            impl->config.width, impl->config.height, av_fmt,
            impl->config.width, impl->config.height, target_fmt,
            SWS_FAST_BILINEAR, nullptr, nullptr, nullptr));
        ensure(impl->sws, "sws_getContext failed");
        impl->sws_in_fmt    = av_fmt;
        impl->sws_in_stride = stride;
    }

    ensure(av_frame_make_writable(impl->sw_frame.get()) >= 0);

    auto src_slices  = std::array<const uint8_t*, 1>();
    auto src_strides = std::array<int, 1>();
    if(y_invert) {
        src_slices[0]  = std::bit_cast<const uint8_t*>(data) + size_t(stride) * (impl->config.height - 1);
        src_strides[0] = -int(stride);
    } else {
        src_slices[0]  = std::bit_cast<const uint8_t*>(data);
        src_strides[0] = int(stride);
    }
    sws_scale(impl->sws.get(), src_slices.data(), src_strides.data(), 0, impl->config.height, impl->sw_frame->data, impl->sw_frame->linesize);

    impl->sw_frame->pts = pts_us;

    auto encode_frame = (AVFrame*)(nullptr);
    if(impl->use_vaapi) {
        // upload NV12 -> VAAPI surface
        const auto rc = av_hwframe_transfer_data(impl->hw_frame.get(), impl->sw_frame.get(), 0);
        ensure(rc >= 0, "av_hwframe_transfer_data: {}", av_err_str(rc));
        impl->hw_frame->pts = impl->sw_frame->pts;

        encode_frame = impl->hw_frame.get();
    } else {
        encode_frame = impl->sw_frame.get();
    }
    if(impl->force_keyframe) {
        impl->force_keyframe    = false;
        encode_frame->pict_type = AV_PICTURE_TYPE_I;
    } else {
        encode_frame->pict_type = AV_PICTURE_TYPE_NONE;
    }

    const auto rc = avcodec_send_frame(impl->ctx.get(), encode_frame);
    ensure(rc >= 0, "avcodec_send_frame: {}", av_err_str(rc));
    return impl->drain_packets(pts_us);
}

auto VideoEncoder::feed_dmabuf(const int fd, const uint32_t drm_fourcc, const uint64_t modifier,
                               const uint32_t width, const uint32_t height,
                               const uint32_t offset, const uint32_t   stride,
                               const bool /*y_invert*/, const uint64_t pts_us) -> bool {
    ensure(impl->use_vaapi, "feed_dmabuf called without VAAPI");

    const auto av_fmt = drm_to_av_fmt(drm_fourcc);
    ensure(av_fmt != AV_PIX_FMT_NONE, "unsupported dmabuf DRM fourcc 0x{:08x}", drm_fourcc);

    if(!impl->drm_device_ctx) {
        const auto rc = av_hwdevice_ctx_create(std::inout_ptr(impl->drm_device_ctx), AV_HWDEVICE_TYPE_DRM, impl->config.vaapi_node, nullptr, 0);
        ensure(rc >= 0, "av_hwdevice_ctx_create(DRM): {}", av_err_str(rc));
    }

    const auto need_rebuild = !impl->drm_frames_ctx || impl->drm_sw_fmt != av_fmt || impl->drm_w != int(width) || impl->drm_h != int(height);
    if(need_rebuild) {
        impl->drm_frames_ctx.reset();
        impl->import_frames_ctx.reset();
        impl->fg.reset();
        impl->fg_src  = nullptr;
        impl->fg_sink = nullptr;

        impl->drm_frames_ctx.reset(av_hwframe_ctx_alloc(impl->drm_device_ctx.get()));
        ensure(impl->drm_frames_ctx);
        const auto dctx = std::bit_cast<AVHWFramesContext*>(impl->drm_frames_ctx->data);
        dctx->format    = AV_PIX_FMT_DRM_PRIME;
        dctx->sw_format = av_fmt;
        dctx->width     = width;
        dctx->height    = height;
        {
            const auto rc = av_hwframe_ctx_init(impl->drm_frames_ctx.get());
            ensure(rc >= 0, "av_hwframe_ctx_init(DRM): {}", av_err_str(rc));
        }
        // derive a VAAPI frames context (sw_format=sw_fmt) we map DRM PRIME into.
        {
            const auto rc = av_hwframe_ctx_create_derived(std::inout_ptr(impl->import_frames_ctx),
                                                          AV_PIX_FMT_VAAPI,
                                                          impl->hw_device_ctx.get(),
                                                          impl->drm_frames_ctx.get(),
                                                          AV_HWFRAME_MAP_DIRECT);
            ensure(rc >= 0, "hwframe_ctx_create_derived: {}", av_err_str(rc));
        }
        ensure(impl->build_filter_graph(width, height));
        impl->drm_sw_fmt = av_fmt;
        impl->drm_w      = width;
        impl->drm_h      = height;
    }

    // allocate descriptor on the heap and wrap in an AVBufferRef so that
    // av_frame_ref (called internally by ff_hwframe_map_create) can refcount
    // the source frame.
    const auto desc = static_cast<AVDRMFrameDescriptor*>(av_mallocz(sizeof(AVDRMFrameDescriptor)));
    ensure(desc);
    desc->nb_objects                       = 1;
    desc->objects[0].fd                    = fd;
    desc->objects[0].size                  = size_t(stride) * height;
    desc->objects[0].format_modifier       = modifier;
    desc->nb_layers                        = 1;
    desc->layers[0].format                 = drm_fourcc;
    desc->layers[0].nb_planes              = 1;
    desc->layers[0].planes[0].object_index = 0;
    desc->layers[0].planes[0].offset       = offset;
    desc->layers[0].planes[0].pitch        = stride;

    if(!impl->drm_in) {
        impl->drm_in.reset(av_frame_alloc());
    }
    av_frame_unref(impl->drm_in.get());
    impl->drm_in->format = AV_PIX_FMT_DRM_PRIME;
    impl->drm_in->width  = width;
    impl->drm_in->height = height;
    impl->drm_in->buf[0] = av_buffer_create(std::bit_cast<uint8_t*>(desc), sizeof(AVDRMFrameDescriptor), [](void*, uint8_t* data) { av_free(data); }, nullptr, 0);
    if(!impl->drm_in->buf[0]) {
        av_free(desc);
        bail("av_buffer_create failed");
    }
    impl->drm_in->data[0]       = impl->drm_in->buf[0]->data;
    impl->drm_in->hw_frames_ctx = av_buffer_ref(impl->drm_frames_ctx.get());
    impl->drm_in->pts           = pts_us;

    if(!impl->vaapi_mapped) {
        impl->vaapi_mapped.reset(av_frame_alloc());
    }
    av_frame_unref(impl->vaapi_mapped.get());
    impl->vaapi_mapped->format        = AV_PIX_FMT_VAAPI;
    impl->vaapi_mapped->hw_frames_ctx = av_buffer_ref(impl->import_frames_ctx.get());
    impl->vaapi_mapped->pts           = pts_us;
    {
        const auto rc = av_hwframe_map(impl->vaapi_mapped.get(), impl->drm_in.get(), AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT);
        ensure(rc >= 0, "av_hwframe_map(DRM->VAAPI): {}", av_err_str(rc));
    }

    // push to filter (GPU BGR0 -> NV12)
    {
        const auto rc = av_buffersrc_add_frame_flags(impl->fg_src, impl->vaapi_mapped.get(), AV_BUFFERSRC_FLAG_KEEP_REF);
        ensure(rc >= 0, "av_buffersrc_add_frame: {}", av_err_str(rc));
    }
    av_frame_unref(impl->vaapi_mapped.get());

    if(!impl->filtered) {
        impl->filtered.reset(av_frame_alloc());
    }
    while(true) {
        av_frame_unref(impl->filtered.get());
        const auto rc = av_buffersink_get_frame(impl->fg_sink, impl->filtered.get());
        if(rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            break;
        }
        ensure(rc >= 0, "buffersink_get_frame: {}", av_err_str(rc));
        impl->filtered->pts = pts_us;
        if(impl->force_keyframe) {
            impl->filtered->pict_type = AV_PICTURE_TYPE_I;
            impl->force_keyframe      = false;
        }
        const auto src = avcodec_send_frame(impl->ctx.get(), impl->filtered.get());
        ensure(src >= 0, "avcodec_send_frame(dmabuf): {}", av_err_str(src));
        ensure(impl->drain_packets(pts_us));
    }
    return true;
}

auto VideoEncoder::request_keyframe() -> void {
    impl->force_keyframe = true;
}

auto VideoEncoder::flush() -> void {
    avcodec_send_frame(impl->ctx.get(), nullptr);
    while(avcodec_receive_packet(impl->ctx.get(), impl->pkt.get()) >= 0) {
        av_packet_unref(impl->pkt.get());
    }
}

VideoEncoder::VideoEncoder()
    : impl(std::make_unique<Impl>()) {
}

VideoEncoder::~VideoEncoder() {
}

#include "libav-decoder.hpp"
#include "../common/libav-utils.hpp"
#include "../macros/logger.hpp"
#include "../util/cleaner.hpp"
#include "../util/pair-table.hpp"

#define CUTIL_MACROS_PRINT_FUNC(...) LOG_ERROR(logger, __VA_ARGS__)
#include "../macros/unwrap.hpp"

namespace {
auto logger = Logger("WLVNC_LIBAV_DEC");
} // namespace

auto DmaBufFrameData::operator=(DmaBufFrameData&& o) -> DmaBufFrameData& {
    if(hw_buf) {
        av_buffer_unref(&hw_buf);
    }
    this->hw_buf = std::exchange(o.hw_buf, nullptr);
    this->planes = std::exchange(o.planes, {});
    return *this;
}

DmaBufFrameData::DmaBufFrameData(DmaBufFrameData&& o) {
    *this = std::move(o);
}

DmaBufFrameData::~DmaBufFrameData() {
    if(hw_buf) {
        av_buffer_unref(&hw_buf);
    }
}

struct VideoDecoder::Impl {
    const AVCodec*     codec = nullptr;
    AutoAVCodecContext ctx;
    AutoAVPacket       pkt;
    AutoAVFrame        frame;
    AutoAVFrame        sw_frame;  // for VAAPI download
    AutoAVFrame        drm_frame; // for VAAPI -> DRM_PRIME map
    AutoAVBufferRef    hw_device_ctx;
    bool               use_vaapi  = false;
    bool               use_dmabuf = false;

    static auto get_format(AVCodecContext*, const AVPixelFormat* fmts) -> AVPixelFormat {
        for(const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
            if(*p == AV_PIX_FMT_VAAPI) return *p;
        }
        return AV_PIX_FMT_NONE;
    }
};

auto VideoDecoder::init(const VideoCodec codec, const char* const vaapi_node, const bool use_dmabuf) -> bool {
    static const auto codec_table = make_pair_table<VideoCodec, AVCodecID>({
        {VideoCodec::H264, AV_CODEC_ID_H264},
        {VideoCodec::H265, AV_CODEC_ID_HEVC},
        {VideoCodec::AV1, AV_CODEC_ID_AV1},
        {VideoCodec::VP9, AV_CODEC_ID_VP9},
    });
    unwrap(codec_str, video_codec_str.find(codec));

    impl->use_vaapi  = vaapi_node != nullptr;
    impl->use_dmabuf = impl->use_vaapi && use_dmabuf;
    unwrap(codec_id, codec_table.find(codec), "unsupported video codec: {}", codec_str);

    impl->codec = avcodec_find_decoder(codec_id);
    ensure(impl->codec, "decoder not found for: {}", codec_str);

    impl->ctx.reset(avcodec_alloc_context3(impl->codec));
    ensure(impl->ctx);
    impl->ctx->thread_count = 0;
    impl->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;

    if(impl->use_vaapi) {
        const auto rc = av_hwdevice_ctx_create(std::inout_ptr(impl->hw_device_ctx), AV_HWDEVICE_TYPE_VAAPI, vaapi_node, nullptr, 0);
        ensure(rc >= 0, "av_hwdevice_ctx_create({}): {}", vaapi_node, av_err_str(rc));
        impl->ctx->hw_device_ctx = av_buffer_ref(impl->hw_device_ctx.get());
        impl->ctx->get_format    = &Impl::get_format;
        if(impl->use_dmabuf) {
            impl->drm_frame.reset(av_frame_alloc());
        } else {
            impl->sw_frame.reset(av_frame_alloc());
        }
    }

    const auto rc = avcodec_open2(impl->ctx.get(), impl->codec, nullptr);
    ensure(rc >= 0, "avcodec_open2: {}", av_err_str(rc));

    impl->pkt.reset(av_packet_alloc());
    impl->frame.reset(av_frame_alloc());

    return true;
}

auto decode_one_frame_dmabuf(AVFrame* const src, AVFrame* const frame) -> std::optional<DmaBufFrameData> {
    // Map the VAAPI surface to a DRM-PRIME dma-buf descriptor.
    // The mapped frame holds a ref on the underlying VAAPI surface
    // (so the GPU memory survives until we release drm_frame).
    av_frame_unref(frame);
    frame->format = AV_PIX_FMT_DRM_PRIME;
    const auto rc = av_hwframe_map(frame, src, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT);
    ensure(rc >= 0, "av_hwframe_map(VAAPI->DRM_PRIME): {}", av_err_str(rc));
    const auto desc = std::bit_cast<const AVDRMFrameDescriptor*>(frame->data[0]);

    auto ret   = DmaBufFrameData();
    ret.hw_buf = av_buffer_ref(frame->buf[0]);

    for(auto li = 0; li < desc->nb_layers; li += 1) {
        const auto& layer = desc->layers[li];
        for(auto pi = 0; pi < layer.nb_planes; pi += 1) {
            const auto& plane = layer.planes[pi];
            const auto& obj   = desc->objects[plane.object_index];
            // For NV12: layer 0 is the Y plane (full res), layer 1 is UV (half res).
            const auto is_uv = li > 0;
            ret.planes.push_back(DmaBufFrameData::Plane{
                .fd       = obj.fd,
                .offset   = uint32_t(plane.offset),
                .pitch    = uint32_t(plane.pitch),
                .fourcc   = layer.format,
                .modifier = obj.format_modifier,
                .width    = uint32_t(is_uv ? src->width / 2 : src->width),
                .height   = uint32_t(is_uv ? src->height / 2 : src->height),
            });
        }
    }
    return ret;
}

auto VideoDecoder::feed(std::span<const std::byte> nal) -> std::optional<std::vector<DecodedFrame>> {
    auto ret = std::vector<DecodedFrame>();

    impl->pkt->data = std::bit_cast<uint8_t*>(nal.data());
    impl->pkt->size = nal.size();
    impl->pkt->pts  = AV_NOPTS_VALUE;

    const auto rc = avcodec_send_packet(impl->ctx.get(), impl->pkt.get());
    ensure(rc >= 0, "avcodec_send_packet: {}", av_err_str(rc));
    while(true) {
        const auto rc = avcodec_receive_frame(impl->ctx.get(), impl->frame.get());
        if(rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            break;
        }
        ensure(rc >= 0);

        auto       src       = impl->frame.get();
        const auto src_defer = Cleaner([src] { av_frame_unref(src); });

        auto& decoded = ret.emplace_back();
        if(impl->use_vaapi && src->format == AV_PIX_FMT_VAAPI && impl->use_dmabuf) {
            unwrap_mut(data, decode_one_frame_dmabuf(src, impl->drm_frame.get()));
            decoded.data.emplace<DmaBufFrameData>(std::move(data));
        } else {
            if(impl->use_vaapi && src->format == AV_PIX_FMT_VAAPI) {
                // download to NV12 in sw_frame
                av_frame_unref(impl->sw_frame.get());
                impl->sw_frame->format = AV_PIX_FMT_NV12;
                const auto rc          = av_hwframe_transfer_data(impl->sw_frame.get(), src, 0);
                ensure(rc >= 0, "av_hwframe_transfer_data: {}", av_err_str(rc));
                impl->sw_frame->pts = src->pts;
                src                 = impl->sw_frame.get();
            }

            const auto in_fmt = AVPixelFormat(src->format);
            const auto desc   = av_pix_fmt_desc_get(in_fmt);
            ensure(desc && desc->nb_components >= 3, "unsupported decoded pix_fmt {}", int(in_fmt));

            const auto ppc_x     = uint8_t(1 << desc->log2_chroma_w);
            const auto ppc_y     = uint8_t(1 << desc->log2_chroma_h);
            const auto y_stride  = src->linesize[0];
            const auto uv_stride = src->linesize[1];
            const auto ch_h      = src->height / ppc_y;
            const auto planes    = (std::byte**)(src->data);

            if(in_fmt == AV_PIX_FMT_NV12) {
                auto& data     = decoded.data.emplace<Nv12FrameData>();
                data.y_stride  = y_stride;
                data.uv_stride = uv_stride;
                data.ppc_x     = ppc_x;
                data.ppc_y     = ppc_y;
                data.y.assign(planes[0], planes[0] + size_t(y_stride) * src->height);
                data.uv.assign(planes[1], planes[1] + size_t(uv_stride) * ch_h);
            } else {
                auto& data     = decoded.data.emplace<Yuv420pFrameData>();
                data.y_stride  = y_stride;
                data.uv_stride = uv_stride;
                data.ppc_x     = ppc_x;
                data.ppc_y     = ppc_y;
                data.y.assign(planes[0], planes[0] + size_t(y_stride) * src->height);
                data.u.assign(planes[1], planes[1] + size_t(uv_stride) * ch_h);
                data.v.assign(planes[2], planes[2] + size_t(uv_stride) * ch_h);
            }
        }

        decoded.width  = src->width;
        decoded.height = src->height;
        decoded.pts_us = uint64_t(src->best_effort_timestamp == AV_NOPTS_VALUE ? 0 : src->best_effort_timestamp);
    }
    return ret;
}

auto VideoDecoder::flush() -> void {
    avcodec_send_packet(impl->ctx.get(), nullptr);
}

VideoDecoder::VideoDecoder()
    : impl(std::make_unique<Impl>()) {
}

VideoDecoder::~VideoDecoder() {
}

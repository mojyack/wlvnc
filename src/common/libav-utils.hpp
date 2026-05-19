#pragma once
#include <memory>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include "../macros/autoptr.hpp"

#define av_declare_autoptr(Name, Type, func)        \
    struct Name##Deleter {                          \
        static auto operator()(Type* ptr) -> void { \
            func(&ptr);                             \
        }                                           \
    };                                              \
    using Auto##Name = std::unique_ptr<Type, Name##Deleter>;

av_declare_autoptr(AVCodecContext, AVCodecContext, avcodec_free_context);
av_declare_autoptr(AVPacket, AVPacket, av_packet_free);
av_declare_autoptr(AVFrame, AVFrame, av_frame_free);
av_declare_autoptr(AVBufferRef, AVBufferRef, av_buffer_unref);
av_declare_autoptr(AVFilterGraph, AVFilterGraph, avfilter_graph_free);
declare_autoptr(SwsContext, SwsContext, sws_freeContext);
declare_autoptr(AVMalloc, void, av_free);

auto av_err_str(int rc) -> std::string;

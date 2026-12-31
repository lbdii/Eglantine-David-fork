// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>

#include "common/logging.h"
#include "video_core/share/stream_codec.h"

extern "C" {
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

namespace VideoCore::Share {
namespace {
constexpr int Rate = 60;

struct Kind {
    const char* name;
    std::vector<std::pair<const char*, const char*>> options;
};

/// The graphics cards' own first.
const std::vector<Kind>& Kinds() {
    static const std::vector<Kind> kinds{
        {"h264_nvenc",
         {{"preset", "p2"}, {"tune", "ull"}, {"zerolatency", "1"}, {"rc", "cbr"}, {"delay", "0"},
          {"forced-idr", "1"}}},
        {"h264_amf",
         {{"usage", "ultralowlatency"}, {"quality", "speed"}, {"rc", "cbr"}, {"forced_idr", "1"},
          {"async_depth", "1"}, {"header_insertion_mode", "idr"}}},
        {"h264_qsv",
         {{"preset", "veryfast"}, {"async_depth", "1"}, {"forced_idr", "1"}, {"look_ahead", "0"}}},
        {"libx264",
         {{"preset", "superfast"}, {"tune", "zerolatency"}, {"forced-idr", "1"}}},
        {"h264_mf",
         {{"rate_control", "cbr"}, {"scenario", "display_remoting"}, {"hw_encoding", "1"}}},
    };
    return kinds;
}

/// BT.709, 16 to 235, one colour for four points.
void ToNv12(const u8* from, u32 width, u32 height, u8* luma, size_t luma_row, u8* chroma,
            size_t chroma_row) {
    for (u32 y = 0; y < height; ++y) {
        const u8* const in = from + size_t{y} * width * 4;
        u8* const out = luma + y * luma_row;
        for (u32 x = 0; x < width; ++x) {
            const u32 b = in[x * 4], g = in[x * 4 + 1], r = in[x * 4 + 2];
            out[x] = static_cast<u8>((47 * r + 157 * g + 16 * b + 128 + (16 << 8)) >> 8);
        }
    }
    for (u32 y = 0; y < height; y += 2) {
        const u8* const a = from + size_t{y} * width * 4;
        const u8* const c = a + size_t{width} * 4;
        u8* const out = chroma + y / 2 * chroma_row;
        for (u32 x = 0; x < width / 2; ++x) {
            const s32 b = a[x * 8] + a[x * 8 + 4] + c[x * 8] + c[x * 8 + 4];
            const s32 g = a[x * 8 + 1] + a[x * 8 + 5] + c[x * 8 + 1] + c[x * 8 + 5];
            const s32 r = a[x * 8 + 2] + a[x * 8 + 6] + c[x * 8 + 2] + c[x * 8 + 6];
            out[x * 2] = static_cast<u8>((-26 * r - 86 * g + 112 * b + 512 + (128 << 10)) >> 10);
            out[x * 2 + 1] = static_cast<u8>((112 * r - 102 * g - 10 * b + 512 + (128 << 10)) >> 10);
        }
    }
}

/// `step`: 1 when the two colours have a plane each, 2 when they share one.
void ToBgra(const AVFrame& frame, u32 step, u8* out) {
    const u32 width = static_cast<u32>(frame.width), height = static_cast<u32>(frame.height);
    // Whole range (some encoders keep it) or 16 to 235.
    const bool whole = frame.color_range == AVCOL_RANGE_JPEG;
    const s32 base = whole ? 0 : 16, scale = whole ? 256 : 298;
    const s32 rv = whole ? 403 : 459, gu = whole ? 48 : 55, gv = whole ? 120 : 136,
              bu = whole ? 475 : 541;
    const auto fit = [](s32 value) {
        return static_cast<u32>((std::min)((std::max)(value >> 8, 0), 255));
    };
    std::vector<s32> du(width), dv(width);
    std::vector<u32> row(width);
    for (u32 y = 0; y < height; ++y) {
        const u8* const luma = frame.data[0] + static_cast<ptrdiff_t>(y) * frame.linesize[0];
        const u8* const us = frame.data[1] + static_cast<ptrdiff_t>(y / 2) * frame.linesize[1];
        const u8* const vs = step == 2 ? us + 1
                                       : frame.data[2] + static_cast<ptrdiff_t>(y / 2) *
                                                             frame.linesize[2];
        // In rows of their own, the processor works on eight points at a time.
        for (u32 x = 0; x < width; ++x) {
            du[x] = us[x / 2 * step] - 128;
            dv[x] = vs[x / 2 * step] - 128;
        }
        for (u32 x = 0; x < width; ++x) {
            const s32 l = (luma[x] - base) * scale + 128;
            const u32 b = fit(l + bu * du[x]);
            const u32 g = fit(l - gu * du[x] - gv * dv[x]);
            const u32 r = fit(l + rv * dv[x]);
            row[x] = 0xff000000u | r << 16 | g << 8 | b;
        }
        std::memcpy(out + size_t{y} * width * 4, row.data(), size_t{width} * 4);
    }
}
} // Anonymous namespace

struct Encoder::Impl {
    AVCodecContext* context{};
    AVFrame* frame{};
    AVPacket* packet{};
    s64 count{};

    ~Impl() {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&context);
    }
};

Encoder::~Encoder() = default;

std::unique_ptr<Encoder> Encoder::Create(u32 width, u32 height, u32 kilobits,
                                         const std::string& only) {
    for (const Kind& kind : Kinds()) {
        if (!only.empty() && only != kind.name) {
            continue;
        }
        const AVCodec* const codec = avcodec_find_encoder_by_name(kind.name);
        if (codec == nullptr) {
            continue;
        }
        auto impl = std::make_unique<Impl>();
        impl->context = avcodec_alloc_context3(codec);
        impl->frame = av_frame_alloc();
        impl->packet = av_packet_alloc();
        if (impl->context == nullptr || impl->frame == nullptr || impl->packet == nullptr) {
            return nullptr;
        }
        AVCodecContext& context = *impl->context;
        context.width = static_cast<int>(width);
        context.height = static_cast<int>(height);
        context.time_base = {1, Rate};
        context.framerate = {Rate, 1};
        context.pix_fmt = AV_PIX_FMT_NV12;
        context.color_range = AVCOL_RANGE_MPEG;
        context.colorspace = AVCOL_SPC_BT709;
        context.color_primaries = AVCOL_PRI_BT709;
        context.color_trc = AVCOL_TRC_BT709;
        context.bit_rate = s64{kilobits} * 1000;
        context.rc_max_rate = context.bit_rate;
        // No picture much bigger than the others: it would arrive late.
        context.rc_buffer_size = static_cast<int>(context.bit_rate / Rate * 3);
        context.gop_size = Rate * 20; // A new player, or a lost picture, asks for one
        context.max_b_frames = 0;
        context.flags |= AV_CODEC_FLAG_LOW_DELAY;
        for (const auto& [option, value] : kind.options) {
            av_opt_set(context.priv_data, option, value, 0);
        }
        if (avcodec_open2(&context, codec, nullptr) < 0) {
            continue;
        }
        impl->frame->format = AV_PIX_FMT_NV12;
        impl->frame->width = context.width;
        impl->frame->height = context.height;
        if (av_frame_get_buffer(impl->frame, 0) < 0) {
            continue;
        }
        std::unique_ptr<Encoder> encoder{new Encoder};
        encoder->impl = std::move(impl);
        encoder->name = kind.name;
        encoder->width = width;
        encoder->height = height;
        LOG_INFO(HW_GPU, "Shared screen: {} for {}x{} at {} kbit/s", kind.name, width, height,
                 kilobits);
        return encoder;
    }
    LOG_ERROR(HW_GPU, "Shared screen: no encoder works");
    return nullptr;
}

std::vector<Encoder::Packet> Encoder::Encode(std::span<const u8> pixels, bool key) {
    std::vector<Packet> out;
    AVFrame& frame = *impl->frame;
    if (pixels.size() < size_t{width} * height * 4 || av_frame_make_writable(&frame) < 0) {
        return out;
    }
    ToNv12(pixels.data(), width, height, frame.data[0], static_cast<size_t>(frame.linesize[0]),
           frame.data[1], static_cast<size_t>(frame.linesize[1]));
    frame.pts = impl->count++;
    frame.pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    if (avcodec_send_frame(impl->context, &frame) < 0) {
        return out;
    }
    while (avcodec_receive_packet(impl->context, impl->packet) >= 0) {
        const AVPacket& packet = *impl->packet;
        out.push_back({{packet.data, packet.data + packet.size},
                       (packet.flags & AV_PKT_FLAG_KEY) != 0});
        av_packet_unref(impl->packet);
    }
    return out;
}

struct Decoder::Impl {
    AVCodecContext* context{};
    AVFrame* frame{};
    AVPacket* packet{};

    ~Impl() {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&context);
    }
};

Decoder::Decoder() : impl{std::make_unique<Impl>()} {
    const AVCodec* const codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    impl->context = codec != nullptr ? avcodec_alloc_context3(codec) : nullptr;
    impl->frame = av_frame_alloc();
    impl->packet = av_packet_alloc();
    if (impl->context == nullptr) {
        return;
    }
    impl->context->flags |= AV_CODEC_FLAG_LOW_DELAY;
    impl->context->thread_count = 4;
    impl->context->thread_type = FF_THREAD_SLICE; // By pictures, it would hold some back
    if (avcodec_open2(impl->context, codec, nullptr) < 0) {
        avcodec_free_context(&impl->context);
    }
}

Decoder::~Decoder() = default;

bool Decoder::Decode(std::span<const u8> data, Picture& out, bool show) {
    if (impl->context == nullptr || impl->frame == nullptr || impl->packet == nullptr ||
        data.empty() || data.size() > (16u << 20)) {
        return false;
    }
    if (av_new_packet(impl->packet, static_cast<int>(data.size())) < 0) {
        return false;
    }
    std::memcpy(impl->packet->data, data.data(), data.size());
    const int sent = avcodec_send_packet(impl->context, impl->packet);
    av_packet_unref(impl->packet);
    if (sent < 0) {
        return false;
    }
    bool have = false;
    while (avcodec_receive_frame(impl->context, impl->frame) >= 0) {
        const AVFrame& frame = *impl->frame;
        const bool shared = frame.format == AV_PIX_FMT_NV12;
        const bool apart =
            frame.format == AV_PIX_FMT_YUV420P || frame.format == AV_PIX_FMT_YUVJ420P;
        if ((shared || apart) && frame.width > 0 && frame.height > 0 && frame.width <= 4096 &&
            frame.height <= 4096 && (frame.flags & AV_FRAME_FLAG_CORRUPT) == 0) {
            have = true;
            if (!show) {
                av_frame_unref(impl->frame);
                continue;
            }
            out.width = static_cast<u32>(frame.width);
            out.height = static_cast<u32>(frame.height);
            out.pixels.resize(size_t{out.width} * out.height * 4);
            ToBgra(frame, shared ? 2 : 1, out.pixels.data());
        }
        av_frame_unref(impl->frame);
    }
    return have;
}

} // namespace VideoCore::Share

#pragma once

// This code only runs inside the short-lived decoder child. No global FFmpeg
// settings or decoder objects are shared with the publisher.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext_drm.h>
}
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <stdexcept>

namespace camera_prime {
constexpr int unsupported = 78;
constexpr const char *option = "--count-drm-prime";
inline std::atomic<bool> logged_error{false};

inline void report(void *, int level, const char *format, va_list args) {
    if (level <= AV_LOG_ERROR) {
        logged_error.store(true);
        vfprintf(stderr, format, args);
    }
}

inline AVPixelFormat hardware_only(AVCodecContext *, const AVPixelFormat *formats) {
    for (; *formats != AV_PIX_FMT_NONE; ++formats)
        if (*formats == AV_PIX_FMT_DRM_PRIME) return *formats;
    return AV_PIX_FMT_NONE;
}

inline void require(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

struct Decoder {
    AVFormatContext *input = nullptr;
    AVCodecContext *codec = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    long count = 0;

    Decoder() = default;
    Decoder(const Decoder &) = delete;
    Decoder &operator=(const Decoder &) = delete;
    ~Decoder() {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&input);
    }

    int receive() {
        for (;;) {
            int rc = avcodec_receive_frame(codec, frame);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return rc;
            require(rc == 0, "receiving decoded frame");
            require(frame->width == 1920 && frame->height == 1080 &&
                    frame->format == AV_PIX_FMT_DRM_PRIME && frame->data[0] &&
                    !(frame->flags & AV_FRAME_FLAG_CORRUPT) && !frame->decode_error_flags,
                    "invalid decoded frame");
            auto *desc = reinterpret_cast<const AVDRMFrameDescriptor *>(frame->data[0]);
            require(desc->nb_objects > 0 && desc->nb_objects <= AV_DRM_MAX_PLANES &&
                    desc->nb_layers > 0 && desc->nb_layers <= AV_DRM_MAX_PLANES &&
                    desc->objects[0].size >= 1920 * 1080 * 3 / 2 &&
                    fcntl(desc->objects[0].fd, F_GETFD) >= 0, "invalid DRM frame descriptor");
            ++count;
            av_frame_unref(frame);
        }
    }

    void decode(const AVPacket *p) {
        int rc;
        while ((rc = avcodec_send_packet(codec, p)) == AVERROR(EAGAIN)) {
            long old = count;
            require(receive() == AVERROR(EAGAIN) && count > old, "decoder made no progress");
        }
        require(rc == 0, "submitting packet");
        require(receive() == (p ? AVERROR(EAGAIN) : AVERROR_EOF), "incomplete decode");
    }

    bool run(const char *path) {
        auto *impl = avcodec_find_decoder_by_name("h264_rkmpp");
        if (!impl) return false;
        require(avformat_open_input(&input, path, nullptr, nullptr) == 0, "opening input");
        require(avformat_find_stream_info(input, nullptr) >= 0, "reading stream info");
        // Preserve ffprobe -select_streams v:0 for files outside the recorder profile.
        if (input->nb_streams != 1) return false;
        auto *par = input->streams[0]->codecpar;
        if (par->codec_id != AV_CODEC_ID_H264 || par->width != 1920 || par->height != 1080)
            return false;

        codec = avcodec_alloc_context3(impl);
        require(codec && avcodec_parameters_to_context(codec, par) == 0, "decoder parameters");
        codec->thread_count = 1;
        codec->err_recognition |= AV_EF_EXPLODE;
        codec->get_format = hardware_only;
        codec->pix_fmt = AV_PIX_FMT_DRM_PRIME;
        require(avcodec_open2(codec, impl, nullptr) == 0, "opening h264_rkmpp");
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        require(packet && frame, "allocating packet or frame");
        int rc;
        while ((rc = av_read_frame(input, packet)) >= 0) {
            require(packet->stream_index == 0 && !(packet->flags & AV_PKT_FLAG_CORRUPT),
                    "unexpected or corrupt packet");
            decode(packet);
            av_packet_unref(packet);
        }
        require(rc == AVERROR_EOF && (!input->pb || !input->pb->error), "input read error");
        decode(nullptr);
        require(count > 0, "no decoded frames");
        return true;
    }
};

inline int child(const char *path) {
    av_log_set_level(AV_LOG_ERROR);
    av_log_set_callback(report);
    try {
        long count;
        bool supported;
        {
            Decoder d;
            supported = d.run(path);
            count = d.count;
        }
        require(!logged_error.load(), "FFmpeg reported a decode error");
        if (!supported) return unsupported;
        std::printf("codec_name=h264|nb_read_frames=%ld\n", count);
        return std::fflush(stdout) == 0 ? 0 : 1;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "DRM PRIME: %s\n", e.what());
        return 1;
    }
}
} // namespace camera_prime

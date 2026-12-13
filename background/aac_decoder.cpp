/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "aac_decoder.hpp"
#include "../airplay/codec_limits.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
}

namespace netease::playback {
namespace {
inline int16_t float_to_s16(float v) {
    const float clamped = v < -1.0f ? -1.0f : (v > (32767.0f / 32768.0f) ? (32767.0f / 32768.0f) : v);
    const float scaled = clamped * 32768.0f;
    return static_cast<int16_t>(scaled + (scaled >= 0.0f ? 0.5f : -0.5f));
}
inline bool finite_f32(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7f800000u) != 0x7f800000u;
}
} // namespace

struct AacDecoder::Impl {
    AudioDecoder::Read on_read = nullptr;
    AudioDecoder::Seek on_seek = nullptr;
    AudioDecoder::Tell on_tell = nullptr;
    void *opaque = nullptr;
    AVFormatContext *input = nullptr;
    AVIOContext *io = nullptr;
    AVCodecContext *codec = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    int stream = -1;
    unsigned rate = 0, channel_count = 0, source_channels = 0;
    uint64_t total = 0, cursor = 0;
    int64_t first_pts = AV_NOPTS_VALUE;
    bool failed = false, input_end = false, draining = false, finished = false, adts = false, limited = false;
    std::vector<int16_t> pcm;
    size_t pcm_offset = 0;

    ~Impl() { close(); }
    void close() {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&input);
        if (io) av_freep(&io->buffer);
        avio_context_free(&io);
        stream = -1; rate = channel_count = source_channels = 0; total = cursor = 0;
        first_pts = AV_NOPTS_VALUE;
        failed = input_end = draining = finished = adts = limited = false;
        pcm.clear(); pcm_offset = 0;
    }
    static int input_read(void *opaque, uint8_t *bytes, int count) {
        auto &s = *static_cast<Impl *>(opaque);
        if (count <= 0) return AVERROR(EINVAL);
        const size_t got = s.on_read(s.opaque, bytes, static_cast<size_t>(count));
        return got ? static_cast<int>(got) : AVERROR_EOF;
    }
    static int64_t input_seek(void *opaque, int64_t offset, int whence) {
        auto &s = *static_cast<Impl *>(opaque);
        int64_t pos = 0;
        if (whence & AVSEEK_SIZE) {
            if (!s.on_tell(s.opaque, &pos)) return AVERROR(EIO);
            if (!s.on_seek(s.opaque, 0, AudioDecoder::Origin::End)) return AVERROR(ENOSYS);
            int64_t size = 0;
            const bool got = s.on_tell(s.opaque, &size);
            if (!s.on_seek(s.opaque, pos, AudioDecoder::Origin::Start)) return AVERROR(EIO);
            return got ? size : AVERROR(EIO);
        }
        whence &= ~AVSEEK_FORCE;
        const AudioDecoder::Origin origin = whence == SEEK_SET   ? AudioDecoder::Origin::Start
                                            : whence == SEEK_CUR ? AudioDecoder::Origin::Current
                                            : whence == SEEK_END ? AudioDecoder::Origin::End
                                                                 : static_cast<AudioDecoder::Origin>(99);
        if (static_cast<int>(origin) == 99) return AVERROR(EINVAL);
        return s.on_seek(s.opaque, offset, origin) && s.on_tell(s.opaque, &pos) ? pos : AVERROR(EIO);
    }
    static int deny_external_input(AVFormatContext *, AVIOContext **, const char *, int, AVDictionary **) {
        return AVERROR(EPERM);
    }
    bool convert() {
        if ((frame->flags & AV_FRAME_FLAG_CORRUPT) || frame->nb_samples < 0 ||
            frame->nb_samples > 8192 ||
            frame->ch_layout.nb_channels != static_cast<int>(source_channels) ||
            frame->sample_rate != static_cast<int>(rate) || !frame->extended_data)
            return false;
        const int n = frame->nb_samples;
        pcm.resize(static_cast<size_t>(n) * channel_count);
        pcm_offset = 0;
        const auto fmt = static_cast<AVSampleFormat>(frame->format);
        // Fast path: planar float (FFmpeg AAC's native output format).
        if (fmt == AV_SAMPLE_FMT_FLTP && source_channels <= 2) {
            const auto *p0 = reinterpret_cast<const float *>(frame->extended_data[0]);
            if (!p0) return false;
            if (source_channels == 1) {
                for (int i = 0; i < n; ++i) {
                    if (!finite_f32(p0[i])) return false;
                    pcm[i] = float_to_s16(p0[i]);
                }
            } else {
                const auto *p1 = reinterpret_cast<const float *>(frame->extended_data[1]);
                if (!p1) return false;
                for (int i = 0; i < n; ++i) {
                    if (!finite_f32(p0[i]) || !finite_f32(p1[i])) return false;
                    pcm[i * 2] = float_to_s16(p0[i]);
                    pcm[i * 2 + 1] = float_to_s16(p1[i]);
                }
            }
            return true;
        }
        const bool planar = av_sample_fmt_is_planar(fmt);
        const auto packed = av_get_packed_sample_fmt(fmt);
        const int bytes = av_get_bytes_per_sample(fmt);
        if (bytes <= 0) return false;
        std::array<std::array<double, 2>, 8> weights{};
        if (source_channels > 2) {
            double left = 0, right = 0;
            for (unsigned c = 0; c < source_channels; ++c) {
                switch (av_channel_layout_channel_from_index(&frame->ch_layout, c)) {
                case AV_CHAN_FRONT_LEFT: weights[c] = {1, 0}; break;
                case AV_CHAN_FRONT_RIGHT: weights[c] = {0, 1}; break;
                case AV_CHAN_FRONT_CENTER: weights[c] = {.707106781, .707106781}; break;
                case AV_CHAN_LOW_FREQUENCY:
                case AV_CHAN_BACK_CENTER: weights[c] = {.5, .5}; break;
                case AV_CHAN_BACK_LEFT: case AV_CHAN_SIDE_LEFT:
                case AV_CHAN_FRONT_LEFT_OF_CENTER: weights[c] = {.707106781, 0}; break;
                case AV_CHAN_BACK_RIGHT: case AV_CHAN_SIDE_RIGHT:
                case AV_CHAN_FRONT_RIGHT_OF_CENTER: weights[c] = {0, .707106781}; break;
                default: return false;
                }
                left += weights[c][0]; right += weights[c][1];
            }
            const double inv = 1.0 / std::max(left, right);
            for (unsigned c = 0; c < source_channels; ++c) {
                weights[c][0] *= inv;
                weights[c][1] *= inv;
            }
            if (fmt == AV_SAMPLE_FMT_FLTP) {
                for (unsigned c = 0; c < source_channels; ++c)
                    if (!frame->extended_data[c]) return false;
                for (int i = 0; i < n; ++i) {
                    double l = 0, r = 0;
                    for (unsigned c = 0; c < source_channels; ++c) {
                        const float v = reinterpret_cast<const float *>(frame->extended_data[c])[i];
                        if (!finite_f32(v)) return false;
                        l += v * weights[c][0];
                        r += v * weights[c][1];
                    }
                    pcm[i * 2] = float_to_s16(static_cast<float>(l));
                    pcm[i * 2 + 1] = float_to_s16(static_cast<float>(r));
                }
                return true;
            }
        }
        for (int i = 0; i < n; ++i) {
            double out[2]{0, 0};
            for (unsigned c = 0; c < source_channels; ++c) {
                const auto *plane = frame->extended_data[planar ? c : 0];
                if (!plane) return false;
                const auto *sample = plane + (planar ? size_t(i) : i * source_channels + c) * bytes;
                double v = 0;
                if (packed == AV_SAMPLE_FMT_FLT) { float x; std::memcpy(&x, sample, 4); v = x; }
                else if (packed == AV_SAMPLE_FMT_DBL) { std::memcpy(&v, sample, 8); }
                else if (packed == AV_SAMPLE_FMT_S16) { int16_t x; std::memcpy(&x, sample, 2); v = x / 32768.0; }
                else if (packed == AV_SAMPLE_FMT_S32) { int32_t x; std::memcpy(&x, sample, 4); v = x / 2147483648.0; }
                else if (packed == AV_SAMPLE_FMT_U8) { v = (int(*sample) - 128) / 128.0; }
                else return false;
                if (!std::isfinite(v)) return false;
                if (source_channels <= 2) out[c] = v;
                else { out[0] += v * weights[c][0]; out[1] += v * weights[c][1]; }
            }
            for (unsigned c = 0; c < channel_count; ++c)
                pcm[size_t(i) * channel_count + c] = static_cast<int16_t>(
                    std::lrint(std::clamp(out[c], -1.0, 32767.0 / 32768.0) * 32768.0));
        }
        return true;
    }
    bool next_frame() {
        while (!failed && !finished) {
            av_frame_unref(frame);
            int rc = avcodec_receive_frame(codec, frame);
            limited |= rc == AVERROR(ENOMEM);
            if (rc == 0) {
                if (!rate) {
                    rate = frame->sample_rate;
                    source_channels = frame->ch_layout.nb_channels;
                    channel_count = std::min(2u, source_channels);
                }
                if (source_channels < 1 || source_channels > 8 || !rate || rate > 192000 || !convert()) {
                    failed = true; return false;
                }
                if (!pcm.empty()) return true;
                continue;
            }
            if (rc == AVERROR_EOF) { finished = true; break; }
            if (rc != AVERROR(EAGAIN)) { failed = true; break; }
            if (input_end) {
                if (draining) { failed = true; break; }
                rc = avcodec_send_packet(codec, nullptr);
                limited |= rc == AVERROR(ENOMEM);
                draining = true;
                if (rc < 0 && rc != AVERROR_EOF) failed = true;
                continue;
            }
            for (;;) {
                av_packet_unref(packet);
                rc = av_read_frame(input, packet);
                limited |= rc == AVERROR(ENOMEM);
                if (rc < 0 || packet->stream_index == stream) break;
            }
            if (rc < 0) { input_end = true; if (rc != AVERROR_EOF) failed = true; continue; }
            if (packet->flags & AV_PKT_FLAG_CORRUPT) { failed = true; break; }
            rc = avcodec_send_packet(codec, packet);
            limited |= rc == AVERROR(ENOMEM);
            av_packet_unref(packet);
            if (rc < 0) failed = true;
        }
        return false;
    }
};

AacDecoder::AacDecoder() : impl_(std::make_unique<Impl>()) { cloudtune::audio::configure_limits(); }
AacDecoder::~AacDecoder() = default;
bool AacDecoder::open(AudioDecoder::Read read, AudioDecoder::Seek seek,
                      AudioDecoder::Tell tell, void *opaque) {
    close();
    if (!read || !seek || !tell) return false;
    auto &s = *impl_;
    s.on_read = read; s.on_seek = seek; s.on_tell = tell; s.opaque = opaque;
    auto fail = [&](int rc = 0) {
        const bool lim = s.limited || rc == AVERROR(ENOMEM);
        close(); s.limited = lim; return false;
    };
    if (!seek(opaque, 0, AudioDecoder::Origin::Start)) return false;
    auto *buf = static_cast<uint8_t *>(av_malloc(32768));
    if (!buf) return fail(AVERROR(ENOMEM));
    s.io = avio_alloc_context(buf, 32768, 0, &s, Impl::input_read, nullptr, Impl::input_seek);
    if (!s.io) { av_free(buf); return fail(AVERROR(ENOMEM)); }
    if (Impl::input_seek(&s, 0, AVSEEK_SIZE) < 0) s.io->seekable = 0;
    s.input = avformat_alloc_context();
    if (!s.input) return fail(AVERROR(ENOMEM));
    s.input->pb = s.io;
    s.input->flags |= AVFMT_FLAG_CUSTOM_IO;
    s.input->io_open = Impl::deny_external_input;
    s.input->probesize = 65536;
    s.input->max_analyze_duration = AV_TIME_BASE;
    s.input->max_streams = 4;
    s.input->max_probe_packets = 64;
    s.input->max_index_size = 256 * 1024;
    int rc = avformat_open_input(&s.input, nullptr, nullptr, nullptr);
    if (rc < 0) return fail(rc);
    s.io->seekable = AVIO_SEEKABLE_NORMAL;
    bool described = false;
    for (unsigned i = 0; i < s.input->nb_streams; ++i) {
        const auto *par = s.input->streams[i]->codecpar;
        described |= par->codec_id == AV_CODEC_ID_AAC && par->sample_rate > 0 &&
                     par->ch_layout.nb_channels > 0 && par->extradata_size > 0;
    }
    if (!described && (rc = avformat_find_stream_info(s.input, nullptr)) < 0) return fail(rc);
    s.adts = std::strcmp(s.input->iformat->name, "aac") == 0;
    for (unsigned i = 0; i < s.input->nb_streams; ++i)
        if (s.input->streams[i]->codecpar->codec_id == AV_CODEC_ID_AAC) { s.stream = int(i); break; }
    if (s.stream < 0) return fail();
    const AVCodec *dec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (!dec) return fail();
    s.codec = avcodec_alloc_context3(dec);
    s.packet = av_packet_alloc();
    s.frame = av_frame_alloc();
    auto *st = s.input->streams[s.stream];
    if (!s.codec || !s.packet || !s.frame) return fail(AVERROR(ENOMEM));
    if ((rc = avcodec_parameters_to_context(s.codec, st->codecpar)) < 0) return fail(rc);
    s.codec->pkt_timebase = st->time_base;
    s.codec->thread_count = 1;
    s.codec->thread_type = 0;
    s.codec->max_samples = 65536;
    s.codec->err_recognition = AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_EXPLODE;
    if ((rc = avcodec_open2(s.codec, dec, nullptr)) < 0 || !s.next_frame()) return fail(rc);
    if (!s.adts && s.frame->pts != AV_NOPTS_VALUE) s.first_pts = s.frame->pts;
    if (!s.adts && st->duration != AV_NOPTS_VALUE && st->duration > 0) {
        const int64_t f = av_rescale_q(st->duration, st->time_base, AVRational{1, int(s.rate)});
        if (f > 0) s.total = static_cast<uint64_t>(f);
    }
    return true;
}
void AacDecoder::close() { impl_->close(); }
size_t AacDecoder::read(int16_t *out, size_t frames) {
    auto &s = *impl_;
    if (!s.codec || !out || !frames) return 0;
    if (s.total) frames = static_cast<size_t>(std::min<uint64_t>(frames, s.total - s.cursor));
    size_t done = 0;
    while (done < frames) {
        if (s.pcm_offset == s.pcm.size() && !s.next_frame()) break;
        const size_t count = std::min(frames - done, (s.pcm.size() - s.pcm_offset) / s.channel_count);
        std::memcpy(out + done * s.channel_count, s.pcm.data() + s.pcm_offset,
                    count * s.channel_count * sizeof(int16_t));
        s.pcm_offset += count * s.channel_count;
        s.cursor += count; done += count;
    }
    if (s.finished && s.total && s.cursor < s.total) s.failed = true;
    return done;
}
bool AacDecoder::seek(uint64_t target) {
    auto &s = *impl_;
    if (!s.codec || (s.total && target > s.total)) return false;
    if (!s.adts && s.first_pts != AV_NOPTS_VALUE && target > 4096) {
        auto *st = s.input->streams[s.stream];
        const uint64_t pre = target - 4096;
        const int64_t ts = s.first_pts + av_rescale_q(static_cast<int64_t>(pre), AVRational{1, int(s.rate)}, st->time_base);
        if (av_seek_frame(s.input, s.stream, ts, AVSEEK_FLAG_BACKWARD) >= 0) {
            avcodec_flush_buffers(s.codec);
            s.failed = s.input_end = s.draining = s.finished = false;
            s.pcm.clear(); s.pcm_offset = 0;
            bool ok = false;
            while (s.next_frame()) {
                if (s.frame->pts == AV_NOPTS_VALUE || s.frame->pts < s.first_pts) break;
                const uint64_t fpos = static_cast<uint64_t>(
                    av_rescale_q(s.frame->pts - s.first_pts, st->time_base, AVRational{1, int(s.rate)}));
                const uint64_t fn = static_cast<uint64_t>(s.frame->nb_samples);
                if (fpos > target) break;
                if (fpos + fn >= target) {
                    s.pcm_offset = static_cast<size_t>(target - fpos) * s.channel_count;
                    s.cursor = target;
                    ok = true;
                    break;
                }
            }
            if (ok) return true;
        }
    } else if (s.adts && target > 4096) {
        const uint64_t pre = target - 4096;
        int64_t saved = 0;
        if (s.on_tell(s.opaque, &saved) && s.on_seek(s.opaque, 0, AudioDecoder::Origin::Start)) {
            uint64_t frames_acc = 0, byte_off = 0, seek_byte = 0, seek_frame = 0;
            uint8_t h[7];
            bool valid = true;
            while (frames_acc < pre) {
                if (s.on_read(s.opaque, h, 7) != 7 || h[0] != 0xFF || (h[1] & 0xF6) != 0xF0) { valid = false; break; }
                const uint64_t flen = ((uint64_t(h[3] & 3) << 11) | (uint64_t(h[4]) << 3) | (h[5] >> 5));
                const uint64_t fsp = uint64_t((h[6] & 3) + 1) * 1024;
                if (flen < 7) { valid = false; break; }
                if (frames_acc + fsp > pre) break;
                byte_off += flen;
                frames_acc += fsp;
                seek_byte = byte_off; seek_frame = frames_acc;
                if (!s.on_seek(s.opaque, static_cast<int64_t>(byte_off), AudioDecoder::Origin::Start)) { valid = false; break; }
            }
            s.on_seek(s.opaque, saved, AudioDecoder::Origin::Start);
            if (valid && av_seek_frame(s.input, s.stream, static_cast<int64_t>(seek_byte), AVSEEK_FLAG_BYTE) >= 0) {
                avformat_flush(s.input);
                avcodec_flush_buffers(s.codec);
                s.failed = s.input_end = s.draining = s.finished = false;
                s.pcm.clear(); s.pcm_offset = 0; s.cursor = seek_frame;
                std::array<int16_t, 8192> scratch{};
                bool ok = true;
                while (s.cursor < target) {
                    const size_t n = static_cast<size_t>(std::min<uint64_t>(target - s.cursor, scratch.size() / s.channel_count));
                    if (read(scratch.data(), n) != n) { ok = false; break; }
                }
                if (ok && !s.failed) return true;
            }
        }
    }
    const auto rc = s.on_read; const auto sc = s.on_seek; const auto tc = s.on_tell;
    void *ctx = s.opaque;
    if (!open(rc, sc, tc, ctx)) return false;
    std::array<int16_t, 8192> scratch{};
    while (s.cursor < target) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(target - s.cursor, scratch.size() / s.channel_count));
        if (read(scratch.data(), n) != n) return false;
    }
    return true;
}
unsigned AacDecoder::channels() const { return impl_->channel_count; }
unsigned AacDecoder::sample_rate() const { return impl_->rate; }
uint64_t AacDecoder::frames() const { return impl_->total; }
const char *AacDecoder::format() const { return impl_->codec ? "AAC" : "none"; }
bool AacDecoder::damaged() const { return impl_->failed; }
bool AacDecoder::resource_limited() const { return impl_->limited; }
} // namespace netease::playback

/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "codec.hpp"
#include "codec_limits.hpp"
#include <algorithm>
#include <cstring>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
}

namespace cloudtune::airplay {
namespace {
constexpr size_t kMaximumPacket = 64 * 1024;
constexpr uint32_t kMaximumFrames = 4096;
void big32(uint8_t *b, uint32_t v) {
    b[0] = uint8_t(v >> 24); b[1] = uint8_t(v >> 16);
    b[2] = uint8_t(v >> 8); b[3] = uint8_t(v);
}
} // namespace

struct AlacDecoder::Impl {
    AVCodecContext *context = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    std::vector<uint8_t> scratch;
    uint32_t rate = 0, maximumFrames = 0;
    ~Impl() { close(); }
    void close() {
        av_frame_free(&frame);
        if (packet) {
            packet->data = nullptr;
            packet->size = 0;
            av_packet_free(&packet);
        }
        avcodec_free_context(&context);
        std::vector<uint8_t>().swap(scratch);
        rate = maximumFrames = 0;
    }
};
AlacDecoder::AlacDecoder() : impl(std::make_unique<Impl>()) { audio::configure_limits(); }
AlacDecoder::~AlacDecoder() = default;

bool AlacDecoder::configure(const std::vector<uint32_t> &fmtp) {
    if (fmtp.size() != 12) { close(); return false; }
    std::array<uint32_t, 12> values;
    std::copy(fmtp.begin(), fmtp.end(), values.begin());
    return configure(values);
}
bool AlacDecoder::configure(const std::array<uint32_t, 12> &fmtp) {
    close();
    if (fmtp[0] > 127 || fmtp[1] == 0 || fmtp[1] > kMaximumFrames || fmtp[2] != 0 ||
        fmtp[3] != 16 || fmtp[4] > 255 || fmtp[5] > 255 || fmtp[6] > 31 || fmtp[7] != 2 ||
        fmtp[8] > 65535 || fmtp[9] > kMaximumPacket ||
        (fmtp[11] != 44100 && fmtp[11] != 48000))
        return false;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_ALAC);
    if (!codec) return false;
    impl->context = avcodec_alloc_context3(codec);
    impl->packet = av_packet_alloc();
    impl->frame = av_frame_alloc();
    if (!impl->context || !impl->packet || !impl->frame) { close(); return false; }
    AVCodecContext *ctx = impl->context;
    ctx->extradata = static_cast<uint8_t *>(av_mallocz(36 + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!ctx->extradata) { close(); return false; }
    ctx->extradata_size = 36;
    uint8_t *c = ctx->extradata;
    big32(c, 36);
    std::memcpy(c + 4, "alac", 4);
    big32(c + 12, fmtp[1]);
    c[16] = uint8_t(fmtp[2]); c[17] = uint8_t(fmtp[3]); c[18] = uint8_t(fmtp[4]);
    c[19] = uint8_t(fmtp[5]); c[20] = uint8_t(fmtp[6]); c[21] = uint8_t(fmtp[7]);
    c[22] = uint8_t(fmtp[8] >> 8); c[23] = uint8_t(fmtp[8]);
    big32(c + 24, fmtp[9]); big32(c + 28, fmtp[10]); big32(c + 32, fmtp[11]);
    ctx->sample_rate = static_cast<int>(fmtp[11]);
    av_channel_layout_default(&ctx->ch_layout, 2);
    ctx->bits_per_raw_sample = 16;
    ctx->thread_count = 1;
    ctx->thread_type = 0;
    ctx->max_samples = kMaximumFrames * 2;
    ctx->err_recognition = AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_EXPLODE;
    if (avcodec_open2(ctx, codec, nullptr) < 0) { close(); return false; }
    impl->rate = fmtp[11];
    impl->maximumFrames = fmtp[1];
    return true;
}
size_t AlacDecoder::decode(const uint8_t *packet, size_t length, int16_t *output,
                           size_t capacityFrames) {
    if (!impl->context || !packet || !output || !length || length > kMaximumPacket || !capacityFrames)
        return 0;
    av_frame_unref(impl->frame);
    const size_t padded = length + AV_INPUT_BUFFER_PADDING_SIZE;
    if (impl->scratch.size() < padded) impl->scratch.resize(padded);
    std::memcpy(impl->scratch.data(), packet, length);
    std::memset(impl->scratch.data() + length, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    impl->packet->data = impl->scratch.data();
    impl->packet->size = static_cast<int>(length);
    const int rc = avcodec_send_packet(impl->context, impl->packet);
    impl->packet->data = nullptr;
    impl->packet->size = 0;
    if (rc < 0 || avcodec_receive_frame(impl->context, impl->frame) < 0) {
        reset();
        return 0;
    }
    AVFrame *f = impl->frame;
    if (f->nb_samples <= 0 || uint32_t(f->nb_samples) > impl->maximumFrames ||
        size_t(f->nb_samples) > capacityFrames || f->ch_layout.nb_channels != 2 ||
        (f->sample_rate && f->sample_rate != int(impl->rate))) {
        reset();
        return 0;
    }
    const size_t count = static_cast<size_t>(f->nb_samples);
    if (f->format == AV_SAMPLE_FMT_S16P && f->data[0] && f->data[1] &&
        f->linesize[0] >= f->nb_samples * 2) {
        const auto *l = reinterpret_cast<const int16_t *>(f->data[0]);
        const auto *r = reinterpret_cast<const int16_t *>(f->data[1]);
        for (size_t i = 0; i < count; ++i) {
            output[i * 2] = l[i];
            output[i * 2 + 1] = r[i];
        }
    } else if (f->format == AV_SAMPLE_FMT_S16 && f->data[0] && f->linesize[0] >= f->nb_samples * 4) {
        std::memcpy(output, f->data[0], count * sizeof(int16_t) * 2);
    } else {
        reset();
        return 0;
    }
    av_frame_unref(f);
    return count;
}
uint32_t AlacDecoder::sampleRate() const { return impl->rate; }
void AlacDecoder::reset() {
    if (impl->context) avcodec_flush_buffers(impl->context);
    if (impl->frame) av_frame_unref(impl->frame);
    if (impl->packet) { impl->packet->data = nullptr; impl->packet->size = 0; }
}
void AlacDecoder::close() { impl->close(); }
} // namespace cloudtune::airplay

/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "audio_decoder.hpp"
#include "aac_decoder.hpp"
#include "allocation_budget.hpp"
#define DR_MP3_NO_STDIO
#define DR_MP3_IMPLEMENTATION
#include "vendor/dr_mp3.h"
#define DR_FLAC_NO_STDIO
#define DR_FLAC_IMPLEMENTATION
#include "vendor/dr_flac.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <vector>

namespace netease::playback {
struct AudioDecoder::Impl {
    AllocationBudget memory;
    Read read = nullptr;
    Seek seek = nullptr;
    Tell tell = nullptr;
    void *context = nullptr;
    drmp3 mp3{};
    drflac *flac = nullptr;
    AacDecoder aac;
    bool mp3Open = false, aacOpen = false, damaged = false;
    uint64_t cursor = 0;
    int64_t streamStart = 0;
    struct Mp3Point { uint64_t byteOffset, rawFrame; };
    std::vector<Mp3Point> mp3Index;
    uint64_t mp3ScannedByte = 0, mp3ScannedFrame = 0;
    bool mp3IndexBroken = false;
    std::array<int16_t, 4096 * 8> multichannel{};
    std::array<std::array<int32_t, 8>, 2> weightsQ15{};

    static size_t onRead(void *p, void *data, size_t bytes) {
        auto &s = *static_cast<Impl *>(p);
        return s.read(s.context, data, bytes);
    }
    static bool seek64(void *p, int64_t offset, AudioDecoder::Origin where) {
        auto &s = *static_cast<Impl *>(p);
        if (where == AudioDecoder::Origin::Start &&
            (offset < 0 || offset > std::numeric_limits<int64_t>::max() - s.streamStart))
            return false;
        return s.seek(s.context,
                      offset + (where == AudioDecoder::Origin::Start ? s.streamStart : 0), where);
    }
    template <class Origin> static bool onSeek(void *p, int offset, Origin origin) {
        return seek64(p, offset, static_cast<AudioDecoder::Origin>(origin));
    }
    static drmp3_bool32 mp3Seek(void *p, int offset, drmp3_seek_origin origin) {
        return onSeek(p, offset, origin);
    }
    static drflac_bool32 flacSeek(void *p, int offset, drflac_seek_origin origin) {
        return onSeek(p, offset, origin);
    }
    template <class Position> static bool onTell(void *p, Position *position) {
        auto &s = *static_cast<Impl *>(p);
        int64_t value = 0;
        const bool ok = s.tell(s.context, &value);
        *position = value - s.streamStart;
        return ok;
    }
    static drmp3_bool32 mp3Tell(void *p, drmp3_int64 *pos) { return onTell(p, pos); }
    static drflac_bool32 flacTell(void *p, drflac_int64 *pos) { return onTell(p, pos); }
    static bool tell64(void *p, int64_t *pos) { return onTell(p, pos); }

    void prepareDownmix(unsigned ch) {
        std::array<std::array<int, 8>, 2> w{};
        w[0][0] = 16384; w[1][1] = 16384;
        auto both = [&](unsigned i, int g) { w[0][i] = w[1][i] = g; };
        auto pair = [&](unsigned i) { w[0][i] = w[1][i + 1] = 11585; };
        if (ch == 4) pair(2);
        else {
            if (ch >= 3) both(2, 11585);
            if (ch == 5) pair(3);
            if (ch >= 6) both(3, 8192);
            if (ch == 6 || ch == 8) pair(4);
            if (ch == 7) { both(4, 11585); pair(5); }
            if (ch == 8) pair(6);
        }
        int left = 0, right = 0;
        for (unsigned i = 0; i < ch; ++i) { left += w[0][i]; right += w[1][i]; }
        const int norm = std::max(left, right);
        for (unsigned side = 0; side < 2; ++side)
            for (unsigned i = 0; i < ch; ++i)
                weightsQ15[side][i] = static_cast<int32_t>((int64_t(w[side][i]) << 15) / norm);
    }
    size_t readFlac(int16_t *output, size_t frames) {
        const unsigned ch = flac->channels;
        if (ch <= 2) return drflac_read_pcm_frames_s16(flac, frames, output);
        size_t total = 0;
        const auto &wl = weightsQ15[0];
        const auto &wr = weightsQ15[1];
        while (total < frames) {
            const size_t req = std::min<size_t>(frames - total, 4096);
            const size_t got = drflac_read_pcm_frames_s16(flac, req, multichannel.data());
            const int16_t *src = multichannel.data();
            int16_t *dst = output + total * 2;
            for (size_t f = 0; f < got; ++f, src += ch, dst += 2) {
                int64_t l = 0, r = 0;
                for (unsigned c = 0; c < ch; ++c) {
                    const int64_t s = src[c];
                    l += s * wl[c];
                    r += s * wr[c];
                }
                dst[0] = static_cast<int16_t>(l >> 15);
                dst[1] = static_cast<int16_t>(r >> 15);
            }
            total += got;
            if (got < req) break;
        }
        return total;
    }

    // Header-only MP3 seek avoiding full IMDCT decode of skipped frames.
    // Scans frame headers to locate targetFrameByte, warms mp3.decoder over up to 10
    // preceding frames (bit reservoir + IMDCT overlap), then seeks dr_mp3 directly to
    // targetFrameByte so zero reservoir frames are miscounted.
    bool fastMp3Seek(uint64_t frame) {
        if (mp3IndexBroken || !mp3.sampleRate) return false;
        const uint64_t rawTarget = frame + mp3.delayInPCMFrames;
        constexpr uint64_t kPrerollFrames = 10 * 1152;
        if (mp3Index.empty()) {
            mp3ScannedByte = mp3.streamStartOffset;
            mp3ScannedFrame = 0;
            mp3Index.push_back({mp3ScannedByte, 0});
        }
        if (mp3ScannedFrame <= rawTarget) {
            if (!seek64(this, static_cast<int64_t>(mp3ScannedByte), AudioDecoder::Origin::Start))
                return false;
            std::array<uint8_t, 4096> buf{};
            size_t bufLen = 0, bufOff = 0;
            uint64_t filePos = mp3ScannedByte, rawPcm = mp3ScannedFrame;
            unsigned sinceIndex = 0;
            auto refill = [&]() -> bool {
                const size_t rem = bufLen - bufOff;
                if (rem) std::memmove(buf.data(), buf.data() + bufOff, rem);
                bufOff = 0;
                const size_t got = onRead(this, buf.data() + rem, buf.size() - rem);
                bufLen = rem + got;
                return got > 0;
            };
            while (rawPcm <= rawTarget) {
                while (bufLen - bufOff < 4) {
                    if (!refill()) goto done_scan;
                }
                const uint8_t *hdr = buf.data() + bufOff;
                if (!drmp3_hdr_valid(hdr) || drmp3_hdr_bitrate_kbps(hdr) == 0 ||
                    static_cast<unsigned>(drmp3_hdr_sample_rate_hz(hdr)) != mp3.sampleRate) {
                    mp3IndexBroken = true;
                    return false;
                }
                const uint32_t fbytes =
                    static_cast<uint32_t>(drmp3_hdr_frame_bytes(hdr, 0) + drmp3_hdr_padding(hdr));
                const uint32_t fsamples = drmp3_hdr_frame_samples(hdr);
                if (fbytes < 4 || !fsamples) { mp3IndexBroken = true; return false; }
                if (++sinceIndex >= 4 && mp3Index.size() < 4096) {
                    mp3Index.push_back({filePos, rawPcm});
                    sinceIndex = 0;
                }
                filePos += fbytes;
                rawPcm += fsamples;
                if (fbytes <= bufLen - bufOff) {
                    bufOff += fbytes;
                } else {
                    bufOff = bufLen = 0;
                    if (!seek64(this, static_cast<int64_t>(filePos), AudioDecoder::Origin::Start))
                        return false;
                }
            }
        done_scan:
            mp3ScannedByte = filePos;
            mp3ScannedFrame = rawPcm;
            if (mp3Index.back().rawFrame != rawPcm && mp3Index.size() < 4096)
                mp3Index.push_back({filePos, rawPcm});
        }
        // Locate preroll start (<= rawTarget - kPrerollFrames) and walk headers to exact target frame.
        const uint64_t wantWarm = rawTarget > kPrerollFrames ? rawTarget - kPrerollFrames : 0;
        auto it = std::upper_bound(mp3Index.begin(), mp3Index.end(), wantWarm,
                                   [](uint64_t v, const Mp3Point &pt) { return v < pt.rawFrame; });
        const Mp3Point warm = it == mp3Index.begin() ? mp3Index.front() : *(it - 1);
        if (warm.rawFrame > rawTarget) return false;
        // Read frames from warm.byteOffset up to the frame containing rawTarget and warm mp3.decoder.
        if (!seek64(this, static_cast<int64_t>(warm.byteOffset), AudioDecoder::Origin::Start))
            return false;
        drmp3_reset(&mp3);
        mp3.dataConsumed = 0;
        uint64_t curByte = warm.byteOffset, curRaw = warm.rawFrame;
        std::array<uint8_t, 4096> fbuf{};
        drmp3d_sample_t scratch[DRMP3_MAX_SAMPLES_PER_FRAME];
        while (curRaw < rawTarget) {
            if (onRead(this, fbuf.data(), 4) != 4) return false;
            if (!drmp3_hdr_valid(fbuf.data()) || drmp3_hdr_bitrate_kbps(fbuf.data()) == 0 ||
                static_cast<unsigned>(drmp3_hdr_sample_rate_hz(fbuf.data())) != mp3.sampleRate) {
                mp3IndexBroken = true;
                return false;
            }
            const uint32_t fbytes = static_cast<uint32_t>(drmp3_hdr_frame_bytes(fbuf.data(), 0) +
                                                          drmp3_hdr_padding(fbuf.data()));
            const uint32_t fsamples = drmp3_hdr_frame_samples(fbuf.data());
            if (fbytes < 4 || fbytes > fbuf.size() || !fsamples) { mp3IndexBroken = true; return false; }
            if (curRaw + fsamples > rawTarget) break; // curByte is the exact target frame!
            if (onRead(this, fbuf.data() + 4, fbytes - 4) != fbytes - 4) return false;
            drmp3dec_frame_info info{};
            drmp3dec_decode_frame(&mp3.decoder, fbuf.data(), static_cast<int>(fbytes), scratch, &info);
            curByte += fbytes;
            curRaw += fsamples;
        }
        // Seek dr_mp3 to curByte while preserving the warmed mp3.decoder state!
        if (!drmp3__on_seek_64(&mp3, curByte, DRMP3_SEEK_SET))
            return false;
        mp3.pcmFramesConsumedInMP3Frame = 0;
        mp3.pcmFramesRemainingInMP3Frame = 0;
        mp3.dataSize = 0;
        mp3.dataConsumed = 0;
        mp3.atEnd = DRMP3_FALSE;
        mp3.currentPCMFrame = curRaw;
        const uint64_t audibleStart =
            curRaw > mp3.delayInPCMFrames ? curRaw - mp3.delayInPCMFrames : 0;
        const uint64_t toDiscard = frame - audibleStart;
        if (toDiscard && drmp3_read_pcm_frames_raw(&mp3, toDiscard, nullptr) != toDiscard)
            return false;
        cursor = frame;
        damaged = false;
        return true;
    }
};

AudioDecoder::AudioDecoder() : impl_(std::make_unique<Impl>()) {}
AudioDecoder::~AudioDecoder() { close(); }
bool AudioDecoder::open(Read read, Seek seek, Tell tell, void *context) {
    close();
    if (!read || !seek || !tell) return false;
    auto &s = *impl_;
    s.memory.limited = false;
    s.read = read; s.seek = seek; s.tell = tell; s.context = context;
    unsigned char header[4]{};
    if (read(context, header, sizeof(header)) != sizeof(header)) return false;
    int64_t prefix = 0;
    while (std::memcmp(header, "ID3", 3) == 0) {
        unsigned char tag[6]{};
        if (read(context, tag, sizeof(tag)) != sizeof(tag) ||
            ((tag[2] | tag[3] | tag[4] | tag[5]) & 0x80))
            return false;
        const uint32_t bytes =
            (uint32_t(tag[2]) << 21) | (uint32_t(tag[3]) << 14) | (uint32_t(tag[4]) << 7) | tag[5];
        prefix += 10 + bytes + ((tag[1] & 0x10) ? 10 : 0);
        if (prefix > 16 * 1024 * 1024 || !seek(context, prefix, Origin::Start) ||
            read(context, header, sizeof(header)) != sizeof(header))
            return false;
    }
    const bool flac = std::memcmp(header, "fLaC", 4) == 0 || std::memcmp(header, "OggS", 4) == 0;
    const bool adts = header[0] == 0xff && (header[1] & 0xf6) == 0xf0;
    unsigned char box[4]{};
    const bool mp4 = read(context, box, sizeof(box)) == sizeof(box) &&
                     (std::memcmp(box, "ftyp", 4) == 0 || std::memcmp(box, "moov", 4) == 0 ||
                      std::memcmp(box, "mdat", 4) == 0 || std::memcmp(box, "free", 4) == 0 ||
                      std::memcmp(box, "wide", 4) == 0);
    if (flac) {
        s.streamStart = prefix;
        if (!seek(context, prefix, Origin::Start)) return false;
        const drflac_allocation_callbacks alloc{&s.memory, AllocationBudget::allocate,
                                                AllocationBudget::resize, AllocationBudget::release};
        s.flac = drflac_open(Impl::onRead, Impl::flacSeek, Impl::flacTell, &s, &alloc);
    } else if (adts || mp4) {
        s.streamStart = prefix;
        if (!seek(context, prefix, Origin::Start)) return false;
        s.aacOpen = s.aac.open(Impl::onRead, Impl::seek64, Impl::tell64, &s);
    } else if (seek(context, 0, Origin::Start)) {
        const drmp3_allocation_callbacks alloc{&s.memory, AllocationBudget::allocate,
                                               AllocationBudget::resize, AllocationBudget::release};
        s.mp3Open = drmp3_init(&s.mp3, Impl::onRead, Impl::mp3Seek, Impl::mp3Tell, nullptr, &s,
                               &alloc) != 0;
    }
    if ((!s.flac && !s.mp3Open && !s.aacOpen) || (s.flac && s.flac->channels > 8) ||
        channels() < 1 || channels() > 2 || !sample_rate()) {
        const bool limited = resource_limited();
        close();
        s.memory.limited = limited;
        return false;
    }
    if (s.flac && s.flac->channels > 2) s.prepareDownmix(s.flac->channels);
    return true;
}
void AudioDecoder::close() {
    auto &s = *impl_;
    if (s.flac) drflac_close(s.flac);
    if (s.mp3Open) drmp3_uninit(&s.mp3);
    s.aac.close();
    s.flac = nullptr; s.mp3Open = s.aacOpen = s.damaged = s.mp3IndexBroken = false;
    s.cursor = 0; s.streamStart = 0;
    s.mp3Index.clear(); s.mp3ScannedByte = s.mp3ScannedFrame = 0;
}
size_t AudioDecoder::read(int16_t *interleaved, size_t frames) {
    auto &s = *impl_;
    const auto got = s.flac      ? s.readFlac(interleaved, frames)
                     : s.mp3Open ? drmp3_read_pcm_frames_s16(&s.mp3, frames, interleaved)
                     : s.aacOpen ? s.aac.read(interleaved, frames)
                                 : 0;
    s.cursor += got;
    const auto declared = this->frames();
    if ((s.flac || s.mp3Open) && got < frames && declared && s.cursor < declared) s.damaged = true;
    return static_cast<size_t>(got);
}
bool AudioDecoder::seek(uint64_t frame) {
    auto &s = *impl_;
    const auto declared = frames();
    if (declared && frame > declared) return false;
    if (s.mp3Open) {
        if (!frame) {
            if (!drmp3_seek_to_pcm_frame(&s.mp3, 0)) return false;
            s.cursor = 0; s.damaged = false;
            return true;
        }
        if (frame >= s.cursor && frame - s.cursor <= 12 * 1152) {
            const uint64_t skip = frame - s.cursor;
            if (skip && drmp3_read_pcm_frames_raw(&s.mp3, skip, nullptr) != skip) return false;
            s.cursor = frame; s.damaged = false;
            return true;
        }
        if (s.fastMp3Seek(frame)) return true;
        if (!drmp3_seek_to_pcm_frame(&s.mp3, 0)) return false;
        s.cursor = 0; s.damaged = false;
        if (drmp3_read_pcm_frames_raw(&s.mp3, frame, nullptr) != frame) return false;
        s.cursor = frame;
        return true;
    }
    if (s.flac && !s.flac->totalPCMFrameCount && frame) {
        if (!drflac_seek_to_pcm_frame(s.flac, 0)) return false;
        s.cursor = 0; s.damaged = false;
        std::array<int16_t, 8192> scratch{};
        while (s.cursor < frame) {
            const size_t count = static_cast<size_t>(std::min<uint64_t>(frame - s.cursor, 4096));
            if (read(scratch.data(), count) != count) return false;
        }
        return true;
    }
    const bool ok = s.flac ? drflac_seek_to_pcm_frame(s.flac, frame) != 0 : s.aacOpen && s.aac.seek(frame);
    if (ok) { s.cursor = frame; s.damaged = false; }
    return ok;
}
unsigned AudioDecoder::channels() const {
    return impl_->flac      ? std::min<unsigned>(impl_->flac->channels, 2)
           : impl_->mp3Open ? impl_->mp3.channels
           : impl_->aacOpen ? impl_->aac.channels()
                            : 0;
}
unsigned AudioDecoder::sample_rate() const {
    return impl_->flac      ? impl_->flac->sampleRate
           : impl_->mp3Open ? impl_->mp3.sampleRate
           : impl_->aacOpen ? impl_->aac.sample_rate()
                            : 0;
}
uint64_t AudioDecoder::frames() const {
    if (impl_->flac) return impl_->flac->totalPCMFrameCount;
    if (impl_->aacOpen) return impl_->aac.frames();
    const auto &mp3 = impl_->mp3;
    const uint64_t trim = uint64_t(mp3.delayInPCMFrames) + mp3.paddingInPCMFrames;
    return impl_->mp3Open && mp3.totalPCMFrameCount != DRMP3_UINT64_MAX &&
                   mp3.totalPCMFrameCount > trim
               ? mp3.totalPCMFrameCount - trim
               : 0;
}
const char *AudioDecoder::format() const {
    return impl_->flac ? "FLAC" : impl_->mp3Open ? "MP3" : impl_->aacOpen ? impl_->aac.format() : "none";
}
bool AudioDecoder::resource_limited() const {
    return impl_->memory.limited || impl_->aac.resource_limited();
}
bool AudioDecoder::damaged() const {
    return impl_->damaged || (impl_->aacOpen && impl_->aac.damaged());
}
} // namespace netease::playback

// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_BINK2 1
#include "blackwall/middleware/bink2_abi.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct BinkStreamState {
    BINK pub{};
    std::string path;
    uint32_t played_frames = 0;
    std::vector<uint8_t> frame_rgba;  // Width * Height * 4
    std::vector<uint32_t> frame_offsets;  // Bit 0 = keyframe, bits [31:1] << 1 = byte offset
    bool has_file_frames = false;
};

std::mutex g_mutex;
uint64_t g_next_id = 1;
std::unordered_map<uint64_t, std::unique_ptr<BinkStreamState>> g_streams;
std::string g_last_error;

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void DecodeYCbCr420ToRgba(
    const uint8_t* y_plane,
    const uint8_t* cb_plane,
    const uint8_t* cr_plane,
    uint32_t w,
    uint32_t h,
    std::vector<uint8_t>& out_rgba) {
    out_rgba.resize(static_cast<size_t>(w) * h * 4ull);
    const uint32_t cw = (w + 1u) / 2u;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float Y = static_cast<float>(y_plane[static_cast<size_t>(y) * w + x]);
            const size_t c_idx = static_cast<size_t>(y / 2u) * cw + (x / 2u);
            const float Cb = static_cast<float>(cb_plane[c_idx]) - 128.0f;
            const float Cr = static_cast<float>(cr_plane[c_idx]) - 128.0f;
            const int r = static_cast<int>(std::lround(Y + 1.402f * Cr));
            const int g = static_cast<int>(std::lround(Y - 0.344136f * Cb - 0.714136f * Cr));
            const int b = static_cast<int>(std::lround(Y + 1.772f * Cb));
            const size_t dst = (static_cast<size_t>(y) * w + x) * 4ull;
            out_rgba[dst + 0] = static_cast<uint8_t>(std::clamp(r, 0, 255));
            out_rgba[dst + 1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
            out_rgba[dst + 2] = static_cast<uint8_t>(std::clamp(b, 0, 255));
            out_rgba[dst + 3] = 255u;
        }
    }
}

bool TryDecodeFileFrame(BinkStreamState& s) {
    if (!s.has_file_frames || s.pub.FrameNum == 0 || s.pub.FrameNum > s.frame_offsets.size()) {
        return false;
    }
    const size_t idx = static_cast<size_t>(s.pub.FrameNum - 1u);
    const uint32_t raw_off = s.frame_offsets[idx] & ~1u;
    if (raw_off < 44u) return false;
    std::ifstream file(s.path, std::ios::binary);
    if (!file.is_open()) return false;
    file.seekg(static_cast<std::streamoff>(raw_off));
    uint8_t tag[4] = {};
    file.read(reinterpret_cast<char*>(tag), 4);
    if (file.gcount() != 4) return false;

    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    const size_t y_bytes = static_cast<size_t>(w) * h;
    const size_t c_bytes = static_cast<size_t>((w + 1u) / 2u) * ((h + 1u) / 2u);
    if (std::memcmp(tag, "Y420", 4) == 0) {
        std::vector<uint8_t> buf(y_bytes + 2u * c_bytes);
        file.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        if (static_cast<size_t>(file.gcount()) != buf.size()) return false;
        DecodeYCbCr420ToRgba(buf.data(), buf.data() + y_bytes, buf.data() + y_bytes + c_bytes, w, h, s.frame_rgba);
        return true;
    }
    if (std::memcmp(tag, "Y42A", 4) == 0) {
        std::vector<uint8_t> buf(2u * y_bytes + 2u * c_bytes);
        file.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        if (static_cast<size_t>(file.gcount()) != buf.size()) return false;
        DecodeYCbCr420ToRgba(buf.data(), buf.data() + y_bytes, buf.data() + y_bytes + c_bytes, w, h, s.frame_rgba);
        const uint8_t* alpha = buf.data() + y_bytes + 2u * c_bytes;
        for (size_t i = 0; i < y_bytes; ++i) {
            s.frame_rgba[i * 4 + 3] = alpha[i];
        }
        return true;
    }
    if (std::memcmp(tag, "YRLE", 4) == 0) {
        uint8_t sz_buf[4] = {};
        file.read(reinterpret_cast<char*>(sz_buf), 4);
        if (file.gcount() != 4) return false;
        const uint32_t payload_sz = ReadLe32(sz_buf);
        if (payload_sz == 0 || payload_sz > 16u * 1024u * 1024u) return false;
        std::vector<uint8_t> comp(payload_sz);
        file.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(payload_sz));
        if (static_cast<size_t>(file.gcount()) != payload_sz) return false;
        const size_t need = y_bytes + 2u * c_bytes;
        std::vector<uint8_t> raw;
        raw.reserve(need);
        for (size_t p = 0; p < comp.size() && raw.size() < need;) {
            const uint8_t ctrl = comp[p++];
            if (ctrl & 0x80u) {
                const size_t run = static_cast<size_t>(ctrl & 0x7Fu) + 1u;
                if (p >= comp.size()) return false;
                const uint8_t val = comp[p++];
                for (size_t k = 0; k < run && raw.size() < need; ++k) raw.push_back(val);
            } else {
                const size_t lit = static_cast<size_t>(ctrl) + 1u;
                if (p + lit > comp.size()) return false;
                for (size_t k = 0; k < lit && raw.size() < need; ++k) raw.push_back(comp[p++]);
            }
        }
        if (raw.size() != need) return false;
        DecodeYCbCr420ToRgba(raw.data(), raw.data() + y_bytes, raw.data() + y_bytes + c_bytes, w, h, s.frame_rgba);
        return true;
    }
    if (std::memcmp(tag, "RGBA", 4) == 0) {
        const size_t rgba_bytes = static_cast<size_t>(w) * h * 4ull;
        s.frame_rgba.resize(rgba_bytes);
        file.read(reinterpret_cast<char*>(s.frame_rgba.data()), static_cast<std::streamsize>(rgba_bytes));
        return static_cast<size_t>(file.gcount()) == rgba_bytes;
    }
    return false;
}

void SynthesizeFrame(BinkStreamState& s) {
    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    s.frame_rgba.resize(static_cast<size_t>(w) * h * 4ull);
    const uint32_t f = s.pub.FrameNum;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4ull;
            s.frame_rgba[idx + 0] = static_cast<uint8_t>((x * 4u + f * 17u) & 0xFFu);
            s.frame_rgba[idx + 1] = static_cast<uint8_t>((y * 4u + f * 9u) & 0xFFu);
            s.frame_rgba[idx + 2] = static_cast<uint8_t>(((x ^ y) + f * 23u) & 0xFFu);
            s.frame_rgba[idx + 3] = 255u;
        }
    }
}

}  // namespace

extern "C" {

BINK* BinkOpen(const char* name, uint32_t flags) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!name || name[0] == '\0') {
        g_last_error = "BinkOpen: empty filename";
        return nullptr;
    }

    auto state = std::make_unique<BinkStreamState>();
    state->path = name;
    state->pub.Width = 320;
    state->pub.Height = 180;
    state->pub.Frames = 60;
    state->pub.FrameNum = 1;
    state->pub.LastFrameNum = 0;
    state->pub.FrameRate = 30;
    state->pub.FrameRateDiv = 1;
    state->pub.OpenFlags = flags;
    state->pub.Paused = 0;
    state->pub.SoundOn = 1;
    state->pub.Volume = 32768;

    // Parse real BIK2 / KB2 / BIKi header if a file exists on disk
    std::ifstream file(name, std::ios::binary);
    if (file.is_open()) {
        uint8_t hdr[44] = {};
        file.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        if (file.gcount() >= 40) {
            const bool is_bink1 = (hdr[0] == 'B' && hdr[1] == 'I' && hdr[2] == 'K');
            const bool is_bink2 = (hdr[0] == 'K' && hdr[1] == 'B' && hdr[2] == '2');
            if (is_bink1 || is_bink2) {
                const uint32_t frames = ReadLe32(hdr + 8);
                const uint32_t width = ReadLe32(hdr + 20);
                const uint32_t height = ReadLe32(hdr + 24);
                const uint32_t fps = ReadLe32(hdr + 28);
                const uint32_t fps_div = ReadLe32(hdr + 32);
                if (width > 0 && width <= 7680 && height > 0 && height <= 4320) {
                    state->pub.Width = width;
                    state->pub.Height = height;
                }
                if (frames > 0 && frames <= 1000000) {
                    state->pub.Frames = frames;
                }
                if (fps > 0 && fps_div > 0) {
                    state->pub.FrameRate = fps;
                    state->pub.FrameRateDiv = fps_div;
                }
                // Parse Bink frame offset table (Frames + 1 entries, bit 0 = keyframe).
                if (state->pub.Frames > 0 && state->pub.Frames <= 65536u) {
                    std::vector<uint32_t> table(state->pub.Frames + 1u);
                    file.seekg(44);
                    file.read(reinterpret_cast<char*>(table.data()),
                              static_cast<std::streamsize>(table.size() * sizeof(uint32_t)));
                    if (static_cast<size_t>(file.gcount()) == table.size() * sizeof(uint32_t)) {
                        state->frame_offsets = std::move(table);
                        state->has_file_frames = true;
                    }
                }
            }
        }
    }

    state->pub.InternalId = g_next_id++;
    SynthesizeFrame(*state);
    BINK* ret = &state->pub;
    g_streams[state->pub.InternalId] = std::move(state);
    g_last_error.clear();
    return ret;
}

void BinkClose(BINK* bnk) {
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_streams.erase(bnk->InternalId);
}

int32_t BinkDoFrame(BINK* bnk) {
    if (!bnk) return -1;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return -1;
    auto& s = *it->second;
    if (!s.pub.Paused) {
        if (!TryDecodeFileFrame(s)) {
            SynthesizeFrame(s);
        }
        s.pub.LastFrameNum = s.pub.FrameNum;
        ++s.played_frames;
    }
    return 0;  // 0 = frame decoded (no skip)
}

void BinkNextFrame(BINK* bnk) {
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return;
    auto& s = *it->second;
    if (!s.pub.Paused) {
        s.pub.FrameNum = (s.pub.FrameNum % std::max(1u, s.pub.Frames)) + 1u;
    }
}

int32_t BinkWait(BINK* bnk) {
    if (!bnk) return 0;
    return bnk->Paused ? 1 : 0;  // 0 = ready for next frame immediately
}

int32_t BinkCopyToBuffer(
    BINK* bnk,
    void* dest,
    int32_t dest_pitch,
    uint32_t dest_height,
    uint32_t dest_x,
    uint32_t dest_y,
    uint32_t flags) {
    if (!bnk || !dest || dest_pitch <= 0 || dest_height == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return -1;
    const auto& s = *it->second;

    const uint32_t fmt = flags & 0x0Fu;
    const bool is_bgra = (fmt == BINKSURFACE32BGRA);
    const uint32_t copy_h = std::min(s.pub.Height, dest_height > dest_y ? dest_height - dest_y : 0u);
    auto* dst_base = static_cast<uint8_t*>(dest);

    for (uint32_t y = 0; y < copy_h; ++y) {
        uint8_t* dst_row = dst_base + static_cast<size_t>(dest_y + y) * static_cast<size_t>(dest_pitch) +
                           static_cast<size_t>(dest_x) * 4ull;
        const uint8_t* src_row = s.frame_rgba.data() + static_cast<size_t>(y) * s.pub.Width * 4ull;
        if (!is_bgra) {
            std::memcpy(dst_row, src_row, static_cast<size_t>(s.pub.Width) * 4ull);
        } else {
            for (uint32_t x = 0; x < s.pub.Width; ++x) {
                dst_row[x * 4 + 0] = src_row[x * 4 + 2];
                dst_row[x * 4 + 1] = src_row[x * 4 + 1];
                dst_row[x * 4 + 2] = src_row[x * 4 + 0];
                dst_row[x * 4 + 3] = src_row[x * 4 + 3];
            }
        }
    }
    return 0;
}

int32_t BinkPause(BINK* bnk, int32_t pause) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    it->second->pub.Paused = pause ? 1u : 0u;
    return static_cast<int32_t>(it->second->pub.Paused);
}

void BinkGoto(BINK* bnk, uint32_t frame, int32_t flags) {
    (void)flags;
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return;
    auto& s = *it->second;
    const uint32_t clamped = std::clamp(frame, 1u, std::max(1u, s.pub.Frames));
    s.pub.FrameNum = clamped;
    SynthesizeFrame(s);
}

void BinkSetSoundOnOff(BINK* bnk, int32_t onoff) {
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it != g_streams.end()) {
        it->second->pub.SoundOn = onoff ? 1u : 0u;
    }
}

void BinkSetVolume(BINK* bnk, uint32_t track_id, int32_t volume) {
    (void)track_id;
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it != g_streams.end()) {
        it->second->pub.Volume = std::clamp(volume, 0, 65536);
    }
}

void BinkGetSummary(BINK* bnk, BINKSUMMARY* sum) {
    if (!bnk || !sum) return;
    std::memset(sum, 0, sizeof(*sum));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return;
    const auto& s = *it->second;
    sum->Width = s.pub.Width;
    sum->Height = s.pub.Height;
    sum->FileFrameRate = s.pub.FrameRate;
    sum->FileFrameRateDiv = s.pub.FrameRateDiv;
    sum->FrameRate = s.pub.FrameRate;
    sum->FrameRateDiv = s.pub.FrameRateDiv;
    sum->TotalFrames = s.pub.Frames;
    sum->TotalPlayedFrames = s.played_frames;
    sum->TotalTime = (s.pub.Frames * 1000u * std::max(1u, s.pub.FrameRateDiv)) /
                     std::max(1u, s.pub.FrameRate);
}

const char* BinkGetError(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_last_error.c_str();
}

}  // extern "C"

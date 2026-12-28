#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>
#include "dr_mp3.h"

namespace fm {

struct Mp3Window {
    uint64_t start = 0;
    std::vector<int16_t> pcm;
    uint64_t end() const { return start + pcm.size() / 2; }
};

class Mp3Reader {
public:
    ~Mp3Reader() { close(); }

    // Only the decode worker calls this. The game's audio callback reads prepared samples.
    bool read(const std::filesystem::path& path, uint64_t offset, size_t frames, int16_t* output)
    {
        if (path != source_) {
            close();
            source_ = path;
            opened_ = drmp3_init_file_w(&decoder_, source_.c_str(), nullptr) != 0;
        }
        if (!opened_ || !decoder_.sampleRate || decoder_.channels < 1 || decoder_.channels > 2)
            return false;

        const auto rate = decoder_.sampleRate;
        const auto first = offset * rate / 48000;
        const auto last = (offset + frames - 1) * rate / 48000;
        const auto needed = static_cast<size_t>(last - first + 2);
        // Keep the already decoded part of consecutive or overlapping windows.
        if (first < cache_start_ || first > cache_start_ + cache_frames_) {
            cache_frames_ = 0;
            if (!drmp3_seek_to_pcm_frame(&decoder_, first)) return false;
            cache_start_ = first;
        }
        const auto skip = static_cast<size_t>(first - cache_start_);
        if (skip) {
            const auto used = cache_frames_ - skip;
            std::move(cache_.begin() + skip * decoder_.channels,
                      cache_.begin() + cache_frames_ * decoder_.channels, cache_.begin());
            cache_frames_ = used;
            cache_start_ = first;
        }
        cache_.resize((std::max)(needed, cache_frames_) * decoder_.channels);
        if (cache_frames_ < needed) {
            cache_frames_ += static_cast<size_t>(drmp3_read_pcm_frames_s16(
                &decoder_, needed - cache_frames_, cache_.data() + cache_frames_ * decoder_.channels));
        }
        if (!cache_frames_) return false;
        for (size_t i = 0; i < frames; ++i) {
            const uint64_t sample = (offset + i) * rate;
            const auto index = static_cast<size_t>(sample / 48000 - first);
            if (index >= cache_frames_) break;
            const auto next = (std::min)(index + 1, cache_frames_ - 1);
            const auto frac = static_cast<int32_t>(sample % 48000);
            for (size_t ch = 0; ch < 2; ++ch) {
                const auto channel = decoder_.channels == 1 ? 0 : ch;
                const int32_t left = cache_[index * decoder_.channels + channel];
                const int32_t right = cache_[next * decoder_.channels + channel];
                output[i * 2 + ch] = static_cast<int16_t>(
                    (int64_t(left) * (48000 - frac) + int64_t(right) * frac) / 48000);
            }
        }
        return true;
    }

private:
    void close()
    {
        if (opened_) drmp3_uninit(&decoder_);
        opened_ = false;
        cache_start_ = 0;
        cache_frames_ = 0;
        cache_.clear();
    }

    std::filesystem::path source_;
    drmp3 decoder_{};
    bool opened_ = false;
    uint64_t cache_start_ = 0;
    size_t cache_frames_ = 0;
    std::vector<int16_t> cache_;
};

} // namespace fm

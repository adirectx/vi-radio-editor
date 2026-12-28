#pragma once

#include <windows.h>
#include <charconv>
#include <sstream>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include "live_mp3.hpp"
#include <algorithm>
#include <array>
#include <numeric>
#include <random>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <cmath>
#include <fstream>
#include <unordered_map>

namespace fm {

// The editor may replace the whole profile directory while a read is in flight.
inline bool read_live_profile_text(const std::filesystem::path& path, size_t maximum, std::string& text)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const auto close = [](void* handle) { CloseHandle(handle); };
    const std::unique_ptr<void, decltype(close)> guard(file, close);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        static_cast<uint64_t>(size.QuadPart) > maximum) return false;
    const auto length = static_cast<DWORD>(size.QuadPart);
    text.resize(length);
    DWORD received = 0;
    return ReadFile(file, text.data(), length, &received, nullptr) && received == length;
}

struct BroadcastTrack {
    uint64_t end_frame;
    std::string title;
    std::string artist;
    std::filesystem::path source;
    float level=1.f;
    bool operator==(const BroadcastTrack&) const = default;
};
// Profile loading only. No file lookups, allocations or meter work in the decoder.
inline void read_levels(const std::filesystem::path& manifest, std::vector<BroadcastTrack>& tracks){
    auto dir=manifest.parent_path().parent_path();
    auto ini=dir/L"radio-levels.ini";
    if(!GetPrivateProfileIntW(L"Music",L"Normalize",0,ini.c_str()))return;
    int target=std::clamp(int(GetPrivateProfileIntW(L"Music",L"TargetLUFS",-16,ini.c_str())),-24,-10);
    int trim=std::clamp(int(GetPrivateProfileIntW(L"StationTrimDB",manifest.stem().c_str(),0,ini.c_str())),-12,6);
    std::ifstream in(dir/L"loudness.tsv",std::ios::binary);
    if(!in)return;
    std::unordered_multimap<std::string,BroadcastTrack*> wanted;
    for(auto& t:tracks){
        auto u=t.source.u8string();
        wanted.emplace(std::string((const char*)u.data(),u.size()),&t);
    }
    std::string line;
    while(getline(in,line)){
        if(!line.empty()&&line.back()=='\r')line.pop_back();
        auto off=line.find_last_of('\t');
        if(off==std::string::npos)continue;
        auto range=wanted.equal_range(line.substr(off+1));
        if(range.first==range.second)continue;
        uint64_t size,stamp;
        double integrated,peak;
        std::istringstream parser(line.substr(0,off));
        parser.imbue(std::locale::classic());
        if(!(parser>>size>>stamp>>integrated>>peak)||!std::isfinite(integrated)||!std::isfinite(peak)
           ||integrated<-65||integrated>10||peak < -90||peak>20)continue;
        for(auto it=range.first;it!=range.second;++it){
            auto t=it->second;
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if(!GetFileAttributesExW(t->source.c_str(),GetFileExInfoStandard,&a))continue;
            if(size!=((uint64_t(a.nFileSizeHigh)<<32)|a.nFileSizeLow)||
               stamp!=((uint64_t(a.ftLastWriteTime.dwHighDateTime)<<32)|a.ftLastWriteTime.dwLowDateTime))continue;
            double db=std::min({0.,target+trim-integrated,-1.-peak});
            t->level=float(std::pow(10.,db/20.));
        }
    }
}

class Broadcast {
public:
    ~Broadcast()
    {
        if (mapped_pcm_) UnmapViewOfFile(mapped_pcm_);
    }

    bool load(const std::wstring& path, uint32_t seed)
    {
        constexpr uint64_t header_size = 16384;
        constexpr uint64_t frame_size = 2 * sizeof(int16_t);
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        const bool valid_size = GetFileSizeEx(file, &size) && size.QuadPart > header_size &&
                                (size.QuadPart - header_size) % frame_size == 0;
        const HANDLE mapping = valid_size ? CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
        CloseHandle(file);
        if (!mapping) return false;
        const auto* base = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
        CloseHandle(mapping);
        if (!base) return false;

        const uint64_t frames = (size.QuadPart - header_size) / frame_size;
        std::vector<BroadcastTrack> tracks;
        if (!read_index(base, header_size, frames, name_, tracks)) {
            UnmapViewOfFile(base);
            return false;
        }
        tracks_ = std::move(tracks);
        mapped_pcm_ = base;
        data_ = reinterpret_cast<const int16_t*>(base + header_size);
        frames_ = frames;
        start_clock(seed);
        return true;
    }

private:
    void start_clock(uint32_t seed)
    {
        shuffle(seed);
        // Anchor the station to UTC once, then use a monotonic clock while the process runs.
        FILETIME utc{};
        GetSystemTimePreciseAsFileTime(&utc);
        ULARGE_INTEGER time{};
        time.LowPart = utc.dwLowDateTime;
        time.HighPart = utc.dwHighDateTime;
        constexpr uint64_t unix_epoch = 116444736000000000ull;
        const uint64_t since_epoch_ms = (time.QuadPart - unix_epoch) / 10000;
        anchor_frame_ = since_epoch_ms * frames_per_ms;
        anchor_tick_ms_ = GetTickCount64();
    }

public:
    bool load_mp3(const std::filesystem::path& manifest, uint32_t seed)
    {
        std::string contents;
        if (!read_live_profile_text(manifest, 256 * 1024 * 1024, contents)) return false;
        std::istringstream input(std::move(contents));
        std::string line, name;
        if (!getline(input, line) || strip_cr(line) != "VI-MP3-1" ||
            !getline(input, name) || strip_cr(name).empty() || name.size() > 1023) return false;
        uint64_t frames = 0;
        std::vector<BroadcastTrack> tracks;
        while (getline(input, line)) {
            strip_cr(line);
            const auto time = line.find('\t');
            const auto artist = time == line.npos ? line.npos : line.find('\t', time + 1);
            const auto title = artist == line.npos ? line.npos : line.find('\t', artist + 1);
            if (title == line.npos || tracks.size() >= 4096) return false;
            uint64_t length = 0;
            const auto parsed = std::from_chars(line.data(), line.data() + time, length);
            if (parsed.ec != std::errc{} || parsed.ptr != line.data() + time || !length || length > 48000ull * 86400)
                return false;
            auto source = std::filesystem::u8path(line.substr(title + 1));
            if (!source.is_absolute()) source = manifest.parent_path() / source;
            if (line.size() == title + 1) return false;
            frames += length;
            tracks.push_back({frames, line.substr(artist + 1, title - artist - 1),
                line.substr(time + 1, artist - time - 1), std::move(source)});
            if (tracks.back().title.empty()) return false;
        }
        if (tracks.empty()) return false;
        name_ = std::move(name);
        if (input.bad()) return false;
        read_levels(manifest,tracks);
        tracks_ = std::move(tracks);
        frames_ = frames;
        mp3_ = true;
        start_clock(seed);
        return true;
    }

    bool is_mp3() const { return mp3_; }
    bool same_playlist(const Broadcast& old) const
    {
        return mp3_ && old.mp3_ && name_ == old.name_ && tracks_ == old.tracks_;
    }

    // Keep the remaining order from the current round, then play the new files.
    // After that, use this playlist's normal deterministic shuffle.
    void continue_from(const Broadcast& old, uint64_t previous_frame, uint64_t cutover)
    {
        anchor_frame_ = old.anchor_frame_;
        anchor_tick_ms_ = old.anchor_tick_ms_;
        schedule_start_ = cutover;
        const auto [order, local] = old.order_at(previous_frame);
        const auto current = next_item(*order, local);
        continuation_.clear();
        std::unordered_map<std::filesystem::path, std::vector<uint32_t>> by_source;
        for (auto index = count(); index > 0; --index)
            by_source[track(index - 1).source].push_back(index - 1);
        std::vector<uint32_t> remap(old.count(), UINT32_MAX);
        std::vector<bool> used(count());
        for (uint32_t i = 0; i < old.count(); ++i) {
            const auto group = by_source.find(old.track(i).source);
            if (group == by_source.end() || group->second.empty()) continue;
            const auto index = group->second.back();
            group->second.pop_back();
            remap[i] = index;
            used[index] = true;
        }
        for (auto item = current + 1; item != order->end(); ++item)
            if (const auto mapped = remap[item->track]; mapped != UINT32_MAX) append_continuation(mapped);
        for (uint32_t i = 0; i < count(); ++i)
            if (!used[i]) append_continuation(i);
        const auto preceding = continuation_.empty() ? remap[current->track] : continuation_.back().track;
        auto& first = orders_.front();
        if (first.size() > 1 && first.front().track == preceding) {
            std::swap(first[0].track, first[1].track);
            first[0].end = length(first[0].track);
        }
    }

    void warm_up_at(uint64_t frame) { if (mp3_) requested_.store(frame); }
    void warm_up() { if (mp3_) requested_.store(position(GetTickCount64())); }

    std::shared_ptr<const Mp3Window> mp3_window(uint64_t frame, uint32_t length) const
    {
        requested_.store(frame, std::memory_order_relaxed);
        auto current = window_.load();
        if (current && frame >= current->start && frame + length <= current->end()) return current;
        return {};
    }

    void update_mp3()
    {
        if (!mp3_) return;
        std::unique_lock lock(decode_mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return;
        const auto frame = requested_.load(std::memory_order_relaxed);
        if (!frame || frame == last_request_) return;
        last_request_ = frame;
        auto previous = window_.load();
        if (previous && frame >= previous->start && frame + 3 * 48000 < previous->end()) return;
        // Put some history at the start so the current window can be consumed during publication.
        constexpr uint64_t history = 2 * 48000;
        const auto start = (std::max)(schedule_start_, frame > history ? frame - history : 0);
        auto next = std::make_shared<Mp3Window>();
        next->start = start;
        next->pcm.resize(8 * 48000 * 2);
        size_t written = 0;
        while (written < next->pcm.size() / 2) {
            const auto part = locate(start + written);
            const auto count = static_cast<size_t>((std::min)(part.remaining, next->pcm.size() / 2 - written));
            const auto begin = part.track ? track(part.track - 1).end_frame : 0;
            reader_.read(track(part.track).source, part.source_frame - begin, count, next->pcm.data() + written * 2);
            written += count;
        }
        window_.store(std::move(next));
    }

    uint64_t position(uint64_t tick_ms) const
    {
        return anchor_frame_ + (tick_ms - anchor_tick_ms_) * frames_per_ms;
    }

    struct Segment {
        uint32_t track;
        uint64_t source_frame;
        uint64_t remaining;
    };

    Segment locate(uint64_t frame) const
    {
        const auto [order, local] = order_at(frame);
        const auto item = next_item(*order, local);
        const uint64_t begin = item == order->begin() ? 0 : (item - 1)->end;
        const uint64_t source = item->track ? tracks_[item->track - 1].end_frame : 0;
        return {item->track, source + local - begin, item->end - local};
    }

    uint64_t schedule_start() const { return schedule_start_; }
    const std::string& name() const { return name_; }
    const BroadcastTrack& track(uint32_t index) const { return tracks_[index]; }
    const int16_t* samples() const { return data_; }
    uint64_t frames() const { return frames_; }
    uint32_t count() const { return static_cast<uint32_t>(tracks_.size()); }

    static constexpr uint64_t frames_per_ms = 48;

private:
    static const std::string& strip_cr(std::string& line)
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return line;
    }

    struct ScheduledTrack { uint64_t end; uint32_t track; };
    using Order = std::vector<ScheduledTrack>;

    std::pair<const Order*, uint64_t> order_at(uint64_t frame) const
    {
        const auto elapsed = frame >= schedule_start_ ? frame - schedule_start_ : 0;
        if (!continuation_.empty() && elapsed < continuation_.back().end)
            return {&continuation_, elapsed};
        const auto regular = elapsed - (continuation_.empty() ? 0 : continuation_.back().end);
        return {&orders_[(regular / frames_) % orders_.size()], regular % frames_};
    }

    static Order::const_iterator next_item(const Order& order, uint64_t local)
    {
        return std::upper_bound(order.begin(), order.end(), local,
            [](uint64_t position, const ScheduledTrack& item) { return position < item.end; });
    }

    uint64_t length(uint32_t index) const
    {
        return tracks_[index].end_frame - (index ? tracks_[index - 1].end_frame : 0);
    }

    void append_continuation(uint32_t index)
    {
        const auto end = continuation_.empty() ? 0 : continuation_.back().end;
        continuation_.push_back({end + length(index), index});
    }

    // Build a cyclic schedule once per profile. No RNG or artist work in the decoder.
    void shuffle(uint32_t seed)
    {
        const size_t n=tracks_.size(), rounds=orders_.size();
        if(!n)return;
        std::mt19937 rng(seed);
        std::vector<uint32_t> ids(n),artist(n);
        std::iota(ids.begin(),ids.end(),0);
        std::shuffle(ids.begin(),ids.end(),rng);
        std::unordered_map<std::string,uint32_t> names;
        std::vector<unsigned> freq(n);
        for(auto id:ids){
            std::string name=tracks_[id].artist;
            if(auto start=name.find_first_not_of(" \t");start!=name.npos){
                name.erase(0,start);
                name.erase(name.find_last_not_of(" \t")+1);
                // Fold case using an invariant locale, including Cyrillic.
                std::wstring wide(name.size(),0);
                int units=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name.data(),int(name.size()),wide.data(),int(wide.size()));
                wide.resize(units);
                std::wstring lower(wide.size(),0);
                if(units>0&&LCMapStringEx(LOCALE_NAME_INVARIANT,LCMAP_LOWERCASE,wide.data(),int(wide.size()),
                      lower.data(),int(lower.size()),nullptr,nullptr,0)>0)
                    name.assign(reinterpret_cast<const char*>(lower.data()),lower.size()*sizeof(wchar_t));
                artist[id]=names.try_emplace(name,id).first->second;
            }else artist[id]=id; // Missing credits do not imply one common artist.
            ++freq[artist[id]];
        }
        std::stable_sort(ids.begin(),ids.end(),[&](auto a,auto b){
            if(freq[artist[a]]!=freq[artist[b]])return freq[artist[a]]>freq[artist[b]];
            return artist[a]<artist[b];
        });
        // Place the busiest artists first. Reduce the gap for very unbalanced user lists.
        size_t gap=std::min<size_t>(4,n / *std::max_element(freq.begin(),freq.end()));
        std::vector<uint32_t> base(n);
        for(;;){
            size_t k=0;
            for(size_t col=0;col<gap;++col)
                for(size_t i=col;i<n;i+=gap)base[i]=ids[k++];
            bool ok=true;
            for(size_t i=0;i<n&&ok;++i)
                for(size_t d=1;d<gap;++d)
                    if(artist[base[i]]==artist[base[(i+d)%n]]){ok=false;break;}
            if(ok)break;
            --gap;
        }
        std::vector<uint32_t> slots(rounds*n),pos(rounds*n);
        for(size_t r=0;r<rounds;r++)
            for(size_t i=0;i<n;i++){
                slots[r*n+i]=base[i];
                pos[r*n+base[i]]=uint32_t(i);
            }
        // Keep at least 60% of a round between the starts of a track, even
        // across the wrap from the last permutation back to the first.
        const size_t minGap=(3*n+4)/5;
        auto fits=[&](size_t r,size_t i,uint32_t id){
            size_t prev=pos[((r+rounds-1)%rounds)*n+id];
            size_t next=pos[((r+1)%rounds)*n+id];
            if(n+i-prev<minGap||n+next-i<minGap)return false;
            for(size_t d=1;d<gap;d++){
                size_t at=r*n+i;
                if(artist[slots[(at+slots.size()-d)%slots.size()]]==artist[id]||
                   artist[slots[(at+d)%slots.size()]]==artist[id])return false;
            }
            return true;
        };
        std::uniform_int_distribution<size_t> pick(0,n-1);
        for(int pass=0;pass<4;++pass)for(size_t r=0;r<rounds;r++){
            for(size_t k=0;k<4*n;k++){
                size_t i=pick(rng),j=pick(rng);
                if(i==j)continue;
                auto& a=slots[r*n+i];auto& b=slots[r*n+j];
                std::swap(a,b);
                if(fits(r,i,a)&&fits(r,j,b)){
                    pos[r*n+a]=uint32_t(i);pos[r*n+b]=uint32_t(j);
                }else std::swap(a,b);
            }
        }
        for(size_t r=0;r<rounds;r++){
            auto& order=orders_[r];order.clear();order.reserve(n);
            uint64_t end=0;
            for(size_t i=0;i<n;i++){
                auto id=slots[r*n+i];
                end+=length(id);order.push_back({end,id});
            }
        }
    }
    template<class T>
    static bool read(const uint8_t*& cursor, const uint8_t* end, T& value)
    {
        if (end - cursor < sizeof(T)) return false;
        memcpy(&value, cursor, sizeof(T));
        cursor += sizeof(T);
        return true;
    }

    static bool read_index(const uint8_t* base, size_t header_size, uint64_t frames,
                           std::string& name, std::vector<BroadcastTrack>& tracks)
    {
        if (memcmp(base, "VIRADIO1", 8) != 0) return false;
        const uint8_t* cursor = base + 8;
        const uint8_t* end = base + header_size;
        uint32_t count = 0, name_bytes = 0;
        if (!read(cursor, end, count) || !read(cursor, end, name_bytes) ||
            !count || count > 256 || !name_bytes || name_bytes > 1023) return false;
        name.assign(reinterpret_cast<const char*>(cursor), name_bytes);
        cursor += name_bytes;
        uint64_t cumulative = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t length = 0;
            uint32_t title = 0, artist = 0;
            if (!read(cursor, end, length) || !read(cursor, end, title) || !read(cursor, end, artist) ||
                !length || length > frames - cumulative || !title || title > 1023 || artist > 1023 ||
                end - cursor < title + artist) return false;
            cumulative += length;
            tracks.push_back({cumulative,
                std::string(reinterpret_cast<const char*>(cursor), title),
                std::string(reinterpret_cast<const char*>(cursor + title), artist)});
            cursor += title + artist;
        }
        return cumulative == frames;
    }

    const uint8_t* mapped_pcm_ = nullptr;
    const int16_t* data_ = nullptr;
    uint64_t frames_ = 0;
    uint64_t anchor_frame_ = 0;
    uint64_t anchor_tick_ms_ = 0;
    uint64_t schedule_start_ = 0;
    bool mp3_ = false;
    std::mutex decode_mutex_;
    Mp3Reader reader_;
    mutable std::atomic<uint64_t> requested_{0};
    uint64_t last_request_ = 0;
    std::atomic<std::shared_ptr<const Mp3Window>> window_;
    std::string name_;
    std::vector<BroadcastTrack> tracks_;
    std::array<Order, 32> orders_;
    Order continuation_;
};

} // namespace fm

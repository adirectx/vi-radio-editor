// VI Radio 1.0.0, adapted for multi-station live radio by adirectx, 2026-12-28.
// SPDX-License-Identifier: GPL-3.0-or-later
// Upstream credits and separate component terms are in README.md.
// game_audio.cpp  --  see game_audio.hpp.
#include "car.hpp"
#include "game_audio.hpp"
#define DR_MP3_IMPLEMENTATION
#include "broadcast.hpp"
#include "wheel_probe.hpp"   // find_game_base

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <thread>
#include <chrono>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fm {
namespace {

#include "station_table.inc"   // generated from the research catalog: audio.rpf offset -> station, song, length

// GTA VI 1.0.2.1: where xapu.dll!XApuEnqueueCommand's address is kept in the game's import table.
constexpr uintptr_t kEnqueueIatRva = 0x6794158;
// ... and xapu.dll!XApuDequeueResult's. The decoded sound is changed when the game collects it here: a
// runner may decode on its own threads after XApuEnqueueCommand returns (vodka's LARP_AUDIO_ASYNC), and
// then only a result the game dequeues is sure to hold the decoded packet.
constexpr uintptr_t kDequeueIatRva = 0x6794148;
constexpr uint32_t kActivate = 1, kDeactivate = 2, kProcess = 3;
constexpr unsigned kRate = 48000;                  // the game's decode rate
constexpr size_t kRing = kRate * 4;                // 4 s of your music, stereo
constexpr uint64_t kLead = kRate * 35 / 100;       // a new stream starts this far behind the newest sample
constexpr uint64_t kTooOld = kRate * 2;            // a stream further behind than this jumps forward
constexpr float kSameLength = 0.2f;                // seconds
constexpr uint8_t kCustomSource = 1;               // Custom's songs come from radio_back_country

using EnqueueFn = HRESULT (*)(void* handle, const uint8_t* command, uint32_t* total);
using DequeueFn = HRESULT (*)(void* handle, uint8_t* result);

LogFn g_log = nullptr;
void** g_slot = nullptr;
std::atomic<EnqueueFn> g_next{nullptr};
void** g_dq_slot = nullptr;
std::atomic<DequeueFn> g_dq_next{nullptr};
std::atomic<bool> g_on{false};

// ---- fingerprints: crc32(previous packet) << 32 | crc32(packet) -> catalog item (1-based) ----
std::vector<std::pair<uint64_t, uint32_t>> g_index;
uint32_t g_crc[256];

void crc_init()
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crc[i] = c;
    }
}

uint32_t crc32(const uint8_t* p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = g_crc[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// The DJ's own recordings (dj-index.lsix, made from the game's audio files by make_dj_index.py):
// 1 = Back Country's DJ lines at the end of songs. (2 was taken for song intros, but that part of the
// game's files is its horn and car alarm bank; the list no longer contains it.)
std::vector<std::pair<uint64_t, uint32_t>> g_dj_index;

uint32_t index_find(const std::vector<std::pair<uint64_t, uint32_t>>& index, uint64_t key)
{
    auto it = std::lower_bound(index.begin(), index.end(), std::make_pair(key, 0u));
    return it != index.end() && it->first == key ? it->second : 0;
}
uint32_t index_find(uint64_t key) { return index_find(g_index, key); }

bool load_index(const std::wstring& path, std::vector<std::pair<uint64_t, uint32_t>>& g_index)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    static const char kMagic[8] = {'L', 'S', 'I', 'X', 1, 0, 0, 0};
    char hdr[12] = {};
    uint32_t n = 0;
    bool ok = fread(hdr, 1, 12, f) == 12 && memcmp(hdr, kMagic, 8) == 0;
    if (ok) {
        memcpy(&n, hdr + 8, 4);
        std::vector<uint8_t> raw((size_t)n * 12);
        ok = n > 0 && fread(raw.data(), 1, raw.size(), f) == raw.size();
        if (ok) {
            g_index.resize(n);
            for (uint32_t i = 0; i < n; ++i) {
                memcpy(&g_index[i].first, &raw[(size_t)i * 12], 8);
                memcpy(&g_index[i].second, &raw[(size_t)i * 12 + 8], 4);
            }
            if (!std::is_sorted(g_index.begin(), g_index.end())) std::sort(g_index.begin(), g_index.end());
        }
    }
    fclose(f);
    return ok;
}

// ---- song lengths ----
constexpr size_t kStations = sizeof(kStationHashes) / sizeof(kStationHashes[0]);
constexpr size_t kItems = sizeof(kCatalog) / sizeof(kCatalog[0]);
#include "broadcast_banks.inc"
static_assert(std::size(kRadioBankStations) == kItems && std::size(kRadioBankUsers) == kItems && kStations <= 32);
std::array<std::atomic<uint64_t>, kItems> g_bank_last_seen{};
std::array<std::atomic<uint64_t>, kStations> g_insert_heard{}, g_music_heard{};
std::atomic<int> g_focus_station{-1};
std::atomic<uint64_t> g_focus_ms{0};
constexpr std::array<unsigned,22> kWheelOrder{0,1,16,2,3,4,5,6,7,8,9,11,10,13,14,15,18,20,21,19,22,23};
std::atomic<float> g_custom_len{0.0f};
std::atomic<float> g_station_len[kStations];

std::atomic<unsigned long long> g_custom_song_ms{0};   // when Custom's current song started (tick time)
std::atomic<uint64_t> g_tuning{0};              // Custom is heard (your car or a speaker near you)
std::atomic<long long> g_dj_muted{0};

// Test builds: every packet that matches the DJ list goes to dj-matches.txt, so recordings that aren't the
// DJ (horn, siren, alarm) can be found and taken out of dj-index.lsix.
#ifndef GTA6CR_DJ_MATCH_LOG
#define GTA6CR_DJ_MATCH_LOG 0
#endif
FILE* g_match_file = nullptr;
long g_match_lines = 0;
constexpr long kMaxMatchLines = 200000;

void match_note(uint64_t stream_key, uint64_t key, uint32_t which, double into, const char* action)
{
    if (!g_match_file || g_match_lines >= kMaxMatchLines) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(g_match_file, "%02d:%02d:%02d.%03d stream=%016llx key=%016llx kind=%s into=%.1f len=%.1f custom=%d %s\n",
                 t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, (unsigned long long)stream_key,
                 (unsigned long long)key, which == 1 ? "end" : "intro", into, g_custom_len.load(),
                 (g_tuning.load() & 0xffu) ? 1 : 0, action);
    ++g_match_lines;
    std::fflush(g_match_file);   // matches are rare now; keep each one even if the game is closed abruptly
}

// 0: not Custom's song. 1: Custom's song. 2: Custom's song, but a real station plays the very same song
// right now (Custom shares Back Country's songs), so the stream could be either.
int is_custom_song(float len)
{
    const float c = g_custom_len.load();
    // The game's length for the playing song is a little under the catalog's (about 0.05-0.1 s).
    const float dc = std::fabs(c - len);
    if (len <= 0 || c <= 0 || dc > kSameLength) return 0;
    int result = 1;
    for (size_t i = 0; i < kStations; ++i) {
        const float v = g_station_len[i].load();
        if (v <= 0) continue;
        if (std::fabs(v - c) < 0.02f) result = 2;            // the same song as Custom's, on a real station
        else if (std::fabs(v - len) <= dc) return 0;         // another station's song of nearly the same length
    }
    return result;
}

// ---- your music: a ring of stereo float at 48 kHz ----
std::mutex g_ring_mu;
std::vector<float> g_ring(kRing * 2);
uint64_t g_written = 0;            // frames written so far
uint64_t g_flush_at = 0;           // frame where the newest song / skip starts
unsigned g_in_rate = 0;
double g_in_pos = 1.0;             // resampler read position in g_work
std::vector<float> g_work;         // last 3 input frames, then the new ones (stereo)

// ---- decode streams ----
struct Stream {
    car::Stereo amp;
    car::Click click;
    bool have_prev = false;
    uint32_t prev_crc = 0;
    bool custom = false;
    uint64_t tuning = 0;
    unsigned broadcast_station = UINT32_MAX;
    uint64_t last_broadcast_packet_ms = 0;
    uint64_t cursor = 0;
    // Packets, matched and replaced ones (counters), the catalog item it plays, its channels.
    uint32_t packets = 0, matched = 0, replaced = 0, item = 0, ch = 0;
    bool dj = false;                 // silenced as Custom's DJ
    bool dj_noted = false;           // "left alone" logged once
    unsigned long long last_ms = 0;  // last packet
    bool ever_item = false;
};
std::mutex g_st_mu;
std::unordered_map<uint64_t, Stream> g_streams;   // key: connection handle ^ stream id
std::atomic<unsigned long long> g_last_heard{0};
std::atomic<long long> g_replaced{0}, g_missed{0};

uint64_t stream_key(void* h, uint32_t stream) { return (uint64_t)(uintptr_t)h * 0x9E3779B97F4A7C15ull ^ stream; }

bool seh_copy(void* dst, const void* src, size_t n)
{
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool seh_zero(void* dst, size_t n)
{
    __try { memset(dst, 0, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Writes `frames` of your music for this stream into the game's decoded buffer.
using BroadcastPtr = std::shared_ptr<Broadcast>;
std::array<std::atomic<BroadcastPtr>, kStations> g_broadcasts;
std::jthread g_profile_worker;
struct HeardCursor { uint64_t frame = 0, tick = 0; };
std::array<HeardCursor, kStations> g_player_cursor{}, g_world_cursor{};

std::filesystem::path station_manifest(const std::filesystem::path& directory, size_t station)
{
    return directory / (std::string(kStationNames[station]) + ".tsv");
}

struct ProfileVersion {
    std::filesystem::file_time_type modified;
    std::string nonce;
    bool operator==(const ProfileVersion&) const = default;
};

std::optional<ProfileVersion> profile_version(const std::filesystem::path& marker)
{
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(marker, error);
    if (error) return {};
    std::string contents;
    if (!read_live_profile_text(marker, 256, contents)) return {};
    std::istringstream marker_file(std::move(contents));
    std::string header, nonce;
    if (!std::getline(marker_file, header) || (header != "VI-LIVE-1" && header != "VI-LIVE-1\r"))
        return {};
    std::getline(marker_file, nonce);
    return ProfileVersion{modified, std::move(nonce)};
}

HeardCursor audible_cursor(size_t station, uint64_t now)
{
    const auto player = g_player_cursor[station];
    if ((g_tuning.load() & 0xffu) == station + 1 && player.tick && now - player.tick < 650)
        return player;
    const auto world = g_world_cursor[station];
    if (world.tick && now - world.tick < 650) return world;
    return {};
}
std::jthread g_decode_worker;
std::jthread g_player_decode_worker;
bool g_car_only = false;
std::atomic<uint32_t> g_playing_track{UINT32_MAX};
std::array<std::atomic<uint64_t>, kStations> g_world_packets{};
std::array<std::atomic<uint32_t>, kStations> g_world_track{};
std::array<std::atomic<uint64_t>, kStations> g_world_heard{};

bool fill(Stream& s, const Broadcast& broadcast, float* out, uint32_t frames, uint32_t ch,
          unsigned station, uint64_t tuning, uint64_t now_ms)
{
    if (!frames || frames > 4096) return false;
    float tmp[8192];
    const auto* samples = broadcast.samples();
    float target=1.f;
    if(tuning)target=car::gains[car::level.load()]*(strcmp(kStationNames[station],"radio_wwfm")==0?car::russian:1.f);
    if (s.broadcast_station != station || s.tuning != tuning || now_ms - s.last_broadcast_packet_ms > 500) {
        s.amp.reset(target);
        s.cursor = broadcast.position(now_ms);
        s.tuning = tuning;
        s.broadcast_station = station;
    }
    s.cursor = (std::max)(s.cursor, broadcast.schedule_start());
    const auto first_track = broadcast.locate(s.cursor).track;
    auto mp3 = broadcast.is_mp3() ? broadcast.mp3_window(s.cursor, frames) : nullptr;
    if (broadcast.is_mp3() && !mp3) {
        // Keep the stream position through a brief miss. The normal gap check resyncs long interruptions.
        seh_zero(out, size_t(frames) * ch * sizeof(float));
        return false;
    }
    if(tuning)s.click.start(now_ms);else s.click.cursor=car::samples;
    s.last_broadcast_packet_ms = now_ms;
    for (uint32_t i = 0; i < frames;) {
        const auto span = broadcast.locate(s.cursor);
        const auto length = static_cast<uint32_t>((std::min)(span.remaining, uint64_t(frames - i)));
        const auto* source = mp3 ? mp3->pcm.data() + 2 * (s.cursor - mp3->start) : samples + 2 * span.source_frame;
        const float scale = broadcast.track(span.track).level / 32768.0f;
        for (uint32_t j = 0; j < length; ++j, ++i) {
            float left = *source++ * scale;
            float right = *source++ * scale;
            if(tuning){s.amp.apply(left,right,target);s.click.mix(left,right);}
            if (ch == 2) { tmp[i * 2] = left; tmp[i * 2 + 1] = right; }
            else tmp[i] = 0.5f * (left + right);
        }
        s.cursor += length;
    }
    if (!seh_copy(out, tmp, (size_t)frames * ch * sizeof(float))) return false;
    g_music_heard[station].store(now_ms, std::memory_order_relaxed);
    if (tuning && g_tuning.load() == tuning) {
        g_playing_track = first_track;
        g_last_heard = now_ms;
        g_player_cursor[station] = {s.cursor, now_ms};
    } else if (!tuning) {
        g_world_track[station].store(first_track, std::memory_order_relaxed);
        g_world_heard[station].store(now_ms, std::memory_order_release);
        g_world_cursor[station] = {s.cursor, now_ms};
    }
    return true;
}

// A PROCESS command whose decoded sound is changed when the game dequeues its result.
struct Pending {
    uint64_t key = 0;        // stream_key(handle, stream)
    uint32_t stream = 0, sequence = 0;
    uint32_t item = 0;
    bool dj = false;
    uintptr_t out = 0;
    uint32_t frames = 0, out_len = 0;
};
std::unordered_map<void*, std::deque<Pending>> g_pending;   // by connection handle, in enqueue order
constexpr size_t kMaxPending = 1024;                        // per connection; older ones are dropped
std::atomic<long long> g_unmatched{0};

// Fingerprints one packet (the packet is the game's input, readable before it is decoded) and decides
// what happens to its decoded sound. Called with g_st_mu held.
void analyse(Stream& s, uint64_t skey, const uint8_t* c, uint32_t frames, uint32_t in_len, uintptr_t in_ptr, uint32_t out_len)
{
    uint8_t pkt[4096];
    if (in_ptr && in_len >= 24 && in_len <= sizeof pkt && seh_copy(pkt, (const void*)in_ptr, in_len)) {
        const uint32_t crc = crc32(pkt, in_len);
        if(in_len==160&&crc==car::markerKeys[5])car::markers[5].store(GetTickCount64(),std::memory_order_relaxed);
        if (s.have_prev) {
            if (const uint32_t item = index_find((uint64_t)s.prev_crc << 32 | crc); item >= 1 && item <= kItems) {
                const auto now = GetTickCount64();
                const auto& bank = kCatalog[item - 1];
                g_bank_last_seen[item - 1].store(now, std::memory_order_relaxed);
                s.custom = kRadioBankStations[item - 1] != 0;
                if (!s.custom && strcmp(bank.role, "non-song") == 0) {
                    const auto users = kRadioBankUsers[item - 1];
                    if (std::has_single_bit(users))
                        g_insert_heard[std::countr_zero(users)].store(now, std::memory_order_relaxed);
                    const auto focus = g_focus_station.load(std::memory_order_relaxed);
                    if (focus >= 0 && (users & (1u << focus)) &&
                        now - g_focus_ms.load(std::memory_order_acquire) < 750)
                        g_insert_heard[focus].store(now, std::memory_order_relaxed);
                }
                s.item = item;
                s.ever_item = true;
                ++s.matched;
            }
        }
        // Custom's DJ: one of the DJ's own recordings while Custom is near you. Nothing else can match:
        // dialogue, people and other stations are different recordings. (A real Back Country radio right
        // next to Custom loses its DJ lines too: they are the same recordings.)
        if (s.have_prev && !s.custom && !s.ever_item && !g_dj_index.empty()) {
            const uint64_t key = (uint64_t)s.prev_crc << 32 | crc;
            if (const uint32_t which = index_find(g_dj_index, key)) {
                const unsigned long long now = GetTickCount64();
                const unsigned long long song_ms = g_custom_song_ms.load();
                const double into = song_ms ? (now - song_ms) / 1000.0 : -1.0;
                static std::atomic<int> s_dj_logs{300};
                const char* action = s.dj ? "muted" : "left";
                if (!s.dj) {
                    // The DJ list holds only the DJ's own lines, so a match while Custom is near is the DJ.
                    // (A window around the song's start and end was tried: the song's start time isn't
                    // known well enough, and it let real DJ lines through.)
                    if ((g_tuning.load() & 0xffu)) {
                        s.dj = true;
                        action = "muted";
                        ++g_dj_muted;
                        if (g_log && s_dj_logs.fetch_sub(1) > 0)
                            g_log("game-sound: silenced Custom's DJ (%s), %.1f s into Custom's song",
                                  which == 1 ? "end-of-song line" : "song intro", into);
                    } else if (!s.dj_noted && g_log && s_dj_logs.fetch_sub(1) > 0) {
                        s.dj_noted = true;
                        g_log("game-sound: the DJ's recording plays but Custom isn't near you; left alone");
                    }
                }
                match_note(skey, key, which, into, action);
            }
        }
        s.prev_crc = crc;
        s.have_prev = true;
    } else {
        s.have_prev = false;
    }

    s.last_ms = GetTickCount64();
    ++s.packets;
    if (frames) s.ch = out_len / (4 * frames) >= 2 ? 2 : 1;
}

// Changes one decoded packet: silence for the DJ, your music for Custom's song. Called with g_st_mu held.
void apply(const Pending& p)
{
    if (!p.out || !p.frames) return;
    Stream& s = g_streams[p.key];
    if (p.dj) {
        const uint32_t ch = s.ch ? s.ch : 1;
        seh_zero(reinterpret_cast<void*>(p.out), (std::min)(p.out_len, p.frames * 4u * ch));
    }
    if (!p.item) return;
    const auto tuning = g_tuning.load();
    const auto selected = static_cast<unsigned>(tuning & 0xffu);
    const auto station_mask = kRadioBankStations[p.item - 1];
    const bool player_match = selected && (station_mask & (1u << (selected - 1)));
    // A uniquely owned music bank identifies a world radio without using the player's tuning.
    if (!player_match && (g_car_only || !std::has_single_bit(station_mask))) return;
    const auto station = player_match ? selected - 1 : std::countr_zero(station_mask);
    const auto broadcast = g_broadcasts[station].load();
    if (!broadcast) return;
    const uint32_t ch = p.out_len / (4 * p.frames) >= 2 ? 2 : 1;
    const uint32_t n = (std::min)(p.frames, p.out_len / (4 * ch));
    if (!fill(s, *broadcast, reinterpret_cast<float*>(p.out), n, ch, station,
              player_match ? tuning : 0, GetTickCount64())) {
        if (player_match) ++g_missed;
        return;
    }
    ++s.replaced;
    ++g_replaced;
    if (!player_match) ++g_world_packets[station];
}

HRESULT hooked_enqueue(void* h, const uint8_t* cmd, uint32_t* total)
{
    const EnqueueFn next = g_next.load();
    uint8_t c[64];
    if (!g_on.load() || !cmd || !seh_copy(c, cmd, sizeof c)) return next(h, cmd, total);
    uint32_t kind, stream, sequence;
    memcpy(&kind, c, 4);
    memcpy(&stream, c + 4, 4);
    memcpy(&sequence, c + 8, 4);
    if (kind != kActivate && kind != kDeactivate && kind != kProcess) return next(h, cmd, total);

    const uint64_t key = stream_key(h, stream);
    if (kind != kProcess) {
        const HRESULT hr = next(h, cmd, total);
        std::lock_guard<std::mutex> lk(g_st_mu);
        g_streams[key] = Stream{};
        return hr;
    }

    // Process: { id[24], pitch_ramp, target_pitch, first_frame, frame_count, input_length, input*, output_length, output* }
    uint32_t frames, in_len, out_len;
    uintptr_t in_ptr, out_ptr;
    memcpy(&frames, c + 36, 4);
    memcpy(&in_len, c + 40, 4);
    memcpy(&in_ptr, c + 44, 8);
    memcpy(&out_len, c + 52, 4);
    memcpy(&out_ptr, c + 56, 8);

    // Decide before the packet is queued: a runner that decodes on its own threads may hand the result
    // to the game (on another thread) before XApuEnqueueCommand even returns.
    bool queued = false;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        Stream& s = g_streams[key];
        analyse(s, key, c, frames, in_len, in_ptr, out_len);
        if ((s.custom || s.dj) && out_ptr && frames) {
            auto& q = g_pending[h];
            if (q.size() >= kMaxPending) q.pop_front();
            q.push_back(Pending{key, stream, sequence, s.custom ? s.item : 0, s.dj, out_ptr, frames, out_len});
            queued = true;
        }
    }
    const HRESULT hr = next(h, cmd, total);
    if (FAILED(hr) && queued) {
        // Not queued after all (queue full, bad stream): its sound never comes.
        std::lock_guard<std::mutex> lk(g_st_mu);
        auto& q = g_pending[h];
        for (auto it = q.end(); it != q.begin();) {
            --it;
            if (it->key == key && it->sequence == sequence && it->out == out_ptr) { q.erase(it); break; }
        }
    }
    return hr;
}

// XApuDequeueResult: the game collects one finished command. Its result starts with the command's id
// { kind, stream, sequence, options, context }; the decoded sound is in the game's buffer by now.
HRESULT hooked_dequeue(void* h, uint8_t* result)
{
    const DequeueFn next = g_dq_next.load();
    const HRESULT hr = next(h, result);
    if (hr != S_OK || !result || !g_on.load()) return hr;
    uint8_t id[12];
    if (!seh_copy(id, result, sizeof id)) return hr;
    uint32_t kind, stream, sequence;
    memcpy(&kind, id, 4);
    memcpy(&stream, id + 4, 4);
    memcpy(&sequence, id + 8, 4);
    if (kind != kProcess) return hr;

    std::lock_guard<std::mutex> lk(g_st_mu);
    auto pit = g_pending.find(h);
    if (pit == g_pending.end() || pit->second.empty()) return hr;
    auto& q = pit->second;
    // Results come in the order commands were queued; match the stream and its command's number.
    auto found = q.end();
    for (auto it = q.begin(); it != q.end(); ++it)
        if (it->stream == stream && it->sequence == sequence) { found = it; break; }
    if (found == q.end()) {
        ++g_unmatched;
        return hr;
    }
    apply(*found);
    q.erase(found);
    return hr;
}

bool readable(const void* p, size_t n, bool exec)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    if (exec && !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

bool patch(void** slot, void* fn, void** old)
{
    DWORD prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) return false;
    *old = InterlockedExchangePointer(slot, fn);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), prot, &ignored);
    return true;
}

} // namespace

bool game_audio_load_broadcast(size_t station, const std::wstring& directory, const std::wstring& live)
{
    auto broadcast = std::make_shared<Broadcast>();
    const auto manifest = station_manifest(live, station);
    bool loaded = false;
    if (std::filesystem::exists(manifest))
        loaded = broadcast->load_mp3(manifest, kStationHashes[station]);
    else if (!std::filesystem::exists(std::filesystem::path(live) / L"profile")) {
        const std::string name(kStationNames[station]);
        const std::wstring filename(name.begin(), name.end());
        loaded = broadcast->load(directory + L"/" + filename + L".pcm", kStationHashes[station]);
    }
    if (loaded) g_broadcasts[station].store(std::move(broadcast));
    return loaded;
}

namespace {
struct PendingBroadcast {
    BroadcastPtr next;
    uint64_t boundary = 0;
    bool changed = false;
};

void watch_profile(std::stop_token stop, const std::filesystem::path& directory, LogFn log)
{
    using namespace std::chrono_literals;
    const auto marker = directory / L"profile";
    std::optional<ProfileVersion> observed;
    std::array<PendingBroadcast, kStations> pending{};
    uint64_t last_poll = 0;
    while (!stop.stop_requested()) {
        const auto now = GetTickCount64();
        if (!last_poll || now - last_poll >= 550) {
            last_poll = now;
            const auto version = profile_version(marker);
            if (version && version != observed) {
                try {
                    std::array<PendingBroadcast, kStations> staged{};
                    bool valid = true;
                    for (size_t i = 0; i < staged.size() && valid; ++i) {
                        auto& entry = staged[i];
                        const auto manifest = station_manifest(directory, i);
                        if (std::filesystem::exists(manifest)) {
                            entry.next = std::make_shared<Broadcast>();
                            valid = entry.next->load_mp3(manifest, kStationHashes[i]);
                        }
                        const auto old = g_broadcasts[i].load();
                        if (!old || !entry.next) entry.changed = bool(old) != bool(entry.next);
                        else entry.changed = !entry.next->same_playlist(*old);
                    }
                    if (profile_version(marker) == version) {
                        observed = version;
                        if (!valid) log("VI Radio: profile update rejected, previous broadcast retained");
                        else {
                            for (size_t i = 0; i < staged.size(); ++i) {
                                auto& entry = staged[i];
                                if (!entry.changed) continue;
                                const auto old = g_broadcasts[i].load();
                                const auto tick = GetTickCount64();
                                HeardCursor heard;
                                { std::lock_guard lock(g_st_mu); heard = audible_cursor(i, GetTickCount64()); }
                                if (old && heard.tick) {
                                    // Use the last sample handed to the game, rather than the UI clock.
                                    const auto last_sample = heard.frame - 1;
                                    entry.boundary = last_sample + old->locate(last_sample).remaining;
                                    if (entry.next) entry.next->continue_from(*old, last_sample, entry.boundary);
                                }
                                if (entry.next) {
                                    entry.next->warm_up_at(entry.boundary ? entry.boundary : entry.next->position(tick));
                                    entry.next->update_mp3();
                                }
                            }
                            if (profile_version(marker) == version) {
                                pending = std::move(staged);
                                const auto count = std::count_if(pending.begin(), pending.end(), [](const auto& entry) {
                                    return entry.changed;
                                });
                                if (count) log("VI Radio: queued live update for %u station(s)", static_cast<unsigned>(count));
                            }
                        }
                    }
                } catch (const std::exception& error) {
                    observed = version;
                    log("VI Radio: profile update failed: %s", error.what());
                }
            }
        }
        for (size_t i = 0; i < pending.size(); ++i) {
            auto& entry = pending[i];
            if (!entry.changed) continue;
            BroadcastPtr previous;
            {
                std::lock_guard lock(g_st_mu);
                const auto heard = audible_cursor(i, GetTickCount64());
                if (entry.boundary && heard.tick && heard.frame < entry.boundary) continue;
                previous = g_broadcasts[i].exchange(std::move(entry.next));
                entry.changed = false;
                g_world_heard[i] = 0;
                g_world_cursor[i] = {};
                g_player_cursor[i] = {};
                if ((g_tuning.load() & 0xffu) == i + 1) {
                    g_last_heard = 0;
                    g_playing_track = UINT32_MAX;
                }
            }
            log("VI Radio: live profile applied for %s", kStationNames[i]);
        }
        std::this_thread::sleep_for(15ms);
    }
}
} // namespace
void game_audio_prepare_wheel(size_t station)
{
    const auto now = GetTickCount64();
    const auto previous = g_focus_station.exchange(static_cast<int>(station), std::memory_order_relaxed);
    if (previous == static_cast<int>(station) && now - g_focus_ms.load(std::memory_order_relaxed) < 250)
        return;
    g_focus_ms.store(now, std::memory_order_release);
    if (const auto current = g_broadcasts[station].load()) current->warm_up();
    const auto position = std::find(kWheelOrder.begin(), kWheelOrder.end(), station);
    if (position == kWheelOrder.end()) return;
    const auto at = static_cast<size_t>(position - kWheelOrder.begin());
    for (const auto delta : {size_t{1}, kWheelOrder.size() - 1})
        if (const auto nearby = g_broadcasts[kWheelOrder[(at + delta) % kWheelOrder.size()]].load())
            nearby->warm_up();
}

void game_audio_start_live(bool car_only, const std::wstring& directory, LogFn log)
{
    g_car_only = car_only;
    g_profile_worker = std::jthread(watch_profile, std::filesystem::path(directory), log);
    g_player_decode_worker = std::jthread([](std::stop_token stop) {
        using namespace std::chrono_literals;
        while (!stop.stop_requested()) {
            const auto station = g_tuning.load() & 0xffu;
            if (station)
                if (const auto current = g_broadcasts[station - 1].load()) current->update_mp3();
            const auto focused = g_focus_station.load(std::memory_order_relaxed);
            const auto focus_time = g_focus_ms.load(std::memory_order_acquire);
            if (focused >= 0 && static_cast<unsigned>(focused + 1) != station &&
                GetTickCount64() - focus_time < 750)
                if (const auto nearby = g_broadcasts[focused].load()) nearby->update_mp3();
            std::this_thread::sleep_for(5ms);
        }
    });
    if (car_only) return;
    g_decode_worker = std::jthread([](std::stop_token stop) {
        using namespace std::chrono_literals;
        while (!stop.stop_requested()) {
            for (size_t i = 0; i < g_broadcasts.size() && !stop.stop_requested(); ++i)
                if ((g_tuning.load() & 0xffu) != i + 1)
                    if (const auto current = g_broadcasts[i].load()) current->update_mp3();
            std::this_thread::sleep_for(15ms);
        }
    });
}
bool game_audio_is_live(size_t station)
{
    const auto current = g_broadcasts[station].load();
    return current && current->is_mp3();
}

const char* game_audio_station_name(size_t station) { return kStationNames[station]; }
std::string game_audio_display_name(size_t station)
{
    const auto current = g_broadcasts[station].load();
    return current ? current->name() : std::string{};
}
uint64_t game_audio_world_packets(size_t station) { return g_world_packets[station].load(); }
unsigned game_audio_track_count(size_t station)
{
    const auto current = g_broadcasts[station].load();
    return current ? current->count() : 0;
}
uint64_t game_audio_broadcast_duration_ms(size_t station)
{
    const auto current = g_broadcasts[station].load();
    return current ? current->frames() / Broadcast::frames_per_ms : 0;
}
uint32_t game_audio_playing_track() { return g_playing_track.load(); }
std::string game_audio_track_label(size_t station, uint32_t index, bool artist)
{
    const auto current = g_broadcasts[station].load();
    if (!current || index >= current->count()) return {};
    const auto& track = current->track(index);
    return artist ? track.artist : track.title;
}
std::string game_audio_track_line(size_t station, bool player_vehicle, bool second_line)
{
    if (station >= kStations) return {};

    std::lock_guard lock(g_st_mu);
    const auto current = g_broadcasts[station].load();
    if (!current) return {};
    uint32_t index = UINT32_MAX;
    if (player_vehicle) {
        // Never borrow another emitter's track when the car has no fresh audio.
        const unsigned ttl = (kStationHashes[station] == 0x2D31AB60u ||
            kStationHashes[station]==0xC93A6878u||kStationHashes[station]==0xACBC6409u) ? 2000u : 650u;
        if ((g_tuning.load() & 0xffu) == station + 1 && game_audio_custom_heard(ttl))
            index = g_playing_track.load();
    } else {
        index = game_audio_world_track(station, 650);
    }
    if (index >= current->count()) return {};
    const auto& track = current->track(index);
    if (second_line) return track.artist.empty() ? std::string{} : track.title;
    return track.artist.empty() ? track.title : track.artist;
}

bool game_audio_install(LogFn log, const std::wstring& index_path)
{
    g_log = log;
    if (g_slot) return true;
    uint8_t* base = find_game_base();
    if (!base) { log("game-sound: the game was not found in memory"); return false; }
    auto** slot = reinterpret_cast<void**>(base + kEnqueueIatRva);
    if (!readable(slot, sizeof(void*), false) || !readable(*slot, 1, true)) {
        log("game-sound: the game's audio decoder import is not where expected (another game version?)");
        return false;
    }
    crc_init();
    if (!load_index(index_path, g_index)) {
        log("game-sound: fingerprint index %ls missing or unreadable", index_path.c_str());
        return false;
    }
    g_work.assign(3 * 2, 0.0f);
    g_next = reinterpret_cast<EnqueueFn>(*slot);
    void* old = nullptr;
    if (!patch(slot, reinterpret_cast<void*>(&hooked_enqueue), &old)) {
        log("game-sound: cannot change the decoder import");
        return false;
    }
    g_slot = slot;
    auto** dq_slot = reinterpret_cast<void**>(base + kDequeueIatRva);
    if (readable(dq_slot, sizeof(void*), false) && readable(*dq_slot, 1, true)) {
        g_dq_next = reinterpret_cast<DequeueFn>(*dq_slot);
        if (patch(dq_slot, reinterpret_cast<void*>(&hooked_dequeue), &old)) g_dq_slot = dq_slot;
    }
    if (!g_dq_slot) {
        log("game-sound: cannot wrap the decoder's result import; Custom is not heard through the game");
        patch(g_slot, reinterpret_cast<void*>(g_next.load()), &old);
        g_slot = nullptr;
        return false;
    }
    g_on = true;
    log("game-sound: on (%zu fingerprints, %zu songs); Custom is heard through the game's own sound", g_index.size(), kItems);
    {
        std::wstring dj = index_path;
        const size_t slash = dj.find_last_of(L"\\/");
        dj = (slash == std::wstring::npos ? std::wstring() : dj.substr(0, slash + 1)) + L"dj-index.lsix";
        if (load_index(dj, g_dj_index)) {
            log("game-sound: DJ silencer ready (%zu fingerprints of the DJ's own recordings)", g_dj_index.size());
#if GTA6CR_DJ_MATCH_LOG
            const std::wstring ml = dj.substr(0, dj.size() - wcslen(L"dj-index.lsix")) + L"dj-matches.txt";
            g_match_file = _wfopen(ml.c_str(), L"a");
            if (g_match_file) {
                std::fprintf(g_match_file, "# new session\n");
                std::fflush(g_match_file);
                log("game-sound: test build: sounds matching the DJ list are written to dj-matches.txt");
            }
#endif
        }
        else
            log("game-sound: dj-index.lsix missing; the DJ is not silenced");
    }
    return true;
}

void game_audio_uninstall()
{
    g_on = false;
    g_profile_worker.request_stop();
    if (g_profile_worker.joinable()) g_profile_worker.join();
    g_player_decode_worker.request_stop();
    g_decode_worker.request_stop();
    if (g_player_decode_worker.joinable()) g_player_decode_worker.join();
    if (g_decode_worker.joinable()) g_decode_worker.join();
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        if (g_match_file) { std::fclose(g_match_file); g_match_file = nullptr; }
    }
    if (g_slot) {
        void* old = nullptr;
        patch(g_slot, reinterpret_cast<void*>(g_next.load()), &old);
        g_slot = nullptr;
    }
    if (g_dq_slot) {
        void* old = nullptr;
        patch(g_dq_slot, reinterpret_cast<void*>(g_dq_next.load()), &old);
        g_dq_slot = nullptr;
    }
}

bool game_audio_installed() { return g_slot != nullptr; }

size_t game_audio_station_count() { return kStations; }
uint32_t game_audio_station_hash(size_t i) { return i < kStations ? kStationHashes[i] : 0; }

void game_audio_set_lengths(float custom, const float* stations, size_t n)
{
    if (std::fabs(custom - g_custom_len.load()) > 0.05f) g_custom_song_ms = GetTickCount64();
    g_custom_len = custom;
    for (size_t i = 0; i < kStations; ++i) g_station_len[i] = i < n ? stations[i] : 0.0f;
}

std::atomic<float> g_feed_boost{1.0f};

void game_feed_set_boost_db(float db) { g_feed_boost = std::pow(10.0f, std::clamp(db, -12.0f, 18.0f) / 20.0f); }

// Limiter for music_boost: rides the volume instead of bending the wave. When a boosted peak would pass
// kCeiling the gain drops at once just enough, then comes back up over about a quarter second. (1.3.3
// bent every sample above 0.8 instead: with +6 dB that squashed loud songs' bass up to 30% of the time,
// which sounded "bass boosted".) Same gain on both channels, so the stereo picture stays put.
constexpr float kCeiling = 0.95f;
float g_lim_gain = 1.0f;                                   // under g_ring_mu
const float kLimRelease = 1.0f - std::exp(-1.0f / (0.25f * 48000.0f));

void game_feed_push(const int16_t* in, size_t frames, unsigned rate, float gain)
{
    if (!g_on.load() || !rate || !frames) return;
    std::lock_guard<std::mutex> lk(g_ring_mu);
    if (rate != g_in_rate) {
        g_in_rate = rate;
        g_in_pos = 1.0;
        g_work.assign(3 * 2, 0.0f);
    }
    const float k = gain / 32768.0f;
    const float boost = g_feed_boost.load();
    const size_t old = g_work.size() / 2;
    g_work.resize((old + frames) * 2);
    for (size_t i = 0; i < frames * 2; ++i) g_work[old * 2 + i] = in[i] * k;
    const size_t total = g_work.size() / 2;
    const double step = (double)rate / kRate;
    // Cubic (Catmull-Rom) resampling to 48 kHz.
    while (g_in_pos + 2.0 < (double)total) {
        const size_t i = (size_t)g_in_pos;
        const float t = (float)(g_in_pos - (double)i);
        const size_t w = (size_t)(g_written % kRing) * 2;
        float out[2];
        for (int c = 0; c < 2; ++c) {
            const float y0 = g_work[(i - 1) * 2 + c], y1 = g_work[i * 2 + c], y2 = g_work[(i + 1) * 2 + c],
                        y3 = g_work[(i + 2) * 2 + c];
            const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
            const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            const float d = -0.5f * y0 + 0.5f * y2;
            out[c] = (((a * t + b) * t + d) * t + y1) * boost;
        }
        const float peak = (std::max)(std::fabs(out[0]), std::fabs(out[1]));
        const float want = peak > kCeiling ? kCeiling / peak : 1.0f;
        g_lim_gain = want < g_lim_gain ? want : g_lim_gain + (want - g_lim_gain) * kLimRelease;
        for (int c = 0; c < 2; ++c) g_ring[w + c] = std::clamp(out[c] * g_lim_gain, -1.0f, 1.0f);
        ++g_written;
        g_in_pos += step;
    }
    // Keep the last 3 input frames for the next call.
    const size_t keep_from = total - 3;
    g_work.erase(g_work.begin(), g_work.begin() + keep_from * 2);
    g_in_pos -= (double)keep_from;
}

void game_audio_select_station(int station)
{
    const unsigned selected = static_cast<unsigned>(station + 1);
    if ((g_tuning.load() & 0xffu) == selected) return;
    std::lock_guard<std::mutex> lock(g_st_mu);
    const auto tuning = g_tuning.load();
    g_last_heard = 0;
    g_playing_track = UINT32_MAX;
    if (selected)
        if (const auto current = g_broadcasts[selected - 1].load()) current->warm_up();
    g_tuning.store(((tuning & ~uint64_t(0xff)) + 0x100u) | selected);
}

bool game_audio_station_insertion(size_t station)
{
    const auto now = GetTickCount64();
    const auto insertion = g_insert_heard[station].load(std::memory_order_relaxed);
    const auto music = g_music_heard[station].load(std::memory_order_relaxed);
    return insertion && now - insertion < 500 && (!music || now - music >= 250);
}

uint32_t game_audio_world_track(size_t station, unsigned max_age_ms)
{
    const auto heard = g_world_heard[station].load(std::memory_order_acquire);
    if (!heard || GetTickCount64() - heard >= max_age_ms) return UINT32_MAX;
    return g_world_track[station].load(std::memory_order_relaxed);
}

unsigned game_audio_broadcast_position_ms(size_t station)
{
    const auto current = g_broadcasts[station].load();
    return current ? static_cast<unsigned>((current->position(GetTickCount64()) % current->frames()) /
                                           Broadcast::frames_per_ms) : 0;
}

void game_feed_flush()
{
    std::lock_guard<std::mutex> lk(g_ring_mu);
    g_flush_at = g_written;
}

bool game_audio_custom_heard(unsigned ms)
{
    const unsigned long long t = g_last_heard.load();
    return t && GetTickCount64() - t < ms;
}

void game_audio_report_recent_banks(LogFn log)
{
    const auto now = GetTickCount64();
    unsigned emitted = 0;
    for (size_t i = 0; i < kItems && emitted < 16; ++i) {
        const auto seen = g_bank_last_seen[i].load(std::memory_order_relaxed);
        if (!seen || now - seen >= 3000) continue;
        const auto& item = kCatalog[i];
        log("VI Radio input: %s %llX %s [%s] mask=%06X age=%llu ms",
            kStationNames[item.station], static_cast<unsigned long long>(item.off), item.title, item.role,
            kRadioBankStations[i], static_cast<unsigned long long>(now - seen));
        ++emitted;
    }
}

void game_audio_stats(long long* replaced, long long* missed)
{
    *replaced = g_replaced.load();
    *missed = g_missed.load();
}

} // namespace fm

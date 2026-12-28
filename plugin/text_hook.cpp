// text_hook.cpp  --  give the Custom station its own wheel name (no other text is touched).
//
// Found in game_scarlett_master.exe (1.0.2.1):
//   0x375D280  GetText(ctx, labelHash, flag)            -> text source, then source->vfunc[1]
//   0x37580D0  FindTextSource(ctx, labelHash, ...)      (locked by 0xAB444B8)
//   0x3758400  walk loaded text dictionaries             -> calls 0x4FFE10 per dictionary
//   0x4FFE10   DictLookup(u32 dictionary, u32 labelHash) -> text object*, or null
//              (swiss table: 16-byte groups, entries {u32 hash, ..., object* at +8}); one caller.
//
// The PS5 mod hooked text lookup for the borrowed label and rewrote the string. Here 0x4FFE10 is
// hooked instead: a NEW label (kCustomLabel) returns a private copy of a real text object whose
// string pointer points at the user's name. Every other label goes straight to the original
// function, so no station's text is modified.

#include "car.hpp"
#include "text_hook.hpp"
#include "game_audio.hpp"
#include "wheel_probe.hpp"

#include <windows.h>

#include <atomic>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <shared_mutex>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <utility>

namespace fm {
namespace {

constexpr uintptr_t kDictLookupRva = 0x4FFE10;
constexpr uint8_t kPrologue[14] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xC8, 0xF7, 0xD0, 0xA9, 0xFF, 0xFF, 0x3F, 0x00};

using DictLookupFn = void*(__fastcall*)(uint32_t dict, uint32_t hash);
DictLookupFn g_orig = nullptr;
std::atomic<void*> g_template{nullptr};   // a real text object (for the template label)
std::atomic<void*> g_fake{nullptr};       // our object for kCustomLabel
uint32_t g_template_label = 0;
// g_mem layout: +0x000 Custom's name object, +0x020 song title object, +0x030 artist object,
// +0x400 / +0x800 name buffers, +0x1000 trampoline, +0x2000 / +0x2400 title buffers,
// +0x2800 / +0x2C00 artist buffers. Each text object is {vtable, text pointer}; the pointer is
// switched between its two buffers so a reader on another thread never sees half-written text.
uint8_t* g_mem = nullptr;
bool g_installed = false;
int g_kind = 0;                           // 1 = UTF-8, 2 = UTF-16 (as the template uses)

constexpr size_t kMemSize = 0x4000;

// The wheel's song lines: labels joaat("<id>S") / joaat("<id>A") for a made-up text id that changes
// with every song (so the wheel never keeps stale text). 0 = no label.
constexpr uint32_t kSongTextIdBase = 9900000;
std::atomic<bool> g_song_ready{false};

struct StationLabel { uint32_t hash; unsigned station; };
#include "broadcast_labels.inc"
struct StationText {
    std::array<uint64_t, 2> object{};
    alignas(uint64_t) uint8_t text[0x400]{};
};
// The game may retain a returned text object. Entries are immutable and
// stay valid for the session, even when a station's playlist is replaced.
std::shared_mutex g_text_mutex;
std::unordered_map<uint32_t, StationText> g_song_text;
std::unordered_map<std::string, uint32_t> g_caption_labels;
uint64_t g_text_vtable = 0;
uint32_t g_next_text_id = kSongTextIdBase;
uint32_t g_insertion_label = 0;
std::atomic<uint32_t> g_station_hits{0};

// Writes text into a 0x400-byte buffer in the template's encoding. Returns false if it can't be encoded.
bool write_text(uint8_t* str, const std::string& text)
{
    memset(str, 0, 0x400);
    if (g_kind == 1) {
        size_t n = text.size() < 0x3FF ? text.size() : 0x3FF;
        while (n > 0 && n < text.size() && ((unsigned char)text[n] & 0xC0) == 0x80) --n;   // whole characters only
        memcpy(str, text.data(), n);
        return true;
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, reinterpret_cast<wchar_t*>(str), 0x1FF);
    if (n <= 0) {
        // Too long for the buffer: take the longest prefix that fits.
        std::wstring w(text.size() + 1, L'\0');
        const int m = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w.data(), (int)w.size());
        if (m <= 0) return false;
        wchar_t* ws = reinterpret_cast<wchar_t*>(str);
        wcsncpy(ws, w.c_str(), 0x1FE);
        ws[0x1FE] = 0;   // the failed call may have left bytes here
    }
    return true;
}

// "Open": the radio wheel asks for this prompt every frame while it is on screen (song bar signal).
constexpr uint32_t kWheelOpenLabel = 0x6CE078BDu;
std::atomic<unsigned long long> g_open_ms{0};

uint32_t intern_caption(const std::string& line);

void* __fastcall detour(uint32_t dict, uint32_t hash)
{
    car::mark(hash);
    if (hash == kWheelOpenLabel) g_open_ms.store(GetTickCount64(), std::memory_order_relaxed);
    if (g_song_ready.load(std::memory_order_acquire)) {
        {
            std::shared_lock lock(g_text_mutex);
            if (const auto song = g_song_text.find(hash); song != g_song_text.end())
                return song->second.object.data();
        }
        if(car::vehicle&&car::isOff(hash)){
            const auto now=GetTickCount64();
            car::offText=now;car::offHash=hash;
        }
        auto row = std::lower_bound(std::begin(kStationLabels), std::end(kStationLabels), hash,
            [](const StationLabel& entry, uint32_t key) { return entry.hash < key; });
        if (row != std::end(kStationLabels) && row->hash == hash) {
            if(car::vehicle)car::stationText=GetTickCount64();
            if (const auto label = intern_caption(game_audio_display_name(row->station))) {
                std::shared_lock lock(g_text_mutex);
                if (const auto found = g_song_text.find(label); found != g_song_text.end()) {
                    g_station_hits.fetch_or(uint32_t{1} << row->station, std::memory_order_relaxed);
                    return found->second.object.data();
                }
            }
        }
    }
    void* r = g_orig(dict, hash);
    if (r && hash == g_template_label && !g_template.load()) g_template = r;
    return r;
}

uint32_t joaat(const char* s)
{
    uint32_t h = 0;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        h += (uint8_t)c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

uint32_t intern_caption(const std::string& line)
{
    if (line.empty()) return 0;
    {
        std::shared_lock lock(g_text_mutex);
        if (const auto known = g_caption_labels.find(line); known != g_caption_labels.end())
            return known->second;
    }
    std::unique_lock lock(g_text_mutex);
    if (const auto known = g_caption_labels.find(line); known != g_caption_labels.end())
        return known->second;
    if (g_song_text.size() >= 65536) return 0;
    uint32_t hash;
    do {
        char key[24];
        snprintf(key, sizeof key, "VI_RADIO_TRACK_%u", g_next_text_id++);
        hash = joaat(key);
    } while (!hash || hash == kWheelOpenLabel || hash == g_template_label || g_song_text.contains(hash) ||
        std::any_of(std::begin(kStationLabels), std::end(kStationLabels),
            [hash](const StationLabel& station) { return station.hash == hash; }));
    auto& text = g_song_text[hash];
    if (!write_text(text.text, line)) {
        g_song_text.erase(hash);
        return 0;
    }
    text.object = {g_text_vtable, reinterpret_cast<uint64_t>(text.text)};
    g_caption_labels.emplace(line, hash);
    return hash;
}

bool rd(uintptr_t a, void* out, size_t n)
{
    if (a < 0x10000) return false;
    __try { memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// NUL-terminated printable text (UTF-8) or UTF-16 at p? Returns 1 = UTF-8, 2 = UTF-16, 0 = no.
int text_kind(uintptr_t p, char* preview, size_t pn)
{
    uint8_t b[128];
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || !rd(p, b, sizeof b)) return 0;
    size_t n = 0;
    while (n < sizeof b && b[n] && (b[n] >= 0x20 || b[n] == '\t')) ++n;
    if (n >= 2 && n < sizeof b && b[n] == 0) {
        snprintf(preview, pn, "%.*s", (int)n, reinterpret_cast<char*>(b));
        return 1;
    }
    size_t w = 0;
    while (w * 2 + 1 < sizeof b && b[w * 2 + 1] == 0 && b[w * 2] >= 0x20) ++w;
    if (w >= 2 && w * 2 + 1 < sizeof b && b[w * 2] == 0 && b[w * 2 + 1] == 0) {
        size_t k = 0;
        for (; k < w && k + 1 < pn; ++k) preview[k] = (char)b[k * 2];
        preview[k] = 0;
        return 2;
    }
    return 0;
}

} // namespace

bool text_hook_install(LogFn L, uint32_t template_label)
{
    if (g_installed) return true;
    uint8_t* base = find_game_base();
    if (!base) { L("text: game image not found"); return false; }
    uint8_t* target = base + kDictLookupRva;
    uint8_t cur[14] = {};
    if (!rd((uintptr_t)target, cur, 14) || memcmp(cur, kPrologue, 14) != 0) {
        L("text: dictionary lookup not where expected (different game build?), using fallback name");
        return false;
    }
    g_template_label = template_label;
    g_mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMemSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_mem) { L("text: alloc failed"); return false; }

    // Trampoline: the 14 original bytes, then jmp [rip] back to target+14.
    uint8_t* tramp = g_mem + 0x1000;
    memcpy(tramp, kPrologue, 14);
    const uint8_t jmp_abs[6] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(tramp + 14, jmp_abs, 6);
    const uint64_t back = (uint64_t)(uintptr_t)(target + 14);
    memcpy(tramp + 20, &back, 8);
    g_orig = reinterpret_cast<DictLookupFn>(tramp);

    // Patch: jmp [rip] -> detour (exactly 14 bytes, over whole instructions).
    uint8_t patch[14];
    memcpy(patch, jmp_abs, 6);
    const uint64_t to = (uint64_t)(uintptr_t)&detour;
    memcpy(patch + 6, &to, 8);
    DWORD old = 0;
    if (!VirtualProtect(target, 14, PAGE_EXECUTE_READWRITE, &old)) { L("text: VirtualProtect failed"); return false; }
    memcpy(target, patch, 14);
    FlushInstructionCache(GetCurrentProcess(), target, 14);
    DWORD tmp;
    VirtualProtect(target, 14, old, &tmp);
    g_installed = true;
    L("text: hooked dictionary lookup at game+%X; Custom label %08X", (unsigned)kDictLookupRva, kCustomLabel);
    return true;
}

bool text_hook_have_template() { return g_template.load() != nullptr; }
bool text_hook_ready() { return g_fake.load() != nullptr; }
void text_hook_disable()
{
    g_song_ready = false;
    g_fake = nullptr;
}

bool text_hook_build(LogFn L)
{
    if (g_fake.load()) return true;
    const uintptr_t t = (uintptr_t)g_template.load();
    if (!t) return false;
    uint8_t obj[0x100] = {};
    if (!rd(t, obj, sizeof obj)) { L("text: template object unreadable"); return false; }
    for (int off = 0; off < 0x40; off += 16) {
        L("text: template +%02X: %016llx %016llx", off, *reinterpret_cast<unsigned long long*>(obj + off),
          *reinterpret_cast<unsigned long long*>(obj + off + 8));
    }
    // Text objects are { vtable (in the game image), const char* text }: on 1.0.2.1 the text is at +8.
    const uintptr_t base = (uintptr_t)find_game_base();
    const uint64_t vt = *reinterpret_cast<uint64_t*>(obj);
    if (!base || vt < base || vt >= base + 0x10000000ull) {
        L("text: template object has no vtable at +0 (%llx); using fallback name", (unsigned long long)vt);
        return false;
    }
    const int field = 8;
    char preview[96] = {};
    const int kind = text_kind((uintptr_t)*reinterpret_cast<uint64_t*>(obj + field), preview, sizeof preview);
    if (!kind) { L("text: template +8 is not text; using fallback name"); return false; }
    L("text: template text at +%02X (%s): \"%s\"", field, kind == 1 ? "UTF-8" : "UTF-16", preview);

    uint8_t* fake = g_mem;
    memset(g_mem, 0, 0x1000);
    memcpy(fake, obj, 0x10);   // vtable + text pointer only
    g_kind = kind;
    g_text_vtable = vt;
    g_insertion_label = intern_caption("Реклама");
    g_song_ready.store(true, std::memory_order_release);
    g_fake = fake;
    L("text: dynamic station and song labels ready");
    return true;
}

uint32_t text_hook_station_hits() { return g_station_hits.exchange(0); }

uint32_t text_hook_insertion_label()
{
    return g_song_ready.load(std::memory_order_acquire) ? g_insertion_label : 0;
}

uint32_t text_hook_song_label(size_t station, bool player_vehicle, bool second_line)
{
    if (!g_song_ready.load(std::memory_order_acquire)) return 0;
    return intern_caption(game_audio_track_line(station, player_vehicle, second_line));
}


unsigned long long text_hook_wheel_open_ms() { return g_open_ms.load(); }

} // namespace fm

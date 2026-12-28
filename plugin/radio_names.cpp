// radio_names.cpp — replace every radio station's display name at runtime.
//
// Station name record:  +0x08 = station hash, +0x10 = text object { vtable, char* }.
// The wheel reads that object directly. We locate the record by hash, verify that
// its current string is the station's original name, and only then point the text
// object at our own string. Verification keeps false positives (and our own data)
// out, which is what truncated names before.

#include <windows.h>
#include <algorithm>
#include <vise.h>
#include <tlhelp32.h>
#include <share.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {

FILE* g_log = nullptr;
std::mutex g_mutex;

struct Name {
    uint32_t hash;
    std::string original;   // current (stock) display name, for verification
    std::string wanted;     // our name
    uint8_t* buffer = nullptr;
    bool done = false;
};

std::vector<Name> g_names;
size_t g_remaining = 0;

// Stock names as the game shows them (verified with the label probe).
const struct { const char* id; const char* original; } kTable[] = {
    {"radio_afrobank_fm", "AfroBank FM"},
    {"radio_back_country", "Back Country Radio"},
    {"radio_the_chamber", "The Chamber 106.6"},
    {"radio_circoloco", "Circoloco Records Radio"},
    {"radio_cocoteo_fm", "Cocoteo FM"},
    {"radio_dirty_south_classics", "Dirty South Classics"},
    {"radio_emotion", "Emotion 98.3"},
    {"radio_flash_fm", "Flash FM"},
    {"radio_gloriana_blues", "Gloriana Blues Radio"},
    {"radio_honey_fm", "Honey FM"},
    {"radio_kaleidoscope_fm", "Kaleidoscope FM"},
    {"radio_la_ola", "Radio La Ola"},
    {"radio_leonida_jazz_radio", "Leonida Jazz Radio"},
    {"radio_mudclub", "Thrillbilly Mud Club Radio"},
    {"radio_on_u", "Radio On-U"},
    {"radio_stockyard_fm", "Stockyard FM"},
    {"radio_symphony_fm", "Symphony FM"},
    {"radio_the_vault", "The Vault Radio"},
    {"radio_the_wipe", "The Wipe"},
    {"radio_vcrr", "VCRR"},
    {"radio_vice_city_fm", "Vice City FM"},
    {"radio_v_rock", "V-Rock"},
    {"radio_wktt", "WKTT"},
    {"radio_wwfm", "Worldwide FM"},
};

void log_line(const char* fmt, ...) {
    if (!g_log) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

std::string plugin_dir() {
    wchar_t path[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring s(path);
    size_t slash = s.find_last_of(L"\\/");
    if (slash != std::wstring::npos) s.resize(slash + 1);
    int need = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), need, nullptr, nullptr);
    out.resize(static_cast<size_t>(need - 1));
    return out;
}

uint32_t joaat(const std::string& s) {
    uint32_t h = 0;
    for (unsigned char c : s) {
        h += c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

bool load_profile_names(std::unordered_map<uint32_t, std::string>& wanted) {
    const auto live = std::filesystem::u8path(plugin_dir()) / "radio-live";
    if (!std::filesystem::exists(live / "profile")) return false;
    for (const auto& row : kTable) {
        std::ifstream manifest(live / (std::string(row.id) + ".tsv"), std::ios::binary);
        std::string header, name;
        if (!getline(manifest, header) || !getline(manifest, name)) continue;
        if (!header.empty() && header.back() == '\r') header.pop_back();
        if (!name.empty() && name.back() == '\r') name.pop_back();
        if (header == "VI-MP3-1" && !name.empty() && name.size() <= 1023)
            wanted.emplace(joaat(row.id), std::move(name));
    }
    return true;
}

void load_names() {
    std::unordered_map<uint32_t, std::string> wanted;
    std::string path = plugin_dir() + "radio-names.txt";
    const bool live = load_profile_names(wanted);
    FILE* f = live ? nullptr : _fsopen(path.c_str(), "rb", _SH_DENYNO);
    if (!f && !live) {
        log_line("radio-names.txt not found");
        return;
    }
    char line[2048];
    while (f && fgets(line, sizeof(line), f)) {
        std::string text(line);
        if (text.size() >= 3 && text[0] == '\xEF' && text[1] == '\xBB' && text[2] == '\xBF')
            text.erase(0, 3);
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) text.pop_back();
        if (text.size() < 3 || text[0] == ';' || text[0] == '#') continue;
        size_t eq = text.find('=');
        if (eq == std::string::npos) continue;
        std::string id = text.substr(0, eq);
        std::string name = text.substr(eq + 1);
        while (!id.empty() && (id.back() == ' ' || id.back() == '\t')) id.pop_back();
        size_t b = name.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        name = name.substr(b);
        if (id.empty() || name.empty()) continue;
        wanted[joaat(id)] = name;
    }
    if (f) fclose(f);

    for (const auto& row : kTable) {
        Name n;
        n.hash = joaat(row.id);
        n.original = row.original;
        auto it = wanted.find(n.hash);
        if (it != wanted.end()) n.wanted = it->second;
        if (!n.wanted.empty()) {
            n.buffer = static_cast<uint8_t*>(VirtualAlloc(
                nullptr, n.wanted.size() + 32, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (n.buffer) memcpy(n.buffer, n.wanted.c_str(), n.wanted.size() + 1);
        }
        if (n.buffer) ++g_remaining;
        g_names.push_back(std::move(n));
    }
    log_line("loaded %zu name(s)", g_names.size());
}

bool readable(uintptr_t p) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(p), &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    return mbi.State == MEM_COMMIT &&
           (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY)) &&
           !(mbi.Protect & PAGE_GUARD);
}

bool read_bytes(uintptr_t src, void* dst, size_t n) {
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string read_text(uintptr_t ptr) {
    if (!ptr || !readable(ptr)) return {};
    char buf[256]{};
    if (!read_bytes(ptr, buf, 255)) return {};
    if (buf[0] && buf[1] == 0 && buf[2] && buf[3] == 0) {
        const wchar_t* w = reinterpret_cast<const wchar_t*>(buf);
        int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
        if (need <= 1) return {};
        std::string out(static_cast<size_t>(need - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
        return out;
    }
    return std::string(buf);
}

bool same(const std::string& a, const std::string& b) {
    return _stricmp(a.c_str(), b.c_str()) == 0;
}

int scan_region(unsigned char* base, size_t size) {
    int patched = 0;
    {
            for (unsigned char* q = base + 8; q + 0x10 <= base + size; q += 8) {
                uint32_t value = 0;
                memcpy(&value, q, 4);
                bool known = false;
                for (const Name& n : g_names)
                    if (!n.done && n.hash == value) { known = true; break; }
                if (!known) continue;
                uintptr_t obj = 0;
                memcpy(&obj, q + 8, 8);
                if (!obj || !readable(obj) || !readable(obj + 8)) continue;
                uintptr_t text = 0;
                memcpy(&text, reinterpret_cast<void*>(obj + 8), 8);
                std::string current = read_text(text);
                if (current.empty()) continue;
                for (Name& n : g_names) {
                    if (n.done || n.hash != value) continue;
                    // This test copy already has a legacy translation for Cocoteo.
                    const bool previous_cocoteo = value == 0xA9A65866u && same(current, "НАШЕ Радио");
                    if (!same(current, n.original) && !same(current, n.wanted) && !previous_cocoteo) continue;
                    if (!n.buffer) break;
                    DWORD old = 0;
                    if (!VirtualProtect(reinterpret_cast<void*>(obj + 8), 8, PAGE_READWRITE, &old))
                        break;
                    memcpy(reinterpret_cast<void*>(obj + 8), &n.buffer, 8);
                    DWORD tmp = 0;
                    VirtualProtect(reinterpret_cast<void*>(obj + 8), 8, old, &tmp);
                    n.done = true;
                    log_line("%s: '%s' -> '%s' (object %p)", n.original.c_str(),
                             current.c_str(), n.wanted.c_str(), (void*)obj);
                    ++patched;
                    if (--g_remaining == 0) return patched;
                    break;
                }
            }
    }
    return patched;
}

int patch_range(uintptr_t begin, uintptr_t end) {
    int total = 0;
    for (uintptr_t address = begin; address < end && g_remaining;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region))) break;
        const auto next = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
        if (next <= address) break;
        const auto size = (std::min)(next, end) - address;
        const bool readable = (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY)) &&
                              !(region.Protect & PAGE_GUARD);
        // Larp's guest heap is private. Mapped files include the complete PCM broadcasts.
        if (readable && region.State == MEM_COMMIT && region.Type == MEM_PRIVATE && size >= 0x20) {
            __try {
                total += scan_region(reinterpret_cast<unsigned char*>(address), size);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        address = next;
    }
    return total;
}

int patch_pass() {
    // Start with the portion of the Larp guest heap that contains the radio records.
    constexpr uintptr_t guest_begin = 0x2000000000ull;
    constexpr uintptr_t guest_end = guest_begin + 64 * 1024 * 1024;
    int total = patch_range(guest_begin, guest_end);
    if (g_remaining) total += patch_range(guest_end, 0x7FFFFFFF0000ull);
    if (g_remaining) total += patch_range(0x10000, guest_begin);
    return total;
}

DWORD WINAPI worker(LPVOID) {
    for (int i = 0; i < 600; ++i) {
        Sleep(500);
        int n = patch_pass();
        if (n) log_line("pass %d: %d name(s) now ours", i, n);
        if (!g_remaining) {
            log_line("all names applied");
            return 0;
        }
    }
    return 0;
}

}  // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    static const char kName[] = "Radio Names";
    static const char kVersion[] = "0.4";
    static const char kAuthor[] = "local";
    if (info) {
        info->size = sizeof(*info);
        info->abi_major = 1;
        info->abi_minor = 1;
        info->name = {kName, sizeof(kName) - 1};
        info->version = {kVersion, sizeof(kVersion) - 1};
        info->author = {kAuthor, sizeof(kAuthor) - 1};
    }
    g_log = _fsopen((plugin_dir() + "radio-names.log").c_str(), "w", _SH_DENYNO);
    log_line("radio-names starting");
    load_names();
    CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
    return VISE_OK;
}

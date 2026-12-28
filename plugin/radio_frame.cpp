// VI Radio 1.0.0, adapted for multi-station live radio by adirectx, 2026-12-28.
// SPDX-License-Identifier: GPL-3.0-or-later
// Upstream credits and separate component terms are in README.md.
#include <windows.h>
#include <vise.h>
#include <tlhelp32.h>
#include <share.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <algorithm>
#include <array>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {

FILE* g_log = nullptr;
std::mutex g_mutex;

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

// ---- DirectStorage request layout (as the title builds it) ------------------
struct DsRequest {
    uint64_t options;
    void* destination;
    uint64_t page_offset;
    uint32_t destination_size;
    uint32_t pad0;
    const void* source;
    uint64_t offset;
    uint32_t source_size;
    uint32_t intermediate_size;
    uint64_t tag;
    const char* name;
};
static_assert(sizeof(DsRequest) == 0x48, "DirectStorage request layout");

struct DsQueueDesc {
    uint64_t source_type;
    uint16_t capacity;
    int8_t priority;
    const char* name;
    uint64_t unknown;
};

constexpr uint64_t kZlib = 1;
constexpr uint64_t kBcpack = 0xFull << 1;
constexpr uint64_t kPageDestination = 1ull << 21;
constexpr uint64_t kMemorySource = 1ull << 22;

constexpr uintptr_t kGetFactoryIatRva = 0x6793FB8;
constexpr GUID kFactoryIid = {0x62959D11, 0xD45F, 0x4884, {0xA0, 0xA3, 0xF7, 0x86, 0x2E, 0xA2, 0x43, 0xAE}};
constexpr int kCreateQueueSlot = 10, kEnqueueSlot = 3;

using GetFactoryFn = HRESULT (*)(const GUID*, void**);
using CreateQueueFn = HRESULT (*)(void*, const DsQueueDesc*, const GUID*, void**);
using EnqueueFn = void (*)(void*, const DsRequest*);

struct Page {
    uint64_t offset;
    uint32_t compressed;
    uint32_t size;
    const char* filename;
    std::vector<uint8_t> data;
};
Page g_pages[] = {
    {0x11e73000ull, 7638, 65536, "11e73000.raw"},
    {0x11e74de0ull, 4705, 65536, "11e74de0.raw"},
    {0x11ea9190ull, 7442, 65536, "11ea9190.raw"},
};
// Experimental PNG layout needs one additional tail page in the standalone wheel.
Page g_image_tail{0x11e76050ull, 848, 5388, "11e76050.raw"};
Page g_image_texture{0x1d9a4f00ull, 1877, 16384, "ornament.bc7"};
std::atomic<EnqueueFn> g_enqueue{nullptr};
using OpenFileFn = HRESULT (*)(void*, const wchar_t*, const GUID*, void**);
std::atomic<OpenFileFn> g_open{nullptr};
std::array<std::atomic<void*>, 16> g_data_files{};
std::atomic<unsigned> g_file_count{0};
std::array<std::atomic<void*>, 16> g_ui_textures{};
std::atomic<unsigned> g_texture_file_count{0};
std::atomic<unsigned> g_texture_traces{0};
constexpr uint32_t kImageTextureSlot = 2048;

HRESULT hooked_open(void* factory, const wchar_t* path, const GUID* iid, void** out)
{
    const auto result = g_open.load()(factory, path, iid, out);
    if (SUCCEEDED(result) && path && out && *out) {
        const wchar_t* tail = wcsrchr(path, L'\\');
        const wchar_t* slash = wcsrchr(path, L'/');
        if (slash && (!tail || slash > tail)) tail = slash;
        if (_wcsicmp(tail ? tail + 1 : path, L"data.rpf") == 0) {
            g_data_files[g_file_count.fetch_add(1) % g_data_files.size()].store(*out);
            log_line("data.rpf opened for frame replacement");
        }
        if (!g_image_texture.data.empty() &&
            _wcsicmp(tail ? tail + 1 : path, L"ttdb_ui.ttpf") == 0) {
            g_ui_textures[g_texture_file_count.fetch_add(1) % g_ui_textures.size()].store(*out);
            log_line("ttdb_ui.ttpf opened for PNG frame");
        }
    }
    return result;
}

bool readable_ptr(const void* p, size_t n, bool exec) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    if (exec && !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                 PAGE_EXECUTE_WRITECOPY)))
        return false;
    return static_cast<const uint8_t*>(p) + n <=
           static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

HRESULT seh_get_factory(GetFactoryFn fn, void** out) {
    __try {
        return fn(&kFactoryIid, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

HRESULT seh_create_queue(CreateQueueFn fn, void* factory, const DsQueueDesc* desc, void** out) {
    __try {
        return fn(factory, desc, nullptr, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

bool patch_slot(void** slot, void* fn, void** old) {
    DWORD prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) return false;
    *old = InterlockedExchangePointer(slot, fn);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), prot, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return true;
}

bool serve_page(EnqueueFn next, void* queue, const DsRequest& request, const Page& page) {
    const bool slot_size = &page == &g_image_texture && request.source_size == kImageTextureSlot;
    if (page.data.empty() || request.offset != page.offset ||
        (request.source_size != page.compressed && !slot_size) ||
        request.destination_size != page.size)
        return false;
    DsRequest replacement = request;
    replacement.options = (request.options & ~kZlib) | kMemorySource;
    replacement.source = page.data.data();
    replacement.offset = 0;
    replacement.source_size = page.size;
    replacement.intermediate_size = 0;
    log_line("frame page %llX served", static_cast<unsigned long long>(page.offset));
    next(queue, &replacement);
    return true;
}

void hooked_enqueue(void* queue, const DsRequest* request)
{
    const auto next = g_enqueue.load();
    if (request && request->source && request->options == kZlib) {
        bool data_file = false;
        for (auto& file : g_data_files) if (file.load() == request->source) { data_file = true; break; }
        if (data_file) {
            for (const auto& page : g_pages)
                if (serve_page(next, queue, *request, page)) return;
            if (serve_page(next, queue, *request, g_image_tail)) return;
        }
    }
    if (request && request->source && !g_image_texture.data.empty() &&
        request->offset >= g_image_texture.offset - 0x2000 &&
        request->offset <= g_image_texture.offset + 0x2000) {
        bool ui_file = false;
        for (auto& file : g_ui_textures)
            if (file.load() == request->source) { ui_file = true; break; }
        if (g_texture_traces.fetch_add(1) < 20) {
            log_line("PNG texture request: offset=%llX src=%u dst=%u flags=%llX ui=%d",
                     static_cast<unsigned long long>(request->offset), request->source_size,
                     request->destination_size, static_cast<unsigned long long>(request->options), ui_file);
        }
        // Some VODKA queues use their own handle for a file already opened through
        // the factory. The exact compressed record still identifies this UI texture.
        const bool compatible = (request->options & (kZlib | kBcpack | kMemorySource)) == kZlib;
        if (compatible && (ui_file || g_texture_file_count.load() > 0) &&
            serve_page(next, queue, *request, g_image_texture)) return;
    }
    next(queue, request);
}

uint8_t* find_image() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    uint8_t* base = nullptr;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsnicmp(me.szModule, L"larp-image-", 11) == 0) {
                base = reinterpret_cast<uint8_t*>(me.modBaseAddr);
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return base;
}

bool install(uint8_t* game) {
    auto** const iat = reinterpret_cast<void**>(game + kGetFactoryIatRva);
    if (!readable_ptr(iat, sizeof(void*), false)) {
        log_line("DirectStorage import not readable");
        return false;
    }
    auto* get_factory = reinterpret_cast<GetFactoryFn>(*iat);
    if (!readable_ptr(reinterpret_cast<void*>(get_factory), 1, true)) return false;
    void* factory = nullptr;
    if (FAILED(seh_get_factory(get_factory, &factory)) || !readable_ptr(factory, sizeof(void*), false))
        return false;
    auto** factory_methods = *static_cast<void***>(factory);
    if (!readable_ptr(factory_methods, sizeof(void*) * (kCreateQueueSlot + 1), false)) return false;
    if (!g_open.load()) {
        g_open.store(reinterpret_cast<OpenFileFn>(factory_methods[4]));
        void* old = nullptr;
        if (!patch_slot(&factory_methods[4], reinterpret_cast<void*>(&hooked_open), &old)) {
            g_open.store(nullptr);
            return false;
        }
    }
    const DsQueueDesc desc{0, 128, 0, "radio frame", 1};
    auto* create_queue = reinterpret_cast<CreateQueueFn>(factory_methods[kCreateQueueSlot]);
    if (!readable_ptr(reinterpret_cast<void*>(create_queue), 1, true)) return false;
    void* queue = nullptr;
    if (FAILED(seh_create_queue(create_queue, factory, &desc, &queue)) ||
        !readable_ptr(queue, sizeof(void*), false)) return false;
    auto** methods = *static_cast<void***>(queue);
    auto* enqueue = methods[kEnqueueSlot];
    HMODULE previous = nullptr;
    if (!readable_ptr(enqueue, 1, true) ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(enqueue), &previous) ||
        previous != GetModuleHandleW(L"radio-logos.asi")) return false;
    g_enqueue.store(reinterpret_cast<EnqueueFn>(enqueue));
    void* old = nullptr;
    if (!patch_slot(&methods[kEnqueueSlot], reinterpret_cast<void*>(&hooked_enqueue), &old))
        return false;
    log_line("frame enqueue hook chained after logos");
    return true;
}

// Only the selected outline uses these vertices. Keep the rest of each UI page intact.
struct FramePoint {
    float x, y;
    uint64_t padding = 0;
};
static_assert(sizeof(FramePoint) == 16);

constexpr std::array<FramePoint, 12> outline(float radius, float corner) {
    constexpr float edge = 232;
    return {{
        {radius, 0}, {edge - radius, 0}, {edge - corner, corner},
        {edge, radius}, {edge, edge - radius}, {edge - corner, edge - corner},
        {edge - radius, edge}, {radius, edge}, {corner, edge - corner},
        {0, edge - radius}, {0, radius}, {corner, corner},
    }};
}

bool set_outline(Page& page, const std::array<FramePoint, 12>& shape) {
    constexpr auto original = outline(12, 3);
    const auto* key = reinterpret_cast<const uint8_t*>(original.data());
    constexpr size_t length = original.size() * sizeof(FramePoint);
    auto point = std::search(page.data.begin(), page.data.end(), key, key + length);
    if (point == page.data.end()) return false;
    if (std::search(point + length, page.data.end(), key, key + length) != page.data.end())
        return false;
    memcpy(&*point, shape.data(), length);
    return true;
}

std::string frame_style(const std::string& path) {
    auto* config = _fsopen(path.c_str(), "rb", _SH_DENYNO);
    if (!config) return "stock";
    char line[32]{};
    const bool read = fgets(line, sizeof(line), config) != nullptr;
    fclose(config);
    if (!read) return "stock";
    line[strcspn(line, "\r\n")] = '\0';
    return line;
}

bool load_page(const std::string& dir, Page& page) {
    auto* file = _fsopen((dir + page.filename).c_str(), "rb", _SH_DENYNO);
    if (!file) return false;
    page.data.resize(page.size);
    const auto got = fread(page.data.data(), 1, page.size, file);
    const auto tail = fgetc(file);
    fclose(file);
    return got == page.size && tail == EOF;
}

DWORD WINAPI worker(LPVOID)
{
    const auto root = plugin_dir();
    const auto style = frame_style(root + "radio-frame.txt");
    const bool image = style == "black";
    const bool white = style == "white" || style == "rounded" || style == "subtle" || style == "soft";
    if (!white && !image) {
        log_line("stock frame selected");
        return 0;
    }
    constexpr auto shape = outline(12, 3);
    log_line("frame style: %s", style.c_str());
    const auto dir = root + (image ? "frame-png/" : "frame-pages/");
    if (image) g_image_texture.filename = "rounded-black.bc7";
    if (image && (!load_page(dir, g_image_tail) || !load_page(dir, g_image_texture))) {
        log_line("PNG frame assets missing or inconsistent");
        return 0;
    }
    for (auto& page : g_pages) {
        if (!load_page(dir, page)) {
            log_line("frame asset missing or inconsistent: %s", page.filename);
            return 0;
        }
        // The middle page has no geometry. It carries the companion layout data.
        if (!image && page.offset != 0x11e74de0ull && !set_outline(page, shape)) {
            log_line("outline not found or ambiguous in %s", page.filename);
            return 0;
        }
    }
    for (unsigned attempt = 0; attempt < 160; ++attempt) {
        if (auto* game = find_image(); game && install(game)) return 0;
        Sleep(25);
    }
    log_line("frame hook did not become ready");
    return 0;
}
}  // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    static const char kName[] = "Radio Frame";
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
    g_log = _fsopen((plugin_dir() + "radio-frame.log").c_str(), "w", _SH_DENYNO);
    log_line("radio-frame starting");
    CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
    return VISE_OK;
}

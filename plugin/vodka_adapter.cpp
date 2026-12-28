#include <windows.h>
#include <vise.h>
#include <array>
#include <cstdio>
#include <filesystem>
#include <string_view>

namespace {
HMODULE self;
void (*wait_frame)(DWORD);
void (*native_init)(uint64_t);
void (*native_push)(uint64_t);
uint64_t* (*native_call)();
BOOL (*native_exists)(uint64_t);
struct Tick { vise_tick_fn call{}; void* user{}; };
std::array<Tick, 8> ticks;
std::filesystem::path folder;
FILE* journal;
INIT_ONCE initialize_once = INIT_ONCE_STATIC_INIT;

void log(void*, vise_log_level_t, vise_str_view_t message) {
    if (journal && message.data) {
        fprintf(journal, "%.*s\n", static_cast<int>(message.len), message.data);
        fflush(journal);
    }
}

vise_status_t register_tick(void*, vise_tick_fn fn, void* user, vise_handle_t* result) {
    if (!fn || !result) return VISE_ERR_INVALID_ARG;
    for (uint32_t i = 0; i < ticks.size(); ++i) {
        if (ticks[i].call) continue;
        ticks[i] = {fn, user};
        *result = {i + 1, 1};
        return VISE_OK;
    }
    return VISE_ERR_OUT_OF_MEMORY;
}

vise_status_t unregister_tick(void*, vise_handle_t handle) {
    if (!handle.id || handle.id > ticks.size() || handle.generation != 1) return VISE_ERR_NOT_FOUND;
    ticks[handle.id - 1] = {};
    return VISE_OK;
}

vise_status_t capability(void*, vise_str_view_t name, int32_t* present) {
    if (!present || !name.data) return VISE_ERR_INVALID_ARG;
    *present = std::string_view(name.data, name.len) == "natives";
    return VISE_OK;
}

vise_status_t invoke(void*, uint64_t hash, vise_native_ctx_v1* context) {
    if (!context || context->size != sizeof(*context) || context->arg_count > VISE_NATIVE_MAX_ARGS)
        return VISE_ERR_INVALID_ARG;
    context->return_count = 0;
    if (!native_exists(hash)) return VISE_ERR_NOT_FOUND;
    native_init(hash);
    for (uint32_t i = 0; i < context->arg_count; ++i) native_push(context->args[i]);
    const auto* result = native_call();
    if (!result) return VISE_ERR_UNAVAILABLE;
    // The radio uses two-cell ped/vehicle handles and scalar HUD/audio results.
    context->returns[0] = result[0];
    context->returns[1] = result[1];
    context->return_count = 2;
    return VISE_OK;
}

const vise_host_api_v1 host{
    sizeof(vise_host_api_v1), VISE_ABI_MAJOR, VISE_ABI_MINOR, nullptr,
    log, register_tick, unregister_tick, capability, nullptr, nullptr, invoke, nullptr, nullptr
};

void load_component(const wchar_t* name) {
    const auto path = folder / name;
    const auto module = LoadLibraryW(path.c_str());
    const auto entry = module ? reinterpret_cast<vise_plugin_entry_fn>(GetProcAddress(module, "vise_plugin_init")) : nullptr;
    vise_plugin_info_v1 info{};
    info.size = sizeof(info);
    info.abi_major = VISE_ABI_MAJOR;
    info.abi_minor = VISE_ABI_MINOR;
    const auto result = entry ? entry(&host, &info) : VISE_ERR_NOT_FOUND;
    if (journal) {
        fprintf(journal, "Component %ls: %d (%.*s)\n", name, result,
                static_cast<int>(info.version.len), info.version.data ? info.version.data : "");
        fflush(journal);
    }
}

BOOL CALLBACK initialize(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t file[32768];
    const auto length = GetModuleFileNameW(self, file, static_cast<DWORD>(std::size(file)));
    if (!length || length == std::size(file)) return FALSE;
    folder = std::filesystem::path(file).parent_path() / L"vi-radio";
    journal = _wfopen((folder / L"vi-radio-vodka.log").c_str(), L"w");
    constexpr std::string_view start = "VI Radio: running on VODKA via ViceHook";
    log(nullptr, VISE_LOG_INFO, {start.data(), start.size()});
    load_component(L"radio-logos.asi");
    if (std::filesystem::exists(folder / L"radio-frame.asi")) load_component(L"radio-frame.asi");
    return TRUE;
}

DWORD WINAPI prepare_textures(void*) {
    return InitOnceExecuteOnce(&initialize_once, initialize, nullptr, nullptr) ? 0 : 1;
}

void run() {
    if (prepare_textures(nullptr) != 0) return;
    load_component(L"vi-radio-broadcast.asi");
    load_component(L"radio-names.asi");
    auto previous = GetTickCount64();
    for (;;) {
        const auto now = GetTickCount64();
        for (const auto& tick : ticks) if (tick.call) tick.call(tick.user, (now - previous) / 1000.0);
        previous = now;
        wait_frame(0);
    }
}
} // namespace

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    self = module;
    const auto hook = GetModuleHandleW(L"ViceHook.dll");
    if (!hook) return FALSE;
    wait_frame = reinterpret_cast<decltype(wait_frame)>(GetProcAddress(hook, "scriptWait"));
    native_init = reinterpret_cast<decltype(native_init)>(GetProcAddress(hook, "nativeInit"));
    native_push = reinterpret_cast<decltype(native_push)>(GetProcAddress(hook, "nativePush64"));
    native_call = reinterpret_cast<decltype(native_call)>(GetProcAddress(hook, "nativeCall"));
    native_exists = reinterpret_cast<decltype(native_exists)>(GetProcAddress(hook, "nativeExists"));
    const auto register_script = reinterpret_cast<void (*)(HMODULE, void (*)())>(GetProcAddress(hook, "scriptRegister"));
    if (!register_script || !wait_frame || !native_init || !native_push || !native_call || !native_exists)
        return FALSE;
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&run), &pinned)) return FALSE;
    if (const auto worker = CreateThread(nullptr, 0, prepare_textures, nullptr, 0, nullptr)) CloseHandle(worker);
    register_script(module, run);
    return TRUE;
}


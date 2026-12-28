// VI Radio 1.0.0, adapted for multi-station live radio by adirectx, 2026-12-28.
// SPDX-License-Identifier: GPL-3.0-or-later
// Upstream credits and separate component terms are in README.md.
// Adapted from realdegrees/VolumeTiers (5c7c507), MIT. See VolumeTiers-LICENSE.txt.
#include <vise.hpp>
#include <vise_game.hpp>
#include <vise_natives.hpp>

#include <windows.h>
#include <intrin.h>
#include <cstdio>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

constexpr uint32_t kGameTimestamp = 0x6AF783D4u;

constexpr uint64_t kFieldChangedRva = 0x044CC950u;
constexpr uint64_t kArrayClearedRva = 0x044CC810u;
constexpr uint64_t kArrayAppendedRva = 0x044CC770u;
constexpr uint64_t kRadioTuneCallbackRva = 0x04BF0D50u;
constexpr uint64_t kRadioLoudnessRva = 0x04BF4060u;
constexpr uint64_t kCreateTextRva = 0x037589B0u;
constexpr uint32_t kWheelScript = 0x5B5EEFFEu;
constexpr uint32_t kWheelModel = 0xAAE9639Cu;
constexpr uint32_t kTabOffset = 0x08u;
constexpr uint32_t kVolumeLabelOffset = 0x78u;
constexpr uint32_t kVolumeShownOffset = 0x80u;
constexpr uint32_t kVolumeEnabledOffset = 0x81u;
constexpr uint32_t kTierTextOffset = 0x88u;

constexpr int kTiers = 3;
constexpr uint32_t kTierLabels[kTiers] = {0xD1B837ABu, 0xBEC691C8u, 0xEC91ED5Eu};
constexpr double kPollSeconds = 0.1;

struct EntityHandle {
    uint64_t low;
    uint64_t high;
};

struct SharedHandle {
    std::atomic<uint64_t> low{0};
    std::atomic<uint64_t> high{0};

    void set(vise::NativeHandle handle)
    {
        low.store(handle.lo, std::memory_order_relaxed);
        high.store(handle.hi, std::memory_order_relaxed);
    }

    bool is(const EntityHandle& handle) const
    {
        return handle.low != 0u && handle.low == low.load(std::memory_order_relaxed) &&
               handle.high == high.load(std::memory_order_relaxed);
    }
};

struct NativeFrame {
    uint64_t* args;
    uint64_t* result;
    int32_t arg_count;
};

using NativeHandler = void(NativeFrame*);
enum class Wheel { Other, Car };

struct Mod {
    vise::Host host{nullptr};
    uintptr_t base = 0;
    uintptr_t image_size = 0;
    vise_handle_t tick{};
    vise_handle_t hooks[4]{};
    NativeHandler* field_changed = nullptr;
    NativeHandler* array_cleared = nullptr;
    NativeHandler* array_appended = nullptr;
    NativeHandler* radio_tune_callback = nullptr;
    NativeHandler* radio_loudness = nullptr;
    NativeHandler* create_text = nullptr;
    std::atomic<int> tls_slot{-1};
    std::atomic<uintptr_t> block{0};
    std::atomic<int> tabs{0};
    std::atomic<bool> volume_bound{false};
    std::atomic<ULONGLONG> settle{0};
    std::atomic<unsigned> repairs{0}, late{0};
    std::atomic<Wheel> wheel{Wheel::Other};
    EntityHandle wheel_entity{};
    SharedHandle vehicle;
    std::atomic<bool> connected{false};
    std::atomic<unsigned> binds{0}, rows{0}, hides{0};
    double since_poll = 0.0;
};

Mod g_mod;

template <typename T>
bool safe_read(uintptr_t address, T& out)
{
    SIZE_T got = 0;
    return address >= 0x10000u &&
           ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), &out, sizeof(out), &got) &&
           got == sizeof(out);
}

template <typename T>
bool safe_write(uintptr_t address, T value)
{
    __try {
        *reinterpret_cast<T*>(address) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t script_thread_in_slot(uintptr_t slots, int slot)
{
    uintptr_t block = 0, thread = 0, vtable = 0;
    if (!safe_read(slots + static_cast<uintptr_t>(slot) * sizeof(uintptr_t), block) ||
        !safe_read(block + 0x1478u, thread) || !safe_read(thread, vtable) || vtable < g_mod.base ||
        vtable >= g_mod.base + g_mod.image_size)
        return 0u;
    return thread;
}

uint32_t running_script()
{
    const uintptr_t slots = static_cast<uintptr_t>(__readgsqword(0x58u));
    const int slot = g_mod.tls_slot.load(std::memory_order_relaxed);
    uintptr_t thread = slot >= 0 ? script_thread_in_slot(slots, slot) : 0u;
    for (int i = 0; thread == 0u && i < 128; ++i) {
        thread = script_thread_in_slot(slots, i);
        if (thread != 0u)
            g_mod.tls_slot.store(i, std::memory_order_relaxed);
    }
    uintptr_t owner = 0;
    uint32_t hash = 0;
    if (thread != 0u && safe_read(thread + 0x08u, owner))
        safe_read(owner + 0x2B8u, hash);
    return hash;
}

int tier_of(float volume)
{
    return volume < 0.5f ? 0 : volume < 0.875f ? 1 : 2;
}

EntityHandle entity_argument(const NativeFrame* frame)
{
    return frame->arg_count >= 2 ? EntityHandle{frame->args[0], frame->args[1]} : EntityHandle{};
}

float radio_loudness(const EntityHandle& entity)
{
    uint64_t args[2] = {entity.low, entity.high};
    uint64_t result = 0;
    NativeFrame frame{args, &result, 2};
    g_mod.radio_loudness(&frame);
    float loudness = 0.0f;
    std::memcpy(&loudness, &result, sizeof(loudness));
    return loudness;
}

void* localized_text(uint32_t label)
{
    uint64_t args[3] = {0u, label, 0u};
    uint64_t result = 0;
    NativeFrame frame{args, &result, 3};
    g_mod.create_text(&frame);
    return reinterpret_cast<void*>(result);
}

int wheel_tier()
{
    return tier_of(radio_loudness(g_mod.wheel_entity));
}

void notify(uintptr_t field)
{
    uint64_t args[2] = {kWheelModel, field};
    uint64_t result = 0;
    NativeFrame frame{args, &result, 2};
    g_mod.field_changed(&frame);
}

// The radio tab is the one before the last. The other tabs use the same slot for their own buttons.
bool on_radio_tab(uintptr_t block)
{
    int32_t tab = -1;
    const int count=g_mod.tabs.load();
    return count>=2 && safe_read(block + kTabOffset, tab) && tab == count - 2;
}

void set_row_flags(uintptr_t block, uint8_t shown)
{
    safe_write(block + kVolumeShownOffset, shown);
    safe_write(block + kVolumeEnabledOffset, shown);
}

void notify_row_flags(uintptr_t block)
{
    notify(block + kVolumeShownOffset);
    notify(block + kVolumeEnabledOffset);
}

bool wheel_event(const NativeFrame* frame, uint64_t& address)
{
    if (frame->arg_count < 2 || static_cast<uint32_t>(frame->args[0]) != kWheelModel)
        return false;
    address = frame->args[1];
    return true;
}

void field_changed_detour(NativeFrame* frame)
{
    static thread_local bool refreshing = false;
    const uintptr_t block = g_mod.block.load(std::memory_order_relaxed);
    uint64_t field = 0;
    if (refreshing || !g_mod.connected.load() || block == 0u || g_mod.wheel.load() == Wheel::Other || !wheel_event(frame, field)) {
        g_mod.field_changed(frame);
        return;
    }
    const uintptr_t offset = static_cast<uintptr_t>(field) - block;
    // The title can build the controls before the tune callback. Its next
    // update may be for a neighbouring field rather than the volume label.
    // Never touch the cached model from a timer or the render thread.
    if (offset < kTabOffset || offset > kTierTextOffset) {
        g_mod.field_changed(frame);
        return;
    }
    const bool radio_tab = on_radio_tab(block);
    g_mod.field_changed(frame);
    if (block != g_mod.block.load() || g_mod.wheel != Wheel::Car ||
        !g_mod.connected || radio_tab != on_radio_tab(block)) return;
    if (radio_tab) {
        uint16_t flags{};
        if (!safe_read(block+kVolumeShownOffset,flags)) return;
        const auto now=GetTickCount64();
        const bool first=!g_mod.volume_bound.load();
        const auto deadline=g_mod.settle.load();
        const bool late=!first && deadline && now>=deadline;
        const bool repair=flags!=0x0101;
        if (!first && !late && !repair && offset!=kVolumeLabelOffset &&
            offset!=kTabOffset && offset!=kTierTextOffset) return;
        refreshing=true;
        void* const text = localized_text(kTierLabels[wheel_tier()]);
        if (text && safe_write(block + kTierTextOffset, text)) {
            // Publish the current label before announcing the enabled row.
            notify(block + kTierTextOffset);
            set_row_flags(block, 1u);
            notify_row_flags(block);
            if(first) g_mod.settle=now+100;
            if(late) {g_mod.settle=0; ++g_mod.late;}
            if(repair && !first) ++g_mod.repairs;
            g_mod.volume_bound=true;
            ++g_mod.rows;
        }
        refreshing=false;
    } else if (offset == kTabOffset && !radio_tab) {
        g_mod.volume_bound = false;
        ++g_mod.hides;
        set_row_flags(block, 0u);
        notify_row_flags(block);
    }
}

void array_cleared_detour(NativeFrame* frame)
{
    uint64_t array = 0;
    if (wheel_event(frame, array)) {
        g_mod.volume_bound = false;
        g_mod.block.store(static_cast<uintptr_t>(array), std::memory_order_relaxed);
        g_mod.tabs.store(0, std::memory_order_relaxed);
    }
    g_mod.array_cleared(frame);
}

void array_appended_detour(NativeFrame* frame)
{
    uint64_t array = 0;
    if (wheel_event(frame, array) && static_cast<uintptr_t>(array) == g_mod.block.load(std::memory_order_relaxed))
        g_mod.tabs.fetch_add(1, std::memory_order_relaxed);
    g_mod.array_appended(frame);
}

void radio_tune_callback_detour(NativeFrame* frame)
{
    const EntityHandle entity = entity_argument(frame);
    if (g_mod.connected && entity.low && running_script() == kWheelScript) {
        g_mod.volume_bound = false;
        Wheel wheel = Wheel::Other;
        if (g_mod.vehicle.is(entity)) {
            ++g_mod.binds;
            wheel = Wheel::Car;
        }
        g_mod.wheel_entity = entity;
        g_mod.wheel.store(wheel, std::memory_order_relaxed);
    }
    g_mod.radio_tune_callback(frame);
}

// No global mixer writes. The broadcast plugin controls its own MP3 gain.
// It pins itself before accepting this handshake. Unrelated receivers use
// their original controls and never receive VI Radio gain changes.
using Publish = BOOL (__cdecl*)(int,unsigned,unsigned,unsigned);
void VISE_CALL on_tick(void*, double dt_seconds)
{
    g_mod.since_poll += dt_seconds;
    if (g_mod.since_poll < kPollSeconds) return;
    g_mod.since_poll = 0;
    HMODULE mod = GetModuleHandleW(L"vi-radio-broadcast.asi");
    auto publish = mod ? reinterpret_cast<Publish>(GetProcAddress(mod,"VIRadioVehicleTierV1")) : nullptr;
    if (!publish) { g_mod.connected=false; return; }
    const vise::game::NativeInvoker inv(g_mod.host);
    namespace n = vise::natives;
    auto ped=inv.call<vise::NativeHandle>(n::PLAYER::PLAYER_PED_ID);
    vise::NativeHandle v{};
    if(ped.valid())v=inv.call<vise::NativeHandle>(n::PED::GET_VEHICLE_PED_IS_USING,ped,false);
    if(!v.valid()||!g_mod.vehicle.is({v.lo,v.hi}))g_mod.wheel=Wheel::Other;
    g_mod.vehicle.set(v);
    int level=-1;
    if(v.valid()&&inv.call<bool>(n::AUDIO::_GET_ENTITY_RADIO_IS_ON,v,false))
        level=tier_of(inv.call<float>(n::AUDIO::_GET_ENTITY_RADIO_LOUDNESS,v));
    bool ok=publish(level,g_mod.binds.load(),g_mod.rows.load(),g_mod.hides.load())!=FALSE;
    static unsigned seen=0, repaired=0, settled=0;
    if(seen!=g_mod.binds || repaired!=g_mod.repairs || settled!=g_mod.late){
        seen=g_mod.binds; repaired=g_mod.repairs; settled=g_mod.late;
        if(seen<=5){
            char msg[160];
            snprintf(msg,sizeof msg,"VI Radio UI 0.8.19: opens=%u rows=%u restored=%u settled=%u",seen,g_mod.rows.load(),repaired,settled);
            g_mod.host.log(VISE_LOG_INFO,msg);
        }
    }
    if(g_mod.connected.exchange(ok)!=ok)
        g_mod.host.log(VISE_LOG_INFO,ok?"VI Radio: vehicle UI linked":"VI Radio: vehicle UI detached");
}

bool hook(int index, uint64_t rva, NativeHandler* detour, NativeHandler** original)
{
    auto status=g_mod.host.register_hook(rva, detour, original, &g_mod.hooks[index]);
    if(status==VISE_OK && *original)return true;
    char why[120]{};
    snprintf(why,sizeof why,"VI Radio: VISE hook %d failed (%s)", index, vise_status_name(status));
    g_mod.host.log(VISE_LOG_WARN,why);
    return false;
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK)
        return status;
    if (g_mod.host)
        return VISE_ERR_ALREADY_REGISTERED;
    if (const auto status = vise::fill_info(info, "VI Radio Vehicle UI", "0.8.19", "VI Radio / realdegrees"); status != VISE_OK)
        return status;

    g_mod.host = api;

    vise_target_image_info_v1 image{};
    image.size = sizeof(image);
    if (!api.has_hooks() || !api.has_natives() || api.target_image(&image) != VISE_OK || image.base_address == 0u) {
        api.log(VISE_LOG_WARN, "VI Radio Vehicle UI: no hooks, natives or game image; inactive");
        return VISE_OK;
    }
    if (image.coff_timestamp != kGameTimestamp || image.image_size != 0xB06D000u || GetModuleHandleW(L"VolumeTiers.asi")) {
        api.log(VISE_LOG_WARN, "VI Radio Vehicle UI: not game build 1.0.2.1; inactive");
        return VISE_OK;
    }
    g_mod.base = static_cast<uintptr_t>(image.base_address);
    g_mod.image_size = static_cast<uintptr_t>(image.image_size);
    g_mod.create_text = reinterpret_cast<NativeHandler*>(g_mod.base + kCreateTextRva);
    g_mod.radio_loudness = reinterpret_cast<NativeHandler*>(g_mod.base+kRadioLoudnessRva);

    if (!hook(0, kFieldChangedRva, &field_changed_detour, &g_mod.field_changed) ||
        !hook(1, kArrayClearedRva, &array_cleared_detour, &g_mod.array_cleared) ||
        !hook(2, kArrayAppendedRva, &array_appended_detour, &g_mod.array_appended) ||
        !hook(3, kRadioTuneCallbackRva, &radio_tune_callback_detour, &g_mod.radio_tune_callback) ||
        api.register_tick(&on_tick, nullptr, &g_mod.tick)!=VISE_OK) {
        for (vise_handle_t& handle : g_mod.hooks) {
            if (handle.id != 0u)
                (void)api.unregister_hook(handle);
            handle = {};
        }
        api.log(VISE_LOG_WARN, "VI Radio Vehicle UI: a hook failed; inactive");
        return VISE_OK;
    }

    api.log(VISE_LOG_INFO, "VI Radio Vehicle UI: ready");
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (g_mod.host.get() != host)
        return;
    if(g_mod.tick.id)(void)g_mod.host.unregister_tick(g_mod.tick);
    for (vise_handle_t& handle : g_mod.hooks) {
        if (handle.id != 0u)
            (void)g_mod.host.unregister_hook(handle);
        handle = {};
    }
    g_mod.connected=false;
    g_mod.tick = {};
    g_mod.host = vise::Host(nullptr);
}

// VI Radio 1.0.0, adapted for multi-station live radio by adirectx, 2026-12-28.
// SPDX-License-Identifier: GPL-3.0-or-later
// Upstream credits and separate component terms are in README.md.
#include "wheel_ui.hpp"
#include "car.hpp"
#include "game_audio.hpp"
#include "text_hook.hpp"
#include "song_hook.hpp"
#include <vise_game.hpp>
#include <windows.h>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <string>

#pragma comment(lib,"user32.lib")
namespace bridge16 {
std::atomic<bool> armed{};
std::atomic<ULONGLONG> last{};
std::atomic<int> tier{-1};
std::atomic<unsigned> binds{},rows{},hides{};
}
extern "C" __declspec(dllexport) BOOL __cdecl VIRadioVehicleTierV1(int level,unsigned binds,unsigned rows,unsigned hides){
    if(!bridge16::armed||level< -1||level>2)return FALSE;
    bridge16::tier=level;bridge16::binds=binds;bridge16::rows=rows;bridge16::hides=hides;
    bridge16::last=GetTickCount64();
    return TRUE;
}
namespace {
void logf(const char*,...);
void volume_tick(bool vehicle,const vise::game::NativeInvoker& inv){
    static car::Toggle toggle;
    DWORD pid=0;GetWindowThreadProcessId(GetForegroundWindow(),&pid);
    const auto now=GetTickCount64();
    const bool active=vehicle&&pid==GetCurrentProcessId();
    car::vehicle=active;
    const bool open=active&&car::inMenu(now);
    using Bridge=unsigned(*)(BOOL);
    static Bridge poll=nullptr;
    static BOOL (*down)()=nullptr;
    static ULONGLONG retry=0;
    if(!poll&&now>=retry){
        retry=now+1000;
        if(auto ds=GetModuleHandleW(L"DualSenseAudio.dll")){
            poll=reinterpret_cast<Bridge>(GetProcAddress(ds,"DSA_RadioWheelV1"));
            down=reinterpret_cast<BOOL(*)()>(GetProcAddress(ds,"DSA_RadioWheelHeld"));
        }
    }
    const auto status=poll?poll(open):0u;
    car::bridge=status!=0;

    bool key=(GetAsyncKeyState(VK_F7)&0x8000)!=0;
    const bool forwarded=down&&down();
    const auto pad=buttons::read(open,open&&inv.call<bool>(vise::natives::PAD::IS_USING_KEYBOARD_AND_MOUSE,0),status!=0,forwarded,now);
    bool held=active&&(forwarded||key||pad.down);
    const bool edge=pad.edge;
    if(!active)toggle.key=false;
    if(wheelui::held.load()&&!held&&now>105&&wheelui::pressedAt.load()+105<now)
        wheelui::pressedAt=now-105;
    wheelui::held=held;
    wheelui::request(active&&(open||status==2),now);
    static int last=-1;
    const int current=wheelui::radius.load();
    if(last!=current){
        logf("RadioWheel panel=%d menu=%d bridge=%u level=%d error=%u hid=%02x packets=%u presses=%u",current,int(open),status,car::level.load()+1,wheelui::error.load(),buttons::reportId.load(),buttons::packets.load(),buttons::presses.load());
        last=current;
    }
    if(active&&toggle.hit(active,open||status==2,key,status==2||edge)){
        wheelui::pressedAt=now;
        bool saved=car::cycle(now);

        logf("RadioWheel volume=%d source=%s saved=%d tick=%llu",car::level.load()+1,edge?(buttons::icon==2?"Y":"Triangle"):status==2?"Bridge":"F7",int(saved),now);
    }
}
vise::Host host_api(nullptr);
vise_handle_t tick_handle{};
std::wstring index_path;
bool hooked = false, subscribed = false;
int selected = -1;
double retry = 0.0, status_timer = 0.0;
unsigned attempts = 0;
bool text_installed = false, captions_ready = false;
std::atomic<bool> label_hit_logged{false};
constexpr uint32_t template_label = 0xFD094486u;
long long previous = 0, previous_missed = 0;
std::array<uint64_t, 24> previous_world{};
uint32_t reported_station = 0, reported_track = UINT32_MAX;

void logf(const char* fmt, ...) {
    std::array<char, 420> message{};
    va_list args;
    va_start(args, fmt);
    vsnprintf(message.data(), message.size(), fmt, args);
    va_end(args);
    host_api.log(VISE_LOG_INFO, message.data());
}

std::wstring module_dir() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_dir), &self)) return {};
    std::array<wchar_t, 32768> path{};
    const auto len = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
    if (!len || len >= path.size()) return {};
    const std::wstring full(path.data(), len);
    return full.substr(0, full.find_last_of(L"\\/"));
}

// Keep a small, local, cross-session history of decoded vehicle music.
std::filesystem::path history;
static void historyTick(int station){
    static int prev=-1;static uint32_t previousTrack=UINT32_MAX;
    if(station<0||!fm::game_audio_custom_heard(650))return;
    auto id=fm::game_audio_playing_track();
    if(id>=fm::game_audio_track_count(station)||(prev==station&&id==previousTrack))return;
    prev=station;previousTrack=id;
    try{
        std::error_code ec;
        auto size=std::filesystem::file_size(history,ec);
        if(!ec&&size>4u*1024u*1024u)return;
        std::ofstream out(history,std::ios::app|std::ios::binary);
        if(!out)return;
        if(ec||!size)out<<"\xef\xbb\xbfLocal time\tSession\tStation\tArtist\tTitle\tPosition (ms)\r\n";
        SYSTEMTIME tm{};GetLocalTime(&tm);char stamp[48]{};
        snprintf(stamp,sizeof stamp,"%04u-%02u-%02u %02u:%02u:%02u",tm.wYear,tm.wMonth,tm.wDay,tm.wHour,tm.wMinute,tm.wSecond);
        out<<stamp<<'\t'<<GetCurrentProcessId()<<'\t'<<fm::game_audio_display_name(station)<<'\t'
           <<fm::game_audio_track_label(station,id,true)<<'\t'<<fm::game_audio_track_label(station,id,false)
           <<'\t'<<fm::game_audio_broadcast_position_ms(station)<<"\r\n";
    }catch(...){/* Local history is optional. */}
}
void VISE_CALL tick(void*, double dt) {
    if (!hooked && (retry -= dt) <= 0.0 && attempts < 12) {
        ++attempts;
        retry = 2.0;
        hooked = fm::game_audio_install(&logf, index_path);
        if (hooked) {
            logf("VI Ola audio test: native PCM replacement ready");
            HMODULE module = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                   reinterpret_cast<LPCWSTR>(&tick), &module)) {
                text_installed = fm::text_hook_install(&logf, template_label);
                if (text_installed) fm::song_hook_install(&logf);
                bridge16::armed=GetPrivateProfileIntW(L"Vehicle",L"NativeRow",1,car::ini.c_str())!=0;
            }
        }
    }
    if (!hooked) return;
    const vise::game::NativeInvoker inv(host_api);
    const int32_t index = inv.call<int32_t>(vise::natives::AUDIO::GET_PLAYER_RADIO_STATION_INDEX);
    const uint32_t hash = inv.call<uint32_t>(vise::natives::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
    vise::NativeHandle vehicle{};
    const auto player_ped = inv.call<vise::NativeHandle>(vise::natives::PLAYER::PLAYER_PED_ID);
    if (player_ped.valid())
        vehicle = inv.call<vise::NativeHandle>(vise::natives::PED::GET_VEHICLE_PED_IS_USING, player_ped, false);
    int station = -1;
    for (size_t i = 0; vehicle.valid() && i < fm::game_audio_station_count(); ++i) {
        if (fm::game_audio_station_hash(i) == hash && fm::game_audio_track_count(i)) {
            station = static_cast<int>(i);
            break;
        }
    }
    static car::Tuned tuned;
    auto stamp=bridge16::last.load();
    const auto nowUi=GetTickCount64();
    static const ULONGLONG waitUntil=nowUi+2500;
    const bool nativeUi=stamp && nowUi-stamp<=1700;
    const bool waiting=bridge16::armed&&!stamp&&nowUi<waitUntil;
    static int ui=-1, priorTier=-2;
    static unsigned oldBinds=0,oldRows=0,oldHidden=0;
    if(!waiting && ui!=int(nativeUi)){
        logf("RadioWheel 0.8.16 UI=%s",nativeUi?"VISE native":"legacy fallback (no VISE link)");
        ui=int(nativeUi);
    }
    if(nativeUi){
        car::vehicle=false;
        wheelui::requested=0;
        int tier=bridge16::tier.load();
        if(tier>=0 && tier<3)car::level=tier;
        unsigned bound=bridge16::binds.load(),shown=bridge16::rows.load(),hidden=bridge16::hides.load();
        if(tier!=priorTier||(!oldRows&&shown)||(!oldBinds&&bound)||(!oldHidden&&hidden)){
            logf("RadioWheel native level=%d binds=%u rows=%u hides=%u",tier+1,bound,shown,hidden);
            priorTier=tier;oldRows=shown;oldBinds=bound;oldHidden=hidden;
        }
    }else if(!waiting){
        volume_tick(tuned.ready(station>=0,nowUi),inv);
    }
    if (text_installed) fm::song_hook_set_vehicle(vehicle.lo, vehicle.hi);
    if (station != selected) {
        selected = station;
        fm::game_audio_select_station(selected);
        fm::song_hook_set_tuned_station(selected >= 0 ? hash : 0);
        if (selected >= 0)
            logf("VI Radio: %s index=%d hash=%08X, live position %u ms", fm::game_audio_station_name(selected),
                 index, hash, fm::game_audio_broadcast_position_ms(selected));
    }
    if (text_installed && !captions_ready) {
        (void)inv.call<bool>(vise::natives::HUD::DOES_TEXT_LABEL_EXIST, template_label);
        captions_ready = fm::text_hook_have_template() && fm::text_hook_build(&logf);
    }
    if (fm::song_hook_last_answer_ms() && !label_hit_logged.exchange(true))
        logf("VI Radio: wheel requested replacement song label");
    const auto source = selected >= 0 ? hash : fm::song_hook_recent_world_station();
    static ULONGLONG markerLast[6]{};
    for(unsigned i=0;i<6;i++){
        auto t=car::markers[i].exchange(0,std::memory_order_relaxed);
        if(!t||t<=markerLast[i]+180)continue;
        markerLast[i]=t;
        if(i==5&&!source&&!vehicle.valid())continue;
        logf("RadioUI tick=%llu vehicle=%d station=%08X key=%08X",t,int(vehicle.valid()),source,car::markerKeys[i]);
    }
    constexpr uint32_t retro_hash = 0xA9A65866u;
    constexpr uint32_t stockyard_hash = 0xCBECB4F9u;
    constexpr uint32_t maximum_hash = 0x5869FB39u;
    if (source != 0x2D31AB60u && source != retro_hash && source != stockyard_hash && source != maximum_hash) {
        reported_station = 0;
        reported_track = UINT32_MAX;
    } else {
        for (size_t i = 0; i < fm::game_audio_station_count(); ++i) {
            if (fm::game_audio_station_hash(i) != source) continue;
            const auto track = selected >= 0 && fm::game_audio_custom_heard(650)
                ? fm::game_audio_playing_track() : fm::game_audio_world_track(i, 650);
            if (source != reported_station || track != reported_track) {
                reported_station = source;
                reported_track = track;
                if (track < fm::game_audio_track_count(i))
                    logf("VI Radio test: %s %u/%u [%u ms] %s", fm::game_audio_station_name(i),
                         track + 1, fm::game_audio_track_count(i), fm::game_audio_broadcast_position_ms(i),
                         fm::game_audio_track_label(i, track, false).c_str());
                else
                    logf("VI Radio test: %s waiting for replacement audio [%u ms]",
                         fm::game_audio_station_name(i), fm::game_audio_broadcast_position_ms(i));
            }
            break;
        }
    }
    if ((status_timer += dt) >= 3.0) {
        status_timer = 0.0;
        historyTick(selected);
        const auto name_hits = fm::text_hook_station_hits();
        for (size_t i = 0; i < previous_world.size(); ++i) {
            const auto world = fm::game_audio_world_packets(i);
            if (world != previous_world[i]) {
                logf("VI Radio world: %s packets=%llu", fm::game_audio_station_name(i),
                     static_cast<unsigned long long>(world - previous_world[i]));
                previous_world[i] = world;
            }
        }
        if ((name_hits & (1u << 3)) || hash == retro_hash || fm::song_hook_recent_world_station() == retro_hash)
            logf("VI Radio Retro: wheel entity=%08X, player tuning=%08X, vehicle=%d, confirmed world track=%u",
                 fm::song_hook_recent_world_station(), hash, vehicle.valid() ? 1 : 0, fm::game_audio_world_track(3, 650));
        if (source == retro_hash || source == maximum_hash) fm::game_audio_report_recent_banks(&logf);
        if (name_hits) logf("VI Radio: dictionary served station names (mask=%06X)", name_hits);
        long long replaced = 0, missed = 0;
        fm::game_audio_stats(&replaced, &missed);
        if (missed != previous_missed) {
            logf("VI Radio: player audio buffer misses=%lld delta=%lld", missed, missed - previous_missed);
            previous_missed = missed;
        }
        if (replaced != previous || selected >= 0) {
            logf("VI Ola audio test: replaced_packets=%lld delta=%lld", replaced, replaced-previous);
            previous = replaced;
        }
    }
}
}

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK) return status;
    if (const auto status = vise::fill_info(info, "vi-radio-broadcast", "0.8.16", "local radio test"); status != VISE_OK)
        return status;
    host_api = api;
    const auto folder = module_dir();
    if (folder.empty() || !api.has_natives()) {
        logf("VI Radio: missing plugin directory or native capability");
        return VISE_OK;
    }
    car::init(folder);
    history=std::filesystem::path(folder)/L"radio-history.tsv";
    auto game=std::filesystem::path(folder).parent_path().parent_path().parent_path()/L"Game";
    std::ifstream config(std::filesystem::path(folder).parent_path().parent_path()/L"game-dir.txt");
    std::string path;
    if(std::getline(config,path)&&!path.empty()){
        if(path.starts_with("\xef\xbb\xbf"))path.erase(0,3);
        auto root=std::filesystem::u8path(path);
        if(root.is_absolute())game=root;
    }
    logf("RadioWheel 0.8.16 original click=%d",int(car::prepareClick(game/L"audio.rpf")));
    const auto directory = folder + L"\\radio-broadcast";
    const auto live = folder + L"/radio-live";
    unsigned stations = 0, tracks = 0;
    for (size_t i = 0; i < fm::game_audio_station_count(); ++i) {
        if (!fm::game_audio_load_broadcast(i, directory, live)) {
            logf("VI Radio: pack unavailable for %s", fm::game_audio_station_name(i));
            continue;
        }
        ++stations;
        tracks += fm::game_audio_track_count(i);
        logf("VI Radio: loaded %s (%s), %u tracks, %llu ms", fm::game_audio_station_name(i),
             fm::game_audio_is_live(i) ? "direct MP3" : "PCM",
             fm::game_audio_track_count(i), static_cast<unsigned long long>(fm::game_audio_broadcast_duration_ms(i)));
    }
    logf("VI Radio: loaded %u stations / %u tracks", stations, tracks);
    const auto index = folder + L"/radio-live-index.lsix";
    index_path = std::filesystem::exists(index) ? index : directory + L"/all-index.lsix";
    const auto result = api.register_tick(&tick, nullptr, &tick_handle);
    subscribed = result == VISE_OK;
    if (subscribed) {
        const bool car_only = std::filesystem::exists(live + L"/car-only");
        fm::game_audio_start_live(car_only, live, &logf);
        logf("VI Radio: separate player MP3 buffer; world audio %s", car_only ? "disabled for diagnostics" : "enabled");
    }
    return result;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    if (host_api.get() != host) return;
    bridge16::armed=false;
    wheelui::stop=true;
    fm::game_audio_select_station(-1);
    fm::song_hook_set_vehicle(0, 0);
    fm::song_hook_set_tuned_station(0);
    fm::text_hook_disable();
    fm::game_audio_uninstall();
    if (subscribed) host_api.unregister_tick(tick_handle);
    host_api = vise::Host(nullptr);
}


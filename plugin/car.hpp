#include <filesystem>
#include <fstream>
#include <opus.h>
#pragma once
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <string>
namespace car {
inline std::atomic<int> level{1};
inline std::atomic<ULONGLONG> wheel{},notice{};
inline float gains[3]={.630957f,1.412538f,1.995262f};
inline std::atomic<bool> vehicle{},bridge{};
inline std::atomic<ULONGLONG> stationText{},offText{},promptAt{};
inline std::atomic<unsigned> offHash{}, rendered{};
inline bool recent(ULONGLONG now,ULONGLONG at){
    return at&&now>=at&&now-at<=270;
}
inline bool inMenu(ULONGLONG now){
    return vehicle&&(recent(now,wheel)||recent(now,stationText));
}
inline bool isOff(unsigned h){
    return h==0x9d0e24fd;
}
// Only timestamp existing menu queries. No rendering, I/O or stack walks on the audio thread.
inline constexpr unsigned markerKeys[]={0xd1b837ab,0xbec691c8,0xec91ed5e,0x9d0e24fd,0x720634fe,0xd71a583b};
inline std::atomic<ULONGLONG> markers[6]{};
inline void mark(unsigned hash){
    for(unsigned i=0;i<5;i++)if(markerKeys[i]==hash){
        markers[i].store(GetTickCount64(),std::memory_order_relaxed);return;
    }
}
inline constexpr unsigned samples=24960;
inline float tick[samples]{};
inline std::atomic<ULONGLONG> clickAt{};
inline bool prepareClick(const std::filesystem::path& path){
    std::ifstream f(path,std::ios::binary);
    unsigned char b[2048];
    f.seekg(10646888448ll+4328032);
    if(!f.read((char*)b,sizeof b))return false;
    unsigned crc=~0u;
    if(b[0]!=160||b[1])return false;
    for(int i=2;i<162;i++){
        crc^=b[i];
        for(int k=0;k<8;k++)crc=(crc>>1)^((crc&1)?0xedb88320u:0);
    }
    if(~crc!=0xd71a583b)return false;
    int err;
    auto d=opus_decoder_create(48000,1,&err);
    if(!d)return false;
    float pcm[samples]{};
    unsigned used=0;
    for(unsigned i=0;i+2<=sizeof b&&used<samples;){
        unsigned n=b[i]+256*b[i+1];i+=2;
        if(!n||i+n>sizeof b)break;
        int count=opus_decode_float(d,b+i,n,pcm+used,samples-used,0);
        if(count<=0)break;
        used+=count;i+=n;
    }
    opus_decoder_destroy(d);
    if(used!=samples)return false;
    for(unsigned j=0;j<samples;j++)tick[j]=std::clamp(pcm[j]*.80f,-.80f,.80f);
    return true;
}
struct Click {
    unsigned cursor=samples;
    void start(ULONGLONG now){
        auto when=clickAt.exchange(0);
        if(when&&now>=when&&now-when<300)cursor=0;
    }
    void mix(float& l,float& r){
        if(cursor>=samples)return;
        float v=tick[cursor++];
        float headroom=1.f-std::abs(v);
        l=l*headroom+v;r=r*headroom+v;
    }
};
inline float russian=.707946f;
inline std::wstring ini;
inline void init(const std::wstring& folder){

    ini=folder+L"/radio-levels.ini";
    auto get=[](const wchar_t* key,int def,int lo,int hi){
        return std::clamp(int(GetPrivateProfileIntW(L"Vehicle",key,def,ini.c_str())),lo,hi);
    };
    level=get(L"Level",2,1,3)-1;
    auto gain=[](int db){return std::pow(10.f,db/20.f);};
    gains[0]=gain(get(L"LowDB",-8,-20,6));
    gains[1]=gain(get(L"MediumDB",3,-20,6));
    gains[2]=gain(get(L"HighDB",9,-20,10));
    russian=gain(get(L"WWFMTrimDB",-3,-12,0));
}
struct Tuned {
    ULONGLONG since{};
    bool ready(bool on,ULONGLONG now){
        if(!on){since=0;return false;}
        if(!since)since=now;
        return now-since>=120;
    }
};
struct Toggle {
    bool key{};
    bool hit(bool active,bool open,bool k,bool edge){
        bool change=active&&((k&&!key)||(open&&edge));
        key=k;return change;
    }
};
inline bool cycle(ULONGLONG now){
    level=(level.load()+1)%3;notice=now+1350;clickAt=now;
    return WritePrivateProfileStringW(L"Vehicle",L"Level",std::to_wstring(level.load()+1).c_str(),ini.c_str())!=0;
}
struct Stereo {
    float volume=1,limiter=1;
    void reset(float target){volume=target;limiter=1;}
    void apply(float &l,float &r,float target){
        volume+=(target-volume)*.0015f;
        const float peak=std::max(std::abs(l),std::abs(r))*volume;
        const float want=peak>.955f?.955f/peak:1.f;
        limiter=std::min(want,limiter+.00010f*(1.f-limiter));
        l*=volume*limiter;r*=volume*limiter;
    }
};
}


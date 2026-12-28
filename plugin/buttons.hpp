#pragma once
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <Xinput.h>
#include <atomic>
#include <string>
#include <vector>
#pragma comment(lib,"hid.lib")
#pragma comment(lib,"setupapi.lib")
#pragma comment(lib,"xinput.lib")
namespace buttons {
inline std::atomic<int> icon{};
inline int choose(bool kb,bool ps,bool xbox,bool tri,bool y,int last){
    if(tri)return 1;
    if(y)return 2;
    if(kb)return 0;
    if(ps&&xbox)return last==2?2:1;
    return ps?1:xbox?2:0;
}
inline std::atomic<bool> connected{}, held{};
inline std::atomic<ULONGLONG> pressed{},enabledUntil{};
inline std::atomic<unsigned> packets{},presses{};
inline std::atomic<int> reportId{};
inline int triangle(const BYTE* b,DWORD n,bool usb){
    if(n<10)return -1;
    if(b[0]==0x31 && !usb && (b[1]&15)==1)return (b[9]>>7)&1;
    if(b[0]==1)return (b[usb?8:5]>>7)&1;
    return -1;
}
struct Changes{
    bool armed=false;
    void sample(bool value,ULONGLONG now){
        held=value;
        if(!value)armed=true;
        else if(armed){
            armed=false;
            if(now<enabledUntil.load()){pressed=now;++presses;}
        }
    }
};
// Only an input handle is needed. The game retains its own independent HID stream.
struct Reader{
    HANDLE device=INVALID_HANDLE_VALUE;
    OVERLAPPED ov{};
    BYTE data[1024]{};
    DWORD length=0;
    bool usb=false,pending=false;
    ULONGLONG retry=0,last=0;
    Changes changes;
    void close(){
        if(device!=INVALID_HANDLE_VALUE){
            if(pending){
                DWORD got=0;
                CancelIoEx(device,&ov);
                GetOverlappedResult(device,&ov,&got,TRUE);
            }
            CloseHandle(device);
        }
        device=INVALID_HANDLE_VALUE;
        pending=false;changes={};connected=false;held=false;pressed=0;
    }
    ~Reader(){close();if(ov.hEvent)CloseHandle(ov.hEvent);}
    bool connect(){
        if(!ov.hEvent)ov.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        if(!ov.hEvent)return false;
        GUID guid;HidD_GetHidGuid(&guid);
        auto set=SetupDiGetClassDevsW(&guid,nullptr,nullptr,DIGCF_DEVICEINTERFACE|DIGCF_PRESENT);
        if(set==INVALID_HANDLE_VALUE)return false;
        SP_DEVICE_INTERFACE_DATA iface{sizeof(iface)};
        for(DWORD i=0;SetupDiEnumDeviceInterfaces(set,nullptr,&guid,i,&iface);++i){
            DWORD size=0;
            SetupDiGetDeviceInterfaceDetailW(set,&iface,nullptr,0,&size,nullptr);
            if(size<sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W))continue;
            std::vector<BYTE> mem(size);
            auto d=reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(mem.data());
            d->cbSize=sizeof(*d);
            if(!SetupDiGetDeviceInterfaceDetailW(set,&iface,d,size,nullptr,nullptr))continue;
            std::wstring path=d->DevicePath;
            CharLowerBuffW(path.data(),(DWORD)path.size());
            bool wire=path.find(L"vid_054c&pid_0ce6")!=path.npos||path.find(L"vid_054c&pid_0df2")!=path.npos;
            if(!wire&&(device!=INVALID_HANDLE_VALUE||(path.find(L"054c_pid&0ce6")==path.npos&&path.find(L"054c_pid&0df2")==path.npos)))continue;
            HANDLE h=CreateFileW(d->DevicePath,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_FLAG_OVERLAPPED,nullptr);
            if(h==INVALID_HANDLE_VALUE)continue;
            PHIDP_PREPARSED_DATA prep=nullptr;HIDP_CAPS caps{};
            if(HidD_GetPreparsedData(h,&prep)){HidP_GetCaps(prep,&caps);HidD_FreePreparsedData(prep);}
            if(caps.UsagePage!=1||caps.Usage!=5||caps.InputReportByteLength<10||caps.InputReportByteLength>sizeof data){
                CloseHandle(h);continue;
            }
            if(device!=INVALID_HANDLE_VALUE)CloseHandle(device);
            device=h;usb=wire;length=caps.InputReportByteLength;
            if(wire)break;
        }
        SetupDiDestroyDeviceInfoList(set);
        return device!=INVALID_HANDLE_VALUE;
    }
    // Called on the UI worker. Never wait for a report on the game thread.
    void pump(ULONGLONG now){
        if(now>=enabledUntil.load()){
            if(device!=INVALID_HANDLE_VALUE)close();
            return;
        }
        if(device==INVALID_HANDLE_VALUE){
            if(now<retry)return;
            if(!connect()){retry=now+1200;return;}
            last=now;
        }
        for(unsigned i=0;i<64;i++){
            DWORD n=0;
            if(pending){
                if(!GetOverlappedResult(device,&ov,&n,FALSE)){
                    if(GetLastError()==ERROR_IO_INCOMPLETE&&now-last<600)return;
                    close();retry=now+300;return;
                }
                pending=false;
            }else{
                ResetEvent(ov.hEvent);
                if(!ReadFile(device,data,length,&n,&ov)){
                    if(GetLastError()==ERROR_IO_PENDING){pending=true;return;}
                    close();retry=now+300;return;
                }
            }
            int v=triangle(data,n,usb);
            if(v>=0){
                last=now;connected=true;reportId=data[0];++packets;
                changes.sample(v!=0,now);
            }
        }
    }
};
struct Input{bool down,edge;};
inline Input read(bool open,bool kb,bool bridge,bool bridgeDown,ULONGLONG now){
    static UINT xi=0;
    static bool ms=false,previous=false;
    static ULONGLONG next{};
    enabledUntil=open&&!bridge?now+140:0;
    auto when=pressed.exchange(0);
    if(!open){previous=false;return {};}
    if(now>=next){
        next=now+1200;ms=false;
        XINPUT_STATE s{};
        for(UINT i=0;i<4;i++)if(XInputGetState(i,&s)==0){xi=i;ms=true;break;}
    }
    XINPUT_STATE s{};
    bool y=ms&&XInputGetState(xi,&s)==0&&(s.Gamepad.wButtons&XINPUT_GAMEPAD_Y);
    bool tri=held.load();
    bool tapped=when&&when<=now+16&&when+200>=now;
    icon=choose(kb,connected||bridge,ms,tri||tapped||bridgeDown,y,icon.load());
    bool edge=tapped||(y&&!previous&&!tri);
    previous=y;
    return {!bridge&&(tri||y),!bridge&&edge};
}
}

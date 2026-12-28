#pragma once
#include "car.hpp"
#include "buttons.hpp"
#include <thread>
#include <objidl.h>
#include <gdiplus.h>
#pragma comment(lib,"gdiplus.lib")
#pragma comment(lib,"gdi32.lib")
namespace wheelui {
inline std::atomic<bool> held{};
inline std::atomic<ULONGLONG> pressedAt{};
inline float motion(ULONGLONG age,bool down){
    if(age<48)return float(age)/48;
    if(down||age<105)return 1.f;
    return std::clamp(1.f-float(age-105)/95.f,0.f,1.f);
}
inline int phaseAt(ULONGLONG start,ULONGLONG now,bool down){
    if(!start)return 0;
    const auto age=now>start?now-start:0;
    return std::max(age<48?1:0,int(motion(age,down)*12));
}
inline int shownLevel(int previous,int current,float depth){
    return previous>=0 && depth>0.01f ? previous : current;
}
inline std::atomic<ULONGLONG> requested{};
inline std::atomic<int> radius{};
inline std::atomic<bool> stop{};
inline std::atomic<unsigned> error{};
inline bool paint(HWND window,POINT at,int r,int width,int mode,float press){
    using namespace Gdiplus;
    int h=3*r;
    BITMAPINFO bi{};bi.bmiHeader={sizeof(BITMAPINFOHEADER),width,-h,1,32,BI_RGB};
    HDC dc=CreateCompatibleDC(nullptr);void* pixels=nullptr;
    auto bmp=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&pixels,nullptr,0);
    if(!bmp){error=GetLastError();DeleteDC(dc);return false;}
    auto old=SelectObject(dc,bmp);
    {
        Bitmap image(width,h,width*4,PixelFormat32bppPARGB,(BYTE*)pixels);
        Graphics g(&image);g.Clear(Color(0,0,0,0));g.SetSmoothingMode(SmoothingModeAntiAlias);
        SolidBrush white(Color(255,251,250,247));
        Pen black(Color(255,7,5,9),r*.19f);
        const float x=1.5f*r,y=1.5f*r;
        float size=r*(1.f-.13f*press);
        Pen circle(Color(255,int(7+press*115),int(5+press*115),int(9+press*115)),r*.10f);
        g.FillEllipse(&white,x-size,y-size,size*2,size*2);
        g.DrawEllipse(&circle,x-size,y-size,size*2,size*2);
        int grey=int(7+press*158);
        Pen symbol(Color(255,grey,grey,grey),size*.17f);
        PointF points[]={{x,y-.62f*size},{x-.56f*size,y+.38f*size},{x+.56f*size,y+.38f*size}};
        if(buttons::icon==1)g.DrawPolygon(&symbol,points,3);
        else {
            FontFamily face(L"Arial");
            GraphicsPath key;RectF box;
            key.AddString(buttons::icon==2?L"Y":L"F7",-1,&face,FontStyleBold,40,PointF(0,0),nullptr);
            key.GetBounds(&box);
            float z=std::min(1.48f*size/box.Width,1.22f*size/box.Height);
            Matrix m(z,0,0,z,x-z*(box.X+box.Width/2),y-z*(box.Y+box.Height/2));
            key.Transform(&m);SolidBrush ink(Color(255,grey,grey,grey));g.FillPath(&ink,&key);
        }
        FontFamily font(L"Arial");
        const wchar_t* labels[]={L"ГРОМКОСТЬ (НИЗКАЯ)",L"ГРОМКОСТЬ (СРЕДНЯЯ)",L"ГРОМКОСТЬ (ВЫСОКАЯ)"};
        GraphicsPath text;RectF bounds;
        text.AddString(labels[mode],-1,&font,FontStyleBold,60,PointF(0,0),nullptr);
        text.GetBounds(&bounds);
        GraphicsPath reference;RectF ref;
        reference.AddString(labels[1],-1,&font,FontStyleBold,60,PointF(0,0),nullptr);
        reference.GetBounds(&ref);
        float sy=1.54f*r/ref.Height,sx=std::min(15.45f*r/ref.Width,(width-3.5f*r)/bounds.Width);
        Matrix mat(sx,0,0,sy,3.18f*r-sx*bounds.X,y-sy*(bounds.Y+bounds.Height*.5f));
        text.Transform(&mat);black.SetLineJoin(LineJoinRound);g.DrawPath(&black,&text);g.FillPath(&white,&text);
    }
    POINT zero{};SIZE size{width,h};BLENDFUNCTION blend{AC_SRC_OVER,0,255,AC_SRC_ALPHA};
    bool ok=UpdateLayeredWindow(window,nullptr,&at,&size,dc,&zero,0,&blend,ULW_ALPHA);
    error=ok?0:GetLastError();
    SelectObject(dc,old);DeleteObject(bmp);DeleteDC(dc);return ok;
}
struct Layout{POINT at;int r,width;};
inline Layout position(int w,int h,POINT pt){
    // Native row is centred at (client centre + 469,120) at 2560x1440.
    const double scale=std::min(w/2560.,h/1440.);
    int r=std::max(4,int(std::lround(20*scale)));
    int x=w/2+int(std::lround(469*scale));
    int y=int(std::lround(177*scale));
    return {{pt.x+x-3*r/2,pt.y+y-3*r/2},r,21*r};
}
inline HWND createPanel(HWND parent){
    auto window=CreateWindowExW(WS_EX_LAYERED|WS_EX_NOACTIVATE|WS_EX_TRANSPARENT|WS_EX_TOOLWINDOW,
        L"STATIC",L"",WS_POPUP,0,0,1,1,parent,nullptr,GetModuleHandleW(nullptr),nullptr);
    if(!window)error=GetLastError();
    return window;
}
inline void run(){
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Gdiplus::GdiplusStartupInput input;ULONG_PTR cookie{};
    if(Gdiplus::GdiplusStartup(&cookie,&input,nullptr)!=Gdiplus::Ok){radius=-3;return;}
    HWND panel=nullptr,parent=nullptr;int last=-1;RECT prior{};
    Layout layout{};int prev=-1,device=-1;
    buttons::Reader reader;
    while(!stop){
        MSG msg;while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}
        HWND win=GetForegroundWindow();DWORD pid=0;GetWindowThreadProcessId(win,&pid);
        RECT client{};GetClientRect(win,&client);POINT pt{};ClientToScreen(win,&pt);
        RECT box{pt.x,pt.y,client.right,client.bottom};
        auto now=GetTickCount64();
        if(pid!=GetCurrentProcessId()||now>=requested||client.right<480||client.bottom<270||IsIconic(win)||
           (panel&&(win!=parent||!EqualRect(&box,&prior)))){
            reader.close();
            if(panel)DestroyWindow(panel);
            panel=nullptr;radius=0;last=-1;prev=-1;
            Sleep(30);continue;
        }
        if(!panel){
            parent=win;prior=box;panel=createPanel(win);
            if(!panel){radius=-2;Sleep(250);continue;}
            layout=position(client.right,client.bottom,pt);
        }
        reader.pump(now);
        const int current=car::level.load();
        const auto start=pressedAt.load();
        const int phase=phaseAt(start,now,held.load());
        const int mode=shownLevel(last,current,phase/12.f);
        int glyph=buttons::icon;
        if((last!=mode||prev!=phase||device!=glyph)&&GetForegroundWindow()==win&&GetTickCount64()<requested){

            if(paint(panel,layout.at,layout.r,layout.width,mode,phase/12.f)){
                SetWindowPos(panel,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW);
                device=glyph;prev=phase;last=mode;radius=layout.r;
            }else{radius=-4;Sleep(120);}
        }
        Sleep(12);
    }
    if(panel)DestroyWindow(panel);
    Gdiplus::GdiplusShutdown(cookie);
}
inline void request(bool active,ULONGLONG now){
    if(active){static bool launched=false;if(!launched){std::thread(run).detach();launched=true;} requested=now+180;}
    else if(!car::vehicle)requested=0;
}
}


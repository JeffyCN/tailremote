#include "Desktop.h"
#include "Host.h"
#include "Input.h"
#include "Json.h"
#include <windowsx.h>
#include <roapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>

// The browser harness samples the same four patches as the macOS fixture.
namespace {
bool clicked, typed, red;
unsigned phase;
LRESULT CALLBACK paint(HWND wnd, UINT msg, WPARAM key, LPARAM l) {
    RECT r{}; GetClientRect(wnd,&r);
    if (msg == WM_TIMER && key == 2) { DestroyWindow(wnd); return 0; }
    if (msg == WM_TIMER) { ++phase; InvalidateRect(wnd,nullptr,FALSE); return 0; }
    if (msg == WM_LBUTTONDOWN) {
        clicked = std::abs(GET_X_LPARAM(l) - r.right*.5) < r.right*.04 && std::abs(GET_Y_LPARAM(l) - r.bottom*.5) < r.bottom*.04;
        red = false; return 0;
    }
    if (msg == WM_MOUSEMOVE && std::abs(GET_X_LPARAM(l)-r.right*.2)<r.right*.025 && std::abs(GET_Y_LPARAM(l)-r.bottom*.5)<r.bottom*.025) red = true;
    if (msg == WM_KEYDOWN && key == 'T' && clicked) { typed = !typed; clicked = false; return 0; }
    if (msg == WM_KEYDOWN && key == VK_ESCAPE) { DestroyWindow(wnd); return 0; }
    if (msg == WM_PAINT) {
        PAINTSTRUCT p{}; HDC dc = BeginPaint(wnd,&p);
        FillRect(dc,&r,(HBRUSH)GetStockObject(BLACK_BRUSH));
        auto patch = [&](double x, double y, double w, double h, COLORREF color){
            RECT box{LONG(x*r.right),LONG(y*r.bottom),LONG((x+w)*r.right),LONG((y+h)*r.bottom)};
            SetDCBrushColor(dc,color); FillRect(dc,&box,(HBRUSH)GetStockObject(DC_BRUSH));
        };
        patch(.13,.4,.14,.2,RGB(255,0,0)); patch(.73,.4,.14,.2,RGB(0,0,255));
        if (typed) patch(.43,.4,.14,.2,RGB(0,255,0));
        if (red) patch(.58,.4,.14,.2,RGB(0,255,0));
        patch((phase%120)*.9/120,.75,.1,.08,RGB(255,255,255));
        SetTextColor(dc,RGB(255,255,255)); SetBkMode(dc,TRANSPARENT);
        constexpr wchar_t title[]=L"TailRemote desktop test   |   Esc to close";
        TextOutW(dc,24,24,title,ARRAYSIZE(title)-1); EndPaint(wnd,&p); return 0;
    }
    if (msg == WM_DESTROY) {PostQuitMessage(0);return 0;}
    return DefWindowProcW(wnd,msg,key,l);
}
}
namespace { HWND fixtureWindow{}; }
// Deliver only the three actions understood by this fixture, exclusively to its own HWND.
void tv::Input::receive(std::string_view bytes) {
    auto doc=tv::JsonDoc::parse(bytes);
    auto e=doc.root();
    if(!e.isObject() || !IsWindow(fixtureWindow)) return;
    auto type=e.str("type"), action=e.str("action");
    if(type=="key" && e.str("code")=="KeyT" && action=="down") PostMessageW(fixtureWindow,WM_KEYDOWN,'T',0);
    if(type!="pointer") return;
    RECT r{};GetClientRect(fixtureWindow,&r);
    LONG x=LONG(std::clamp(e.num("x",0.),0.,1.)*(r.right-1)), y=LONG(std::clamp(e.num("y",0.),0.,1.)*(r.bottom-1));
    UINT msg=action=="move"?WM_MOUSEMOVE:action=="down"?WM_LBUTTONDOWN:WM_LBUTTONUP;
    PostMessageW(fixtureWindow,msg,0,MAKELPARAM(x,y));
}
void tv::Input::release() {}
int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    auto displays = tv::displays();
    auto d = std::find_if(displays.begin(),displays.end(),[](auto& x){return x.primary;});
    if (d == displays.end()) return 2;
    WNDCLASSW wc{}; wc.hInstance=GetModuleHandleW(nullptr); wc.lpfnWndProc=paint; wc.lpszClassName=L"TailRemoteInputFixture";
    RegisterClassW(&wc);
    auto r=d->bounds;
    HWND wnd=CreateWindowExW(0,wc.lpszClassName,L"TailRemote E2E",WS_VISIBLE|WS_POPUP,
        r.left+64,r.top+64,960,540,nullptr,nullptr,wc.hInstance,nullptr);
    if (!wnd) return 3;
    fixtureWindow=wnd; SetTimer(wnd,1,16,nullptr); SetTimer(wnd,2,90000,nullptr);
    std::atomic_bool quitting=false;
    std::thread server([&]{
        RoInitialize(RO_INIT_MULTITHREADED);
        std::string err;
        if (!tv::serve(true, quitting, wnd, nullptr, nullptr, &err)) {
            std::fprintf(stderr, "%s\n", err.c_str());
        }
        PostMessageW(wnd,WM_CLOSE,0,0); RoUninitialize();
    });
    MSG msg{}; while(GetMessageW(&msg,nullptr,0,0)>0){TranslateMessage(&msg);DispatchMessageW(&msg);}
    quitting=true;server.join();
}

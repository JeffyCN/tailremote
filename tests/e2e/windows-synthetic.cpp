#include "Desktop.h"
#include "Host.h"
#include "Input.h"
#include "Loopback.h"
#include <d3d10.h>
#include "Json.h"
#include <roapi.h>
#include <atomic>
#include <cmath>
#include <thread>

// This executable substitutes both platform endpoints at link time. It never
// captures a monitor or sends OS input. Everything else is the shipping host.
namespace { bool testDetail = false; }
namespace tv {
class GraphicsCapture {};
class WgcBridgeClient {};
Desktop::~Desktop() = default;
namespace {
std::atomic_bool clicked=false, green=false, hover=false;
}
void check(HRESULT hr,const char* what){ if(FAILED(hr)) throw std::runtime_error(what); }
std::vector<Display> displays() {
    ComPtr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI factory");
    for(UINT i=0;;++i) {
        Display d{};
        auto hr = factory->EnumAdapters1(i,&d.adapter);
        if(hr == DXGI_ERROR_NOT_FOUND) break;
        check(hr,"EnumAdapters1");
        DXGI_ADAPTER_DESC1 desc{}; d.adapter->GetDesc1(&desc);
        if(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        d.vendor=desc.VendorId; d.primary=true; d.id="fixture"; d.bounds=testDetail ? RECT{0,0,3440,1440} : RECT{0,0,960,540};
        return {d};
    }
    throw std::runtime_error("No GPU");
}
Desktop::Desktop(const Display& d) : width_(d.bounds.right),height_(d.bounds.bottom) {
    check(D3D11CreateDevice(d.adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        nullptr,0,D3D11_SDK_VERSION,&device_,nullptr,&context_),"Create test device");
    ComPtr<ID3D10Multithread> protection;
    check(context_.As(&protection),"Protect device");
    protection->SetMultithreadProtected(TRUE);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=width_; desc.Height=height_; desc.Format=DXGI_FORMAT_NV12;
    desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    check(device_->CreateTexture2D(&desc,nullptr,&surface_),"Create test surface");
}
CaptureResult Desktop::captureFrame(unsigned, bool) {
    const int w=width_,h=height_;
    std::vector<uint8_t> image(w*h*3/2,16);
    std::fill(image.begin()+w*h,image.end(),128);
    auto rect=[&](int x,int y,int rw,int rh,int Y,int U,int V) {
        for(int j=y;j<y+rh;++j) std::fill_n(image.begin()+j*w+x,rw,Y);
        for(int j=y/2;j<(y+rh)/2;++j) for(int i=x&~1;i<x+rw-1;i+=2) {
            image[w*h+j*w+i]=U; image[w*h+j*w+i+1]=V;
        }
    };
    if (testDetail) {
        // Repeating one-pixel strokes with two known phases model a scrolling text area.
        static unsigned frame = 0;
        const int phase = (frame++ / 4) % 2;
        for (int y = 0; y < h / 3; ++y) {
            auto row = image.data() + y*w;
            for (int x = 0; x < w; ++x) {
                int col = (x + phase*7) % 17;
                row[x] = ((col == 2 || col == 8 || (y%13 == 3 && col >= 2 && col <= 8)) && y%13 < 10) ? 40 : 215;
            }
        }
    }
    rect(w*.13,h*.4,w*.14,h*.2,63,102,240);
    rect(w*.73,h*.4,w*.14,h*.2,32,240,118);
    if(green) rect(w*.43,h*.4,w*.14,h*.2,173,42,26);
    if(hover) rect(w*.58,h*.4,w*.14,h*.2,173,42,26);
    rect(int((GetTickCount64()/10)%800),h*.75,70,36,235,128,128);
    context_->UpdateSubresource(surface_.Get(),0,nullptr,image.data(),w,0);
    return CaptureResult::Frame;
}
void Input::receive(std::string_view bytes) {
    auto doc=JsonDoc::parse(bytes);
    auto v=doc.root();
    if(!v.isObject()) return;
    if(v.str("type")=="pointer"){
        auto x=v.num("x",0.), y=v.num("y",0.);
        if(v.str("action")=="down") clicked=std::abs(x-.5)<.04 && std::abs(y-.5)<.04;
        if(std::abs(x-.2)<.03 && std::abs(y-.5)<.03) hover=true;
    }
    if(v.str("type")=="key" && v.str("action")=="down" && v.str("code")=="KeyT" && clicked.exchange(false)) green=!green;
}
void Input::release(){}
int32_t Loopback::StartRecording() {
    if(recording_.exchange(true)) return 0;
    thread_=std::jthread([this](std::stop_token stop){
        int16_t tone[960]{};
        for(int i=0;i<480;++i) tone[2*i]=tone[2*i+1]=int16_t(12000*std::sin(i*2.*3.14159265/48.));
        while(!stop.stop_requested()){
            uint32_t level=0;
            if(auto c=transport_.load()) c->RecordedDataIsAvailable(tone,480,4,2,48000,0,0,0,false,level);
            Sleep(10);
        }
    });
    return 0;
}
int32_t Loopback::StopRecording() {
    if(thread_.joinable()){thread_.request_stop();thread_.join();}
    recording_=false;return 0;
}
}
int main(int argc, char** argv) {
    testDetail = argc == 2 && std::string_view(argv[1]) == "--detail";
    RoInitialize(RO_INIT_MULTITHREADED);
    std::atomic_bool stop=false;
    std::jthread deadline([&](std::stop_token s){for(int i=0;i<900 && !s.stop_requested();++i) Sleep(100);stop=true;});
    try { tv::serve(true,stop); }
    catch(const std::exception& e) {std::fprintf(stderr,"%s\n",e.what());return 1;}
    return 0;
}

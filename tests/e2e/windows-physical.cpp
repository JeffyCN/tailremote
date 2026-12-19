#include "Host.h"
#include "Input.h"
#include <roapi.h>
#include <thread>

// This test host uses a named secondary output, never connects to Tailscale and ignores input.
void tv::Input::receive(std::string_view) {}
void tv::Input::release() {}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RoInitialize(RO_INIT_MULTITHREADED);
    std::atomic_bool quit=false;
    std::jthread timeout([&](std::stop_token stop){
        for(int i=0;i<750 && !stop.stop_requested();++i) Sleep(100);
        quit=true;
    });
    tv::serve(true,quit,nullptr,argv[1]);
}

#pragma once
#include <windows.h>
#include <string>

namespace tv {
struct ServiceChildExit {
    bool hasExitCode = false;
    DWORD exitCode = 0;
    std::string at;
};
void wakeDisplay();
bool syncInputDesktop();
bool serviceInstalled();
bool serviceManaged();
ServiceChildExit lastServiceChildExit();
int installService();
int uninstallService();
int runService();
}

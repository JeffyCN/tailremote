#pragma once
#include <windows.h>
#include <string>

namespace installer {
extern std::wstring gVersion;
extern std::wstring gSetupExe;
extern std::wstring gPayloadDir;
extern DWORD gSetupUiPid;
bool isElevated();
bool isServiceInstalled();
bool isSafeInstallDir(const std::wstring &dir, std::wstring &errOut);
std::wstring selfPath();
std::wstring defaultInstallDir();
bool performInstall(const std::wstring &targetDirStr, bool installService, bool desktopShortcut, std::wstring &errOut);
bool performUninstall(std::wstring &errOut);
int runInstaller(HINSTANCE instance, int show);
} // namespace installer

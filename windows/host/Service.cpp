#include "Service.h"
#include "DesktopSync.h"
#include "Tailnet.h"
#include "WinFs.h"
#include <wtsapi32.h>
#include <cstdio>
#include <string>
#include <thread>
#include <chrono>
#include <vector>

namespace tv {
namespace {
constexpr wchar_t kServiceName[] = L"TailRemote";
constexpr wchar_t kServiceDisplay[] = L"TailRemote Remote Unlock Service";
constexpr wchar_t kServiceDesc[] = L"Allows TailRemote to stream and unlock the Windows lock screen and UAC prompts.";
constexpr wchar_t kServiceDeps[] = L"Tcpip\0";
static_assert(sizeof(kServiceDeps) == 7 * sizeof(wchar_t));
constexpr wchar_t kStopEventName[] = L"Global\\TailRemote.ServiceStop";
constexpr wchar_t kServiceDiagKey[] = L"SOFTWARE\\TailRemote\\ServiceDiag";

struct ScHandle {
    SC_HANDLE h = nullptr;
    ~ScHandle() { if (h) CloseServiceHandle(h); }
    operator SC_HANDLE() const { return h; }
};

struct WinHandle {
    HANDLE h = nullptr;
    ~WinHandle() { if (h) CloseHandle(h); }
    operator HANDLE() const { return h; }
};

SERVICE_STATUS_HANDLE gStatusHandle = nullptr;
SERVICE_STATUS gStatus{};
HANDLE gServiceStop = nullptr;
HANDLE gSessionEvent = nullptr;

void reportStatus(DWORD state, DWORD exitCode = NO_ERROR, DWORD waitHint = 0) {
    gStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gStatus.dwCurrentState = state;
    gStatus.dwWin32ExitCode = exitCode;
    gStatus.dwWaitHint = waitHint;
    gStatus.dwControlsAccepted = state == SERVICE_RUNNING
        ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE)
        : 0;
    if (gStatusHandle) SetServiceStatus(gStatusHandle, &gStatus);
}

DWORD WINAPI serviceControlHandler(DWORD control, DWORD eventType, LPVOID, LPVOID) {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        reportStatus(SERVICE_STOP_PENDING, NO_ERROR, 5000);
        if (gServiceStop) SetEvent(gServiceStop);
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE:
        if (eventType == WTS_CONSOLE_CONNECT || eventType == WTS_CONSOLE_DISCONNECT ||
            eventType == WTS_SESSION_LOGON || eventType == WTS_SESSION_LOGOFF) {
            if (gSessionEvent) SetEvent(gSessionEvent);
        }
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void enablePrivilege(HANDLE token, const wchar_t* name) {
    LUID luid{};
    if (!LookupPrivilegeValueW(nullptr, name, &luid)) return;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
}

HANDLE launchHostInSession(DWORD sessionId) {
    WinHandle processToken;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES, &processToken.h))
        return nullptr;
    enablePrivilege(processToken, SE_TCB_NAME);
    enablePrivilege(processToken, SE_ASSIGNPRIMARYTOKEN_NAME);
    enablePrivilege(processToken, SE_INCREASE_QUOTA_NAME);

    WinHandle dupToken;
    if (!DuplicateTokenEx(processToken, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary, &dupToken.h))
        return nullptr;
    if (!SetTokenInformation(dupToken, TokenSessionId, &sessionId, sizeof(sessionId)))
        return nullptr;

    std::wstring dir = executableDirectory();
    std::wstring cmd = L"\"" + fs::join(dir, L"TailRemote.exe") + L"\" --host";
    wchar_t desktop[] = L"winsta0\\default";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = desktop;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessAsUserW(dupToken, nullptr, cmd.data(), nullptr, nullptr, FALSE,
                              CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, dir.c_str(), &si, &pi)) {
        return nullptr;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

void logChildExit(DWORD pid, DWORD sessionId, bool hasExitCode, DWORD exitCode, DWORD queryErr) {
    wchar_t buf[256]{};
    if (hasExitCode) {
        swprintf_s(buf, L"TailRemote host child (pid=%lu, session=%lu) exited unexpectedly with code 0x%08lX (%lu)",
                   pid, sessionId, exitCode, exitCode);
    } else {
        swprintf_s(buf, L"TailRemote host child (pid=%lu, session=%lu) exited unexpectedly (GetExitCodeProcess failed: %lu)",
                   pid, sessionId, queryErr);
    }
    std::wstring dbg = std::wstring(buf) + L"\n";
    OutputDebugStringW(dbg.c_str());
    if (HANDLE eventLog = RegisterEventSourceW(nullptr, kServiceName)) {
        const WORD eventType = (hasExitCode && exitCode == 0) ? EVENTLOG_WARNING_TYPE : EVENTLOG_ERROR_TYPE;
        LPCWSTR strings[1] = { buf };
        ReportEventW(eventLog, eventType, 0, 1001, nullptr, 1, 0, strings, nullptr);
        DeregisterEventSource(eventLog);
    }
    SYSTEMTIME st{};
    GetSystemTime(&st);
    wchar_t iso[32]{};
    swprintf_s(iso, L"%04u-%02u-%02uT%02u:%02u:%02uZ",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    const DWORD isoBytes = static_cast<DWORD>((wcslen(iso) + 1) * sizeof(wchar_t));
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, kServiceDiagKey, L"LastChildExitAt", REG_SZ, iso, isoBytes);
    if (hasExitCode) {
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, kServiceDiagKey, L"LastChildExitCode", REG_DWORD, &exitCode, sizeof(exitCode));
    } else {
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, kServiceDiagKey, L"LastChildExitCode");
    }
}

void stopChild(HANDLE& child, HANDLE stopEvent) {
    if (!child) return;
    if (stopEvent) SetEvent(stopEvent);
    if (WaitForSingleObject(child, 3000) == WAIT_TIMEOUT) {
        TerminateProcess(child, 0);
        WaitForSingleObject(child, 1000);
    }
    CloseHandle(child);
    child = nullptr;
    if (stopEvent) ResetEvent(stopEvent);
}

VOID WINAPI serviceMain(DWORD, LPWSTR*) {
    gStatusHandle = RegisterServiceCtrlHandlerExW(kServiceName, serviceControlHandler, nullptr);
    if (!gStatusHandle) return;
    reportStatus(SERVICE_START_PENDING, NO_ERROR, 3000);

    WinHandle stopEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    WinHandle sessEvt{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    WinHandle childStopEvt{CreateEventW(nullptr, TRUE, FALSE, kStopEventName)};
    gServiceStop = stopEvt;
    gSessionEvent = sessEvt;
    if (!stopEvt || !sessEvt || !childStopEvt) {
        reportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }

    reportStatus(SERVICE_RUNNING);

    HANDLE child = nullptr;
    DWORD childSession = 0xFFFFFFFF;
    while (WaitForSingleObject(stopEvt, 0) != WAIT_OBJECT_0) {
        DWORD active = WTSGetActiveConsoleSessionId();
        if (active != 0xFFFFFFFF && (!child || active != childSession)) {
            stopChild(child, childStopEvt);
            ResetEvent(childStopEvt);
            child = launchHostInSession(active);
            childSession = child ? active : 0xFFFFFFFF;
        }
        HANDLE waits[3]{stopEvt, sessEvt, child};
        DWORD count = child ? 3 : 2;
        DWORD result = WaitForMultipleObjects(count, waits, FALSE, child ? 5000 : 1000);
        if (result == WAIT_OBJECT_0) break;
        if (child && result == WAIT_OBJECT_0 + 2) {
            DWORD exitCode = 0;
            const bool hasExitCode = GetExitCodeProcess(child, &exitCode) != FALSE;
            const DWORD queryErr = hasExitCode ? ERROR_SUCCESS : GetLastError();
            const DWORD pid = GetProcessId(child);
            logChildExit(pid, childSession, hasExitCode, exitCode, queryErr);
            CloseHandle(child);
            child = nullptr;
            childSession = 0xFFFFFFFF;
            if (WaitForSingleObject(stopEvt, 1000) == WAIT_OBJECT_0) break;
        }
    }

    stopChild(child, childStopEvt);
    gServiceStop = nullptr;
    gSessionEvent = nullptr;
    reportStatus(SERVICE_STOPPED);
}

void stopUserHost() {
    if (HWND existing = FindWindowW(L"TailRemoteHost", nullptr)) {
        PostMessageW(existing, WM_CLOSE, 0, 0);
        for (int i = 0; i < 30 && IsWindow(existing); ++i) Sleep(100);
    }
}
} // namespace

void wakeDisplay() {
    syncInputDesktop();
    SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, -1);
    INPUT nudge{};
    nudge.type = INPUT_MOUSE;
    nudge.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &nudge, sizeof(nudge));
}

bool syncInputDesktop() {
    return syncThreadInputDesktop();
}

bool serviceInstalled() {
    ScHandle scm{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (!scm) return false;
    ScHandle svc{OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS)};
    if (!svc) return false;
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    return QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) != FALSE;
}

ServiceChildExit lastServiceChildExit() {
    ServiceChildExit out;
    DWORD code = 0;
    DWORD codeSize = sizeof(code);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kServiceDiagKey, L"LastChildExitCode",
                     RRF_RT_REG_DWORD, nullptr, &code, &codeSize) == ERROR_SUCCESS &&
        codeSize == sizeof(code)) {
        out.hasExitCode = true;
        out.exitCode = code;
    }
    wchar_t atBuf[64]{};
    DWORD atBytes = sizeof(atBuf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kServiceDiagKey, L"LastChildExitAt",
                     RRF_RT_REG_SZ, nullptr, atBuf, &atBytes) == ERROR_SUCCESS &&
        atBuf[0]) {
        for (const wchar_t* p = atBuf; *p; ++p) {
            if (*p >= 0x20 && *p < 0x7F) out.at.push_back(static_cast<char>(*p));
        }
    }
    return out;
}

bool serviceManaged() {
    ScHandle scm{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (!scm) return false;
    ScHandle svc{OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG)};
    if (!svc) {
        svc.h = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS);
        if (!svc) return false;
        SERVICE_STATUS_PROCESS ssp{};
        DWORD needed = 0;
        return QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) != FALSE;
    }
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed))
        return false;
    if (ssp.dwCurrentState == SERVICE_RUNNING || ssp.dwCurrentState == SERVICE_START_PENDING ||
        ssp.dwCurrentState == SERVICE_CONTINUE_PENDING) {
        return true;
    }
    DWORD cfgBytes = 0;
    QueryServiceConfigW(svc, nullptr, 0, &cfgBytes);
    if (cfgBytes == 0) return false;
    std::vector<BYTE> buf(cfgBytes);
    auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
    if (!QueryServiceConfigW(svc, cfg, cfgBytes, &cfgBytes)) return false;
    return cfg->dwStartType != SERVICE_DISABLED;
}

int installService() {
    stopUserHost();
    ScHandle scm{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE)};
    if (!scm) return 1;
    std::wstring binPath = L"\"" + fs::join(executableDirectory(), L"TailRemote.exe") + L"\" --service";
    ScHandle svc{OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS)};
    if (!svc) {
        svc.h = CreateServiceW(
            scm, kServiceName, kServiceDisplay, SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
            binPath.c_str(), nullptr, nullptr, kServiceDeps, nullptr, nullptr);
        if (!svc) return 2;
    } else {
        ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                             binPath.c_str(), nullptr, nullptr, kServiceDeps, nullptr, nullptr, kServiceDisplay);
    }
    SERVICE_DESCRIPTIONW desc{const_cast<LPWSTR>(kServiceDesc)};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) &&
        ssp.dwCurrentState == SERVICE_RUNNING) {
        return 0;
    }
    if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
        return 3;
    for (int i = 0; i < 50; ++i) {
        Sleep(100);
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) &&
            ssp.dwCurrentState == SERVICE_RUNNING) {
            return 0;
        }
    }
    return 4;
}

int uninstallService() {
    ScHandle scm{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (!scm) return 1;
    ScHandle svc{OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE)};
    if (!svc) return GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST ? 0 : 2;
    SERVICE_STATUS status{};
    ControlService(svc, SERVICE_CONTROL_STOP, &status);
    for (int i = 0; i < 50; ++i) {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD needed = 0;
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) ||
            ssp.dwCurrentState == SERVICE_STOPPED) {
            break;
        }
        Sleep(100);
    }
    if (!DeleteService(svc) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE)
        return 3;
    return 0;
}

int runService() {
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(kServiceName), serviceMain},
        {nullptr, nullptr}
    };
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}
} // namespace tv

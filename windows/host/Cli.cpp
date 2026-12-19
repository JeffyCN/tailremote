#include "Cli.h"
#include "Service.h"
#include "DirectNetwork.h"
#include "Tailnet.h"
#include "WakeOnLAN.h"
#include "WinFs.h"
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#include "Json.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <optional>
#include <thread>

namespace tv {
namespace {

struct Internet {
    HINTERNET h = nullptr;
    ~Internet() { if (h) WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
};

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void attachParentConsoleIfNeeded() {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    auto isRedirected = [](HANDLE h) {
        if (!h || h == INVALID_HANDLE_VALUE) return false;
        DWORD t = GetFileType(h);
        return t == FILE_TYPE_PIPE || t == FILE_TYPE_DISK;
    };
    const bool outRedir = isRedirected(out);
    const bool errRedir = isRedirected(err);
    if (outRedir && errRedir) return;
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f = nullptr;
        if (!outRedir) freopen_s(&f, "CONOUT$", "w", stdout);
        if (!errRedir) freopen_s(&f, "CONOUT$", "w", stderr);
    }
}

int fail(const std::string& msg) {
    std::fprintf(stderr, "Error: %s\n", msg.c_str());
    std::fflush(stderr);
    return 1;
}

struct HttpResult {
    DWORD status = 0;
    DWORD winHttpError = 0;
    std::string body;
};

bool isHostNotRunningError(DWORD err) {
    return err == ERROR_WINHTTP_CANNOT_CONNECT;
}

HttpResult localApi(const wchar_t* method, const wchar_t* path, const std::string& body = {}, int receiveTimeoutMs = 3000) {
    HttpResult res;
    Internet http{WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0)};
    if (!http) { res.winHttpError = GetLastError(); return res; }
    WinHttpSetTimeouts(http, 1500, 1500, 2000, receiveTimeoutMs);
    Internet conn{WinHttpConnect(http, L"127.0.0.1", 17581, 0)};
    if (!conn) { res.winHttpError = GetLastError(); return res; }
    Internet req{WinHttpOpenRequest(conn, method, path, nullptr, WINHTTP_NO_REFERER,
                                    WINHTTP_DEFAULT_ACCEPT_TYPES, 0)};
    if (!req) { res.winHttpError = GetLastError(); return res; }
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects));
    const wchar_t* headers = body.empty()
        ? L"Origin: http://127.0.0.1:17581\r\n"
        : L"Origin: http://127.0.0.1:17581\r\nContent-Type: application/json\r\n";
    if (!WinHttpSendRequest(req, headers, -1,
                            body.empty() ? nullptr : const_cast<char*>(body.data()),
                            DWORD(body.size()), DWORD(body.size()), 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        res.winHttpError = GetLastError();
        return res;
    }
    DWORD sz = sizeof(res.status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &res.status, &sz, nullptr);
    char buf[4096];
    DWORD n = 0;
    while (WinHttpReadData(req, buf, sizeof(buf), &n) && n) {
        res.body.append(buf, n);
        if (res.body.size() > 1024 * 1024) break;
    }
    return res;
}

std::optional<JsonDoc> fetchStatus() {
    auto res = localApi(L"GET", L"/api/status");
    if (res.status != 200) return std::nullopt;
    auto parsed = JsonDoc::parse(res.body);
    if (!parsed.isObject()) return std::nullopt;
    return parsed;
}

struct PeerDiscovery {
    std::vector<std::string> lines;
    std::string error;
};

PeerDiscovery discoverPeerLines() {
    PeerDiscovery out;
    auto res = readTailnet();
    if (!res.ok()) {
        out.error = res.error.empty() ? "Could not query Tailscale." : res.error;
        return out;
    }
    auto found = availableDesktops(res.net.peers);
    for (const auto& peer : found) {
        if (peer.dns.empty()) continue;
        std::string name = peer.name.empty() ? peer.dns : peer.name;
        std::string meta;
        if (!peer.os.empty()) meta += peer.os + ", ";
        meta += "online";
        std::string route = peer.networkPath;
        if (peer.latencyMs) {
            if (!route.empty()) route += " ";
            route += std::to_string(*peer.latencyMs) + "ms";
        }
        if (!route.empty()) meta += ", " + route;
        out.lines.push_back(name + " (" + meta + "): https://" + peer.dns + ":7443");
    }
    return out;
}

int emitStatus(const JsonDoc& statusDoc, bool includePeers) {
    auto status = statusDoc.root();
    std::string url = status.str("url");
    std::string netErr = status.str("networkError");
    auto updateObj = status["update"];
    std::string version = updateObj.str("current");
    if (version.empty()) version = updateObj.str("currentVersion");
    std::string availableVersion = updateObj.str("available");
    auto displays = status["displays"];
    auto directObj = status["direct"];
    const bool directEnabled = directObj.boolean("enabled", false);
    const std::string directErr = directObj.str("error");
    const bool directListening = directObj.boolean("listening", directEnabled && directErr.empty());
    const bool directReady = directEnabled && directListening && directErr.empty();

    std::vector<std::string> actions;
    if (url.empty() && !directReady) {
        if (directEnabled && !directErr.empty()) {
            actions.push_back(directErr);
        } else {
            actions.push_back(netErr.empty() ? "Connect Tailscale and enable HTTPS on your tailnet." : netErr);
        }
    }
    if (!displays.isArray() || displays.size() == 0) {
        actions.push_back("No active display detected. Connect or enable a display to share this PC.");
    }
    const bool ready = actions.empty();
    std::vector<std::string> hints;
    {
        std::vector<std::string> relayedRegions;
        bool anyRelayed = false;
        status["sessions"].forEachArray([&](JsonVal sess) {
            const std::string path = sess.str("networkPath");
            if (path.rfind("relay:", 0) == 0) {
                anyRelayed = true;
                std::string region = path.substr(6);
                if (!region.empty() &&
                    std::find(relayedRegions.begin(), relayedRegions.end(), region) == relayedRegions.end()) {
                    relayedRegions.push_back(std::move(region));
                }
            }
        });
        if (anyRelayed) {
            std::string derp = "DERP";
            if (!relayedRegions.empty()) {
                derp += " (";
                for (size_t i = 0; i < relayedRegions.size(); ++i) {
                    if (i > 0) derp += ", ";
                    derp += relayedRegions[i];
                }
                derp += ")";
            }
            hints.push_back("Active session is relayed via " + derp +
                            ". Run `tailscale netcheck` and check proxy bypass (Tailscale app, 100.64.0.0/10, fd7a:115c:a1e0::/48), IPv6, or router UPnP/NAT-PMP.");
        }
    }

    std::fprintf(stdout, "Device:   %s\n", status.str("name", "This PC").c_str());
    if (!version.empty()) {
        if (!availableVersion.empty() && availableVersion != version) {
            std::fprintf(stdout, "Version:  %s (%s available; run `tailremote update`)\n",
                         version.c_str(), availableVersion.c_str());
        } else {
            std::fprintf(stdout, "Version:  %s\n", version.c_str());
        }
    }
    std::fprintf(stdout, "Status:   %s\n", ready ? "Ready" : "Action required");
    std::fprintf(stdout, "URL:      %s\n", url.empty() ? "(unavailable)" : url.c_str());
    if (directEnabled) {
        auto d = status["direct"];
        std::fprintf(stdout, "Direct:   enabled (port %d)\n", d.i32("port", int(DirectConfig::kDefaultPort)));
        d["urls"].forEachArray([](JsonVal u) {
            if (u.isString()) std::fprintf(stdout, "  - %s\n", u.str().c_str());
        });
    } else {
        std::fputs("Direct:   disabled\n", stdout);
    }
    if (!displays.isArray() || displays.size() == 0) {
        std::fputs("Displays: none\n", stdout);
    } else {
        std::fputs("Displays:\n", stdout);
        displays.forEachArray([](JsonVal d) {
            std::string dispName = d.str("name");
            if (dispName.empty()) dispName = d.str("id");
            if (dispName.empty()) dispName = "Display";
            const int width = d.i32("width", 0);
            const int height = d.i32("height", 0);
            const int pixelWidth = d.i32("pixelWidth", 0);
            const int pixelHeight = d.i32("pixelHeight", 0);
            const int hz = static_cast<int>(std::lround(d.num("refreshRate", 0.0)));

            std::vector<std::string> meta;
            if (width > 0 && height > 0) {
                meta.push_back(std::to_string(width) + "x" + std::to_string(height));
            }
            if (pixelWidth > 0 && pixelHeight > 0 && (pixelWidth != width || pixelHeight != height)) {
                meta.push_back(std::to_string(pixelWidth) + "x" + std::to_string(pixelHeight) + " px");
            }
            if (hz > 0) {
                meta.push_back(std::to_string(hz) + "Hz");
            }
            if (d.boolean("primary", false)) meta.push_back("primary");
            if (d.boolean("isVirtual", false)) meta.push_back("virtual");
            if (d.boolean("hdr", false)) meta.push_back("HDR");
            const std::string gpu = d.str("gpu");
            if (!gpu.empty()) meta.push_back(gpu);

            if (meta.empty()) {
                std::fprintf(stdout, "  - %s\n", dispName.c_str());
            } else {
                std::string joined;
                for (size_t i = 0; i < meta.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += meta[i];
                }
                std::fprintf(stdout, "  - %s (%s)\n", dispName.c_str(), joined.c_str());
            }
        });
    }
    auto sessions = status["sessions"];
    const int connections = status.i32("connections", 0);
    if (sessions.isArray() && sessions.size() > 0) {
        std::fputs("Sessions:\n", stdout);
        sessions.forEachArray([](JsonVal sess) {
            const int width = sess.i32("width", 0);
            const int height = sess.i32("height", 0);
            const int fps = static_cast<int>(std::lround(sess.num("fps", 0.0)));
            const std::string encoder = sess.str("encoder");
            const std::string codec = sess.str("codec");
            const std::string networkPath = sess.str("networkPath");
            const bool isDirect = sess.boolean("direct", false);
            const std::string connState = sess.str("connectionState");

            std::vector<std::string> meta;
            if (width > 0 && height > 0) {
                meta.push_back(std::to_string(width) + "x" + std::to_string(height));
            }
            if (fps > 0) {
                meta.push_back(std::to_string(fps) + "fps");
            }
            if (!encoder.empty()) {
                meta.push_back(encoder);
            } else if (!codec.empty()) {
                meta.push_back(codec);
            }
            if (!networkPath.empty()) {
                meta.push_back(networkPath);
            } else if (isDirect) {
                meta.push_back("direct");
            }
            if (!connState.empty()) {
                meta.push_back(connState);
            }

            if (!meta.empty()) {
                std::string joined;
                for (size_t i = 0; i < meta.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += meta[i];
                }
                std::fprintf(stdout, "  - %s\n", joined.c_str());
            } else {
                const std::string id = sess.str("id");
                std::fprintf(stdout, "  - %s\n", id.empty() ? "active" : id.c_str());
            }
        });
    } else if (connections > 0) {
        std::fprintf(stdout, "Sessions: %d\n", connections);
    } else {
        std::fputs("Sessions: none\n", stdout);
    }
    if (includePeers) {
        auto peers = discoverPeerLines();
        if (!peers.error.empty()) {
            std::fprintf(stdout, "Peers:    unavailable (%s)\n", peers.error.c_str());
        } else if (peers.lines.empty()) {
            std::fputs("Peers:    none\n", stdout);
        } else {
            std::fputs("Peers:\n", stdout);
            for (const auto& line : peers.lines) {
                std::fprintf(stdout, "  - %s\n", line.c_str());
            }
        }
    }
    if (!actions.empty()) {
        std::fputs("\nAction required:\n", stdout);
        for (const auto& item : actions) {
            std::fprintf(stdout, "  - %s\n", item.c_str());
        }
    }
    if (!hints.empty()) {
        std::fputs("\nHints:\n", stdout);
        for (const auto& item : hints) {
            std::fprintf(stdout, "  - %s\n", item.c_str());
        }
    }
    if (!actions.empty() || !hints.empty()) {
        std::fputs("\nHelp:     https://tailremote.com/SKILL.md\n", stdout);
    }
    std::fflush(stdout);
    return 0;
}

void printHelp() {
    std::fputs(
        "TailRemote - Remote desktop over Tailscale\n"
        "\n"
        "Usage:\n"
        "  tailremote                         Open the TailRemote desktop window\n"
        "  tailremote start [--headless]      Launch host in background and wait until ready\n"
        "  tailremote stop                    Stop the running TailRemote host\n"
        "  tailremote status                  Show host status, URL, displays, and online peers\n"
        "  tailremote url                     Print this device's HTTPS remote desktop URL\n"
        "  tailremote update                  Check for updates and install if available\n"
        "  tailremote direct on [--port N]    Enable Direct Network (LAN / VPN) listener\n"
        "  tailremote direct off              Disable Direct Network listener\n"
        "  tailremote direct rotate-token     Generate a new Direct Network passcode\n"
        "  tailremote display add [--width W] [--height H] [--hidpi]\n"
        "                                     Create or resize the virtual display\n"
        "  tailremote display remove          Remove the virtual display\n"
        "  tailremote wake <peer|mac>         Send Wake-on-LAN packet to an offline peer or MAC\n"
        "  tailremote --help                  Show this help message\n"
        "\n"
        "Troubleshooting & agent guide: https://tailremote.com/SKILL.md\n",
        stdout);
    std::fflush(stdout);
}

bool launchAppDetached(const wchar_t* arg) {
    auto dir = executableDirectory();
    auto exe = fs::join(dir, L"TailRemote.exe");
    if (!fs::exists(exe)) return false;
    std::wstring cmd = L"\"" + exe + L"\"";
    if (arg && *arg) {
        cmd += L" ";
        cmd += arg;
    }
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    DWORD flags = DETACHED_PROCESS | CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, dir.c_str(), &si, &pi) &&
        !CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        flags, nullptr, dir.c_str(), &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool launchTrayDetached() {
    return launchAppDetached(L"--tray");
}

void ensureTrayRunning() {
    if (FindWindowW(L"TailRemoteHost", nullptr)) return;
    if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\TailRemote.Tray")) {
        CloseHandle(m);
        return;
    }
    launchTrayDetached();
}

bool startWindowsServiceIfStopped(std::string& errOut) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS | SERVICE_START);
    bool canStart = (svc != nullptr);
    if (!svc) svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    bool queried = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                        sizeof(ssp), &needed) != FALSE;
    if (!queried || ssp.dwCurrentState == SERVICE_RUNNING || ssp.dwCurrentState == SERVICE_START_PENDING) {
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return false;
    }

    bool started = false;
    if (canStart) {
        started = StartServiceW(svc, 0, nullptr) != FALSE || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    }
    if (!started) {
        SHELLEXECUTEINFOW sei{sizeof(sei)};
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        sei.lpFile = L"sc.exe";
        sei.lpParameters = L"start TailRemote";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei)) {
            if (sei.hProcess) {
                WaitForSingleObject(sei.hProcess, 15000);
                CloseHandle(sei.hProcess);
            }
            started = true;
        } else {
            DWORD e = GetLastError();
            errOut = (e == ERROR_CANCELLED)
                ? "Administrator approval was cancelled while starting the TailRemote service."
                : "Could not start the TailRemote service (administrator privileges required).";
        }
    }
    if (started) {
        for (int i = 0; i < 40; ++i) {
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                     sizeof(ssp), &needed) &&
                ssp.dwCurrentState == SERVICE_RUNNING) {
                break;
            }
            Sleep(250);
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return started;
}

int runStart() {
    if (auto status = fetchStatus(); status && !status->root().str("url").empty()) {
        ensureTrayRunning();
        return emitStatus(*status, false);
    }

    auto exe = fs::join(executableDirectory(), L"TailRemote.exe");
    if (!fs::exists(exe)) {
        return fail("Could not locate TailRemote.exe");
    }
    if (serviceInstalled()) {
        std::string svcErr;
        startWindowsServiceIfStopped(svcErr);
        if (!svcErr.empty()) return fail(svcErr);
    }
    if (!launchTrayDetached()) {
        return fail("Could not launch TailRemote.exe");
    }

    std::optional<JsonDoc> lastStatus;
    for (int i = 0; i < 60; ++i) {
        if (auto status = fetchStatus()) {
            const bool done = !status->root().str("url").empty() || !status->root().str("networkError").empty();
            lastStatus = std::move(status);
            if (done) return emitStatus(*lastStatus, false);
        }
        Sleep(250);
    }
    if (lastStatus) return emitStatus(*lastStatus, false);
    return fail("Timed out waiting for TailRemote host on 127.0.0.1:17581.");
}

bool stopWindowsServiceIfRunning(bool& attempted, std::string& errOut) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS | SERVICE_STOP);
    bool canStop = (svc != nullptr);
    if (!svc) svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    bool running = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                        sizeof(ssp), &needed) &&
                   ssp.dwCurrentState != SERVICE_STOPPED;
    if (!running) {
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return false;
    }
    attempted = true;
    bool stopRequested = false;
    if (canStop) {
        SERVICE_STATUS st{};
        stopRequested = ControlService(svc, SERVICE_CONTROL_STOP, &st) != FALSE;
    }
    if (!stopRequested) {
        wchar_t sysDir[MAX_PATH]{};
        GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
        auto scExe = fs::join(sysDir, L"sc.exe");
        SHELLEXECUTEINFOW sei{sizeof(sei)};
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        sei.lpFile = scExe.c_str();
        sei.lpParameters = L"stop TailRemote";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei)) {
            if (sei.hProcess) {
                WaitForSingleObject(sei.hProcess, 8000);
                CloseHandle(sei.hProcess);
            }
            stopRequested = true;
        } else {
            errOut = "TailRemote is running as a Windows service. Run from an elevated terminal or approve UAC to stop it.";
        }
    }
    bool stopped = false;
    if (stopRequested) {
        for (int i = 0; i < 40; ++i) {
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                     sizeof(ssp), &needed) &&
                ssp.dwCurrentState == SERVICE_STOPPED) {
                stopped = true;
                break;
            }
            Sleep(200);
        }
        if (!stopped && errOut.empty())
            errOut = "Timed out waiting for TailRemote Windows service to stop.";
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return stopped;
}

int runStop() {
    int stopped = 0;
    bool serviceAttempted = false;
    std::string serviceErr;
    if (stopWindowsServiceIfRunning(serviceAttempted, serviceErr)) {
        stopped = 1;
    } else if (serviceAttempted && !serviceErr.empty()) {
        return fail(serviceErr);
    }
    if (HWND wnd = FindWindowW(L"TailRemoteHost", nullptr)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(wnd, &pid);
        HANDLE proc = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
        PostMessageW(wnd, WM_CLOSE, 0, 0);
        if (proc) {
            WaitForSingleObject(proc, 4000);
            CloseHandle(proc);
        } else {
            for (int i = 0; i < 40 && IsWindow(wnd); ++i) Sleep(100);
        }
        stopped = 1;
    }
    std::fputs(stopped > 0 ? "Stopped TailRemote.\n" : "TailRemote is not running.\n", stdout);
    std::fflush(stdout);
    return 0;
}

int runUrl() {
    auto status = fetchStatus();
    if (!status) {
        return fail("TailRemote is not running. Run `tailremote start` first.");
    }
    auto url = status->root().str("url");
    if (url.empty()) {
        auto reason = status->root().str("networkError");
        return fail(reason.empty() ? "Tailscale HTTPS URL is not ready yet." : reason);
    }
    std::fprintf(stdout, "%s\n", url.c_str());
    std::fflush(stdout);
    return 0;
}

int runStatus() {
    auto status = fetchStatus();
    if (!status) {
        std::fputs("Status:   Not running\n", stderr);
        auto peers = discoverPeerLines();
        if (!peers.error.empty()) {
            std::fprintf(stderr, "Peers:    unavailable (%s)\n", peers.error.c_str());
        } else if (peers.lines.empty()) {
            std::fputs("Peers:    none\n", stderr);
        } else {
            std::fputs("Peers:\n", stderr);
            for (const auto& line : peers.lines) {
                std::fprintf(stderr, "  - %s\n", line.c_str());
            }
        }
        std::fputs("\nAction required:\n  - TailRemote is not running. Run `tailremote start`.\n", stderr);
        std::fflush(stderr);
        return 1;
    }
    return emitStatus(*status, true);
}

int runUpdate() {
    auto checkRes = localApi(L"POST", L"/api/update/check", R"({"manual":true})", 15000);
    if (checkRes.status == 0) {
        if (isHostNotRunningError(checkRes.winHttpError)) {
            return fail("TailRemote is not running. Run `tailremote start` first.");
        }
        return fail(checkRes.winHttpError == ERROR_WINHTTP_TIMEOUT
                        ? "Timed out waiting for TailRemote host to check for updates."
                        : ("Could not communicate with TailRemote host (WinHTTP error " +
                           std::to_string(checkRes.winHttpError) + ")."));
    }
    auto checkDoc = JsonDoc::parse(checkRes.body);
    if (checkRes.status != 200 || !checkDoc.isObject()) {
        std::string err = checkDoc.isObject() ? checkDoc.root().str("error") : "";
        return fail(err.empty() ? "Could not check for updates." : err);
    }
    auto root = checkDoc.root();
    if (!root.boolean("ok", true)) {
        std::string err = root.str("error");
        return fail(err.empty() ? "Could not check for updates." : err);
    }
    auto updateObj = root["update"];
    std::string current = root.str("currentVersion");
    if (current.empty()) current = updateObj.str("current");
    const bool updateAvailable = root.boolean("updateAvailable", false);
    std::string latest = updateObj.str("available");
    if (!updateAvailable || latest.empty() || latest == current) {
        if (current.empty()) {
            std::fputs("Up to date.\n", stdout);
        } else {
            std::fprintf(stdout, "Up to date (%s).\n", current.c_str());
        }
        std::fflush(stdout);
        return 0;
    }

    auto installRes = localApi(L"POST", L"/api/update/install", {}, 15000);
    if (installRes.status == 0) {
        if (isHostNotRunningError(installRes.winHttpError)) {
            return fail("TailRemote is not running. Run `tailremote start` first.");
        }
        return fail(installRes.winHttpError == ERROR_WINHTTP_TIMEOUT
                        ? "Timed out waiting for TailRemote host to start update."
                        : ("Could not communicate with TailRemote host (WinHTTP error " +
                           std::to_string(installRes.winHttpError) + ")."));
    }
    auto installDoc = JsonDoc::parse(installRes.body);
    if (installRes.status != 200) {
        std::string err = installDoc.isObject() ? installDoc.root().str("error") : "";
        return fail(err.empty() ? "Could not start update." : err);
    }
    std::fprintf(stdout, "Updating %s -> %s...\n", current.c_str(), latest.c_str());
    std::fflush(stdout);
    return 0;
}

std::optional<int> parseIntStrict(std::string_view s) {
    if (s.empty()) return std::nullopt;
    int v = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

std::optional<int> intFlag(const std::string& name, const std::vector<std::string>& args) {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == name) {
            return parseIntStrict(args[i + 1]);
        }
    }
    return std::nullopt;
}

int runDirect(const std::vector<std::string>& args) {
    if (args.size() < 3) {
        return fail("Usage: tailremote direct on [--port N] | off | rotate-token");
    }
    const std::string& action = args[2];
    auto payloadDoc = MutJsonDoc::object();
    std::optional<bool> setEnabled;
    std::optional<int> setPort;
    bool rotateToken = false;
    if (action == "on") {
        setEnabled = true;
        payloadDoc.root().set("enabled", true);
        if (auto port = intFlag("--port", args)) {
            setPort = *port;
            payloadDoc.root().set("port", *port);
        }
    } else if (action == "off") {
        setEnabled = false;
        payloadDoc.root().set("enabled", false);
    } else if (action == "rotate-token") {
        rotateToken = true;
        payloadDoc.root().set("rotateToken", true);
    } else {
        return fail("Unknown direct subcommand: " + action);
    }

    auto res = localApi(L"POST", L"/api/direct", payloadDoc.dump(), 10000);
    if (res.status == 0) {
        if (!isHostNotRunningError(res.winHttpError)) {
            return fail(res.winHttpError == ERROR_WINHTTP_TIMEOUT
                            ? "Timed out waiting for TailRemote host to update Direct Network settings."
                            : ("Could not communicate with TailRemote host (WinHTTP error " +
                               std::to_string(res.winHttpError) + ")."));
        }
        DirectConfig cfg = loadDirectConfig();
        if (setEnabled) cfg.enabled = *setEnabled;
        if (setPort) {
            if (!isValidDirectPort(*setPort))
                return fail("Direct port must be between 1024 and 65535 (excluding 7443 and 17581).");
            cfg.port = static_cast<uint16_t>(*setPort);
        }
        if (rotateToken || (cfg.enabled && cfg.token.empty())) {
            std::string tokErr;
            cfg.token = generateDirectToken(&tokErr);
            if (cfg.token.empty()) return fail(tokErr.empty() ? "Failed to generate random token" : tokErr);
        }
        std::string saveErr;
        if (!saveDirectConfig(cfg, &saveErr)) {
            return fail(saveErr.empty() ? "Could not save Direct Network settings." : saveErr);
        }
        std::fprintf(stdout, "Direct:   %s (port %d; starts on next `tailremote start`)\n",
                     cfg.enabled ? "enabled" : "disabled", cfg.port);
        if (cfg.enabled && !cfg.token.empty()) {
            auto ifaces = listDirectInterfaces();
            if (!ifaces.empty()) {
                std::fputs("URLs:\n", stdout);
                for (const auto& iface : ifaces) {
                    auto u = directShareURL(iface.address, cfg.port, cfg.token);
                    std::fprintf(stdout, "  - %s\n", u.c_str());
                }
            }
        }
        std::fflush(stdout);
        return 0;
    }

    auto parsed = JsonDoc::parse(res.body);
    if (res.status != 200 || !parsed.isObject()) {
        std::string err = parsed.isObject() ? parsed.root().str("error") : "";
        return fail(err.empty() ? "Could not update Direct Network settings." : err);
    }
    bool enabled = parsed.root().boolean("enabled", false);
    int port = parsed.root().i32("port", int(DirectConfig::kDefaultPort));
    std::fprintf(stdout, "Direct:   %s (port %d)\n", enabled ? "enabled" : "disabled", port);
    if (enabled && parsed["urls"].isArray() && parsed["urls"].size() > 0) {
        std::fputs("URLs:\n", stdout);
        parsed["urls"].forEachArray([](JsonVal u) {
            if (u.isString()) std::fprintf(stdout, "  - %s\n", u.str().c_str());
        });
    }
    std::fflush(stdout);
    return 0;
}
int runDisplay(const std::vector<std::string>& args) {
    if (args.size() < 3) {
        return fail("Usage: tailremote display <add|remove> [--width W] [--height H] [--hidpi]");
    }
    const auto& action = args[2];
    if (action == "remove") {
        auto res = localApi(L"DELETE", L"/api/displays/virtual", {}, 15000);
        if (res.status == 0) {
            return fail("TailRemote is not running. Run `tailremote start` first.");
        }
        auto parsed = JsonDoc::parse(res.body);
        if (res.status != 200) {
            std::string err = parsed.isObject() ? parsed.root().str("error") : "";
            return fail(err.empty() ? "Could not remove virtual display." : err);
        }
        std::fputs("Display:  removed\n", stdout);
        std::fflush(stdout);
        return 0;
    }
    if (action != "add") {
        return fail("Unknown display action `" + action + "`. Expected `add` or `remove`.");
    }

    int width = 1920, height = 1080;
    bool hiDPI = false;
    for (size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--hidpi") { hiDPI = true; continue; }
        if ((args[i] == "--width" || args[i] == "--height") && i + 1 < args.size()) {
            const bool isW = (args[i] == "--width");
            int val = parseIntStrict(args[++i]).value_or(0);
            if (val < 640 || val > 32768) {
                return fail("Invalid display dimension. Expected an integer between 640 and 32768.");
            }
            if (isW) width = val; else height = val;
        } else {
            return fail("Unknown option `" + args[i] + "`.");
        }
    }

    auto payloadDoc = MutJsonDoc::object();
    payloadDoc.root().set("width", width).set("height", height).set("hiDPI", hiDPI);
    auto res = localApi(L"POST", L"/api/displays", payloadDoc.dump(), 15000);
    if (res.status == 0) {
        return fail("TailRemote is not running. Run `tailremote start` first.");
    }
    auto parsed = JsonDoc::parse(res.body);
    if (res.status != 200 || !parsed.isObject()) {
        std::string err = parsed.isObject() ? parsed.root().str("error") : "";
        return fail(err.empty() ? "Could not create virtual display." : err);
    }
    std::fprintf(stdout, "Display:  %dx%d (%dx%d px)\n",
                 parsed.root().i32("width", width), parsed.root().i32("height", height),
                 parsed.root().i32("pixelWidth", width), parsed.root().i32("pixelHeight", height));
    std::fflush(stdout);
    return 0;
}

int runWake(const std::vector<std::string>& args) {
    std::string target;
    std::string broadcastOverride;
    for (size_t i = 2; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (arg == "--broadcast") {
            if (i + 1 >= args.size()) return fail("Missing IPv4 address after --broadcast.");
            broadcastOverride = args[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::fputs("Usage: tailremote wake <peer|mac> [--broadcast <ip>]\n", stdout);
            std::fflush(stdout);
            return 0;
        } else if (!arg.empty() && arg[0] == '-') {
            return fail("Unknown flag: " + arg);
        } else if (target.empty()) {
            target = arg;
        } else {
            return fail("Unexpected argument: " + arg);
        }
    }
    if (target.empty()) {
        return fail("Usage: tailremote wake <peer|mac> [--broadcast <ip>]");
    }
    if (!broadcastOverride.empty() && !wol::isValidBroadcastIPv4(broadcastOverride)) {
        return fail("Invalid broadcast IPv4 address: " + broadcastOverride);
    }

    auto cached = wol::findCachedPeer(target);
    auto targetInterfaces = wol::resolveInterfaces(target, cached ? &*cached : nullptr);
    auto rawMac = wol::normalizeMac(target);
    if (targetInterfaces.empty()) {
        if (rawMac) {
            std::string err;
            if (!wol::sendMagicPacket(*rawMac, broadcastOverride, &err)) {
                return fail(err.empty() ? "Could not send Wake-on-LAN packet." : err);
            }
            std::fprintf(stdout, "Wake packet sent via %s (%s).\n", deviceName().c_str(), rawMac->c_str());
            std::fflush(stdout);
            return 0;
        }
        return fail("No cached MAC address found for '" + target +
                    "'. Run `tailremote status` while the peer is online first, or pass a MAC address (XX:XX:XX:XX:XX:XX).");
    }

    std::vector<TailnetPeer> onlinePeers;
    const auto localLans = wol::activeLanInterfaces();
    bool hasLocalMatch = false;
    for (const auto& iface : targetInterfaces) {
        if (wol::matchesSubnet(localLans, iface.subnet, iface.ip)) {
            hasLocalMatch = true;
            break;
        }
    }
    if (!hasLocalMatch) {
        auto ts = readTailnet();
        if (ts.ok()) {
            onlinePeers = availableDesktops(ts.net.peers);
        }
    }

    auto wr = wol::wakeInterfaces(targetInterfaces, broadcastOverride, onlinePeers, deviceName());
    if (!wr.ok) {
        return fail(wr.error.empty() ? "Could not send Wake-on-LAN packet." : wr.error);
    }
    std::fprintf(stdout, "Wake packet sent via %s (%s).\n", wr.via.c_str(), wr.mac.c_str());
    std::fflush(stdout);
    return 0;
}
} // namespace

std::vector<std::string> commandLineArgs() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> out;
    if (argv) {
        out.reserve(argc);
        for (int i = 0; i < argc; ++i) out.push_back(utf8(argv[i]));
        LocalFree(argv);
    }
    return out;
}

bool isCliCommand(const std::vector<std::string>& args) {
    if (args.size() < 2) return false;
    const auto& cmd = args[1];
    return cmd == "start" || cmd == "stop" || cmd == "url" || cmd == "status" ||
           cmd == "update" || cmd == "direct" || cmd == "display" || cmd == "wake" ||
           cmd == "help" || cmd == "--help" || cmd == "-h";
}

int runCli(const std::vector<std::string>& args, bool attachConsole) {
    if (attachConsole) attachParentConsoleIfNeeded();
    SetConsoleOutputCP(CP_UTF8);
    if (args.size() < 2) {
        printHelp();
        return 0;
    }
    const auto& cmd = args[1];
    if (cmd == "help" || cmd == "--help" || cmd == "-h") {
        printHelp();
        return 0;
    }
    if (cmd == "start") return runStart();
    if (cmd == "stop") return runStop();
    if (cmd == "url") return runUrl();
    if (cmd == "status") return runStatus();
    if (cmd == "update") return runUpdate();
    if (cmd == "direct") return runDirect(args);
    if (cmd == "display") return runDisplay(args);
    if (cmd == "wake") return runWake(args);
    printHelp();
    return 2;
}
} // namespace tv

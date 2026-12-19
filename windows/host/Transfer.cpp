#include "Transfer.h"
#include "DesktopSync.h"
#include "I18n.h"
#include "TransferPath.h"
#include "WinFs.h"
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <wtsapi32.h>
#include "Json.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace tv {
namespace {
using Microsoft::WRL::ComPtr;
inline std::wstring utf8ToWide(std::string_view s) { return i18n::toWide(s); }
inline std::string wideToUtf8(std::wstring_view w) { return i18n::toUtf8(w); }

struct ScopedHGlobal {
    HGLOBAL h = nullptr;
    ScopedHGlobal() = default;
    explicit ScopedHGlobal(HGLOBAL handle) : h(handle) {}
    ~ScopedHGlobal() { if (h) GlobalFree(h); }
    ScopedHGlobal(const ScopedHGlobal&) = delete;
    ScopedHGlobal& operator=(const ScopedHGlobal&) = delete;
    ScopedHGlobal(ScopedHGlobal&& o) noexcept : h(o.h) { o.h = nullptr; }
    ScopedHGlobal& operator=(ScopedHGlobal&& o) noexcept {
        if (this != &o) { if (h) GlobalFree(h); h = o.h; o.h = nullptr; }
        return *this;
    }
    explicit operator bool() const { return h != nullptr; }
    HGLOBAL release() { HGLOBAL out = h; h = nullptr; return out; }
};

// Returns: 1 = LocalSystem, 0 = normal user, -1 = error.
int queryLocalSystemProcess() {
    static const int cached = []() -> int {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return -1;
        DWORD needed = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
        int state = -1;
        if (needed > 0) {
            std::vector<BYTE> buf(needed);
            if (GetTokenInformation(tok, TokenUser, buf.data(), needed, &needed)) {
                auto* user = reinterpret_cast<TOKEN_USER*>(buf.data());
                state = IsWellKnownSid(user->User.Sid, WinLocalSystemSid) ? 1 : 0;
            }
        }
        CloseHandle(tok);
        return state;
    }();
    return cached;
}

bool isLocalSystemProcess(bool& out, std::string* err = nullptr) {
    int state = queryLocalSystemProcess();
    if (state < 0) {
        if (err) *err = "Could not determine process identity.";
        return false;
    }
    out = (state == 1);
    return true;
}

HANDLE querySessionUserToken() {
    DWORD sessionId = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &sessionId))
        sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId == 0xFFFFFFFF) return nullptr;
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken)) return nullptr;
    return userToken;
}

// Impersonates the active session user while performing file I/O in user-controlled directories
// when the host worker runs as LocalSystem (--service). No-op in ordinary user mode.
struct SessionUserImpersonation {
    bool impersonating = false;
    bool ok = true;
    std::string error;
    explicit SessionUserImpersonation(bool requireInService = true) {
        bool isSys = false;
        if (!isLocalSystemProcess(isSys, &error)) {
            ok = false;
            return;
        }
        if (!isSys) return;
        HANDLE tok = querySessionUserToken();
        if (!tok) {
            ok = false;
            if (requireInService) error = "Active user session unavailable for clipboard file access.";
            return;
        }
        impersonating = ImpersonateLoggedOnUser(tok) != FALSE;
        CloseHandle(tok);
        if (!impersonating) {
            ok = false;
            if (requireInService) error = "Failed to impersonate session user.";
        }
    }
    ~SessionUserImpersonation() {
        if (impersonating && !RevertToSelf()) {
            __fastfail(FAST_FAIL_FATAL_APP_EXIT);
        }
    }
    SessionUserImpersonation(const SessionUserImpersonation&) = delete;
    SessionUserImpersonation& operator=(const SessionUserImpersonation&) = delete;
};

bool knownFolder(REFKNOWNFOLDERID id, std::wstring& out, std::string* err = nullptr);

bool clipboardTempDir(std::wstring& out, std::string* err = nullptr) {
    bool isSys = false;
    if (!isLocalSystemProcess(isSys, err)) return false;
    std::wstring base;
    if (isSys) {
        // In service mode, never silently fall back to C:\Windows\TEMP (unreadable by user apps).
        if (!knownFolder(FOLDERID_LocalAppData, base, err)) return false;
        out = fs::join(fs::join(base, L"Temp"), L"TailRemoteClipboard");
        return true;
    }
    if (knownFolder(FOLDERID_LocalAppData, base)) {
        out = fs::join(fs::join(base, L"Temp"), L"TailRemoteClipboard");
        return true;
    }
    out = fs::join(fs::tempDirectory(), L"TailRemoteClipboard");
    return true;
}

bool isReparsePoint(const std::wstring& p) {
    DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

void cleanupStaleClipboardTempFilesInDir(const std::wstring& dir) {
    if (!fs::exists(dir) || isReparsePoint(dir)) return;
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const uint64_t now100ns = (static_cast<uint64_t>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    constexpr uint64_t kMaxAge100ns = 24ULL * 3600ULL * 10'000'000ULL;
    fs::forEachDirEntry(dir, [&](const fs::DirEntry& entry) {
        if (entry.isReparsePoint() || (!entry.isRegularFile() && !entry.isDirectory())) return;
        const uint64_t mtime100ns = (static_cast<uint64_t>(entry.lastWriteTime.dwHighDateTime) << 32) |
                                    entry.lastWriteTime.dwLowDateTime;
        if (now100ns > mtime100ns && (now100ns - mtime100ns) > kMaxAge100ns) {
            if (entry.isDirectory()) {
                fs::removeAll(entry.path);
            } else {
                fs::removePath(entry.path);
            }
        }
    });
}

void cleanupStaleClipboardTempFiles() {
    std::wstring dir;
    if (!clipboardTempDir(dir)) return;
    SessionUserImpersonation impersonate(/*requireInService=*/false);
    if (!impersonate.ok) return;
    cleanupStaleClipboardTempFilesInDir(dir);
}

std::string randomToken() {
    GUID g{};
    CoCreateGuid(&g);
    wchar_t buf[40]{};
    StringFromGUID2(g, buf, 40);
    std::string out;
    for (auto c : std::wstring_view(buf).substr(1, 36)) out.push_back(static_cast<char>(c));
    return out;
}

struct ClipboardOwner {
    HWND hwnd = nullptr;
    ClipboardOwner() {
        hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    }
    ~ClipboardOwner() {
        if (hwnd) DestroyWindow(hwnd);
    }
    ClipboardOwner(const ClipboardOwner&) = delete;
    ClipboardOwner& operator=(const ClipboardOwner&) = delete;
};

bool openClipboardRetry(HWND owner = nullptr) {
    for (int i = 0; i < 6; ++i) {
        if (OpenClipboard(owner)) return true;
        Sleep(10);
    }
    return false;
}

bool knownFolder(REFKNOWNFOLDERID id, std::wstring& out, std::string* err) {
    bool isSys = false;
    if (!isLocalSystemProcess(isSys, err)) return false;
    HANDLE userToken = querySessionUserToken();
    if (isSys && !userToken) {
        if (err) *err = "Could not resolve session user folder";
        return false;
    }

    PWSTR p = nullptr;
    HRESULT hr = SHGetKnownFolderPath(id, 0, userToken, &p);
    if (FAILED(hr) && userToken && !isSys)
        hr = SHGetKnownFolderPath(id, 0, nullptr, &p);
    if (userToken) CloseHandle(userToken);
    if (FAILED(hr) || !p) {
        if (err) *err = "Could not resolve destination folder";
        return false;
    }
    out.assign(p);
    CoTaskMemFree(p);
    return true;
}

std::wstring sanitizeFilename(const std::string& raw) {
    auto decoded = utf8ToWide(transfer_path::percentDecodeLenient(raw));
    // Extract leaf component after any '/' or '\\'
    auto pos = decoded.find_last_of(L"/\\");
    if (pos != std::wstring::npos) decoded = decoded.substr(pos + 1);
    for (auto& ch : decoded) {
        if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch) != nullptr) ch = L'_';
    }
    while (!decoded.empty() && (decoded.front() == L' ' || decoded.front() == L'\t')) decoded.erase(decoded.begin());
    while (!decoded.empty() && (decoded.back() == L' ' || decoded.back() == L'\t' || decoded.back() == L'.')) decoded.pop_back();
    if (decoded.empty() || decoded == L"." || decoded == L"..") {
        auto secs = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return L"file-" + std::to_wstring(secs);
    }
    if (transfer_path::isWindowsReservedDeviceName(wideToUtf8(decoded))) {
        decoded.insert(decoded.begin(), L'_');
    }
    return decoded;
}

bool ensureSafeSubdirectories(const std::wstring& rootDir, const std::vector<std::string>& dirSegments,
                              std::wstring& outDir, std::string* err) {
    std::wstring cur = rootDir;
    for (const auto& seg : dirSegments) {
        cur = fs::join(cur, utf8ToWide(seg));
        DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(cur.c_str(), nullptr)) {
                const DWORD createErr = GetLastError();
                if (createErr != ERROR_ALREADY_EXISTS) {
                    if (err) *err = "Could not create destination subdirectory";
                    return false;
                }
            }
            attrs = GetFileAttributesW(cur.c_str());
        }
        if (attrs == INVALID_FILE_ATTRIBUTES ||
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            if (err) *err = "Invalid destination directory";
            return false;
        }
    }
    outDir = std::move(cur);
    return true;
}

bool createExclusiveFile(const std::wstring& dir, const std::wstring& filename,
                         Transfer::UploadFile& out, std::string* err) {
    auto tryCreate = [](const std::wstring& candidate) -> HANDLE {
        return CreateFileW(
            candidate.c_str(),
            GENERIC_WRITE | DELETE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
    };
    auto fail = [&]() {
        if (err) *err = "Could not create destination file";
        return false;
    };
    auto candidate = fs::join(dir, filename);
    HANDLE h = tryCreate(candidate);
    if (h != INVALID_HANDLE_VALUE) { out = {h, std::move(candidate)}; return true; }
    if (GetLastError() != ERROR_FILE_EXISTS) return fail();

    auto stem = fs::stem(candidate);
    auto ext = fs::extension(candidate);
    for (int i = 1; i <= 999; ++i) {
        auto next = fs::join(dir, stem + L" (" + std::to_wstring(i) + L")" + ext);
        h = tryCreate(next);
        if (h != INVALID_HANDLE_VALUE) { out = {h, std::move(next)}; return true; }
        if (GetLastError() != ERROR_FILE_EXISTS) return fail();
    }
    auto fallback = fs::join(dir, utf8ToWide(randomToken()) + L"-" + filename);
    h = tryCreate(fallback);
    if (h == INVALID_HANDLE_VALUE) return fail();
    out = {h, std::move(fallback)};
    return true;
}
bool htmlContainsMedia(std::string_view html) {
    std::string lower;
    lower.reserve(html.size());
    for (unsigned char c : html) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    if (lower.find("data:image/") != std::string::npos) return true;
    static constexpr std::string_view kTags[] = {
        "<img", "<svg", "<picture", "<canvas", "<video", "<object"
    };
    for (auto tag : kTags) {
        size_t pos = 0;
        while ((pos = lower.find(tag, pos)) != std::string::npos) {
            size_t end = pos + tag.size();
            if (end >= lower.size()) return true;
            unsigned char next = static_cast<unsigned char>(lower[end]);
            if (!std::isalnum(next) && next != '_' && next != '-') return true;
            pos = end;
        }
    }
    return false;
}

std::string formatCfHtml(const std::string& html) {
    constexpr std::string_view kPrefix = "<!--StartFragment-->";
    constexpr std::string_view kSuffix = "<!--EndFragment-->";
    char header[160];
    int headerLen = std::snprintf(
        header, sizeof(header),
        "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
        size_t{0}, size_t{0}, size_t{0}, size_t{0});
    if (headerLen <= 0) return {};
    const size_t startHtml = static_cast<size_t>(headerLen);
    const size_t startFragment = startHtml + kPrefix.size();
    const size_t endFragment = startFragment + html.size();
    const size_t endHtml = endFragment + kSuffix.size();
    std::snprintf(
        header, sizeof(header),
        "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
        startHtml, endHtml, startFragment, endFragment);
    std::string out;
    out.reserve(endHtml);
    out.append(header, startHtml);
    out.append(kPrefix);
    out.append(html);
    out.append(kSuffix);
    return out;
}
} // namespace

Transfer::Transfer(const std::wstring& fixtureDirectory)
    : fixtureDirectory_(fixtureDirectory), lastSeq_(GetClipboardSequenceNumber()) {
    if (!fixtureDirectory_.empty()) {
        downloads_.emplace_back("known", DownloadEntry{fs::join(fixtureDirectory_, L"\u6587\u4EF6 caf\u00E9.png"), "\xE6\x96\x87\xE4\xBB\xB6 caf\xC3\xA9.png"});
    } else cleanupStaleClipboardTempFiles();
}

void Transfer::syncSequence() {
    std::lock_guard lock(mutex_);
    lastSeq_ = GetClipboardSequenceNumber();
}

std::string Transfer::clipboardText() const {
    std::lock_guard lock(mutex_);
    if (!openClipboardRetry()) return {};
    struct Close { ~Close() { CloseClipboard(); } } closeGuard;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return {};
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) return {};
    const auto* wptr = static_cast<const wchar_t*>(GlobalLock(h));
    if (!wptr) return {};
    std::wstring wide(wptr);
    GlobalUnlock(h);
    auto text = wideToUtf8(wide);
    if (text.size() > kMaxClipboardTextBytes) return {};
    return text;
}

bool Transfer::setClipboardText(const std::string& text, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    if (text.size() > kMaxClipboardTextBytes)
        return fail("Clipboard text exceeds 2 MB limit.");
    auto wide = utf8ToWide(text);
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) return fail("Clipboard memory allocation failed.");
    if (void* ptr = GlobalLock(mem)) {
        std::memcpy(ptr, wide.c_str(), bytes);
        GlobalUnlock(mem);
    } else {
        GlobalFree(mem);
        return fail("Clipboard memory lock failed.");
    }
    std::lock_guard lock(mutex_);
    ClipboardOwner owner;
    if (!owner.hwnd || !openClipboardRetry(owner.hwnd)) {
        GlobalFree(mem);
        return fail("Windows clipboard is busy.");
    }
    if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, mem)) {
        CloseClipboard();
        GlobalFree(mem);
        return fail("Failed to write clipboard text.");
    }
    CloseClipboard();
    lastSeq_ = GetClipboardSequenceNumber();
    return true;
}

bool Transfer::setClipboardHtml(const std::string& html, const std::string& text, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    if (html.size() > kMaxClipboardTextBytes || text.size() > kMaxClipboardTextBytes ||
        html.size() + text.size() > kMaxClipboardTextBytes) {
        return fail("Clipboard content exceeds 2 MB limit.");
    }
    if (html.empty()) {
        return setClipboardText(text, err);
    }
    const UINT htmlFmt = RegisterClipboardFormatW(L"HTML Format");
    if (htmlFmt == 0) return fail("Failed to register HTML clipboard format.");

    const std::string cfHtml = formatCfHtml(html);
    ScopedHGlobal htmlMem(GlobalAlloc(GMEM_MOVEABLE, cfHtml.size() + 1));
    if (!htmlMem) return fail("Clipboard memory allocation failed.");
    if (void* ptr = GlobalLock(htmlMem.h)) {
        std::memcpy(ptr, cfHtml.c_str(), cfHtml.size() + 1);
        GlobalUnlock(htmlMem.h);
    } else {
        return fail("Clipboard memory lock failed.");
    }

    ScopedHGlobal textMem;
    if (!text.empty()) {
        auto wide = utf8ToWide(text);
        const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        textMem = ScopedHGlobal(GlobalAlloc(GMEM_MOVEABLE, bytes));
        if (!textMem) return fail("Clipboard memory allocation failed.");
        if (void* ptr = GlobalLock(textMem.h)) {
            std::memcpy(ptr, wide.c_str(), bytes);
            GlobalUnlock(textMem.h);
        } else {
            return fail("Clipboard memory lock failed.");
        }
    }

    std::lock_guard lock(mutex_);
    ClipboardOwner owner;
    if (!owner.hwnd || !openClipboardRetry(owner.hwnd)) {
        return fail("Windows clipboard is busy.");
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        return fail("Failed to empty clipboard.");
    }
    if (!SetClipboardData(htmlFmt, htmlMem.h)) {
        lastSeq_ = GetClipboardSequenceNumber();
        CloseClipboard();
        return fail("Failed to write clipboard HTML.");
    }
    htmlMem.release();
    if (textMem) {
        if (SetClipboardData(CF_UNICODETEXT, textMem.h)) {
            textMem.release();
        }
    }
    lastSeq_ = GetClipboardSequenceNumber();
    CloseClipboard();
    return true;
}

struct DecodedClipboardImage {
    ScopedHGlobal dibv5;
    ScopedHGlobal png;
    UINT pngFormat = 0;
};

constexpr size_t kMaxEncodedClipboardImageBytes = 32u * 1024u * 1024u;
constexpr uint64_t kMaxDecodedClipboardImageBytes = 64u * 1024u * 1024u;

bool isImageExtension(const std::wstring& path) {
    auto ext = fs::extension(path);
    for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".webp" || ext == L".gif" || ext == L".bmp";
}

std::vector<BYTE> readBoundedFileBytes(const std::wstring& path, size_t maxBytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    struct HandleGuard { HANDLE h; ~HandleGuard() { CloseHandle(h); } } guard{h};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
        return {};
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(h, &fileSize) || fileSize.QuadPart <= 0 || static_cast<uint64_t>(fileSize.QuadPart) > maxBytes)
        return {};
    const size_t size = static_cast<size_t>(fileSize.QuadPart);
    std::vector<BYTE> buf(size);
    size_t offset = 0;
    while (offset < size) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, buf.data() + offset, chunk, &got, nullptr) || got == 0) return {};
        offset += got;
    }
    return buf;
}

DecodedClipboardImage prepareClipboardImage(const std::wstring& path) {
    DecodedClipboardImage out;
    static std::mutex imageDecodeMutex;
    std::lock_guard decodeLock(imageDecodeMutex);

    // Single bounded file open/read used for both WIC decode and optional PNG clipboard publication.
    auto encoded = readBoundedFileBytes(path, kMaxEncodedClipboardImageBytes);
    if (encoded.empty()) return out;

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = (coHr == S_OK || coHr == S_FALSE);
    struct CoGuard { bool active; ~CoGuard() { if (active) CoUninitialize(); } } coGuard{uninit};
    if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE) return out;

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return out;
    ComPtr<IWICStream> wicStream;
    if (FAILED(factory->CreateStream(&wicStream))) return out;
    if (FAILED(wicStream->InitializeFromMemory(encoded.data(), static_cast<DWORD>(encoded.size()))))
        return out;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
        return out;
    GUID containerFormat{};
    const bool isPngContainer = SUCCEEDED(decoder->GetContainerFormat(&containerFormat)) &&
                                InlineIsEqualGUID(containerFormat, GUID_ContainerFormatPng);

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return out;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) return out;
    const uint64_t pixelBytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4u;
    if (pixelBytes > kMaxDecodedClipboardImageBytes) return out;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter))) return out;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return out;

    ComPtr<IWICBitmapFlipRotator> flipper;
    if (FAILED(factory->CreateBitmapFlipRotator(&flipper))) return out;
    if (FAILED(flipper->Initialize(converter.Get(), WICBitmapTransformFlipVertical))) return out;

    const size_t totalBytes = sizeof(BITMAPV5HEADER) + static_cast<size_t>(pixelBytes);
    ScopedHGlobal mem(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, totalBytes));
    if (!mem) return out;
    auto* hdr = static_cast<BITMAPV5HEADER*>(GlobalLock(mem.h));
    if (!hdr) return out;
    hdr->bV5Size = sizeof(BITMAPV5HEADER);
    hdr->bV5Width = static_cast<LONG>(w);
    hdr->bV5Height = static_cast<LONG>(h); // positive = bottom-up DIBV5
    hdr->bV5Planes = 1;
    hdr->bV5BitCount = 32;
    hdr->bV5Compression = BI_BITFIELDS;
    hdr->bV5SizeImage = static_cast<DWORD>(pixelBytes);
    hdr->bV5RedMask   = 0x00FF0000u;
    hdr->bV5GreenMask = 0x0000FF00u;
    hdr->bV5BlueMask  = 0x000000FFu;
    hdr->bV5AlphaMask = 0xFF000000u;
    hdr->bV5CSType    = LCS_sRGB;
    hdr->bV5Intent    = LCS_GM_IMAGES;
    auto* dst = reinterpret_cast<BYTE*>(hdr + 1);
    const HRESULT copyHr = flipper->CopyPixels(nullptr, w * 4u, static_cast<UINT>(pixelBytes), dst);
    GlobalUnlock(mem.h);
    if (FAILED(copyHr)) return out;

    out.dibv5 = std::move(mem);
    if (isPngContainer) {
        out.pngFormat = RegisterClipboardFormatW(L"PNG");
        if (out.pngFormat != 0) {
            ScopedHGlobal pngMem(GlobalAlloc(GMEM_MOVEABLE, encoded.size()));
            if (pngMem) {
                if (void* ptr = GlobalLock(pngMem.h)) {
                    std::memcpy(ptr, encoded.data(), encoded.size());
                    GlobalUnlock(pngMem.h);
                    out.png = std::move(pngMem);
                }
            }
        }
    }
    return out;
}

bool Transfer::setClipboardFiles(const std::vector<std::string>& filenames, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    std::wstring dir;
    if (fixtureDirectory_.empty()) {
        if (!clipboardTempDir(dir, err)) return false;
    } else {
        dir = fixtureDirectory_;
    }
    std::vector<std::wstring> paths;
    paths.reserve(filenames.size());
    size_t totalChars = 1; // trailing double-null terminator
    DecodedClipboardImage decodedImg;
    {
        SessionUserImpersonation impersonate(/*requireInService=*/fixtureDirectory_.empty());
        if (!impersonate.ok) {
            if (err) *err = impersonate.error.empty() ? "Active user session unavailable for clipboard file access." : impersonate.error;
            return false;
        }
        if (isReparsePoint(dir)) return fail("Invalid clipboard directory.");
        for (const auto& raw : filenames) {
            auto segs = transfer_path::parseSafeRelativePath(raw, /*percentDecode=*/false);
            if (!segs) continue;
            std::wstring cur = dir;
            bool valid = true;
            for (size_t i = 0; i < segs->size(); ++i) {
                cur = fs::join(cur, utf8ToWide((*segs)[i]));
                DWORD attrs = GetFileAttributesW(cur.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                    valid = false;
                    break;
                }
                if (i + 1 < segs->size()) {
                    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                        valid = false;
                        break;
                    }
                } else {
                    const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    const bool isReg = (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) == 0;
                    if (!isDir && !isReg) {
                        valid = false;
                        break;
                    }
                }
            }
            if (!valid) continue;
            totalChars += cur.size() + 1;
            paths.push_back(std::move(cur));
        }
        if (paths.empty()) return fail("No valid clipboard files.");

        // For a single image (e.g. pasted screenshot), also prepare verified PNG + CF_DIBV5
        // while impersonating the session user so browsers, chat apps, Paint, Office paste inline.
        if (paths.size() == 1 && fs::isRegularFile(paths[0]) && isImageExtension(paths[0])) {
            decodedImg = prepareClipboardImage(paths[0]);
        }
    }

    const size_t bytes = sizeof(DROPFILES) + totalChars * sizeof(wchar_t);
    ScopedHGlobal dropMem(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes));
    if (!dropMem) return fail("Clipboard memory allocation failed.");
    if (auto* df = static_cast<DROPFILES*>(GlobalLock(dropMem.h))) {
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<char*>(df) + sizeof(DROPFILES));
        for (const auto& p : paths) {
            std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
            dst += p.size() + 1;
        }
        *dst = L'\0';
        GlobalUnlock(dropMem.h);
    } else {
        return fail("Clipboard memory lock failed.");
    }

    const UINT dropEffectFmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    ScopedHGlobal dropEffectMem;
    if (dropEffectFmt != 0) {
        dropEffectMem = ScopedHGlobal(GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD)));
        if (dropEffectMem) {
            if (auto* effect = static_cast<DWORD*>(GlobalLock(dropEffectMem.h))) {
                *effect = DROPEFFECT_COPY;
                GlobalUnlock(dropEffectMem.h);
            } else {
                dropEffectMem = ScopedHGlobal{};
            }
        }
    }

    std::lock_guard lock(mutex_);
    if (fixtureDirectory_.empty()) syncThreadInputDesktop();
    ClipboardOwner owner;
    if (!owner.hwnd || !openClipboardRetry(owner.hwnd)) {
        return fail("Windows clipboard is busy.");
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        return fail("Failed to empty clipboard.");
    }
    // Publish preferred image formats first (Windows synthesizes CF_DIB/CF_BITMAP from CF_DIBV5),
    // then CF_HDROP + CFSTR_PREFERREDDROPEFFECT (DROPEFFECT_COPY) for File Explorer.
    if (decodedImg.png && decodedImg.pngFormat != 0) {
        if (SetClipboardData(decodedImg.pngFormat, decodedImg.png.h)) decodedImg.png.release();
    }
    if (decodedImg.dibv5) {
        if (SetClipboardData(CF_DIBV5, decodedImg.dibv5.h)) decodedImg.dibv5.release();
    }
    if (!SetClipboardData(CF_HDROP, dropMem.h)) {
        lastSeq_ = GetClipboardSequenceNumber();
        CloseClipboard();
        return fail("Failed to write clipboard files.");
    }
    dropMem.release();
    if (dropEffectFmt != 0 && dropEffectMem) {
        if (SetClipboardData(dropEffectFmt, dropEffectMem.h)) dropEffectMem.release();
    }
    lastSeq_ = GetClipboardSequenceNumber();
    CloseClipboard();
    return true;
}

bool Transfer::createUploadFile(const std::string& rawFilename, const std::string& destination,
                                UploadFile& out, std::string* err,
                                const std::string& rawRelativePath,
                                const std::string& transferId,
                                int* httpStatus) const {
    return createUploadEntry(/*isDirectory=*/false, rawFilename, destination, out, err, rawRelativePath, transferId, httpStatus);
}

bool Transfer::createUploadDirectory(const std::string& rawFilename, const std::string& destination,
                                     UploadFile& out, std::string* err,
                                     const std::string& rawRelativePath,
                                     const std::string& transferId,
                                     int* httpStatus) const {
    return createUploadEntry(/*isDirectory=*/true, rawFilename, destination, out, err, rawRelativePath, transferId, httpStatus);
}

bool Transfer::createUploadEntry(bool isDirectory, const std::string& rawFilename, const std::string& destination,
                                 UploadFile& out, std::string* err,
                                 const std::string& rawRelativePath,
                                 const std::string& transferId,
                                 int* httpStatus) const {
    auto fail = [&](int status, const char* msg) {
        if (httpStatus) *httpStatus = status;
        if (err) *err = msg;
        return false;
    };
    if (!transferId.empty() && !transfer_path::isValidTransferId(transferId)) {
        return fail(400, "Invalid transfer ID.");
    }

    std::vector<std::string> dirSegments;
    std::wstring leafWide;
    if (!rawRelativePath.empty()) {
        auto parsed = transfer_path::parseSafeRelativePath(rawRelativePath, /*percentDecode=*/true);
        if (!parsed) return fail(400, "Invalid relative path.");
        if (isDirectory) {
            dirSegments = std::move(*parsed);
        } else {
            leafWide = utf8ToWide(parsed->back());
            parsed->pop_back();
            dirSegments = std::move(*parsed);
        }
    } else {
        leafWide = sanitizeFilename(rawFilename);
        if (isDirectory) {
            dirSegments.push_back(wideToUtf8(leafWide));
        }
    }

    const bool reserveTopDir =
        destination != "clipboard" &&
        !transferId.empty() &&
        !dirSegments.empty();

    if (destination == "clipboard" && !transferId.empty()) {
        dirSegments.insert(dirSegments.begin(), transferId);
    }

    auto resolveBaseAndCreate = [&](const std::wstring& baseDir) -> bool {
        if (reserveTopDir) {
            std::lock_guard lock(dirReservationMutex_);
            auto resolved = dirReservations_.resolveOrReserve(
                destination,
                transferId,
                dirSegments[0],
                [&](const std::string& candidate) -> transfer_path::DirReserveResult {
                    std::wstring full = fs::join(baseDir, utf8ToWide(candidate));
                    if (CreateDirectoryW(full.c_str(), nullptr)) {
                        return transfer_path::DirReserveResult::Created;
                    }
                    const DWORD createErr = GetLastError();
                    if (createErr == ERROR_ALREADY_EXISTS) {
                        return transfer_path::DirReserveResult::Exists;
                    }
                    return transfer_path::DirReserveResult::Error;
                });
            if (!resolved) {
                return fail(500, "Could not reserve destination directory");
            }
            dirSegments[0] = std::move(*resolved);
        }

        std::wstring targetDir;
        if (!ensureSafeSubdirectories(baseDir, dirSegments, targetDir, err)) {
            if (httpStatus) *httpStatus = 400;
            return false;
        }
        if (isDirectory) {
            out.handle = INVALID_HANDLE_VALUE;
            out.path = std::move(targetDir);
            out.relativePath = transfer_path::joinPosixRelativePath(dirSegments);
            return true;
        }
        if (!createExclusiveFile(targetDir, leafWide, out, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
        dirSegments.push_back(wideToUtf8(fs::filename(out.path)));
        out.relativePath = transfer_path::joinPosixRelativePath(dirSegments);
        return true;
    };

    if (!fixtureDirectory_.empty()) {
        return resolveBaseAndCreate(fixtureDirectory_);
    }

    std::wstring baseDir;
    if (destination == "desktop") {
        if (!knownFolder(FOLDERID_Desktop, baseDir, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
    } else if (destination == "clipboard") {
        if (!clipboardTempDir(baseDir, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
    } else {
        if (!knownFolder(FOLDERID_Downloads, baseDir, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
    }

    SessionUserImpersonation impersonate(/*requireInService=*/true);
    if (!impersonate.ok) {
        if (httpStatus) *httpStatus = 500;
        if (err) *err = impersonate.error.empty() ? "Active user session unavailable for clipboard file access." : impersonate.error;
        return false;
    }
    if (destination == "clipboard") {
        if (!fs::createDirectories(baseDir) || isReparsePoint(baseDir)) {
            return fail(500, "Could not create clipboard directory");
        }
    }

    if (!resolveBaseAndCreate(baseDir)) return false;
    if (destination == "clipboard") {
        cleanupStaleClipboardTempFilesInDir(baseDir);
    }
    return true;
}

std::optional<Transfer::DownloadEntry> Transfer::lookupDownload(const std::string& token) const {
    std::lock_guard lock(mutex_);
    for (const auto& [key, entry] : downloads_) {
        if (key == token) {
            if (fs::isRegularFile(entry.path)) return entry;
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::string> Transfer::pollClipboard() {
    std::lock_guard lock(mutex_);
    DWORD seq = GetClipboardSequenceNumber();
    if (seq == lastSeq_) return std::nullopt;

    if (!openClipboardRetry()) return std::nullopt;
    struct Close { ~Close() { CloseClipboard(); } } closeGuard;
    lastSeq_ = seq;

    if (IsClipboardFormatAvailable(CF_HDROP)) {
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            auto drop = static_cast<HDROP>(h);
            UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            if (count > 0) {
                UINT len = DragQueryFileW(drop, 0, nullptr, 0);
                if (len > 0 && len < 32768) {
                    std::wstring pathBuf(len + 1, L'\0');
                    if (DragQueryFileW(drop, 0, pathBuf.data(), len + 1)) {
                        pathBuf.resize(len);
                        uint64_t sz = 0;
                        if (fs::isRegularFile(pathBuf) && fs::fileSize(pathBuf, sz) && sz > 0) {
                            std::string token = randomToken();
                            std::string name = wideToUtf8(fs::filename(pathBuf));
                            if (downloads_.size() >= 8) downloads_.erase(downloads_.begin());
                            downloads_.emplace_back(token, DownloadEntry{pathBuf, name});
                            auto doc = MutJsonDoc::object();
                            doc.root().set("type", "clipboard-file")
                                      .set("name", name)
                                      .set("size", sz)
                                      .set("token", token);
                            return doc.dump();
                        }
                    }
                }
            }
        }
    }

    static const UINT kFmtPng = RegisterClipboardFormatW(L"PNG");
    static const UINT kFmtJfif = RegisterClipboardFormatW(L"JFIF");
    static const UINT kFmtGif = RegisterClipboardFormatW(L"GIF");
    static const UINT kFmtImagePng = RegisterClipboardFormatW(L"image/png");
    static const UINT kFmtImageJpeg = RegisterClipboardFormatW(L"image/jpeg");
    static const UINT kFmtHtml = RegisterClipboardFormatW(L"HTML Format");

    const bool hasImage =
        IsClipboardFormatAvailable(CF_DIB) ||
        IsClipboardFormatAvailable(CF_DIBV5) ||
        IsClipboardFormatAvailable(CF_BITMAP) ||
        IsClipboardFormatAvailable(CF_ENHMETAFILE) ||
        (kFmtPng != 0 && IsClipboardFormatAvailable(kFmtPng)) ||
        (kFmtJfif != 0 && IsClipboardFormatAvailable(kFmtJfif)) ||
        (kFmtGif != 0 && IsClipboardFormatAvailable(kFmtGif)) ||
        (kFmtImagePng != 0 && IsClipboardFormatAvailable(kFmtImagePng)) ||
        (kFmtImageJpeg != 0 && IsClipboardFormatAvailable(kFmtImageJpeg));

    bool htmlHasMedia = false;
    if (!hasImage && kFmtHtml != 0 && IsClipboardFormatAvailable(kFmtHtml)) {
        if (HANDLE h = GetClipboardData(kFmtHtml)) {
            const SIZE_T maxBytes = GlobalSize(h);
            if (maxBytes > 0) {
                if (const auto* ptr = static_cast<const char*>(GlobalLock(h))) {
                    const size_t len = strnlen(ptr, std::min<size_t>(maxBytes, kMaxClipboardTextBytes));
                    htmlHasMedia = (len == kMaxClipboardTextBytes) || htmlContainsMedia(std::string_view(ptr, len));
                    GlobalUnlock(h);
                }
            }
        }
    }

    std::string text;
    bool hasText = false;
    if (!hasImage && !htmlHasMedia && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* wptr = static_cast<const wchar_t*>(GlobalLock(h))) {
                std::wstring wide(wptr);
                GlobalUnlock(h);
                text = wideToUtf8(wide);
                hasText = !text.empty();
            }
        }
    }

    if (hasImage || htmlHasMedia || (CountClipboardFormats() > 0 && !hasText)) {
        auto doc = MutJsonDoc::object();
        doc.root().set("type", "clipboard-rich");
        return doc.dump();
    }

    if (hasText && text.size() <= kMaxClipboardTextBytes) {
        auto doc = MutJsonDoc::object();
        if (text.size() <= kMaxInlineClipboardBytes) {
            doc.root().set("type", "clipboard-text").set("text", text);
        } else {
            doc.root().set("type", "clipboard-text").set("fetch", true);
        }
        return doc.dump();
    }

    return std::nullopt;
}
} // namespace tv

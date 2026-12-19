#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include "LzmaBcj.h"

#define PAYLOAD_RES_ID 201

/* Minimal CRT-free memory helpers (no /NODEFAULTLIB link errors) */
#pragma function(memset)
void *memset(void *dst, int val, size_t len) {
    unsigned char *p = (unsigned char *)dst;
    while (len--) *p++ = (unsigned char)val;
    return dst;
}

#pragma function(memcpy)
void *memcpy(void *dst, const void *src, size_t len) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (len--) *d++ = *s++;
    return dst;
}

static size_t wlen(const wchar_t *s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

static int wcat_checked(wchar_t *dst, size_t cap, const wchar_t *src) {
    size_t d = wlen(dst);
    size_t i = 0;
    while (src[i]) {
        if (d + 1 >= cap) return 0;
        dst[d++] = src[i++];
    }
    dst[d] = 0;
    return 1;
}

static int wcat_quoted(wchar_t *dst, size_t cap, const wchar_t *arg) {
    size_t d = wlen(dst);
    if (d + 1 >= cap) return 0;
    dst[d++] = L'"';
    for (size_t i = 0; arg[i]; ++i) {
        size_t bs = 0;
        while (arg[i] == L'\\') {
            ++bs;
            ++i;
        }
        if (arg[i] == 0) {
            for (size_t k = 0; k < bs * 2; ++k) {
                if (d + 1 >= cap) return 0;
                dst[d++] = L'\\';
            }
            break;
        } else if (arg[i] == L'"') {
            for (size_t k = 0; k < bs * 2 + 1; ++k) {
                if (d + 1 >= cap) return 0;
                dst[d++] = L'\\';
            }
            if (d + 1 >= cap) return 0;
            dst[d++] = L'"';
        } else {
            for (size_t k = 0; k < bs; ++k) {
                if (d + 1 >= cap) return 0;
                dst[d++] = L'\\';
            }
            if (d + 1 >= cap) return 0;
            dst[d++] = arg[i];
        }
    }
    if (d + 2 >= cap) return 0;
    dst[d++] = L'"';
    dst[d] = 0;
    return 1;
}

static void wappend_u64(wchar_t *dst, size_t cap, uint64_t v) {
    wchar_t tmp[24];
    int n = 0;
    if (v == 0) {
        tmp[n++] = L'0';
    } else {
        while (v && n < 23) {
            tmp[n++] = (wchar_t)(L'0' + (v % 10));
            v /= 10;
        }
    }
    size_t d = wlen(dst);
    while (n > 0 && d + 1 < cap) dst[d++] = tmp[--n];
    dst[d] = 0;
}

static int is_silent_cmdline(const wchar_t *cmd) {
    if (!cmd) return 0;
    for (const wchar_t *p = cmd; *p; ++p) {
        if (*p == L'/' || *p == L'-') {
            const wchar_t *q = p + 1;
            if ((q[0] == L'S' || q[0] == L's') && (q[1] == 0 || q[1] == L' ')) return 1;
            if ((q[0] == L'Q' || q[0] == L'q') && (q[1] == 0 || q[1] == L' ')) return 1;
            if ((q[0] == L'V' || q[0] == L'v') && (q[1] == L'E' || q[1] == L'e') &&
                (q[2] == L'R' || q[2] == L'r') && (q[3] == L'Y' || q[3] == L'y')) return 1;
            if ((q[0] == L'-') && (q[1] == L's' || q[1] == L'S') &&
                (q[2] == L'i' || q[2] == L'I') && (q[3] == L'l' || q[3] == L'L')) return 1;
            if ((q[0] == L'S' || q[0] == L's') && (q[1] == L'I' || q[1] == L'i') &&
                (q[2] == L'L' || q[2] == L'l') && (q[3] == L'E' || q[3] == L'e')) return 1;
            if ((q[0] == L'Q' || q[0] == L'q') && (q[1] == L'U' || q[1] == L'u') &&
                (q[2] == L'I' || q[2] == L'i') && (q[3] == L'E' || q[3] == L'e')) return 1;
        }
    }
    return 0;
}

static const wchar_t *skip_argv0(const wchar_t *cmd) {
    if (!cmd) return L"";
    while (*cmd == L' ' || *cmd == L'\t') ++cmd;
    if (*cmd == L'"') {
        ++cmd;
        while (*cmd && *cmd != L'"') ++cmd;
        if (*cmd == L'"') ++cmd;
    } else {
        while (*cmd && *cmd != L' ' && *cmd != L'\t') ++cmd;
    }
    while (*cmd == L' ' || *cmd == L'\t') ++cmd;
    return cmd;
}

static void fail_msg(const wchar_t *msg, int silent) {
    if (!silent) MessageBoxW(NULL, msg, L"TailRemote Setup", MB_OK | MB_ICONERROR);
}

static void ensure_dirs(wchar_t *path) {
    for (wchar_t *p = path; *p; ++p) {
        if (*p == L'\\' || *p == L'/') {
            if (p > path && *(p - 1) == L':') continue;
            wchar_t saved = *p;
            *p = 0;
            CreateDirectoryW(path, NULL);
            *p = saved;
        }
    }
}

static void remove_tree(const wchar_t *dir) {
    DWORD dirAttr = GetFileAttributesW(dir);
    if (dirAttr == INVALID_FILE_ATTRIBUTES) return;
    if (dirAttr & FILE_ATTRIBUTE_REPARSE_POINT) {
        RemoveDirectoryW(dir);
        return;
    }
    HANDLE heap = GetProcessHeap();
    wchar_t *pattern = (wchar_t *)HeapAlloc(heap, 0, 1024 * sizeof(wchar_t));
    wchar_t *child = (wchar_t *)HeapAlloc(heap, 0, 1024 * sizeof(wchar_t));
    if (!pattern || !child) {
        if (pattern) HeapFree(heap, 0, pattern);
        if (child) HeapFree(heap, 0, child);
        return;
    }
    pattern[0] = 0;
    if (wcat_checked(pattern, 1024, dir) && wcat_checked(pattern, 1024, L"\\*")) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pattern, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.cFileName[0] == L'.' && fd.cFileName[1] == 0) ||
                    (fd.cFileName[0] == L'.' && fd.cFileName[1] == L'.' && fd.cFileName[2] == 0)) {
                    continue;
                }
                child[0] = 0;
                if (!wcat_checked(child, 1024, dir) || !wcat_checked(child, 1024, L"\\") ||
                    !wcat_checked(child, 1024, fd.cFileName)) {
                    continue;
                }
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                        RemoveDirectoryW(child);
                    } else {
                        remove_tree(child);
                    }
                } else {
                    SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                    DeleteFileW(child);
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    HeapFree(heap, 0, child);
    HeapFree(heap, 0, pattern);
    SetFileAttributesW(dir, FILE_ATTRIBUTE_NORMAL);
    RemoveDirectoryW(dir);
}

static int parse_tar_num(const uint8_t *field, size_t len, uint64_t *out) {
    if (len > 0 && (field[0] & 0x80)) {
        if (field[0] & 0x40) return 0; /* negative base-256 invalid */
        uint64_t v = (uint64_t)(field[0] & 0x7F);
        for (size_t i = 1; i < len; ++i) {
            if (v > (UINT64_MAX >> 8)) return 0;
            v = (v << 8) | field[i];
        }
        *out = v;
        return 1;
    }
    uint64_t v = 0;
    size_t i = 0;
    while (i < len && (field[i] == ' ' || field[i] == 0)) ++i;
    for (; i < len; ++i) {
        uint8_t c = field[i];
        if (c == ' ' || c == 0) break;
        if (c < '0' || c > '7') return 0;
        if (v > (UINT64_MAX >> 3)) return 0;
        v = (v << 3) | (uint64_t)(c - '0');
    }
    *out = v;
    return 1;
}

static int is_reserved_dos_name(const wchar_t *seg, int len) {
    int baseLen = len;
    for (int i = 0; i < len; ++i) {
        if (seg[i] == L'.') {
            baseLen = i;
            break;
        }
    }
    if (baseLen < 3 || baseLen > 4) return 0;
    wchar_t up[4];
    for (int i = 0; i < baseLen; ++i) {
        wchar_t c = seg[i];
        up[i] = (c >= L'a' && c <= L'z') ? (wchar_t)(c - L'a' + L'A') : c;
    }
    if (baseLen == 3) {
        if ((up[0] == L'C' && up[1] == L'O' && up[2] == L'N') ||
            (up[0] == L'P' && up[1] == L'R' && up[2] == L'N') ||
            (up[0] == L'A' && up[1] == L'U' && up[2] == L'X') ||
            (up[0] == L'N' && up[1] == L'U' && up[2] == L'L')) {
            return 1;
        }
    } else if (baseLen == 4 && up[3] >= L'1' && up[3] <= L'9') {
        if ((up[0] == L'C' && up[1] == L'O' && up[2] == L'M') ||
            (up[0] == L'L' && up[1] == L'P' && up[2] == L'T')) {
            return 1;
        }
    }
    return 0;
}

static int sanitize_rel_utf8(const char *raw, size_t rawLen, wchar_t *out, size_t outCap) {
    if (!raw || rawLen == 0) return 0;
    /* Reject embedded NUL bytes and leading absolute slashes */
    if (raw[0] == '/' || raw[0] == '\\') return 0;
    for (size_t k = 0; k < rawLen; ++k) {
        if (raw[k] == 0) return 0;
    }
    static wchar_t wide[512];
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, (int)rawLen, wide, 511);
    if (wn <= 0 || wn >= 511) return 0;
    wide[wn] = 0;

    size_t dst = 0;
    int i = 0;
    while (i < wn) {
        while (i < wn && (wide[i] == L'/' || wide[i] == L'\\')) ++i;
        if (i >= wn) break;
        int start = i;
        while (i < wn && wide[i] != L'/' && wide[i] != L'\\') {
            wchar_t c = wide[i];
            if (c == 0 || c < 0x20 || c == L':' || c == L'<' || c == L'>' ||
                c == L'"' || c == L'|' || c == L'?' || c == L'*') {
                return 0;
            }
            ++i;
        }
        int segLen = i - start;
        if (segLen == 1 && wide[start] == L'.') continue;
        if (segLen == 2 && wide[start] == L'.' && wide[start + 1] == L'.') return 0;
        /* Windows strips trailing dots/spaces, creating alias paths */
        if (wide[start + segLen - 1] == L'.' || wide[start + segLen - 1] == L' ') return 0;
        if (is_reserved_dos_name(wide + start, segLen)) return 0;
        if (dst > 0) {
            if (dst + 1 >= outCap) return 0;
            out[dst++] = L'\\';
        }
        if (dst + (size_t)segLen >= outCap) return 0;
        for (int k = 0; k < segLen; ++k) out[dst++] = wide[start + k];
    }
    out[dst] = 0;
    return dst > 0 ? 1 : 0;
}

static int extract_tar(const uint8_t *data, size_t size, const wchar_t *stageDir) {
    size_t off = 0;
    static char paxPath[512];
    size_t paxPathLen = 0;
    int hasPaxSize = 0;
    uint64_t paxSize = 0;
    static char gnuName[512];
    size_t gnuNameLen = 0;
    static char rawPath[512];
    static wchar_t rel[512];
    static wchar_t fullPath[1024];

    while (off + 512 <= size) {
        const uint8_t *hdr = data + off;
        int allZero = 1;
        for (int i = 0; i < 512; ++i) {
            if (hdr[i] != 0) { allZero = 0; break; }
        }
        if (allZero) break;

        uint64_t entryLen = 0;
        if (!parse_tar_num(hdr + 124, 12, &entryLen)) return 0;
        char type = (char)hdr[156];
        size_t dataOff = off + 512;
        if (entryLen > UINT64_MAX - 511u) return 0;
        uint64_t padded = (entryLen + 511u) & ~(uint64_t)511u;
        if (entryLen > size || dataOff > size - (size_t)entryLen || padded > size - dataOff) return 0;
        size_t nextOff = dataOff + (size_t)padded;

        if (type == 'L') {
            size_t n = (size_t)entryLen;
            while (n > 0 && data[dataOff + n - 1] == 0) --n;
            if (n == 0 || n >= sizeof(gnuName)) return 0;
            memcpy(gnuName, data + dataOff, n);
            gnuName[n] = 0;
            gnuNameLen = n;
            off = nextOff;
            continue;
        }
        if (type == 'x') {
            size_t p = 0;
            while (p < (size_t)entryLen) {
                uint64_t recLen = 0;
                size_t numStart = p;
                size_t rem = (size_t)entryLen - numStart;
                while (p < (size_t)entryLen && data[dataOff + p] >= '0' && data[dataOff + p] <= '9') {
                    uint64_t d = (uint64_t)(data[dataOff + p] - '0');
                    if (recLen > (rem - d) / 10u) return 0;
                    recLen = recLen * 10u + d;
                    ++p;
                }
                if (p == numStart || p >= (size_t)entryLen || data[dataOff + p] != ' ') return 0;
                if (recLen < (uint64_t)(p - numStart) + 2u || recLen > (uint64_t)rem) return 0;
                if (data[dataOff + numStart + (size_t)recLen - 1] != '\n') return 0;
                ++p; /* skip space */
                size_t kvEnd = numStart + (size_t)recLen - 1; /* exclude '\n' */
                size_t eq = p;
                while (eq < kvEnd && data[dataOff + eq] != '=') ++eq;
                if (eq < kvEnd) {
                    size_t klen = eq - p;
                    size_t vlen = kvEnd - (eq + 1);
                    const char *k = (const char *)(data + dataOff + p);
                    const char *v = (const char *)(data + dataOff + eq + 1);
                    if (klen == 4 && k[0] == 'p' && k[1] == 'a' && k[2] == 't' && k[3] == 'h') {
                        if (vlen == 0 || vlen >= sizeof(paxPath)) return 0;
                        memcpy(paxPath, v, vlen);
                        paxPath[vlen] = 0;
                        paxPathLen = vlen;
                    } else if (klen == 4 && k[0] == 's' && k[1] == 'i' && k[2] == 'z' && k[3] == 'e') {
                        if (vlen == 0) return 0;
                        uint64_t sz = 0;
                        for (size_t j = 0; j < vlen; ++j) {
                            if (v[j] < '0' || v[j] > '9') return 0;
                            uint64_t d = (uint64_t)(v[j] - '0');
                            if (sz > (UINT64_MAX - d) / 10u) return 0;
                            sz = sz * 10u + d;
                        }
                        paxSize = sz;
                        hasPaxSize = 1;
                    }
                }
                p = numStart + (size_t)recLen;
            }
            off = nextOff;
            continue;
        }
        if (type == 'g') {
            off = nextOff;
            continue;
        }
        /* Reject symlinks, hardlinks, devices, FIFOs */
        if (type != '0' && type != 0 && type != '5') return 0;

        if (hasPaxSize) {
            entryLen = paxSize;
            if (entryLen > UINT64_MAX - 511u) return 0;
            padded = (entryLen + 511u) & ~(uint64_t)511u;
            if (entryLen > size || dataOff > size - (size_t)entryLen || padded > size - dataOff) return 0;
            nextOff = dataOff + (size_t)padded;
        }

        size_t rawLen = 0;
        if (paxPathLen > 0) {
            memcpy(rawPath, paxPath, paxPathLen);
            rawLen = paxPathLen;
        } else if (gnuNameLen > 0) {
            memcpy(rawPath, gnuName, gnuNameLen);
            rawLen = gnuNameLen;
        } else {
            size_t prefLen = 0;
            while (prefLen < 155 && hdr[345 + prefLen] != 0) ++prefLen;
            size_t nameLen = 0;
            while (nameLen < 100 && hdr[nameLen] != 0) ++nameLen;
            if (prefLen > 0) {
                if (prefLen + 1 + nameLen >= sizeof(rawPath)) return 0;
                memcpy(rawPath, hdr + 345, prefLen);
                rawPath[prefLen] = '/';
                memcpy(rawPath + prefLen + 1, hdr, nameLen);
                rawLen = prefLen + 1 + nameLen;
            } else {
                memcpy(rawPath, hdr, nameLen);
                rawLen = nameLen;
            }
        }
        paxPathLen = 0;
        hasPaxSize = 0;
        gnuNameLen = 0;

        if (!sanitize_rel_utf8(rawPath, rawLen, rel, 512)) {
            return 0;
        }

        fullPath[0] = 0;
        if (!wcat_checked(fullPath, 1024, stageDir) || !wcat_checked(fullPath, 1024, L"\\") ||
            !wcat_checked(fullPath, 1024, rel)) {
            return 0;
        }

        if (type == '5') {
            ensure_dirs(fullPath);
            CreateDirectoryW(fullPath, NULL);
        } else {
            ensure_dirs(fullPath);
            HANDLE f = CreateFileW(fullPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (f == INVALID_HANDLE_VALUE) return 0;
            size_t writtenTotal = 0;
            while (writtenTotal < (size_t)entryLen) {
                size_t rem = (size_t)entryLen - writtenTotal;
                DWORD chunk = rem > (1024u * 1024u) ? (1024u * 1024u) : (DWORD)rem;
                DWORD written = 0;
                if (!WriteFile(f, data + dataOff + writtenTotal, chunk, &written, NULL) || written != chunk) {
                    CloseHandle(f);
                    return 0;
                }
                writtenTotal += written;
            }
            CloseHandle(f);
        }
        off = nextOff;
    }
    if (paxPathLen > 0 || hasPaxSize || gnuNameLen > 0) return 0;
    return 1;
}

void WINAPI wWinMainCRTStartup(void) {
    const wchar_t *fullCmd = GetCommandLineW();
    const wchar_t *extraArgs = skip_argv0(fullCmd);
    int silent = is_silent_cmdline(extraArgs);

    static wchar_t selfSetupExe[MAX_PATH];
    DWORD selfLen = GetModuleFileNameW(NULL, selfSetupExe, MAX_PATH);
    if (selfLen == 0 || selfLen >= MAX_PATH) {
        fail_msg(L"Could not resolve installer executable path.", silent);
        ExitProcess(1);
    }

    HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(PAYLOAD_RES_ID), RT_RCDATA);
    if (!res) {
        fail_msg(L"Installer payload missing (build via windows/release.ps1).", silent);
        ExitProcess(1);
    }
    HGLOBAL loaded = LoadResource(NULL, res);
    DWORD resSize = SizeofResource(NULL, res);
    const void *resData = loaded ? LockResource(loaded) : NULL;
    if (!resData || resSize == 0) {
        fail_msg(L"Could not load embedded installer payload.", silent);
        ExitProcess(1);
    }

    TrLzmaHeader hdr;
    if (!TrLzmaParseHeader((const uint8_t *)resData, resSize, &hdr)) {
        fail_msg(L"Corrupted installer payload.", silent);
        ExitProcess(1);
    }
    SIZE_T tarSize = (SIZE_T)hdr.uncompressedSize;
    uint8_t *tarBuf = (uint8_t *)VirtualAlloc(NULL, tarSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    void *probsBuf = VirtualAlloc(NULL, hdr.probsBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!tarBuf || !probsBuf) {
        if (tarBuf) VirtualFree(tarBuf, 0, MEM_RELEASE);
        if (probsBuf) VirtualFree(probsBuf, 0, MEM_RELEASE);
        fail_msg(L"Out of memory while extracting installer.", silent);
        ExitProcess(1);
    }
    int dOk = TrLzmaBcjDecode((const uint8_t *)resData, resSize, tarBuf, tarSize, probsBuf, hdr.probsBytes);
    VirtualFree(probsBuf, 0, MEM_RELEASE);
    if (!dOk) {
        VirtualFree(tarBuf, 0, MEM_RELEASE);
        fail_msg(L"Failed to decompress installer payload.", silent);
        ExitProcess(1);
    }
    SIZE_T actualSize = tarSize;

    static wchar_t tmpBase[MAX_PATH];
    DWORD tmpLen = GetTempPathW(MAX_PATH, tmpBase);
    if (tmpLen == 0 || tmpLen >= MAX_PATH - 64) {
        VirtualFree(tarBuf, 0, MEM_RELEASE);
        fail_msg(L"Could not locate temporary directory.", silent);
        ExitProcess(1);
    }

    static wchar_t stageDir[512];
    int createdDir = 0;
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    uint64_t nonce = ((uint64_t)GetCurrentProcessId() << 32) ^ (uint64_t)qpc.QuadPart ^ (uint64_t)GetTickCount64();
    for (uint64_t attempt = 0; attempt < 32; ++attempt) {
        stageDir[0] = 0;
        if (!wcat_checked(stageDir, 512, tmpBase) ||
            !wcat_checked(stageDir, 512, L"TailRemote-setup-")) {
            break;
        }
        wappend_u64(stageDir, 512, nonce + attempt * 0x9E3779B97F4A7C15ULL);
        if (CreateDirectoryW(stageDir, NULL)) {
            createdDir = 1;
            break;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    if (!createdDir) {
        VirtualFree(tarBuf, 0, MEM_RELEASE);
        fail_msg(L"Could not create temporary staging directory.", silent);
        ExitProcess(1);
    }

    int ok = extract_tar(tarBuf, actualSize, stageDir);
    VirtualFree(tarBuf, 0, MEM_RELEASE);
    if (!ok) {
        remove_tree(stageDir);
        fail_msg(L"Failed to extract installer files.", silent);
        ExitProcess(1);
    }

    static wchar_t payloadDir[640];
    payloadDir[0] = 0;
    wcat_checked(payloadDir, 640, stageDir);
    wcat_checked(payloadDir, 640, L"\\TailRemote");

    static wchar_t exePath[700];
    exePath[0] = 0;
    wcat_checked(exePath, 700, payloadDir);
    wcat_checked(exePath, 700, L"\\TailRemote.exe");

    if (GetFileAttributesW(exePath) == INVALID_FILE_ATTRIBUTES) {
        payloadDir[0] = 0;
        wcat_checked(payloadDir, 640, stageDir);
        exePath[0] = 0;
        wcat_checked(exePath, 700, payloadDir);
        wcat_checked(exePath, 700, L"\\TailRemote.exe");
    }

    size_t extraLen = extraArgs ? wlen(extraArgs) : 0;
    /* Worst-case quoting doubles every char plus overhead */
    size_t cmdCap = wlen(exePath) * 2 + wlen(selfSetupExe) * 2 + wlen(payloadDir) * 2 + extraLen + 128;
    HANDLE heap = GetProcessHeap();
    wchar_t *childCmd = (wchar_t *)HeapAlloc(heap, HEAP_ZERO_MEMORY, cmdCap * sizeof(wchar_t));
    if (!childCmd) {
        remove_tree(stageDir);
        fail_msg(L"Out of memory launching installer.", silent);
        ExitProcess(1);
    }

    int cmdOk = wcat_quoted(childCmd, cmdCap, exePath) &&
                wcat_checked(childCmd, cmdCap, L" --setup --from-bootstrap --setup-exe ") &&
                wcat_quoted(childCmd, cmdCap, selfSetupExe) &&
                wcat_checked(childCmd, cmdCap, L" --payload-dir ") &&
                wcat_quoted(childCmd, cmdCap, payloadDir);
    if (cmdOk && extraLen > 0) {
        cmdOk = wcat_checked(childCmd, cmdCap, L" ") && wcat_checked(childCmd, cmdCap, extraArgs);
    }

    DWORD exitCode = 1;
    if (!cmdOk) {
        fail_msg(L"Installer command line is too long.", silent);
    } else {
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof(si));
        memset(&pi, 0, sizeof(pi));
        si.cb = sizeof(si);
        if (CreateProcessW(exePath, childCmd, NULL, NULL, FALSE, 0, NULL, payloadDir, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            fail_msg(L"Could not launch TailRemote installer.", silent);
        }
    }

    HeapFree(heap, 0, childCmd);
    remove_tree(stageDir);
    ExitProcess(exitCode);
}

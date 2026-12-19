/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#pragma once
#include <windows.h>
#include "TransferPath.h"
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace tv {
class Transfer {
public:
    static constexpr size_t kMaxClipboardTextBytes = 2 * 1024 * 1024;
    static constexpr size_t kMaxInlineClipboardBytes = 64 * 1024;

    struct DownloadEntry {
        std::wstring path;
        std::string name;
    };

    struct UploadFile {
        HANDLE handle = INVALID_HANDLE_VALUE;
        std::wstring path;
        std::string relativePath;
    };

    // A fixture directory isolates uploads and supplies a known download without clipboard writes.
    explicit Transfer(const std::wstring& fixtureDirectory = {});
    void syncSequence();
    std::string clipboardText() const;
    bool setClipboardText(const std::string& text, std::string* err = nullptr);
    bool setClipboardHtml(const std::string& html, const std::string& text = {}, std::string* err = nullptr);
    bool setClipboardFiles(const std::vector<std::string>& filenames, std::string* err = nullptr);
    bool createUploadFile(const std::string& rawFilename, const std::string& destination,
                          UploadFile& out, std::string* err = nullptr,
                          const std::string& rawRelativePath = {},
                          const std::string& transferId = {},
                          int* httpStatus = nullptr) const;
    bool createUploadDirectory(const std::string& rawFilename, const std::string& destination,
                               UploadFile& out, std::string* err = nullptr,
                               const std::string& rawRelativePath = {},
                               const std::string& transferId = {},
                               int* httpStatus = nullptr) const;
    std::optional<DownloadEntry> lookupDownload(const std::string& token) const;
    std::optional<std::string> pollClipboard();

private:
    bool createUploadEntry(bool isDirectory, const std::string& rawFilename, const std::string& destination,
                           UploadFile& out, std::string* err,
                           const std::string& rawRelativePath,
                           const std::string& transferId,
                           int* httpStatus) const;

    std::wstring fixtureDirectory_;
    mutable std::mutex mutex_;
    mutable std::mutex dirReservationMutex_;
    mutable transfer_path::TopDirReservationTable dirReservations_;
    DWORD lastSeq_ = 0;
    std::vector<std::pair<std::string, DownloadEntry>> downloads_;
};
}

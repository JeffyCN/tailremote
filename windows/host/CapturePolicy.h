/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#pragma once

#include <cstdint>

namespace tv {

enum class DuplicationErrorKind {
    Transient,
    DeviceLost,
    Permanent,
};

inline constexpr uint64_t kSecureDesktopGraceMs = 2000;

inline DuplicationErrorKind classifyDuplicationError(long hr) {
    const uint32_t code = static_cast<uint32_t>(hr);
    switch (code) {
        case 0x887A0005u: // DXGI_ERROR_DEVICE_REMOVED
        case 0x887A0007u: // DXGI_ERROR_DEVICE_RESET
            return DuplicationErrorKind::DeviceLost;
        case 0x80070005u: // E_ACCESSDENIED
        case 0x887A0022u: // DXGI_ERROR_NOT_CURRENTLY_AVAILABLE
        case 0x887A0028u: // DXGI_ERROR_SESSION_DISCONNECTED
        case 0x887A0026u: // DXGI_ERROR_ACCESS_LOST
            return DuplicationErrorKind::Transient;
        default:
            return DuplicationErrorKind::Permanent;
    }
}

inline bool shouldUseDuplicateOutput1(bool hdr) {
    return hdr;
}

inline bool shouldRetryDuplicateOutputRefresh(long hr) {
    const uint32_t code = static_cast<uint32_t>(hr);
    return code == 0x80070057u // E_INVALIDARG
        || code == 0x887A0002u; // DXGI_ERROR_NOT_FOUND
}

inline uint64_t startDeadlineOnce(uint64_t currentDeadline, uint64_t nowMs, uint64_t windowMs) {
    return currentDeadline != 0 ? currentDeadline : (nowMs + windowMs);
}

inline bool shouldActivateSecureGdiFallback(DuplicationErrorKind kind, bool graceExpired,
                                            bool threadVerifiedOnSecureDesktop) {
    if (!threadVerifiedOnSecureDesktop) return false;
    return kind == DuplicationErrorKind::Permanent
        || (kind == DuplicationErrorKind::Transient && graceExpired);
}

inline bool shouldFallbackFromSecureTimeout(bool receivedFirstFrame, bool graceExpired,
                                            bool threadVerifiedOnSecureDesktop) {
    return !receivedFirstFrame && graceExpired && threadVerifiedOnSecureDesktop;
}

inline bool shouldRecreateForFallbackAdapter(bool isSecure, bool hasOutputOnCurrentAdapter,
                                             bool hasOutputOnOtherAdapter,
                                             bool alreadyUsingFallbackAdapter) {
    return isSecure && !hasOutputOnCurrentAdapter && hasOutputOnOtherAdapter && !alreadyUsingFallbackAdapter;
}

} // namespace tv

#include "../host/CapturePolicy.h"

#include <cstdio>
#include <cstdlib>

using namespace tv;

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void testClassifyDuplicationError() {
    // Device lost
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0005u)) == DuplicationErrorKind::DeviceLost);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0007u)) == DuplicationErrorKind::DeviceLost);

    // Transient desktop-switch errors
    CHECK(classifyDuplicationError(static_cast<long>(0x80070005u)) == DuplicationErrorKind::Transient);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0022u)) == DuplicationErrorKind::Transient);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0028u)) == DuplicationErrorKind::Transient);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0026u)) == DuplicationErrorKind::Transient);

    // Permanent errors
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0004u)) == DuplicationErrorKind::Permanent); // DXGI_ERROR_UNSUPPORTED
    CHECK(classifyDuplicationError(static_cast<long>(0x80070057u)) == DuplicationErrorKind::Permanent); // E_INVALIDARG
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0002u)) == DuplicationErrorKind::Permanent); // DXGI_ERROR_NOT_FOUND
    CHECK(classifyDuplicationError(static_cast<long>(0x80004005u)) == DuplicationErrorKind::Permanent); // E_FAIL
    CHECK(classifyDuplicationError(static_cast<long>(0x80004001u)) == DuplicationErrorKind::Permanent); // E_NOTIMPL
}

static void testDuplicateOutput1AndRefreshPolicy() {
    CHECK(!shouldUseDuplicateOutput1(false));
    CHECK(shouldUseDuplicateOutput1(true));

    CHECK(shouldRetryDuplicateOutputRefresh(static_cast<long>(0x80070057u))); // E_INVALIDARG
    CHECK(shouldRetryDuplicateOutputRefresh(static_cast<long>(0x887A0002u))); // DXGI_ERROR_NOT_FOUND
    CHECK(!shouldRetryDuplicateOutputRefresh(static_cast<long>(0x887A0004u))); // DXGI_ERROR_UNSUPPORTED
    CHECK(!shouldRetryDuplicateOutputRefresh(static_cast<long>(0x80070005u))); // E_ACCESSDENIED
}

static void testDeadlineSurvivesRetries() {
    const uint64_t d1 = startDeadlineOnce(0, 1000, kSecureDesktopGraceMs);
    CHECK(d1 == 3000);
    // Subsequent retries must preserve the original deadline rather than extending it.
    CHECK(startDeadlineOnce(d1, 2500, kSecureDesktopGraceMs) == 3000);
    CHECK(startDeadlineOnce(d1, 4000, kSecureDesktopGraceMs) == 3000);
}

static void testSecureGdiFallbackSecurityBoundaryAndGrace() {
    // Security gate: MUST NOT activate unless thread desktop attachment to secure desktop is verified.
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, false, false));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, true, false));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Transient, true, false));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::DeviceLost, true, true));

    // Verified secure desktop: Permanent activates immediately; Transient waits for grace expiry.
    CHECK(shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, false, true));
    CHECK(shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, true, true));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Transient, false, true));
    CHECK(shouldActivateSecureGdiFallback(DuplicationErrorKind::Transient, true, true));
}

static void testFirstFrameStarvationTimeoutPolicy() {
    // Before grace expiry -> stay on DXGI timeout.
    CHECK(!shouldFallbackFromSecureTimeout(false, false, true));
    // After grace expiry with unverified thread desktop -> MUST NOT fall back to GDI.
    CHECK(!shouldFallbackFromSecureTimeout(false, true, false));
    // After grace expiry with verified secure desktop and zero frames -> fall back to GDI.
    CHECK(shouldFallbackFromSecureTimeout(false, true, true));
    // After a valid frame was received -> ordinary idle timeouts must remain Timeout.
    CHECK(!shouldFallbackFromSecureTimeout(true, true, true));
}

static void testFallbackAdapterSingleShotGuard() {
    CHECK(shouldRecreateForFallbackAdapter(true, false, true, false));
    CHECK(!shouldRecreateForFallbackAdapter(true, false, true, true));   // already using fallback -> no loop
    CHECK(!shouldRecreateForFallbackAdapter(true, true, true, false));   // current adapter already has output
    CHECK(!shouldRecreateForFallbackAdapter(true, false, false, false)); // no other adapter has output
    CHECK(!shouldRecreateForFallbackAdapter(false, false, true, false)); // unlocked desktop
}

int main() {
    testClassifyDuplicationError();
    testDuplicateOutput1AndRefreshPolicy();
    testDeadlineSurvivesRetries();
    testSecureGdiFallbackSecurityBoundaryAndGrace();
    testFirstFrameStarvationTimeoutPolicy();
    testFallbackAdapterSingleShotGuard();
    std::printf("PASS test_capture_policy (%d checks)\n", g_checks);
    return 0;
}

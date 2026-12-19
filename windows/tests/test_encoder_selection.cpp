#include "../host/EncoderSelection.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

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

static void testCaptureGpuOneFrameBufferingStaysOnCaptureGpu() {
    // 60 fps: 1 frame of MFT pipeline buffering produces latencyP95Ms == 16.667 ms.
    // Previously `p95 < 1000.0 / 60` (16.667 < 16.667) was false, triggering cross-GPU fallback.
    EncoderMetrics capture60{};
    capture60.latencyP95Ms = 1000.0 / 60.0;
    capture60.avgFrameMs = 3.2;
    capture60.bufferedFramesP95 = 1.0;
    capture60.onCaptureGpu = true;

    CHECK(isEncoderHealthy(capture60, 60));
    CHECK(!shouldProbeFallbackGpus({capture60}, 60));

    // Even if a cross-GPU encoder has 0-frame buffering and lower synthetic latency,
    // a healthy capture-GPU encoder must win to avoid per-frame CPU Map(READ) + PCIe upload.
    EncoderMetrics crossGpu0Buf{};
    crossGpu0Buf.latencyP95Ms = 5.0;
    crossGpu0Buf.avgFrameMs = 5.0;
    crossGpu0Buf.bufferedFramesP95 = 0.0;
    crossGpu0Buf.onCaptureGpu = false;

    CHECK(encoderCandidateBetter(capture60, crossGpu0Buf, 60));
    CHECK(!encoderCandidateBetter(crossGpu0Buf, capture60, 60));
}

static void testHighRefreshRateOneFrameBuffering() {
    // 120 fps: 1-frame buffered capture GPU with 4ms per-frame encode time.
    EncoderMetrics capture120{};
    capture120.latencyP95Ms = 1000.0 / 120.0;
    capture120.avgFrameMs = 4.0;
    capture120.bufferedFramesP95 = 1.0;
    capture120.onCaptureGpu = true;

    CHECK(isEncoderHealthy(capture120, 120));
    CHECK(!shouldProbeFallbackGpus({capture120}, 120));
}

static void testFallbackTriggeredWhenCaptureGpuMissingOrUnhealthy() {
    // No hardware MFT on capture GPU -> probe fallback GPUs.
    CHECK(shouldProbeFallbackGpus({}, 60));

    // Capture GPU cannot sustain real-time (avgFrameMs >= 16.67ms) -> probe fallback GPUs.
    EncoderMetrics slowCapture{};
    slowCapture.latencyP95Ms = 24.0;
    slowCapture.avgFrameMs = 22.0;
    slowCapture.bufferedFramesP95 = 0.0;
    slowCapture.onCaptureGpu = true;
    CHECK(!isEncoderHealthy(slowCapture, 60));
    CHECK(shouldProbeFallbackGpus({slowCapture}, 60));

    // Capture GPU buffers 3 frames -> probe fallback GPUs.
    EncoderMetrics deepBufferCapture{};
    deepBufferCapture.latencyP95Ms = 50.0;
    deepBufferCapture.avgFrameMs = 3.0;
    deepBufferCapture.bufferedFramesP95 = 3.0;
    deepBufferCapture.onCaptureGpu = true;
    CHECK(!isEncoderHealthy(deepBufferCapture, 60));
    CHECK(shouldProbeFallbackGpus({deepBufferCapture}, 60));

    // A healthy cross-GPU encoder beats an unhealthy capture-GPU encoder.
    EncoderMetrics healthyCross{};
    healthyCross.latencyP95Ms = 6.0;
    healthyCross.avgFrameMs = 6.0;
    healthyCross.bufferedFramesP95 = 0.0;
    healthyCross.onCaptureGpu = false;
    CHECK(encoderCandidateBetter(healthyCross, slowCapture, 60));
    CHECK(encoderCandidateBetter(healthyCross, deepBufferCapture, 60));

    // If cross-GPU is also unhealthy, stay on capture GPU to avoid CPU readback overhead.
    EncoderMetrics slowCross{};
    slowCross.latencyP95Ms = 20.0;
    slowCross.avgFrameMs = 19.0;
    slowCross.bufferedFramesP95 = 0.0;
    slowCross.onCaptureGpu = false;
    CHECK(encoderCandidateBetter(slowCapture, slowCross, 60));
}

static void testSameTierPrefersLowerLatency() {
    EncoderMetrics zeroBuf{3.5, 3.5, 0.0, true};
    EncoderMetrics oneBuf{16.667, 2.5, 1.0, true};
    CHECK(encoderCandidateBetter(zeroBuf, oneBuf, 60));
    CHECK(!encoderCandidateBetter(oneBuf, zeroBuf, 60));

    std::vector<EncoderMetrics> list = {
        {20.0, 20.0, 0.0, false}, // tier 3
        oneBuf,                   // tier 0 (16.667ms)
        {5.0, 5.0, 0.0, false},   // tier 1
        {25.0, 22.0, 0.0, true},  // tier 2
        zeroBuf,                  // tier 0 (3.5ms)
    };
    std::sort(list.begin(), list.end(), [](const EncoderMetrics& a, const EncoderMetrics& b) {
        return encoderCandidateBetter(a, b, 60);
    });
    CHECK(list[0].onCaptureGpu && list[0].latencyP95Ms == 3.5);
    CHECK(list[1].onCaptureGpu && list[1].latencyP95Ms == 16.667);
    CHECK(!list[2].onCaptureGpu && list[2].latencyP95Ms == 5.0);
    CHECK(list[3].onCaptureGpu && list[3].latencyP95Ms == 25.0);
    CHECK(!list[4].onCaptureGpu && list[4].latencyP95Ms == 20.0);
}

static void testH264ProfileFromLevelId() {
    CHECK(h264ProfileFromLevelId("640034") == H264Profile::High);
    CHECK(h264ProfileFromLevelId("640028") == H264Profile::High);
    CHECK(h264ProfileFromLevelId("4d0032") == H264Profile::Main);
    CHECK(h264ProfileFromLevelId("4d001f") == H264Profile::Main);
    CHECK(h264ProfileFromLevelId("4d401f") == H264Profile::Main);
    CHECK(h264ProfileFromLevelId("4D002A") == H264Profile::Main);
    CHECK(h264ProfileFromLevelId("4d801f") == H264Profile::Baseline);
    CHECK(h264ProfileFromLevelId("4dc01f") == H264Profile::Baseline);
    CHECK(h264ProfileFromLevelId("42e01f") == H264Profile::Baseline);
    CHECK(h264ProfileFromLevelId("42001f") == H264Profile::Baseline);
    CHECK(h264ProfileFromLevelId("") == H264Profile::Baseline);
    CHECK(h264ProfileFromLevelId("4d") == H264Profile::Baseline);
    CHECK(h264ProfileFromLevelId("xx0032") == H264Profile::Baseline);
}

int main() {
    testCaptureGpuOneFrameBufferingStaysOnCaptureGpu();
    testHighRefreshRateOneFrameBuffering();
    testFallbackTriggeredWhenCaptureGpuMissingOrUnhealthy();
    testSameTierPrefersLowerLatency();
    testH264ProfileFromLevelId();
    std::printf("PASS test_encoder_selection (%d checks)\n", g_checks);
    return 0;
}

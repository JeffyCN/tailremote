#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

struct Float3 {
    float r;
    float g;
    float b;
};

float saturate(float x) {
    return std::clamp(x, 0.0f, 1.0f);
}

float linearToSrgbChannel(float c) {
    c = saturate(c);
    if (c < 0.0031308f) return 12.92f * c;
    return 1.055f * std::pow(std::max(c, 0.0031308f), 1.0f / 2.4f) - 0.055f;
}

Float3 linearToSrgb(Float3 c) {
    return {linearToSrgbChannel(c.r), linearToSrgbChannel(c.g), linearToSrgbChannel(c.b)};
}

float srgbToLinearChannel(float s) {
    s = saturate(s);
    if (s <= 0.04045f) return s / 12.92f;
    return std::pow((s + 0.055f) / 1.055f, 2.4f);
}

float pqToLinearNitsChannel(float pq) {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    const float np = std::pow(saturate(pq), 1.0f / m2);
    const float num = std::max(np - c1, 0.0f);
    const float den = std::max(c2 - c3 * np, 1e-6f);
    return std::pow(num / den, 1.0f / m1) * 10000.0f;
}

float linearNitsToPqChannel(float nits) {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    const float y = saturate(nits / 10000.0f);
    const float ym1 = std::pow(y, m1);
    return std::pow((c1 + c2 * ym1) / (1.0f + c3 * ym1), m2);
}

// Mirrors toSrgb() in windows/host/Desktop.cpp (kRgbToNv12Hlsl).
Float3 toLinearToneMapped(Float3 rgb, unsigned mode, float sdrWhiteScale) {
    const float white = std::max(sdrWhiteScale, 1.0f);
    if (mode == 1u) {
        rgb = {
            std::max(rgb.r, 0.0f) / white,
            std::max(rgb.g, 0.0f) / white,
            std::max(rgb.b, 0.0f) / white,
        };
    } else if (mode == 2u) {
        const Float3 nits2020 = {
            pqToLinearNitsChannel(rgb.r),
            pqToLinearNitsChannel(rgb.g),
            pqToLinearNitsChannel(rgb.b),
        };
        const Float3 nits709 = {
            nits2020.r * 1.6604910f + nits2020.g * -0.5876411f + nits2020.b * -0.0728499f,
            nits2020.r * -0.1245505f + nits2020.g * 1.1328999f + nits2020.b * -0.0083494f,
            nits2020.r * -0.0181508f + nits2020.g * -0.1005789f + nits2020.b * 1.1187297f,
        };
        const float denom = white * 80.0f;
        rgb = {
            std::max(nits709.r, 0.0f) / denom,
            std::max(nits709.g, 0.0f) / denom,
            std::max(nits709.b, 0.0f) / denom,
        };
    }
    const float peak = std::max(rgb.r, std::max(rgb.g, rgb.b));
    if (peak > 1.0f) {
        rgb.r /= peak;
        rgb.g /= peak;
        rgb.b /= peak;
    }
    return rgb;
}

Float3 toSrgb(Float3 rgb, unsigned mode, float sdrWhiteScale) {
    if (mode == 0u) return rgb;
    return linearToSrgb(toLinearToneMapped(rgb, mode, sdrWhiteScale));
}

int toByte(float v) {
    return static_cast<int>(std::lround(saturate(v) * 255.0f));
}

bool isFinite3(Float3 v) {
    return std::isfinite(v.r) && std::isfinite(v.g) && std::isfinite(v.b);
}

void testScRgbSdrWhiteLevels() {
    for (float scale : {1.0f, 3.0f, 6.0f}) { // 80, 240, 480 nits
        const Float3 out = toSrgb({scale, scale, scale}, 1u, scale);
        CHECK(isFinite3(out));
        CHECK(std::fabs(out.r - 1.0f) < 1e-5f);
        CHECK(std::fabs(out.g - 1.0f) < 1e-5f);
        CHECK(std::fabs(out.b - 1.0f) < 1e-5f);
        CHECK(toByte(out.r) == 255 && toByte(out.g) == 255 && toByte(out.b) == 255);
    }
}

void testScRgbMidGray() {
    const float linGray = srgbToLinearChannel(128.0f / 255.0f); // ~0.21586
    CHECK(std::fabs(linGray - 0.21586f) < 1e-4f);
    for (float scale : {1.0f, 3.0f, 6.0f}) {
        const Float3 out = toSrgb({linGray * scale, linGray * scale, linGray * scale}, 1u, scale);
        CHECK(isFinite3(out));
        CHECK(std::abs(toByte(out.r) - 128) <= 1);
        CHECK(std::abs(toByte(out.g) - 128) <= 1);
        CHECK(std::abs(toByte(out.b) - 128) <= 1);
    }
}

void testScRgbPurePrimaries() {
    for (float scale : {1.0f, 3.0f, 6.0f}) {
        const Float3 r = toSrgb({scale, 0.0f, 0.0f}, 1u, scale);
        const Float3 g = toSrgb({0.0f, scale, 0.0f}, 1u, scale);
        const Float3 b = toSrgb({0.0f, 0.0f, scale}, 1u, scale);
        CHECK(toByte(r.r) == 255 && toByte(r.g) == 0 && toByte(r.b) == 0);
        CHECK(toByte(g.r) == 0 && toByte(g.g) == 255 && toByte(g.b) == 0);
        CHECK(toByte(b.r) == 0 && toByte(b.g) == 0 && toByte(b.b) == 255);
    }
}

void testScRgbHdrHighlightPreservesHue() {
    // 1000 nits orange in scRGB (1.0 == 80 nits => 12.5, 6.25, 0.0)
    for (float scale : {1.0f, 3.0f}) {
        const Float3 lin = toLinearToneMapped({12.5f, 6.25f, 0.0f}, 1u, scale);
        CHECK(isFinite3(lin));
        CHECK(std::fabs(lin.r - 1.0f) < 1e-5f);
        CHECK(std::fabs(lin.g - 0.5f) < 1e-5f);
        CHECK(std::fabs(lin.b) < 1e-5f);
        CHECK(std::fabs((lin.r / lin.g) - 2.0f) < 1e-5f);

        const Float3 srgb = toSrgb({12.5f, 6.25f, 0.0f}, 1u, scale);
        CHECK(isFinite3(srgb));
        CHECK(toByte(srgb.r) == 255);
        CHECK(srgb.g > 0.7f && srgb.g < 0.75f); // linear 0.5 -> sRGB ~0.7354
        CHECK(toByte(srgb.b) == 0);
    }

    // Out-of-gamut negative scRGB values must clamp cleanly without NaN/Inf.
    const Float3 neg = toSrgb({-0.5f, 0.25f, -10.0f}, 1u, 1.0f);
    CHECK(isFinite3(neg));
    CHECK(neg.r == 0.0f && neg.g > 0.0f && neg.b == 0.0f);
}

void testPqBt2020SdrWhiteAndHighlight() {
    // 240 nits SDR white encoded in ST.2084 PQ with sdrWhiteScale = 3.0 (240 / 80).
    const float pq240 = linearNitsToPqChannel(240.0f);
    const Float3 white240 = toSrgb({pq240, pq240, pq240}, 2u, 3.0f);
    CHECK(isFinite3(white240));
    CHECK(std::fabs(white240.r - 1.0f) < 0.01f);
    CHECK(std::fabs(white240.g - 1.0f) < 0.01f);
    CHECK(std::fabs(white240.b - 1.0f) < 0.01f);

    // 80 nits SDR white encoded in ST.2084 PQ with sdrWhiteScale = 1.0.
    const float pq80 = linearNitsToPqChannel(80.0f);
    const Float3 white80 = toSrgb({pq80, pq80, pq80}, 2u, 1.0f);
    CHECK(isFinite3(white80));
    CHECK(std::fabs(white80.r - 1.0f) < 0.01f);
    CHECK(std::fabs(white80.g - 1.0f) < 0.01f);
    CHECK(std::fabs(white80.b - 1.0f) < 0.01f);

    // Black (0.0) in PQ maps to exact black without NaN.
    const Float3 black = toSrgb({0.0f, 0.0f, 0.0f}, 2u, 3.0f);
    CHECK(isFinite3(black));
    CHECK(black.r == 0.0f && black.g == 0.0f && black.b == 0.0f);

    // 1000 nits orange highlight in PQ BT.2020 compresses cleanly into [0, 1].
    const Float3 pqOrange = {
        linearNitsToPqChannel(1000.0f),
        linearNitsToPqChannel(500.0f),
        0.0f,
    };
    const Float3 out = toSrgb(pqOrange, 2u, 3.0f);
    CHECK(isFinite3(out));
    CHECK(out.r >= 0.0f && out.r <= 1.0f);
    CHECK(out.g >= 0.0f && out.g <= 1.0f);
    CHECK(out.b >= 0.0f && out.b <= 1.0f);
    CHECK(toByte(out.r) == 255);
}

} // namespace

int main() {
    testScRgbSdrWhiteLevels();
    testScRgbMidGray();
    testScRgbPurePrimaries();
    testScRgbHdrHighlightPreservesHue();
    testPqBt2020SdrWhiteAndHighlight();
    std::printf("PASS test_hdr_tonemap (%d checks)\n", g_checks);
    return 0;
}

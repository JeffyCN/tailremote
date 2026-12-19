#include "RtcMedia.h"
#include <roapi.h>
#include <algorithm>
#include <chrono>
#include <vector>

namespace tv {

VideoPipeline::VideoPipeline(Display display,
                             std::shared_ptr<StreamStats> stats,
                             VideoCodec codec,
                             H264Profile h264Profile,
                             int initialBitrate,
                             PacketCallback onPacket,
                             std::function<void(RECT)> onBoundsChanged,
                             std::function<void()> onFatalStop,
                             std::function<void(bool)> onCursorEmbedded,
                             std::function<void(const char*)> onCursorShape)
    : targetBitrate_(std::max(300000, initialBitrate)) {
    worker_ = std::jthread([this, display, stats = std::move(stats), codec, h264Profile,
                            onPacket = std::move(onPacket),
                            onBoundsChanged = std::move(onBoundsChanged),
                            onFatalStop = std::move(onFatalStop),
                            onCursorEmbedded = std::move(onCursorEmbedded),
                            onCursorShape = std::move(onCursorShape)](std::stop_token stop) {
        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
        auto init = RoInitialize(RO_INIT_MULTITHREADED);
        Display currentDisplay = display;
        int consecutiveErrors = 0;
        bool lastCursorEmbedded = false;
        const char* lastCursorShape = "default";
        constexpr int kMaxConsecutiveErrors = 15;
        const auto epoch = std::chrono::steady_clock::now();

        auto refreshDisplay = [&]() -> bool {
            if (currentDisplay.window) return true;
            for (const auto& d : displays()) {
                if (d.id == currentDisplay.id) {
                    const bool boundsChanged =
                        d.bounds.left != currentDisplay.bounds.left || d.bounds.top != currentDisplay.bounds.top ||
                        d.bounds.right != currentDisplay.bounds.right || d.bounds.bottom != currentDisplay.bounds.bottom;
                    currentDisplay = d;
                    if (boundsChanged && onBoundsChanged) onBoundsChanged(d.bounds);
                    return true;
                }
            }
            return false;
        };

        struct ExitNotifier {
            VideoPipeline* self;
            ~ExitNotifier() {
                {
                    std::lock_guard lk(self->switchMutex_);
                    self->workerExited_ = true;
                }
                self->switchCv_.notify_all();
            }
        } exitNotifier{this};

        while (!stop.stop_requested()) {
            bool recreateRequested = false;
            bool switchRequested = false;
            std::optional<Display> pendingSwitch;
            uint64_t pendingSeq = 0;
            {
                std::lock_guard lk(switchMutex_);
                if (pendingDisplay_) {
                    pendingSwitch = std::move(pendingDisplay_);
                    pendingDisplay_.reset();
                    pendingSeq = switchSeq_;
                }
            }

            std::string iterErr;
            bool iterFailed = false;
            {
                std::unique_ptr<Desktop> desktop;
                std::unique_ptr<Encoder> encoder;
                std::string implementation;
                std::vector<std::string> failed;
                int openedFps = 0;
                int appliedBitrate = 0;

                if (pendingSwitch) {
                    const int initFps = std::max(1, stats->captureFps.load(std::memory_order_relaxed));
                    const int initRate = std::max(300000, targetBitrate_.load(std::memory_order_relaxed));
                    std::string switchErr;
                    desktop = Desktop::create(*pendingSwitch, &switchErr);
                    if (desktop) {
                        encoder = selectEncoder(desktop->texture(), pendingSwitch->vendor, codec,
                                                initFps, initRate, implementation, failed, &switchErr, h264Profile);
                    }
                    if (!desktop || !encoder) {
                        {
                            std::lock_guard lock(stats->mutex);
                            stats->error = switchErr.empty() ? "Failed to open target display" : switchErr;
                        }
                        {
                            std::lock_guard lk(switchMutex_);
                            completedSeq_ = pendingSeq;
                            switchOk_ = false;
                        }
                        switchCv_.notify_all();
                        continue;
                    }
                    openedFps = initFps;
                    appliedBitrate = initRate;
                    {
                        std::lock_guard lk(switchMutex_);
                        if (cancelledSeq_ >= pendingSeq) {
                            encoder.reset();
                            desktop.reset();
                            continue;
                        }
                        currentDisplay = std::move(*pendingSwitch);
                        consecutiveErrors = 0;
                        stats->forceKeyFrame.store(true, std::memory_order_release);
                        completedSeq_ = pendingSeq;
                        switchOk_ = true;
                    }
                    {
                        std::lock_guard lock(stats->mutex);
                        stats->backend = implementation;
                        stats->width = desktop->width();
                        stats->height = desktop->height();
                        stats->targetBitrate = appliedBitrate;
                        stats->error.clear();
                    }
                    if (onBoundsChanged) onBoundsChanged(currentDisplay.bounds);
                    switchCv_.notify_all();
                } else {
                    desktop = Desktop::create(currentDisplay, &iterErr);
                    if (!desktop) {
                        iterFailed = true;
                    }
                }

                if (!iterFailed) {
                    const char* lastCaptureMode = desktop->captureMode();
                    {
                        std::lock_guard lock(stats->mutex);
                        stats->capture = lastCaptureMode;
                        stats->colorConvert = desktop->colorConvertMode();
                    }

                    bool valid = false;
                    int settleRemaining = 0;
                    auto lastSent = std::chrono::steady_clock::time_point{};
                    auto next = std::chrono::steady_clock::now();
                    auto stillInterval = [&]() -> std::chrono::milliseconds {
                        static constexpr int kSettleIntervalsMs[6] = {35, 50, 70, 95, 120, 150};
                        if (settleRemaining > 0) {
                            const int idx = std::clamp(6 - settleRemaining, 0, 5);
                            return std::chrono::milliseconds(kSettleIntervalsMs[idx]);
                        }
                        return std::chrono::milliseconds(250);
                    };

                    while (!stop.stop_requested()) {
                        {
                            std::lock_guard lk(switchMutex_);
                            if (pendingDisplay_) {
                                switchRequested = true;
                                break;
                            }
                        }
                        const int fps = std::max(1, stats->captureFps.load(std::memory_order_relaxed));
                        const bool kfPending = stats->forceKeyFrame.load(std::memory_order_relaxed);
                        const auto beforeCapture = std::chrono::steady_clock::now();
                        const auto frameInterval = std::chrono::microseconds(1000000 / fps);
                        unsigned waitMs = 100;
                        if (valid) {
                            if (kfPending || beforeCapture - lastSent >= stillInterval()) {
                                waitMs = 0;
                            } else {
                                const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(next - beforeCapture).count();
                                const auto capMs = std::clamp<long long>(frameInterval.count() / 1000, 1, 16);
                                waitMs = static_cast<unsigned>(std::clamp<long long>(remMs > 0 ? remMs : capMs, 1, 16));
                            }
                        }
                        auto res = desktop->captureFrame(waitMs, stats->showCursor.load(std::memory_order_relaxed), &iterErr);
                        const auto now = std::chrono::steady_clock::now();
                        const char* captureMode = desktop->captureMode();
                        if (captureMode != lastCaptureMode) {
                            lastCaptureMode = captureMode;
                            std::lock_guard lock(stats->mutex);
                            stats->capture = captureMode;
                        }
                        const bool embedded = desktop->cursorEmbedded();
                        if (embedded != lastCursorEmbedded) {
                            lastCursorEmbedded = embedded;
                            if (onCursorEmbedded) onCursorEmbedded(embedded);
                        }
                        const char* shape = desktop->cursorShape();
                        if (shape != lastCursorShape) {
                            lastCursorShape = shape;
                            if (onCursorShape) onCursorShape(shape);
                        }
                        if (res == CaptureResult::Error) {
                            iterFailed = true;
                            break;
                        }
                        if (res == CaptureResult::Recreate) {
                            recreateRequested = true;
                            break;
                        }
                        const bool changed = (res == CaptureResult::Frame);
                        if (changed) {
                            consecutiveErrors = 0;
                            settleRemaining = 6;
                        }
                        valid |= changed;

                        bool encoded = false;
                        // Resend a still frame on a fast post-motion settle burst, then every 250 ms.
                        if (valid && (changed || kfPending || now - lastSent >= stillInterval())) {
                            const int rate = std::max(300000, targetBitrate_.load(std::memory_order_relaxed));
                            bool key = stats->forceKeyFrame.exchange(false, std::memory_order_acq_rel);
                            if (encoder && openedFps != fps) {
                                encoder.reset();
                                failed.clear();
                            }
                            auto encStart = std::chrono::steady_clock::now();
                            std::string encErr;
                            bool encOk = true;
                            if (!encoder) {
                                encoder = selectEncoder(desktop->texture(), currentDisplay.vendor, codec,
                                                        fps, rate, implementation, failed, &encErr, h264Profile);
                                if (!encoder) {
                                    encOk = false;
                                } else {
                                    openedFps = fps;
                                    appliedBitrate = rate;
                                    key = true;
                                    std::lock_guard lock(stats->mutex);
                                    stats->backend = implementation;
                                    stats->width = desktop->width();
                                    stats->height = desktop->height();
                                    stats->targetBitrate = rate;
                                    stats->error.clear();
                                }
                            } else if (appliedBitrate != rate) {
                                encoder->setBitrate(rate);
                                appliedBitrate = rate;
                                std::lock_guard lock(stats->mutex);
                                stats->targetBitrate = rate;
                            }

                            if (encOk) {
                                const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(now - epoch).count();
                                const uint32_t rtpTs90k = static_cast<uint32_t>((static_cast<uint64_t>(elapsedUs) * 90ULL) / 1000ULL);
                                encOk = encoder->encode(desktop->texture(), rtpTs90k, key, [&](const EncodedPacket& p) {
                                    if (onPacket) onPacket(p, static_cast<uint32_t>(p.pts));
                                    std::lock_guard lock(stats->mutex);
                                    stats->targetBitrate = appliedBitrate;
                                    stats->frames++;
                                    stats->seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - encStart).count();
                                }, &encErr);
                            }

                            if (encOk) {
                                lastSent = now;
                                if (!changed && settleRemaining > 0) --settleRemaining;
                                encoded = true;
                            } else {
                                {
                                    std::lock_guard lock(stats->mutex);
                                    stats->error = encErr;
                                }
                                if (encoder) {
                                    failed.push_back(implementation);
                                    encoder.reset();
                                    stats->forceKeyFrame.store(true, std::memory_order_release);
                                } else {
                                    iterErr = encErr;
                                    iterFailed = true;
                                    break;
                                }
                            }
                        }

                        if (encoded) {
                            next = std::max(next + frameInterval, std::chrono::steady_clock::now());
                            std::unique_lock lk(switchMutex_);
                            switchCv_.wait_until(lk, next, [&] {
                                return stop.stop_requested() || pendingDisplay_.has_value();
                            });
                            if (pendingDisplay_) {
                                switchRequested = true;
                                break;
                            }
                        } else if (std::chrono::steady_clock::now() - beforeCapture < std::chrono::milliseconds(1)) {
                            next = std::chrono::steady_clock::now() + std::min(frameInterval, std::chrono::microseconds(16000));
                            std::unique_lock lk(switchMutex_);
                            switchCv_.wait_until(lk, next, [&] {
                                return stop.stop_requested() || pendingDisplay_.has_value();
                            });
                            if (pendingDisplay_) {
                                switchRequested = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (iterFailed) {
                ++consecutiveErrors;
                std::lock_guard lock(stats->mutex);
                stats->error = iterErr.empty() ? "Windows capture failed" : iterErr;
            }
            if (stop.stop_requested()) break;
            if (switchRequested) {
                consecutiveErrors = 0;
                continue;
            }
            if (recreateRequested) {
                consecutiveErrors = 0;
                refreshDisplay();
                continue;
            }
            if (consecutiveErrors >= kMaxConsecutiveErrors) {
                if (onFatalStop) onFatalStop();
                break;
            }
            bool hasPending = false;
            {
                std::unique_lock lk(switchMutex_);
                switchCv_.wait_for(lk, std::chrono::milliseconds(150), [&] {
                    return stop.stop_requested() || pendingDisplay_.has_value();
                });
                hasPending = pendingDisplay_.has_value();
            }
            if (!hasPending) refreshDisplay();
        }
        if (SUCCEEDED(init)) RoUninitialize();
        SetThreadExecutionState(ES_CONTINUOUS);
    });
}

VideoPipeline::~VideoPipeline() {
    if (worker_.joinable()) {
        worker_.request_stop();
        {
            std::lock_guard lk(switchMutex_);
        }
        switchCv_.notify_all();
        worker_.join();
    }
}

void VideoPipeline::setTargetBitrate(int bps) {
    targetBitrate_.store(std::max(300000, bps), std::memory_order_relaxed);
}

bool VideoPipeline::switchDisplay(Display nextDisplay) {
    std::unique_lock lk(switchMutex_);
    if (workerExited_) return false;
    const uint64_t mySeq = ++switchSeq_;
    pendingDisplay_ = std::move(nextDisplay);
    switchCv_.notify_all();
    const bool done = switchCv_.wait_for(lk, std::chrono::seconds(5), [&] {
        return workerExited_ || completedSeq_ >= mySeq;
    });
    if (!done) {
        cancelledSeq_ = std::max(cancelledSeq_, mySeq);
        if (switchSeq_ == mySeq) pendingDisplay_.reset();
        return false;
    }
    if (workerExited_) return false;
    return completedSeq_ == mySeq && switchOk_;
}

} // namespace tv

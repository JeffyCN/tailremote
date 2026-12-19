#include "PanelState.h"

namespace panel_ui {

void invalidateControl(int id) {
    InvalidateRect(window, &controls[id].rect, FALSE);
}

static void showIfChanged(int id, bool show) {
    if (controls[id].visible != show) {
        controls[id].visible = show;
        invalidateControl(id);
    }
}

static void enableIfChanged(int id, bool enable) {
    if (controls[id].enabled != enable) {
        controls[id].enabled = enable;
        invalidateControl(id);
    }
}

RECT controlScreenRect(int id) {
    RECT r = controls[id].rect;
    MapWindowPoints(window, nullptr, reinterpret_cast<POINT *>(&r), 2);
    return r;
}

std::string utf8(const std::wstring &w) { return tv::i18n::toUtf8(w); }
std::wstring T(tv::i18n::Key k) { return tv::i18n::tr(model.language, k); }
void colors() { initThemeColors(); }
void readScale() { readTextScale(); }
RECT box(int x, int y, int w, int h) { return {px(x), px(y), px(x + w), px(y + h)}; }

void put(int id, int x, int y, int w, int h) {
    controls[id].rect = box(x, y, w, h);
}
void putScrollable(int id, int x, int y, int w, int h) {
    put(id, x, y, w, h);
    controls[id].scrollable = true;
    OffsetRect(&controls[id].rect, 0, -scrollY);
}
void set(int id, const std::wstring &s) {
    if (controls[id].text != s) {
        controls[id].text = s;
        invalidateControl(id);
    }
}

std::wstring getText(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0)
        return {};
    std::wstring s(len + 1, L'\0');
    GetWindowTextW(h, s.data(), len + 1);
    s.resize(wcslen(s.c_str()));
    return s;
}

ShareTab loadShareTab() {
    wchar_t buf[32]{};
    DWORD sz = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\TailRemote", L"ShareTab", RRF_RT_REG_SZ, nullptr, buf, &sz) ==
            ERROR_SUCCESS &&
        _wcsicmp(buf, L"direct") == 0)
        return ShareTab::Direct;
    return ShareTab::Tailscale;
}

void saveShareTab(ShareTab tab) {
    const wchar_t *val = tab == ShareTab::Direct ? L"direct" : L"tailscale";
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\TailRemote", L"ShareTab", REG_SZ, val,
                    DWORD((wcslen(val) + 1) * sizeof(wchar_t)));
}


bool isTailscaleHttpsRequired() {
    return model.url.empty() && model.networkError.find(L"login.tailscale.com/admin/dns") != std::wstring::npos;
}

bool isTailscaleUnexpectedError() {
    if (!model.url.empty() || model.networkError.empty() || isTailscaleHttpsRequired())
        return false;
    return model.networkError != L"Install Tailscale for Windows" &&
           model.networkError != L"Connect to Tailscale" &&
           model.networkError != L"Tailscale is reconnecting...";
}

float desiredCardHeight() {
    if (shareTab == ShareTab::Tailscale) {
        if (!model.url.empty())
            return 120.0f;
        return (isTailscaleHttpsRequired() || isTailscaleUnexpectedError()) ? 114.0f : 72.0f;
    }
    if (model.directEnabled)
        return model.directError.empty() ? 162.0f : 200.0f;
    return model.directError.empty() ? 72.0f : 114.0f;
}

void fitWindowHeight() {
    if (!window || IsIconic(window))
        return;
    RECT outer{}, client{};
    GetWindowRect(window, &outer);
    GetClientRect(window, &client);
    int curOuterH = outer.bottom - outer.top;
    int curOuterW = outer.right - outer.left;
    int curClientH = client.bottom - client.top;
    int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);

    MONITORINFO mi{sizeof mi};
    RECT work{0, 0, 1920, 1080};
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mi))
        work = mi.rcWork;
    int workH = std::max(1, int(work.bottom - work.top));
    int minClientPx = px(kMinH);
    int maxAutoPx = std::min(px(kMaxAutoH), std::max(minClientPx, workH - frameY - px(48)));

    int desiredClientDip = 82 + int(std::round(desiredCardHeight())) + 44 + devicesCardHeight() + 18 + kFooterH;
    int targetClientPx = std::clamp(px(desiredClientDip), minClientPx, maxAutoPx);
    if (userResized && targetClientPx < curClientH)
        return;

    int targetOuterPx = targetClientPx + frameY;
    int newTop = outer.top;
    if (newTop + targetOuterPx > work.bottom)
        newTop = std::max<int>(work.top, work.bottom - targetOuterPx);
    if (std::abs(targetOuterPx - curOuterH) < 2 && newTop == outer.top)
        return;
    UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | (newTop == outer.top ? SWP_NOMOVE : 0);
    SetWindowPos(window, nullptr, outer.left, newTop, curOuterW, targetOuterPx, flags);
}

void startCardAnimation() {
    if (targetCardH != desiredCardHeight()) {
        targetCardH = desiredCardHeight();
        fitWindowHeight();
        layout();
    }
    float targetT = model.directEnabled ? 1.0f : 0.0f;
    bool needAnim = std::fabs(tabAnim - (shareTab == ShareTab::Direct ? 1.f : 0.f)) >= 0.01f || std::fabs(targetCardH - currentCardH) >= 0.5f || std::fabs(targetT - toggleAnim) >= 0.01f;
    if (window && needAnim) {
        if (animQpcFreq.QuadPart == 0)
            QueryPerformanceFrequency(&animQpcFreq);
        QueryPerformanceCounter(&animLastQpc);
        SetTimer(window, 7, 8, nullptr);
    } else {
        currentCardH = targetCardH;
        toggleAnim = targetT;
        if (window)
            KillTimer(window, 7);
    }
}

bool compact() { return width < 448; }
int deviceTop() { return 82 + int(std::round(currentCardH)) + 44; }
int devicesCardHeight() {
    if (peers.empty())
        return 56;
    return int(peers.size()) * kRowH + 2;
}
int totalContentHeight() {
    // Content spans from y = kHeaderH to bottom of My Devices card + 16dip bottom padding.
    return (deviceTop() + devicesCardHeight() + 16) - kHeaderH;
}
int maxContentScroll() {
    int viewH = std::max(1, height - kHeaderH - kFooterH);
    return std::max(0, px(totalContentHeight()) - px(viewH));
}

void layoutDevices() {
    putScrollable(PeersTitle, 22, deviceTop() - 26, width - 44, 20);
    for (size_t i = 0; i < peers.size(); ++i)
        putScrollable(FirstPeer + int(i), 21, deviceTop() + 1 + int(i) * kRowH, width - 42, kRowH);
    putScrollable(EmptyLabel, 36, deviceTop() + 12, width - 72, 32);
}

void layout() {
    RECT r{};
    GetClientRect(window, &r);
    width = std::max(360, MulDiv(r.right, 9600, dpi * textScale));
    height = std::max(380, MulDiv(r.bottom, 9600, dpi * textScale));
    scrollY = std::clamp(scrollY, 0, maxContentScroll());

    // Fixed header: Left globe + status | Center segmented Tailscale/LAN tabs | Right minimize & close
    constexpr int kSegW = 178, kSegH = 26;
    constexpr int kLangX = 14, kLangW = 26, kLangGap = 4;
    int segX = (width - kSegW) / 2;
    int statusX = kLangX + kLangW + kLangGap;
    float stateTw = measureTextWidth(controls[StatusLabel].text, fmtSemiBold.Get()) / (float(dpi * textScale) / 9600.0f);
    int maxStateW = std::max(68, segX - statusX - 10);
    int statePillW = std::clamp(int(std::ceil(stateTw)) + 34, 68, std::min(compact() ? 104 : 124, maxStateW));
    put(LangMenu, kLangX, 12, kLangW, 25);
    put(StatusLabel, statusX, 12, statePillW, 25);
    put(TabTailscale, segX + 2, 13, 86, kSegH - 4);
    put(TabDirect, segX + 90, 13, 86, kSegH - 4);
    put(WinMinBtn, width - 82, 8, 36, 32);
    put(WinCloseBtn, width - 44, 8, 36, 32);

    // Scrollable middle content (Share This PC + My Devices)
    putScrollable(SectionLabel, 22, 54, width - 44, 20);

    // Tailscale card controls
    int cardTop = 82;
    int textWidth = width - ((!model.url.empty() && !compact()) ? 224 : 124);
    putScrollable(HostLabel, 88, cardTop + 14, textWidth, 21);
    putScrollable(HintLabel, 88, cardTop + 36, textWidth, 18);
    putScrollable(Copy, 36, cardTop + 69, 116, 34);
    putScrollable(QR, width - 122, cardTop + 17, 86, 86);
    {
        float scaleF = float(dpi * textScale) / 9600.0f;
        int consoleW = std::clamp(
            int(std::ceil(measureTextWidth(controls[TsOpenConsole].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
            std::max(116, width - 72));
        putScrollable(TsOpenConsole, 36, cardTop + 68, consoleW, 32);
        int tsAiW = std::clamp(
            int(std::ceil(measureTextWidth(controls[TsCopyAiBtn].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
            std::max(116, width - 72));
        putScrollable(TsCopyAiBtn, 36, cardTop + 68, tsAiW, 32);
    }

    // Direct Network inline card controls (top-right toggle pinned at cardTop + 22)
    float dirTitleW = std::min(float(width - 190), measureTextWidth(controls[DirectTitle].text, fmtHost.Get()) /
                                                       (float(dpi * textScale) / 9600.0f) + 6.0f);
    int dirTitleDip = std::max(40, int(std::ceil(dirTitleW)));
    const int dirErrShift = model.directError.empty() ? 0 : 38;
    putScrollable(DirectTitle, 36, cardTop + 14, dirTitleDip, 21);
    putScrollable(DirPortPill, 36 + dirTitleDip + 6, cardTop + 14, 58, 20);
    putScrollable(DirToggle, width - 36 - 38, cardTop + 22, 38, 22);
    putScrollable(DirectSubtitle, 36, cardTop + 37, width - 122, 18);
    {
        float scaleF = float(dpi * textScale) / 9600.0f;
        int dirAiW = std::clamp(
            int(std::ceil(measureTextWidth(controls[DirCopyAiBtn].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
            std::max(116, width - 72));
        putScrollable(DirCopyAiBtn, 36, cardTop + 68, dirAiW, 30);
    }
    putScrollable(DirAddrCombo, 36, cardTop + 73 + dirErrShift, std::min(220, width - 170), 28);
    putScrollable(NoInterface, 36, cardTop + 77 + dirErrShift, std::min(260, width - 160), 20);
    putScrollable(DirCopyBtn, 36, cardTop + 112 + dirErrShift, 116, 30);
    putScrollable(DirResetBtn, 160, cardTop + 112 + dirErrShift, 34, 30);
    putScrollable(DirQrBtn, width - 36 - 86, cardTop + 67 + dirErrShift, 86, 86);

    layoutDevices();

    // Fixed footer -- measure checkbox widths dynamically so CJK and English both sit right-aligned with crisp 16dip gap
    float scaleF = float(dpi * textScale) / 9600.0f;
    int loginW = std::clamp(int(std::ceil(measureTextWidth(controls[Login].text, fmtRegular.Get()) / scaleF)) + 26, 68, 150);
    int unlockW =
        std::clamp(int(std::ceil(measureTextWidth(controls[RemoteUnlock].text, fmtRegular.Get()) / scaleF)) + 26, 68, 150);
    int gap = 16;
    int loginX = width - 20 - loginW;
    int unlockX = loginX - gap - unlockW;
    const bool footerIconMode = dialogs.updateApplyBusy || model.updateState != "idle";
    int verW = footerIconMode
        ? 26
        : std::clamp(int(std::ceil(measureTextWidth(controls[FooterVersion].text, fmtMono ? fmtMono.Get() : fmtSmall.Get()) / scaleF)) + 16,
                     48, std::max(48, unlockX - 32));
    put(FooterVersion, 20, height - 35, verW, 24);
    put(RemoteUnlock, unlockX, height - 35, unlockW, 24);
    put(Login, loginX, height - 35, loginW, 24);

    for (int id : {RemoteUnlock, DirPortPill, DirResetBtn, FooterVersion}) {
        TOOLINFOW tool{sizeof tool};
        tool.hwnd = window;
        tool.uId = id;
        if (controls[id].visible) {
            tool.rect = controls[id].rect;
            if (controls[id].scrollable) {
                RECT middle{0, px(kHeaderH), r.right, px(height - kFooterH)};
                IntersectRect(&tool.rect, &controls[id].rect, &middle);
            }
        }
        SendMessageW(tooltipHwnd, TTM_NEWTOOLRECTW, 0, LPARAM(&tool));
    }
    InvalidateRect(window, nullptr, FALSE);
}

void fonts() {
    initThemeFonts();
}

void syncDirectControls() {
    static bool prevDirectErrorState = false;
    static bool prevDirectEnabled = false;
    const bool showDirect = (shareTab == ShareTab::Direct);
    const bool showExpanded = showDirect && model.directEnabled;

    set(DirectTitle, T(tv::i18n::Key::DirectCardTitle));
    set(DirPortPill, L":" + std::to_wstring(model.directPort));
    const bool hasDirectErr = !model.directError.empty();
    std::wstring sub = hasDirectErr        ? T(tv::i18n::Key::AiDirectFailed)
                     : model.directEnabled ? T(tv::i18n::Key::DirectSubtitleActive)
                                           : T(tv::i18n::Key::DirectSubtitleInactive);
    set(DirectSubtitle, sub);
    if (!dirAiCopied)
        set(DirCopyAiBtn, T(tv::i18n::Key::AiCopyBtn));
    if (hasDirectErr != prevDirectErrorState) {
        prevDirectErrorState = hasDirectErr;
        invalidateControl(DirectSubtitle);
        layout();
    }
    set(NoInterface, T(tv::i18n::Key::DirectStatusNoInterface));

    if (!model.directAddresses.empty()) {
        directAddrIndex = std::clamp(directAddrIndex, 0, int(model.directAddresses.size()) - 1);
        set(DirAddrCombo, model.directAddresses[directAddrIndex].label);
    } else {
        set(DirAddrCombo, L"");
    }

    auto share = model.directEnabled ? currentDirectShareUrl() : L"";
    if (directQrText != share) {
        directQrText = share;
        directQr.reset();
        if (!share.empty()) {
            directQr = QrCode::encodeText(utf8(share).c_str());
        }
        invalidateControl(DirQrBtn);
    }

    showIfChanged(DirectTitle, showDirect);
    showIfChanged(DirectSubtitle, showDirect);
    showIfChanged(DirToggle, showDirect);
    showIfChanged(DirCopyAiBtn, showDirect && hasDirectErr);
    showIfChanged(DirPortPill, showExpanded);
    showIfChanged(DirAddrCombo, showExpanded && !model.directAddresses.empty());
    showIfChanged(NoInterface, showExpanded && model.directAddresses.empty());
    showIfChanged(DirCopyBtn, showExpanded);
    showIfChanged(DirResetBtn, showExpanded);
    showIfChanged(DirQrBtn, showExpanded && directQr.has_value());

    enableIfChanged(DirToggle, model.reachable);
    enableIfChanged(DirCopyAiBtn, showDirect && hasDirectErr);
    enableIfChanged(DirPortPill, model.reachable);
    enableIfChanged(DirCopyBtn, showExpanded && !share.empty());
    enableIfChanged(DirResetBtn, showExpanded && model.reachable);
    enableIfChanged(DirQrBtn, showExpanded && directQr.has_value());

    if (model.directEnabled != prevDirectEnabled) {
        prevDirectEnabled = model.directEnabled;
        invalidateControl(DirToggle);
    }
}

void updateTooltipText(int target, const std::wstring &tipText) {
    if (!tooltipHwnd || !target)
        return;
    std::wstring copy = tipText;
    TOOLINFOW ti{sizeof ti};
    ti.hwnd = window;
    ti.uId = (UINT_PTR)target;
    ti.lpszText = copy.data();
    SendMessageW(tooltipHwnd, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
}

void applyLanguage() {
    appliedLanguage = model.language;
    if (!window)
        return;
    fonts();
    set(SectionLabel, T(tv::i18n::Key::SectionShareThisPc));
    set(Copy, T(tv::i18n::Key::BtnCopyLink));
    set(TsOpenConsole, T(tv::i18n::Key::TailscaleOpenConsole));
    set(TsCopyAiBtn, T(tsAiCopied ? tv::i18n::Key::AiCopiedBtn : tv::i18n::Key::AiCopyBtn));
    set(DirCopyAiBtn, T(dirAiCopied ? tv::i18n::Key::AiCopiedBtn : tv::i18n::Key::AiCopyBtn));
    set(DirCopyBtn, T(tv::i18n::Key::BtnCopyLink));
    set(PeersTitle, T(tv::i18n::Key::SectionMyDevices));
    set(RemoteUnlock, T(tv::i18n::Key::RemoteUnlockLabel));
    set(Login, T(tv::i18n::Key::LaunchAtLoginLabel));
    invalidateControl(LangMenu);
    updateTooltipText(RemoteUnlock, T(tv::i18n::Key::RemoteUnlockTooltip));
    updateTooltipText(DirPortPill, T(tv::i18n::Key::DirectPortTooltip));
    updateTooltipText(DirResetBtn, T(tv::i18n::Key::DirectRotateTooltip));
    updateTooltipText(FooterVersion, T(tv::i18n::Key::UpdateCheckMenu));
    syncDirectControls();
    if (peers.empty()) {
        set(EmptyLabel, T(stalePeers ? tv::i18n::Key::DevicesLoadFailed : tv::i18n::Key::DevicesEmpty));
    }
    layout();
}

void syncShareTabVisibility() {
    static bool initialized = false;
    static ShareTab prevTab = ShareTab::Tailscale;
    static bool prevTsActive = false;
    static bool prevDirActive = false;

    const bool showTs = (shareTab == ShareTab::Tailscale);
    const bool showTsConsole = showTs && isTailscaleHttpsRequired();
    const bool showTsAi = showTs && isTailscaleUnexpectedError();
    showIfChanged(HostLabel, showTs);
    showIfChanged(HintLabel, showTs);
    showIfChanged(Copy, showTs && !model.url.empty());
    showIfChanged(QR, showTs && !model.url.empty() && !compact() && qr.has_value());
    enableIfChanged(Copy, !model.url.empty());
    enableIfChanged(QR, !model.url.empty());
    showIfChanged(TsOpenConsole, showTsConsole);
    enableIfChanged(TsOpenConsole, showTsConsole);
    showIfChanged(TsCopyAiBtn, showTsAi);
    enableIfChanged(TsCopyAiBtn, showTsAi);
    if (!tsAiCopied)
        set(TsCopyAiBtn, T(tv::i18n::Key::AiCopyBtn));
    syncDirectControls();

    const bool tsActive = !model.url.empty() && model.networkError.empty();
    const bool dirActive = model.directEnabled && model.directError.empty();
    if (!initialized || shareTab != prevTab || tsActive != prevTsActive)
        invalidateControl(TabTailscale);
    if (!initialized || shareTab != prevTab || dirActive != prevDirActive)
        invalidateControl(TabDirect);
    initialized = true;
    prevTab = shareTab;
    prevTsActive = tsActive;
    prevDirActive = dirActive;
}

void apply(Snapshot next) {
    if (directToggleInFlight || desiredDirectEnabled.has_value()) {
        next.directEnabled = desiredDirectEnabled.value_or(model.directEnabled);
    }
    const bool langChanged = appliedLanguage != next.language;
    const bool urlChanged = model.url != next.url;
    const bool tsWentOffline = !model.url.empty() && next.url.empty();
    const bool tsCameOnline = model.url.empty() && !next.url.empty();
    if (urlChanged) {
        set(Copy, tv::i18n::tr(next.language, tv::i18n::Key::BtnCopyLink));
        qr.reset();
        if (!next.url.empty())
            qr = QrCode::encodeText(utf8(next.url).c_str());
        invalidateControl(QR);
    }
    const bool prevFooterIcon = dialogs.updateApplyBusy || model.updateState != "idle";
    const std::string prevUpdateState = model.updateState;
    const double prevUpdateProgress = model.updateProgress;
    if (next.reachable) {
        // Host is the single source of truth for update state while reachable.
        if (next.updateState == "idle" && !dialogs.updateApplyBusy) {
            dialogs.activeUpdateInfo.reset();
        }
        if (dialogs.updateApplyBusy && next.updateState == "idle") {
            next.updateState = model.updateState;
            next.updateProgress = model.updateProgress;
            next.updateAvailable = model.updateAvailable;
            next.updateCurrent = model.updateCurrent;
        }
        if (!next.updateAvailable.empty()) {
            dialogs.activeUpdateCurrentVer = next.updateCurrent.empty() ? tv::updater::currentVersion() : next.updateCurrent;
        }
    } else if (dialogs.activeUpdateInfo && next.updateState == "idle" && !dialogs.updateApplyBusy) {
        next.updateState = "available";
        next.updateAvailable = dialogs.activeUpdateInfo->version;
        next.updateCurrent = dialogs.activeUpdateCurrentVer;
    }
    const bool prevHttpsReq = isTailscaleHttpsRequired();
    const bool prevTsUnexpected = isTailscaleUnexpectedError();
    const bool prevErrHint = model.url.empty() && !model.networkError.empty();
    const bool prevLogin = model.login;
    const bool prevRemoteUnlock = model.remoteUnlock;
    model = std::move(next);
    const bool nextFooterIcon = dialogs.updateApplyBusy || model.updateState != "idle";
    if (nextFooterIcon != prevFooterIcon || urlChanged || isTailscaleHttpsRequired() != prevHttpsReq ||
        isTailscaleUnexpectedError() != prevTsUnexpected) {
        layout();
    } else if (model.updateState != prevUpdateState || std::fabs(model.updateProgress - prevUpdateProgress) > 0.005) {
        invalidateControl(FooterVersion);
    }
    if (model.updateState == "verifying" || model.updateState == "installing") {
        SetTimer(window, 8, 30, nullptr);
    } else {
        KillTimer(window, 8);
    }
    if (model.updateState == "available" || model.updateState == "error") {
        std::wstring ver = tv::i18n::toWide(model.updateAvailable.empty() && dialogs.activeUpdateInfo
                                                ? dialogs.activeUpdateInfo->version
                                                : model.updateAvailable);
        std::wstring tip = T(tv::i18n::Key::UpdateAvailableTitle);
        if (!ver.empty()) tip += L" (v" + ver + L")";
        updateTooltipText(FooterVersion, tip);
    } else if (model.updateState == "downloading") {
        updateTooltipText(FooterVersion, T(tv::i18n::Key::UpdateDownloading));
    } else if (model.updateState == "verifying") {
        updateTooltipText(FooterVersion, T(tv::i18n::Key::UpdateVerifying));
    } else if (model.updateState == "installing") {
        updateTooltipText(FooterVersion, T(tv::i18n::Key::UpdateInstalling));
    } else {
        updateTooltipText(FooterVersion, T(tv::i18n::Key::UpdateCheckMenu));
    }
    if (langChanged)
        applyLanguage();
    set(HostLabel, model.name.empty() ? T(tv::i18n::Key::ThisPc) : model.name);
    std::wstring hintText;
    if (!model.reachable)
        hintText = T(tv::i18n::Key::HintWaitingHost);
    else if (!model.url.empty() && !model.displays)
        hintText = T(tv::i18n::Key::HintConnectDisplay);
    else if (!model.url.empty())
        hintText = T(tv::i18n::Key::HintScanOrCopy);
    else if (isTailscaleHttpsRequired())
        hintText = T(tv::i18n::Key::TailscaleHttpsRequired);
    else if (isTailscaleUnexpectedError())
        hintText = T(tv::i18n::Key::AiTailscaleFailed);
    else if (!model.networkError.empty())
        hintText = model.networkError;
    else
        hintText = T(tv::i18n::Key::HintConnectingTailscale);
    set(HintLabel, hintText);
    if ((model.url.empty() && !model.networkError.empty()) != prevErrHint)
        invalidateControl(HintLabel);
    const bool online = (!model.url.empty() && model.networkError.empty()) ||
                        (model.directEnabled && model.directError.empty());
    const std::wstring nextState = !online             ? T(tv::i18n::Key::StatusOffline)
                                   : !model.displays   ? T(tv::i18n::Key::StatusNoDisplay)
                                   : model.connections ? tv::i18n::format(T(tv::i18n::Key::StatusConnectedFmt), L"{n}",
                                                                          std::to_wstring(model.connections))
                                                       : T(tv::i18n::Key::StatusReady);
    const bool stateChanged = (controls[StatusLabel].text != nextState);
    set(StatusLabel, nextState);
    if (stateChanged) {
        layout();
        RECT hdr{0, 0, px(width), px(kHeaderH)};
        RedrawWindow(window, &hdr, nullptr, RDW_INVALIDATE);
    }
    syncShareTabVisibility();
    startCardAnimation();
    enableIfChanged(Login, model.reachable && !settingsBusy);
    enableIfChanged(RemoteUnlock, !serviceBusy);
    if (model.login != prevLogin)
        invalidateControl(Login);
    if (model.remoteUnlock != prevRemoteUnlock)
        invalidateControl(RemoteUnlock);
    static bool fastPoll = false;
    const bool wantFastPoll = model.reachable && model.url.empty() && model.networkError.empty();
    if (wantFastPoll != fastPoll) {
        fastPoll = wantFastPoll;
        SetTimer(window, 1, fastPoll ? 300 : 2000, nullptr);
    }
    if (tsWentOffline || tsCameOnline)
        beginDiscovery();
    if (model.writeFailed)
        MessageBoxW(window, T(tv::i18n::Key::ErrUpdateLogin).c_str(), T(tv::i18n::Key::AppTitle).c_str(),
                    MB_ICONWARNING);
}

} // namespace panel_ui

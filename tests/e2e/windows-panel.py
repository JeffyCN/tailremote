# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Run the shipping native panel against an isolated loopback fixture on a Windows desktop."""
import argparse
import ctypes as c
from ctypes import wintypes as w
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import threading
import time

parser = argparse.ArgumentParser()
parser.add_argument("panel", type=Path)
parser.add_argument("--preview", action="store_true", help="Keep the example window open briefly for visual inspection")
args = parser.parse_args()

user = c.WinDLL("user32", use_last_error=True)
ole32 = c.WinDLL("ole32", use_last_error=True)
oleaut32 = c.WinDLL("oleaut32", use_last_error=True)
oleaut32.SysFreeString.argtypes = [c.c_void_p]
oleaut32.SysFreeString.restype = None


def api(name, result, *types, dll=user):
    fn = getattr(dll, name)
    fn.argtypes, fn.restype = types, result
    return fn


find = api("FindWindowW", w.HWND, w.LPCWSTR, w.LPCWSTR)
child = api("FindWindowExW", w.HWND, w.HWND, w.HWND, w.LPCWSTR, w.LPCWSTR)
post = api("PostMessageW", w.BOOL, w.HWND, w.UINT, c.c_size_t, c.c_ssize_t)
send = api("SendMessageW", c.c_ssize_t, w.HWND, w.UINT, c.c_size_t, c.c_ssize_t)
move = api("MoveWindow", w.BOOL, w.HWND, c.c_int, c.c_int, c.c_int, c.c_int, w.BOOL)


class GUID(c.Structure):
    _fields_ = [
        ("Data1", w.DWORD),
        ("Data2", w.WORD),
        ("Data3", w.WORD),
        ("Data4", c.c_ubyte * 8),
    ]

    @classmethod
    def from_str(cls, s):
        g = cls()
        ole32.CLSIDFromString(c.c_wchar_p(s), c.byref(g))
        return g


def vcall(ptr, index, restype, *argtypes):
    vtbl = c.cast(ptr, c.POINTER(c.POINTER(c.c_void_p))).contents
    fn = c.WINFUNCTYPE(restype, c.c_void_p, *argtypes)(vtbl[index])
    return lambda *a: fn(ptr, *a)


def com_release(ptr):
    if ptr:
        vcall(ptr, 2, c.c_ulong)()


def take_bstr(bstr_val):
    if not bstr_val:
        return ""
    text = c.wstring_at(bstr_val)
    oleaut32.SysFreeString(bstr_val)
    return text


class UiaClient:
    CLSID_CUIAutomation = GUID.from_str("{ff48dba4-60ef-4201-aa87-54103eef594e}")
    IID_IUIAutomation = GUID.from_str("{30cbe57d-d9d0-452a-ab13-7ac5ac4825ee}")
    TreeScope_Children = 2
    UIA_InvokePatternId = 10000
    UIA_TogglePatternId = 10015

    def __init__(self):
        ole32.CoInitializeEx(None, 0x2)  # COINIT_APARTMENTTHREADED
        self.uia = c.c_void_p()
        hr = ole32.CoCreateInstance(
            c.byref(self.CLSID_CUIAutomation),
            None,
            1,  # CLSCTX_INPROC_SERVER
            c.byref(self.IID_IUIAutomation),
            c.byref(self.uia),
        )
        if hr != 0:
            raise OSError(f"CoCreateInstance(CUIAutomation) failed: 0x{hr & 0xffffffff:08x}")
        self.true_cond = c.c_void_p()
        vcall(self.uia, 21, c.c_long, c.POINTER(c.c_void_p))(c.byref(self.true_cond))

    def close(self):
        com_release(self.true_cond)
        com_release(self.uia)
        ole32.CoUninitialize()

    def _children(self, hwnd):
        root = c.c_void_p()
        if vcall(self.uia, 6, c.c_long, w.HWND, c.POINTER(c.c_void_p))(hwnd, c.byref(root)) != 0 or not root:
            return []
        arr = c.c_void_p()
        items = []
        try:
            hr = vcall(root, 6, c.c_long, c.c_int, c.c_void_p, c.POINTER(c.c_void_p))(
                self.TreeScope_Children, self.true_cond, c.byref(arr)
            )
            if hr != 0 or not arr:
                return []
            length = c.c_int()
            vcall(arr, 3, c.c_long, c.POINTER(c.c_int))(c.byref(length))
            for i in range(length.value):
                el = c.c_void_p()
                if vcall(arr, 4, c.c_long, c.c_int, c.POINTER(c.c_void_p))(i, c.byref(el)) == 0 and el:
                    items.append(el)
        finally:
            com_release(arr)
            com_release(root)
        return items

    def snapshot(self, hwnd):
        out = {}
        elems = self._children(hwnd)
        try:
            for el in elems:
                aid = c.c_void_p()
                name = c.c_void_p()
                ctype = c.c_int()
                en = c.c_int()
                rect = w.RECT()
                for hr, label in (
                    (vcall(el, 29, c.c_long, c.POINTER(c.c_void_p))(c.byref(aid)), "AutomationId"),
                    (vcall(el, 23, c.c_long, c.POINTER(c.c_void_p))(c.byref(name)), "Name"),
                    (vcall(el, 21, c.c_long, c.POINTER(c.c_int))(c.byref(ctype)), "ControlType"),
                    (vcall(el, 28, c.c_long, c.POINTER(c.c_int))(c.byref(en)), "IsEnabled"),
                    (vcall(el, 43, c.c_long, c.POINTER(w.RECT))(c.byref(rect)), "BoundingRectangle"),
                ):
                    if hr != 0:
                        raise AssertionError(f"UIA {label} failed: 0x{hr & 0xffffffff:08x}")
                toggle_state = None
                tpat = c.c_void_p()
                if vcall(el, 16, c.c_long, c.c_int, c.POINTER(c.c_void_p))(self.UIA_TogglePatternId, c.byref(tpat)) == 0 and tpat:
                    try:
                        st = c.c_int()
                        if vcall(tpat, 4, c.c_long, c.POINTER(c.c_int))(c.byref(st)) == 0:
                            toggle_state = st.value
                    finally:
                        com_release(tpat)
                key = take_bstr(aid.value)
                out[key] = {
                    "name": take_bstr(name.value),
                    "controlType": ctype.value,
                    "enabled": bool(en.value),
                    "rect": (rect.left, rect.top, rect.right, rect.bottom),
                    "toggleState": toggle_state,
                }
        finally:
            for el in elems:
                com_release(el)
        return out

    def invoke(self, hwnd, automation_id):
        elems = self._children(hwnd)
        try:
            for el in elems:
                aid = c.c_void_p()
                if vcall(el, 29, c.c_long, c.POINTER(c.c_void_p))(c.byref(aid)) != 0:
                    continue
                if take_bstr(aid.value) != automation_id:
                    continue
                pat = c.c_void_p()
                hr = vcall(el, 16, c.c_long, c.c_int, c.POINTER(c.c_void_p))(self.UIA_InvokePatternId, c.byref(pat))
                if hr != 0 or not pat:
                    raise AssertionError(f"Missing InvokePattern on {automation_id}")
                try:
                    hr = vcall(pat, 3, c.c_long)()
                    if hr != 0:
                        raise AssertionError(f"Invoke({automation_id}) failed: 0x{hr & 0xffffffff:08x}")
                    return
                finally:
                    com_release(pat)
            raise AssertionError(f"UIA control not found: {automation_id}")
        finally:
            for el in elems:
                com_release(el)

    def toggle(self, hwnd, automation_id):
        elems = self._children(hwnd)
        try:
            for el in elems:
                aid = c.c_void_p()
                if vcall(el, 29, c.c_long, c.POINTER(c.c_void_p))(c.byref(aid)) != 0:
                    continue
                if take_bstr(aid.value) != automation_id:
                    continue
                pat = c.c_void_p()
                hr = vcall(el, 16, c.c_long, c.c_int, c.POINTER(c.c_void_p))(self.UIA_TogglePatternId, c.byref(pat))
                if hr != 0 or not pat:
                    raise AssertionError(f"Missing TogglePattern on {automation_id}")
                try:
                    hr = vcall(pat, 3, c.c_long)()
                    if hr != 0:
                        raise AssertionError(f"Toggle({automation_id}) failed: 0x{hr & 0xffffffff:08x}")
                    return
                finally:
                    com_release(pat)
            raise AssertionError(f"UIA toggle control not found: {automation_id}")
        finally:
            for el in elems:
                com_release(el)


url = "https://studio.example.test:7443"
peers = [{"name": "MacBook Pro", "dns": "studio.example.test"}]
logged_in = False
screen_count = 1
discover = threading.Event()
fail_peers = False


class Fixture(BaseHTTPRequestHandler):
    def reply(self, obj, code=200):
        buf = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Length", str(len(buf)))
        self.end_headers()
        self.wfile.write(buf)

    def do_GET(self):
        if self.path == "/api/status":
            self.reply(dict(
                name="Studio PC",
                url=url,
                networkError="",
                displays=[{}] * screen_count,
                connections=0,
                launchAtLogin=logged_in,
                language="en",
            ))
        elif self.path == "/api/peers":
            discover.wait(14)
            self.reply(peers, 503 if fail_peers else 200)
        else:
            self.reply({}, 404)

    def do_POST(self):
        global logged_in
        if self.path != "/api/settings" or self.headers.get("Origin") != "http://127.0.0.1:17581":
            return self.reply({}, 403)
        logged_in = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["launchAtLogin"]
        self.reply({})

    def log_message(self, *args):
        pass


def until(predicate, label, seconds=8):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        result = predicate()
        if result:
            return result
        time.sleep(0.04)
    raise AssertionError(label)


if find("TailRemote.NativePanel", None):
    raise RuntimeError("Close the existing panel before running the fixture")

uia = UiaClient()
try:
    with ThreadingHTTPServer(("127.0.0.1", 17581), Fixture) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        proc = subprocess.Popen([str(args.panel.resolve()), "--panel"])
        try:
            wnd = until(lambda: find("TailRemote.NativePanel", None), "panel window")
            assert not child(wnd, 0, None, None), "Single-surface D2D panel must have zero child HWNDs"

            until(
                lambda: (s := uia.snapshot(wnd)).get("Login", {}).get("enabled")
                and s.get("Copy", {}).get("enabled"),
                "login and copy controls ready via UIA during slow discovery",
            )
            assert uia.snapshot(wnd)["Login"]["toggleState"] == 0
            uia.toggle(wnd, "Login")
            until(
                lambda: logged_in
                and (l := uia.snapshot(wnd).get("Login", {})).get("enabled")
                and l.get("toggleState") == 1,
                "login toggle write independent of discovery",
            )

            discover.set()
            until(
                lambda: "MacBook Pro" in uia.snapshot(wnd).get("Peer:studio.example.test", {}).get("name", "")
                and "online" in uia.snapshot(wnd).get("Peer:studio.example.test", {}).get("name", ""),
                "accessible peer connect UIA item",
            )

            second = subprocess.run([str(args.panel.resolve()), "--panel"], timeout=5)
            assert second.returncode == 0 and find("TailRemote.NativePanel", None) == wnd

            # Tab switching via UIA TabItem Invoke
            uia.invoke(wnd, "TabDirect")
            until(lambda: "DirToggle" in uia.snapshot(wnd) and "Copy" not in uia.snapshot(wnd), "switch to Direct tab")
            uia.invoke(wnd, "TabTailscale")
            until(lambda: "Copy" in uia.snapshot(wnd) and "DirToggle" not in uia.snapshot(wnd), "switch back to Tailscale tab")

            # QR popup via UIA Invoke
            uia.invoke(wnd, "QR")
            qr = until(lambda: find("TailRemote.ShareCode", None), "QR popup")
            until(lambda: child(qr, 0, "Edit", url), "selectable URL")
            post(qr, 0x0010, 0, 0)
            until(lambda: not find("TailRemote.ShareCode", None), "QR closes")

            if args.preview:
                time.sleep(90)

            context = api("GetWindowDpiAwarenessContext", w.HANDLE, w.HWND)(wnd)
            assert api("AreDpiAwarenessContextsEqual", w.BOOL, w.HANDLE, w.HANDLE)(context, -4), "PerMonitorV2"
            api("SetThreadDpiAwarenessContext", w.HANDLE, w.HANDLE)(-4)
            screens = []
            callback = c.WINFUNCTYPE(w.BOOL, w.HANDLE, w.HDC, c.POINTER(w.RECT), w.LPARAM)

            @callback
            def monitor(handle, dc, rect, data):
                screens.append((rect.contents.left, rect.contents.top))
                return True

            user.EnumDisplayMonitors(None, None, monitor, 0)
            getdpi = api("GetDpiForWindow", w.UINT, w.HWND)
            seen = []
            for x, y in screens:
                move(wnd, x + 30, y + 30, 800, 620, True)
                dpi = getdpi(wnd)
                l, t, r, b = uia.snapshot(wnd)["Copy"]["rect"]
                seen.append((dpi, r - l))
                assert abs((r - l) * 96 / dpi - 116) <= 1, "Copy Link width must remain 116 DIPs"
            print("PerMonitorV2: (DPI, Copy Link physical width)", seen)

            move(wnd, 60, 60, 510, 490, True)
            fail_peers = True
            post(wnd, 0x0113, 3, 0)  # trigger discovery timer
            time.sleep(0.3)
            until(
                lambda: "last seen online" in uia.snapshot(wnd).get("Peer:studio.example.test", {}).get("name", ""),
                "cached peer and stale state",
            )

            url = ""
            until(lambda: "Copy" not in uia.snapshot(wnd), "offline hides sharing actions")

            url = "https://reconnected.example.test:7443"
            screen_count = 1
            fail_peers = False
            peers.extend({"name": f"Desktop {i}", "dns": f"desktop{i}.example.test"} for i in range(30))
            post(wnd, 0x0113, 3, 0)
            until(lambda: "Peer:desktop29.example.test" in uia.snapshot(wnd), "long peer list via UIA")
            until(lambda: uia.snapshot(wnd).get("Copy", {}).get("enabled"), "sharing recovers")

            uia.invoke(wnd, "QR")
            qr = until(lambda: find("TailRemote.ShareCode", None), "reconnected QR")
            assert child(qr, 0, "Edit", url)
            post(qr, 0x0010, 0, 0)

            # Scroll wheel moves visible content upward while footer stays fixed
            move(wnd, 60, 60, 460, 355, True)
            before = uia.snapshot(wnd)
            copy_top_before = before["Copy"]["rect"][1]
            login_top_before = before["Login"]["rect"][1]
            send(wnd, 0x020A, ((-120) & 0xFFFF) << 16, 0)  # WM_MOUSEWHEEL down
            after = uia.snapshot(wnd)
            assert after["Copy"]["rect"][1] < copy_top_before, "wheel must scroll middle content"
            assert after["Login"]["rect"][1] == login_top_before, "footer must remain fixed while scrolling"

            print("Passed native panel UIA E2E: zero child HWNDs, login toggle, peers, tabs, singleton, QR, DPI, offline recovery, and scroll")
        finally:
            discover.set()
            if proc.poll() is None:
                panel = find("TailRemote.NativePanel", None)
                if panel:
                    post(panel, 0x0010, 0, 0)
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.terminate()
                    proc.wait()
            server.shutdown()
finally:
    uia.close()

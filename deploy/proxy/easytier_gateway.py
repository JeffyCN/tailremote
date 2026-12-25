#!/usr/bin/env python3
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""
easytier_gateway.py - Zero-dependency EasyTier-only reverse proxy, portal & file hub for TailRemote.

Features & performance optimizations:
  1. Strict CIDR enforcement (e.g. 10.144.144.0/24 only) bound to explicit IP(s).
  2. True zero-token access to official signed Windows hosts by injecting
     "Cookie: tr_direct=<HOST_TOKEN>" on proxied requests.
  3. Optional HTTPS/TLS (--cert / --key) for Secure Context (navigator.clipboard).
  4. Non-invasive injection of tr-lan-helper.js (auto-reloaded on mtime change).
  5. High-performance HTTP/1.1 engine: TCP_NODELAY, client Keep-Alive (explicit
     opt-in for browsers), on-the-fly Gzip compression, ETag + 304 Not Modified,
     and in-memory static asset caching.
  6. Fast parallel Portal /api/hosts probing with short timeout + TTL cache.
  7. SFTP ControlMaster multiplexed file hub (/files, /api/files/*) with
     subdirectories, mtime, mkdir, rename, batch delete, safe inline preview,
     and cross-host direct copy.
"""
import argparse
import base64
import sys
sys.dont_write_bytecode = True
import asyncio
import datetime
import gzip
import hashlib
import html
import ipaddress
import json
import logging
import os
import posixpath
import re
import secrets
import shutil
import socket
import ssl
import stat
import sys
import time
import urllib.parse
from pathlib import Path
from typing import Dict, List, Optional, Tuple
from urllib.parse import urlsplit, urlunsplit

log = logging.getLogger("tailremote.gateway")

# Hard cap on one request head (request line + headers).
MAX_HEAD_BYTES = 64 * 1024
MAX_TRAILER_BYTES = 8 * 1024
MAX_HEADER_LINE = MAX_HEAD_BYTES

# Keep-Alive & compression tuning.
KEEPALIVE_IDLE_TIMEOUT = 12.0
KEEPALIVE_MAX_REQS = 64
STATIC_CACHE_TTL = 60.0
STATIC_CACHE_MAX_BYTES = 2 * 1024 * 1024
STATIC_CACHE_MAX_ENTRIES = 128
GZIP_MIN_BYTES = 512

_STATIC_EXTS = (
    ".js", ".mjs", ".css", ".svg", ".png", ".ico", ".webmanifest", ".woff2", ".wasm",
)
_COMPRESSIBLE_PREFIXES = (
    "text/",
    "application/javascript",
    "application/json",
    "application/manifest+json",
    "image/svg+xml",
)

FAVICON_SVG = (
    b'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">'
    b'<defs><linearGradient id="g" x1="0" y1="0" x2="1" y2="1">'
    b'<stop offset="0%" stop-color="#2563eb"/><stop offset="100%" stop-color="#0ea5e9"/>'
    b'</linearGradient></defs>'
    b'<rect width="64" height="64" rx="16" fill="url(#g)"/>'
    b'<rect x="12" y="16" width="40" height="26" rx="4" fill="none" stroke="#fff" stroke-width="4"/>'
    b'<path d="M24 50h16M32 42v8" stroke="#fff" stroke-width="4" stroke-linecap="round"/>'
    b'</svg>'
)

_BASE_DIR = Path(__file__).resolve().parent
_TEMPLATE_CACHE: Dict[str, Tuple[int, str]] = {}


def _load_template(filename: str, fallback: str) -> str:
    p = _BASE_DIR / filename
    try:
        mtime = p.stat().st_mtime_ns
        cached = _TEMPLATE_CACHE.get(filename)
        if cached and cached[0] == mtime:
            return cached[1]
        text = p.read_text(encoding="utf-8")
        _TEMPLATE_CACHE[filename] = (mtime, text)
        return text
    except OSError:
        return fallback


class BadRequest(Exception):
    """The request framing is ambiguous or invalid; answer 400 and close."""


def set_tcp_nodelay(writer: asyncio.StreamWriter):
    sock = writer.get_extra_info("socket")
    if sock is not None:
        try:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass


def parse_cidrs(cidrs: List[str]) -> List[ipaddress.IPv4Network]:
    return [ipaddress.ip_network(c.strip(), strict=False) for c in cidrs if c.strip()]


def load_networks(cfg: dict) -> List[ipaddress.IPv4Network]:
    """The allow list, fail-closed: no empty list and no match-everything entry."""
    raw = cfg.get("allow_cidrs")
    if raw is None:
        raw = ["10.144.144.0/24"]
    try:
        nets = parse_cidrs(raw)
    except ValueError as exc:
        sys.exit(f"ERROR: invalid allow_cidrs: {exc}")
    if not nets:
        sys.exit("ERROR: allow_cidrs is empty; refusing to run with no allow list")
    for net in nets:
        if net.prefixlen == 0:
            sys.exit(f"ERROR: allow_cidrs entry {net} allows every address; refusing")
    return nets


def ip_allowed(peer_ip: str, nets: List[ipaddress.IPv4Network]) -> bool:
    if not nets:
        return False
    try:
        ip_obj = ipaddress.ip_address(peer_ip)
        if isinstance(ip_obj, ipaddress.IPv6Address) and ip_obj.ipv4_mapped:
            ip_obj = ip_obj.ipv4_mapped
        if not isinstance(ip_obj, ipaddress.IPv4Address):
            return False
        return any(ip_obj in n for n in nets)
    except ValueError:
        return False


def _host_key(value: str) -> str:
    v = value.strip().lower()
    if v.startswith("["):
        end = v.find("]")
        host, port = (v[:end + 1], v[end + 2:]) if end >= 0 else (v, "")
    elif v.count(":") == 1:
        host, port = v.split(":", 1)
    else:
        host, port = v, ""
    return host + ":" + (port or "80")


def check_request_source(method: str, headers, gateway_hosts) -> Optional[str]:
    hosts = []
    origins = []
    sec_fetch_site = []
    for k, v in headers:
        kl = k.lower()
        if kl == "host":
            hosts.append(v)
        elif kl == "origin":
            origins.append(v)
        elif kl == "sec-fetch-site":
            sec_fetch_site.append(v.strip().lower())
    if len(hosts) != 1:
        return "bad_host"
    req_authority = _host_key(hosts[0])
    if not any(_host_key(h) == req_authority for h in gateway_hosts):
        return "bad_host"
    if "cross-site" in sec_fetch_site:
        return "bad_origin"
    if method not in ("GET", "HEAD"):
        for o in origins:
            ou = urlsplit(o)
            if ou.scheme not in ("https", "http") or _host_key(ou.netloc) != req_authority:
                return "bad_origin"
    return None


def _reject_controls(value: str, where: str):
    for ch in value:
        if ord(ch) < 0x20 or ord(ch) == 0x7f:
            raise BadRequest(f"control character in {where}")


def client_wants_keepalive(headers) -> bool:
    """Keep connection alive only when the client explicitly asks for it.

    Browsers send `Connection: keep-alive` on HTTP/1.1; raw socket tests
    omit the header and read until EOF.
    """
    want = False
    for k, v in headers:
        if k.lower() == "connection":
            tokens = [t.strip().lower() for t in v.split(",")]
            if "close" in tokens:
                return False
            if "keep-alive" in tokens:
                want = True
    return want


def client_accepts_gzip(headers) -> bool:
    for k, v in headers:
        if k.lower() == "accept-encoding":
            for part in v.split(","):
                item = part.strip().lower()
                if item == "gzip" or item.startswith("gzip;"):
                    if "q=0" in item and not re.search(r"q=0\.[0-9]*[1-9]", item):
                        return False
                    return True
    return False


def get_header_first(headers, name_lower: str) -> str:
    for k, v in headers:
        if k.lower() == name_lower:
            return v
    return ""


def is_compressible_ctype(ctype: str) -> bool:
    low = (ctype or "").split(";", 1)[0].strip().lower()
    return any(low.startswith(p) for p in _COMPRESSIBLE_PREFIXES)


def make_etag(data: bytes) -> str:
    return '"' + hashlib.sha256(data).hexdigest()[:16] + '"'


def etag_matches(headers, etag: str) -> bool:
    inm = get_header_first(headers, "if-none-match")
    if not inm or not etag:
        return False
    for part in inm.split(","):
        tok = part.strip()
        if tok == "*" or tok == etag or tok == "W/" + etag:
            return True
    return False


async def read_http_message(reader: asyncio.StreamReader, max_body: int = 16 * 1024 * 1024,
                            read_body: bool = True):
    try:
        raw_head = await reader.readuntil(b"\r\n\r\n")
    except asyncio.LimitOverrunError as exc:
        raise ValueError("request head too large") from exc
    head_text = raw_head[:-4].decode("latin1")
    lines = head_text.split("\r\n")
    start_line = lines[0]
    _reject_controls(start_line, "request line")
    headers = []
    content_length = None
    has_transfer_encoding = False
    is_chunked = False
    for line in lines[1:]:
        if len(line) > MAX_HEADER_LINE:
            raise BadRequest("header line too long")
        if ":" not in line:
            raise BadRequest("malformed header line")
        k, v = line.split(":", 1)
        k_s, v_s = k.strip(), v.strip()
        _reject_controls(k_s, "header name")
        _reject_controls(v_s, "header value")
        headers.append((k_s, v_s))
        kl = k_s.lower()
        if kl == "content-length":
            if not re.fullmatch(r"0|[1-9][0-9]*", v_s):
                raise BadRequest("invalid content-length")
            value = int(v_s)
            if content_length is not None and content_length != value:
                raise BadRequest("conflicting content-length")
            content_length = value
        elif kl == "transfer-encoding":
            has_transfer_encoding = True
            codings = [c.strip().lower() for c in v_s.split(",") if c.strip()]
            if codings == ["chunked"]:
                is_chunked = True
    if has_transfer_encoding and content_length is not None:
        raise BadRequest("content-length with transfer-encoding")
    if has_transfer_encoding and not is_chunked:
        raise BadRequest("unsupported transfer-encoding")
    if not read_body:
        return start_line, headers, is_chunked, content_length, b""

    body = await _read_body_from(reader, is_chunked, content_length, max_body)
    return start_line, headers, is_chunked, content_length, body


async def _read_body_from(reader: asyncio.StreamReader, is_chunked: bool,
                          content_length: Optional[int], max_body: int) -> bytes:
    body = b""
    if is_chunked:
        chunks = []
        total = 0
        while True:
            sz_line = await reader.readline()
            if not sz_line.endswith(b"\r\n") or len(sz_line) > MAX_HEADER_LINE:
                raise BadRequest("invalid chunk size line")
            try:
                sz = int(sz_line.strip().split(b";", 1)[0], 16)
            except ValueError as exc:
                raise BadRequest("invalid chunk size") from exc
            if sz < 0:
                raise BadRequest("invalid chunk size")
            if sz == 0:
                trailer_bytes = 0
                while True:
                    trailer = await reader.readline()
                    trailer_bytes += len(trailer)
                    if trailer_bytes > MAX_TRAILER_BYTES:
                        raise BadRequest("chunked trailers too large")
                    if trailer in (b"\r\n", b"\n", b""):
                        break
                break
            total += sz
            if total > max_body:
                raise BadRequest("chunked body too large")
            chunk = await reader.readexactly(sz)
            if await reader.readexactly(2) != b"\r\n":
                raise BadRequest("invalid chunk terminator")
            chunks.append(chunk)
        body = b"".join(chunks)
    elif content_length:
        if content_length > max_body:
            raise BadRequest("body too large")
        body = await reader.readexactly(content_length)
    return body


def rewrite_referer(value: str, origin: str) -> str:
    try:
        ref = urlsplit(value)
        org = urlsplit(origin)
    except ValueError:
        return value
    if not ref.scheme or not ref.netloc:
        return value
    return urlunsplit((org.scheme, org.netloc, ref.path, ref.query, ""))


async def _rdp_ondemand_signal(action: str, host: str, timeout: float = 2.0) -> Optional[dict]:
    try:
        r, w = await asyncio.wait_for(asyncio.open_unix_connection("/run/tailremote-rdp/ctrl.sock"), timeout=1.0)
        try:
            w.write((json.dumps({"action": action, "host": host}) + "\n").encode("utf-8"))
            await w.drain()
            raw = await asyncio.wait_for(r.readline(), timeout=timeout)
            if raw:
                return json.loads(raw.decode("utf-8", "replace"))
        finally:
            w.close()
            try:
                await w.wait_closed()
            except Exception:
                pass
    except Exception:
        pass
    return None


def build_response(status: str, ctype: str, body: bytes, extra_headers=None,
                   keep_alive: bool = False, cache_control: str = "no-store",
                   compress_gzip: bool = False, head_only: bool = False) -> bytes:
    payload = body
    hdrs = [f"HTTP/1.1 {status}"]
    if ctype:
        hdrs.append(f"Content-Type: {ctype}")
    if compress_gzip and not head_only and len(payload) >= GZIP_MIN_BYTES and is_compressible_ctype(ctype):
        gz = gzip.compress(payload, compresslevel=5)
        if len(gz) < len(payload):
            payload = gz
            hdrs.append("Content-Encoding: gzip")
            hdrs.append("Vary: Accept-Encoding")
    hdrs.append(f"Content-Length: {len(payload)}")
    if keep_alive:
        hdrs.append("Connection: keep-alive")
        hdrs.append(f"Keep-Alive: timeout={int(KEEPALIVE_IDLE_TIMEOUT)}, max={KEEPALIVE_MAX_REQS}")
    else:
        hdrs.append("Connection: close")
    if cache_control:
        hdrs.append(f"Cache-Control: {cache_control}")
    if extra_headers:
        for k, v in extra_headers:
            hdrs.append(f"{k}: {v}")
    head_bytes = ("\r\n".join(hdrs) + "\r\n\r\n").encode("latin1")
    return head_bytes if head_only else (head_bytes + payload)


async def close_connection(writer: asyncio.StreamWriter):
    try:
        writer.close()
        await writer.wait_closed()
    except (ConnectionError, OSError) as exc:
        log.debug("close failed: %s", exc)


# ---------------------------------------------------------------------------
# File transfer & cross-host file hub (SFTP ControlMaster multiplexed + local)
# ---------------------------------------------------------------------------
SPOOL_ROOT = "/var/lib/tailremote-gateway/spool"
FILES_SSH_CONFIG = "/etc/tailremote-gateway/ssh/ssh_config"
FILES_MAX_BYTES = 256 * 1024 * 1024
FILES_DISK_MARGIN = 512 * 1024 * 1024
FILES_SEM_GLOBAL = asyncio.Semaphore(6)
FILES_SEM_PER_TARGET = 3
_FILES_SEMS: Dict[str, asyncio.Semaphore] = {}
_FILES_LS_CACHE: Dict[Tuple[str, str], Tuple[float, list]] = {}
_WIN_RESERVED = re.compile(r"^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(\..*)?$", re.I)
_SAFE_FILENAME = re.compile(r"^[A-Za-z0-9\u4e00-\u9fff._()+\- ]{1,128}$")
_IO_CHUNK = 256 * 1024

_SFTP_CTL_DIR = ""
_SFTP_CTL_OPTS = [
    "-o", "ControlMaster=auto",
    "-o", "ControlPersist=180",
    "-o", "ServerAliveInterval=15",
    "-o", "ServerAliveCountMax=3",
    "-o", "ConnectTimeout=8",
    "-o", "Compression=no",
]

# Safe inline preview MIME allowlist (deliberately excludes html/htm/svg/js!)
_PREVIEW_MIMES = {
    "png": "image/png",
    "jpg": "image/jpeg",
    "jpeg": "image/jpeg",
    "gif": "image/gif",
    "webp": "image/webp",
    "bmp": "image/bmp",
    "pdf": "application/pdf",
    "mp4": "video/mp4",
    "webm": "video/webm",
    "mp3": "audio/mpeg",
    "wav": "audio/wav",
    "ogg": "audio/ogg",
    "m4a": "audio/mp4",
    "txt": "text/plain; charset=utf-8",
    "log": "text/plain; charset=utf-8",
    "md": "text/plain; charset=utf-8",
    "json": "text/plain; charset=utf-8",
    "yaml": "text/plain; charset=utf-8",
    "yml": "text/plain; charset=utf-8",
    "toml": "text/plain; charset=utf-8",
    "ini": "text/plain; charset=utf-8",
    "conf": "text/plain; charset=utf-8",
    "cfg": "text/plain; charset=utf-8",
    "csv": "text/plain; charset=utf-8",
    "py": "text/plain; charset=utf-8",
    "js": "text/plain; charset=utf-8",
    "ts": "text/plain; charset=utf-8",
    "c": "text/plain; charset=utf-8",
    "cpp": "text/plain; charset=utf-8",
    "h": "text/plain; charset=utf-8",
    "java": "text/plain; charset=utf-8",
    "go": "text/plain; charset=utf-8",
    "rs": "text/plain; charset=utf-8",
    "sh": "text/plain; charset=utf-8",
    "css": "text/plain; charset=utf-8",
    "xml": "text/plain; charset=utf-8",
    "sql": "text/plain; charset=utf-8",
}

_MONTH_MAP = {
    "jan": 1, "feb": 2, "mar": 3, "apr": 4, "may": 5, "jun": 6,
    "jul": 7, "aug": 8, "sep": 9, "oct": 10, "nov": 11, "dec": 12,
}

_TEXT_EDIT_MAX_BYTES = 5 * 1024 * 1024
_EDITABLE_EXTS = {
    "txt", "md", "markdown", "log", "json", "jsonl", "yaml", "yml", "toml",
    "ini", "conf", "cfg", "env", "properties", "csv", "tsv", "py", "js", "mjs",
    "cjs", "ts", "tsx", "jsx", "c", "cc", "cpp", "h", "hpp", "java", "kt",
    "kts", "go", "rs", "sh", "bash", "zsh", "fish", "ps1", "bat", "cmd", "css",
    "scss", "html", "htm", "xml", "svg", "sql", "lua", "rb", "php", "pl", "r",
    "service", "timer", "socket", "target", "mount", "gitignore", "gitattributes",
    "editorconfig", "npmrc", "yarnrc",
}
_EDITABLE_BASENAMES = {
    "dockerfile", "makefile", "gnumakefile", "cmakelists.txt", "readme",
    "license", "copying", "hosts", "fstab", "crontab", ".bashrc", ".bash_profile",
    ".profile", ".zshrc", ".gitconfig", ".gitignore", ".env", "authorized_keys",
    "known_hosts", "config", "ssh_config",
}
_SFTP_HOME_CACHE: Dict[str, Tuple[str, bool]] = {}
_FILES_INFLIGHT: Dict[Tuple[str, str], asyncio.Task] = {}
_FILES_CACHE_FRESH_SEC = 60.0
_FILES_CACHE_STALE_SEC = 600.0
_LS_LINE_RE = re.compile(
    r"^([\-dlcbps][rwxstST\-\*\+@]{9,11})\s+\S+\s+.*?\s+(\d+)\s+"
    r"([A-Za-z]{3})\s+(\d{1,2})\s+(\d{4}|\d{1,2}:\d{2})\s(.*)$"
)
_I18N_LANGS = {"zh-Hans", "zh-Hant", "ja", "ko", "de", "fr", "es", "pt"}


class FilesBackendError(Exception):
    """The SFTP/local file backend failed; surface a sanitized message."""


def configure_files(spool_root: str, ssh_config: str, max_bytes: int):
    global SPOOL_ROOT, FILES_SSH_CONFIG, FILES_MAX_BYTES, _SFTP_CTL_DIR
    SPOOL_ROOT = spool_root
    FILES_SSH_CONFIG = ssh_config
    FILES_MAX_BYTES = max_bytes
    rt_dir = (os.environ.get("RUNTIME_DIRECTORY") or "").split(":")[0].strip()
    ctl_base = rt_dir if rt_dir else os.path.join(os.path.dirname(spool_root.rstrip("/")) or ".", "ssh-ctl")
    _SFTP_CTL_DIR = ctl_base


def _sftp_control_path() -> str:
    base = _SFTP_CTL_DIR
    if not base:
        rt_dir = (os.environ.get("RUNTIME_DIRECTORY") or "").split(":")[0].strip()
        base = rt_dir if rt_dir else os.path.join(os.path.dirname(SPOOL_ROOT.rstrip("/")) or ".", "ssh-ctl")
    os.makedirs(base, mode=0o700, exist_ok=True)
    try:
        os.chmod(base, 0o700)
    except OSError:
        pass
    return os.path.join(base, "tr-ssh-%C")


def _assert_safe_sftp_path(path: str) -> str:
    if any(ch in path for ch in ("\r", "\n", "\x00", '"', "\\")):
        raise ValueError("invalid characters in remote path")
    return path


def _files_sem(target: str) -> asyncio.Semaphore:
    return _FILES_SEMS.setdefault(target, asyncio.Semaphore(FILES_SEM_PER_TARGET))


def _invalidate_ls_cache(target: str):
    for k in [k for k in _FILES_LS_CACHE if k[0] == target]:
        _FILES_LS_CACHE.pop(k, None)


def _scrub(msg: str, *extra: str) -> str:
    out = (msg or "").replace(SPOOL_ROOT, "<spool>").replace(FILES_SSH_CONFIG, "<sshcfg>")
    for path in extra:
        if path:
            out = out.replace(path, "<dir>")
    return out


def sanitize_file_name(raw: str) -> str:
    name = (raw or "").strip()
    if (not name or name.startswith((".", "-")) or name.endswith((".", " "))
            or ".." in name or not _SAFE_FILENAME.fullmatch(name)
            or _WIN_RESERVED.match(name)):
        raise ValueError("invalid file name")
    return name


def sanitize_rel_dir(raw: str) -> str:
    text = (raw or "").strip().strip("/")
    if not text or text == ".":
        return ""
    parts = [p for p in text.split("/") if p]
    if len(parts) > 8:
        raise ValueError("directory depth limit exceeded")
    clean = [sanitize_file_name(seg) for seg in parts]
    return "/".join(clean)


def _file_ext(name: str) -> str:
    if "." not in name:
        return ""
    base = name[1:] if name.startswith(".") else name
    if "." not in base:
        return ""
    return base.rsplit(".", 1)[1].lower()[:16]


def _is_editable_entry(name: str, ext: str, size: int, is_dir: bool) -> bool:
    if is_dir or size > _TEXT_EDIT_MAX_BYTES:
        return False
    if ext in _EDITABLE_EXTS or name.lower() in _EDITABLE_BASENAMES:
        return True
    if name.startswith(".") and "." not in name[1:] and size <= 512 * 1024:
        return True
    if ext == "" and size <= 512 * 1024:
        return True
    return False


def sanitize_browse_name(raw: str, allow_drive: bool = False) -> str:
    name = (raw or "").strip()
    if allow_drive and re.fullmatch(r"[A-Za-z]:", name):
        return name
    if not name or len(name) > 255 or name in (".", ".."):
        raise ValueError("invalid file name")
    if any(ord(ch) < 0x20 or ord(ch) == 0x7f or ch in ('/', '\\', '"', '`') for ch in name):
        raise ValueError("invalid characters in file name")
    if name.endswith(" ") or _WIN_RESERVED.match(name):
        raise ValueError("invalid file name")
    return name


def sanitize_rel_subpath(raw: str) -> str:
    text = (raw or "").replace("\\", "/").strip().strip("/")
    if not text or text == ".":
        raise ValueError("invalid relative path")
    segs = [s for s in text.split("/") if s]
    if not segs or len(segs) > 20:
        raise ValueError("path depth limit exceeded")
    clean = [sanitize_browse_name(s) for s in segs]
    return "/".join(clean)


def normalize_sftp_path(raw: str, home_path: str) -> str:
    text = (raw or "").strip()
    for ch in text:
        if ord(ch) < 0x20 or ord(ch) == 0x7f or ch in ('"', '`'):
            raise ValueError("invalid characters in path")
    text = text.replace("\\", "/")
    home_clean = (home_path or "/").rstrip("/") or "/"
    if not text or text == "~":
        text = home_clean
    elif text.startswith("~/"):
        text = ("" if home_clean == "/" else home_clean) + "/" + text[2:]
    elif re.match(r"^[A-Za-z]:(/.*)?$", text):
        text = "/" + text
    elif not text.startswith("/"):
        text = ("" if home_clean == "/" else home_clean) + "/" + text
    norm = posixpath.normpath(text)
    if not norm.startswith("/"):
        norm = "/" + norm
    if re.fullmatch(r"/[A-Za-z]:", norm):
        norm = norm + "/"
    return norm


def _parent_of_path(cwd: str) -> Optional[str]:
    if not cwd or cwd == "/":
        return None
    if re.fullmatch(r"/[A-Za-z]:/?", cwd):
        return "/"
    parent = posixpath.dirname(cwd.rstrip("/"))
    if re.fullmatch(r"/[A-Za-z]:", parent):
        return parent + "/"
    return parent or "/"


def _join_browse_path(dir_path: str, name: str) -> str:
    base = (dir_path or "/").strip() or "/"
    clean = sanitize_browse_name(name, allow_drive=(base == "/"))
    if base == "/" and re.fullmatch(r"[A-Za-z]:", clean):
        return f"/{clean}/"
    return (base.rstrip("/") + "/" + clean) if base != "/" else ("/" + clean)


def _join_local_vpath(base_dir: str, raw_vpath: str) -> Tuple[str, str]:
    os.makedirs(base_dir, exist_ok=True)
    base_real = os.path.realpath(base_dir)
    text = (raw_vpath or "").strip()
    for ch in text:
        if ord(ch) < 0x20 or ord(ch) == 0x7f or ch in ('"', '`'):
            raise ValueError("invalid characters in path")
    text = text.replace("\\", "/")
    if not text or text in ("~", "/"):
        return base_real, "/"
    if text.startswith("~/"):
        text = "/" + text[2:]
    raw_segs = [s for s in text.split("/") if s and s != "."]
    if any(s == ".." for s in raw_segs):
        raise ValueError("path traversal refused")
    if len(raw_segs) > 24:
        raise ValueError("directory depth limit exceeded")
    clean_segs = [sanitize_browse_name(s) for s in raw_segs]
    cur = base_real
    for seg in clean_segs:
        nxt = os.path.join(cur, seg)
        if os.path.islink(nxt):
            raise ValueError("symlinks are not permitted")
        cur = nxt
    parent_real = os.path.realpath(os.path.dirname(cur))
    if parent_real != base_real and not parent_real.startswith(base_real + os.sep):
        raise ValueError("path escapes root")
    return cur, "/" + "/".join(clean_segs)


def _perms_to_octal(perms: str) -> Optional[str]:
    if not perms or len(perms) < 10 or "*" in perms:
        return None
    triads = perms[1:10]
    if any(ch not in "rwxstST-" for ch in triads):
        return None
    mode = 0
    bits = [
        (0, "r", 0o400), (1, "w", 0o200), (2, "x", 0o100),
        (3, "r", 0o040), (4, "w", 0o020), (5, "x", 0o010),
        (6, "r", 0o004), (7, "w", 0o002), (8, "x", 0o001),
    ]
    for idx, ch_match, val in bits:
        ch = triads[idx]
        if ch == ch_match or (ch_match == "x" and ch in ("s", "t")):
            mode |= val
    if triads[2] in ("s", "S"):
        mode |= 0o4000
    if triads[5] in ("s", "S"):
        mode |= 0o2000
    if triads[8] in ("t", "T"):
        mode |= 0o1000
    return f"{mode:04o}"


def _stat_to_perms(st_mode: int) -> Tuple[str, str]:
    return stat.filemode(st_mode), f"{stat.S_IMODE(st_mode):04o}"


async def _get_sftp_home(alias: str) -> Tuple[str, bool]:
    hit = _SFTP_HOME_CACHE.get(alias)
    if hit:
        return hit
    out = await _sftp_batch(alias, b"pwd\n")
    home = "/"
    for ln in out.splitlines():
        if "Remote working directory:" in ln:
            home = ln.split("Remote working directory:", 1)[1].strip() or "/"
            break
    if re.fullmatch(r"/[A-Za-z]:", home):
        home += "/"
    is_win = bool(re.match(r"^/[A-Za-z]:(/|$)", home))
    _SFTP_HOME_CACHE[alias] = (home, is_win)
    return home, is_win


def _build_bookmarks(kind: str, home: str, is_win: bool) -> list:
    if kind == "local":
        return [
            {"label": "\u4f20\u8f93\u7bb1 /", "path": "/"},
        ]
    h = home.rstrip("/") or "/"
    if is_win:
        drive = h.split("/")[1] if len(h.split("/")) > 1 and h.split("/")[1].endswith(":") else "C:"
        return [
            {"label": "\u4e3b\u76ee\u5f55 ~", "path": h},
            {"label": "\u684c\u9762", "path": f"{h}/Desktop"},
            {"label": "\u4e0b\u8f7d", "path": f"{h}/Downloads"},
            {"label": "\u4f20\u8f93\u7bb1", "path": f"{h}/tailremote-files"},
            {"label": f"{drive} \u76d8", "path": f"/{drive}/"},
            {"label": "\u5168\u90e8\u78c1\u76d8", "path": "/"},
        ]
    bms = [{"label": "\u4e3b\u76ee\u5f55 ~", "path": h}]
    if h.startswith("/home/"):
        bms.append({"label": "\u684c\u9762", "path": f"{h}/Desktop"})
        bms.append({"label": "\u4e0b\u8f7d", "path": f"{h}/Downloads"})
    bms.extend([
        {"label": "\u4f20\u8f93\u7bb1", "path": (f"{h}/tailremote-files" if h != "/" else "/tailremote-files")},
        {"label": "/srv", "path": "/srv"},
        {"label": "/opt", "path": "/opt"},
        {"label": "/tmp", "path": "/tmp"},
        {"label": "\u6839\u76ee\u5f55 /", "path": "/"},
    ])
    return bms


def _is_protected_root(path_norm: str, home: str = "") -> bool:
    p = (path_norm or "").rstrip("/") or "/"
    if p == "/" or re.fullmatch(r"/[A-Za-z]:", p):
        return True
    if home and p == (home.rstrip("/") or "/"):
        return True
    return False


_POSIX_PROTECTED_DIRS = frozenset({
    "bin", "boot", "dev", "etc", "lib", "lib32", "lib64", "libx32",
    "lost+found", "proc", "run", "sbin", "sys", "usr", "var",
})
_WIN_PROTECTED_DIRS = frozenset({
    "windows", "program files", "program files (x86)", "programdata",
    "boot", "efi", "system volume information", "$recycle.bin",
})
_WIN_PROTECTED_ROOT_FILES = frozenset({
    "pagefile.sys", "hiberfil.sys", "swapfile.sys", "bootmgr",
})


def _normalize_guard_path(raw_path: str, home: str = "") -> str:
    text = str(raw_path or "").strip()
    if not text:
        return ""
    p = re.sub(r"/+", "/", text.replace("\\", "/"))
    m_win = re.match(r"^/?([A-Za-z]):(/.*)?$", p)
    if m_win:
        drive = m_win.group(1).upper()
        sub = re.sub(r"^/+", "/", posixpath.normpath("/" + (m_win.group(2) or "")))
        return f"/{drive}:" if sub == "/" else f"/{drive}:{sub}"
    if not p.startswith("/"):
        if home:
            h = re.sub(r"/+", "/", str(home).replace("\\", "/")).rstrip("/") or "/"
            p = f"{h}/{p}" if h != "/" else f"/{p}"
            m_win_h = re.match(r"^/?([A-Za-z]):(/.*)?$", p)
            if m_win_h:
                drive = m_win_h.group(1).upper()
                sub = re.sub(r"^/+", "/", posixpath.normpath("/" + (m_win_h.group(2) or "")))
                return f"/{drive}:" if sub == "/" else f"/{drive}:{sub}"
        else:
            return ""
    return re.sub(r"^/+", "/", posixpath.normpath(p))


def _files_protected_violation(raw_path: str, home: str = "") -> Optional[str]:
    norm = _normalize_guard_path(raw_path, home=home)
    if not norm:
        return None
    m_win = re.match(r"^/([A-Z]):(?:/(.*))?$", norm)
    if m_win:
        drive, rest = m_win.group(1), m_win.group(2)
        raw_segs = [s for s in (rest or "").split("/") if s]
        if not raw_segs:
            return f"/{drive}:"
        segs = [s.lower() for s in raw_segs]
        if segs[0] in _WIN_PROTECTED_DIRS:
            return f"/{drive}:/{raw_segs[0]}"
        if len(segs) == 1 and segs[0] in _WIN_PROTECTED_ROOT_FILES:
            return f"/{drive}:/{raw_segs[0]}"
        if len(segs) == 3 and segs[0] == "users" and segs[2].startswith("ntuser.dat"):
            return f"/{drive}:/Users/*/NTUSER.DAT*"
        return None
    if norm == "/":
        return "/"
    # Anti-lockout: the files hub authenticates to this host via the root
    # account's SSH keys; losing authorized_keys (or the whole .ssh dir to a
    # recursive delete) would sever the hub itself.  Protect the subtree.
    if norm == "/root/.ssh" or norm.startswith("/root/.ssh/"):
        return "/root/.ssh"
    if re.match(r"^/home/[^/]+/\.ssh(?:/|$)", norm):
        return "/home/*/.ssh"
    if norm == "/root/tailremote-files" or norm.startswith("/root/tailremote-files/"):
        return None
    first = norm.lstrip("/").split("/", 1)[0]
    if first in _POSIX_PROTECTED_DIRS:
        return f"/{first}"
    return None


def _files_forbidden_resp(raw_path: str) -> dict:
    return {"http": "403 Forbidden", "error": f"受保护路径，已拒绝该操作: {raw_path}"}


def _join_rel_guard_cand(rel_dir: str, name: str) -> str:
    n = str(name or "").strip()
    r = str(rel_dir or "").strip()
    if not r or n.startswith("/") or re.match(r"^[A-Za-z]:([/\\]|$)", n):
        return n
    return f"{r.rstrip('/')}/{n}"


def _parse_ls_mtime(mon_s: str, day_s: str, yr_or_tm: str) -> Tuple[Optional[int], str]:
    txt = f"{mon_s} {day_s} {yr_or_tm}"
    try:
        mon = _MONTH_MAP.get(mon_s.lower()[:3])
        day = int(day_s)
        if not mon:
            return None, txt
        now = datetime.datetime.now()
        if ":" in yr_or_tm:
            hh, mm = yr_or_tm.split(":", 1)
            dt = datetime.datetime(now.year, mon, day, int(hh), int(mm))
            if dt > now + datetime.timedelta(days=2):
                dt = dt.replace(year=now.year - 1)
        else:
            dt = datetime.datetime(int(yr_or_tm), mon, day, 0, 0)
        return int(dt.timestamp()), txt
    except Exception:
        return None, txt


def _files_csrf_error(method: str, headers, expected_scheme: str = "https") -> Optional[str]:
    if method in ("GET", "HEAD"):
        return None
    hosts = [v for k, v in headers if k.lower() == "host"]
    origins = [v for k, v in headers if k.lower() == "origin"]
    if len(hosts) != 1 or len(origins) != 1:
        return "bad_origin"
    ou = urlsplit(origins[0])
    if ou.scheme != expected_scheme or _host_key(ou.netloc) != _host_key(hosts[0]):
        return "bad_origin"
    if not any(k.lower() == "x-tr-files" and v.strip() == "1" for k, v in headers):
        return "bad_csrf"
    return None


async def _run_sftp(alias: str, batch: bytes, use_mux: bool = True) -> Tuple[int, bytes, bytes]:
    cmd = ["sftp", "-F", FILES_SSH_CONFIG, "-b", "-", "-o", "BatchMode=yes"]
    if use_mux:
        cmd.extend(_SFTP_CTL_OPTS)
        cmd.extend(["-o", f"ControlPath={_sftp_control_path()}"])
    else:
        cmd.extend(["-o", "ControlMaster=no", "-o", "ConnectTimeout=8"])
    cmd.append(alias)
    proc = await asyncio.create_subprocess_exec(
        *cmd,
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    try:
        out, err = await asyncio.wait_for(proc.communicate(batch), timeout=600)
    except asyncio.TimeoutError:
        proc.kill()
        await proc.wait()
        raise FilesBackendError("sftp timed out")
    return proc.returncode, out or b"", err or b""


async def _sftp_batch(alias: str, batch: bytes) -> str:
    """Run one SFTP batch using SSH ControlMaster multiplexing for low latency."""
    rc, out, err = await _run_sftp(alias, batch, use_mux=True)
    if rc == 255:
        err_txt = err.decode("utf-8", "replace")
        if any(tok in err_txt.lower() for tok in ("control", "mux", "broken pipe", "closed by remote")):
            rc, out, err = await _run_sftp(alias, batch, use_mux=False)
    if rc != 0:
        lines = [ln for ln in err.decode("utf-8", "replace").splitlines()
                 if ln.strip() and not ln.startswith("sftp>")]
        tail = [ln for ln in lines if "Connecting to" not in ln][-2:]
        raise FilesBackendError("sftp rc=%s: %s" % (rc, " | ".join(tail)[:240]))
    return out.decode("utf-8", "replace")


def _remote_dir(rel_dir: str = "") -> str:
    base = "tailremote-files"
    return f"{base}/{rel_dir}" if rel_dir else base


def _join_local_safe(base_dir: str, rel_dir: str = "", name: str = "") -> str:
    os.makedirs(base_dir, exist_ok=True)
    base_real = os.path.realpath(base_dir)
    cur = base_real
    segs = ([s for s in rel_dir.split("/") if s] if rel_dir else []) + ([name] if name else [])
    for seg in segs:
        nxt = os.path.join(cur, seg)
        if os.path.islink(nxt):
            raise ValueError("symlinks are not permitted")
        cur = nxt
    parent_real = os.path.realpath(os.path.dirname(cur))
    if parent_real != base_real and not parent_real.startswith(base_real + os.sep):
        raise ValueError("path escapes root")
    return cur


async def files_ls(target: str, backend, rel_dir: str = "", fresh: bool = False) -> list:
    now = time.monotonic()
    ck = (target, rel_dir)
    if not fresh:
        hit = _FILES_LS_CACHE.get(ck)
        if hit and now - hit[0] < 2.0:
            return hit[1]
    kind, arg = backend
    entries = []
    if kind == "local":
        dir_path = _join_local_safe(arg, rel_dir)
        if not os.path.isdir(dir_path):
            if not rel_dir:
                os.makedirs(dir_path, exist_ok=True)
            else:
                raise FilesBackendError("directory not found")

        def _scan():
            out_list = []
            for name in sorted(os.listdir(dir_path)):
                if name.startswith("."):
                    continue
                p = os.path.join(dir_path, name)
                if os.path.islink(p):
                    continue
                try:
                    st = os.stat(p)
                except OSError:
                    continue
                if os.path.isdir(p):
                    out_list.append({
                        "name": name, "isDir": True, "size": 0,
                        "mtime": int(st.st_mtime), "mtimeText": "",
                        "ext": "", "previewable": False,
                    })
                elif os.path.isfile(p):
                    ext = _file_ext(name)
                    out_list.append({
                        "name": name, "isDir": False, "size": st.st_size,
                        "mtime": int(st.st_mtime), "mtimeText": "",
                        "ext": ext, "previewable": ext in _PREVIEW_MIMES,
                    })
            return out_list

        entries = await asyncio.to_thread(_scan)
    else:
        rdir = _remote_dir(rel_dir)
        mkdir_cmd = '-mkdir "tailremote-files"\n' if not rel_dir else ""
        out = await _sftp_batch(arg, (f'{mkdir_cmd}cd "{rdir}"\nls -ln\n').encode())
        for line in out.splitlines():
            line = line.strip()
            if not line or line[0] not in ("-", "d"):
                continue
            fields = line.split(None, 8)
            if len(fields) < 9:
                continue
            name = fields[8]
            if name in (".", "..") or name.startswith("."):
                continue
            is_dir = line.startswith("d")
            try:
                sz = 0 if is_dir else int(fields[4])
            except ValueError:
                sz = 0
            mtime, mtime_txt = _parse_ls_mtime(fields[5], fields[6], fields[7])
            ext = "" if is_dir else _file_ext(name)
            entries.append({
                "name": name,
                "isDir": is_dir,
                "size": sz,
                "mtime": mtime,
                "mtimeText": mtime_txt,
                "ext": ext,
                "previewable": (not is_dir) and (ext in _PREVIEW_MIMES),
            })
    _FILES_LS_CACHE[ck] = (now, entries)
    return entries


async def files_upload(target: str, backend, name: str, reader, body_meta, rel_dir: str = "") -> dict:
    kind, arg = backend
    is_chunked, content_length = body_meta
    if content_length is not None and content_length > FILES_MAX_BYTES:
        return {"http": "413 Payload Too Large", "error": "file too large"}
    spool_dir = os.path.join(SPOOL_ROOT, target)
    os.makedirs(spool_dir, exist_ok=True)
    try:
        need = min(content_length or FILES_MAX_BYTES, FILES_MAX_BYTES) + FILES_DISK_MARGIN
        if shutil.disk_usage(spool_dir).free < need:
            return {"http": "507 Insufficient Storage", "error": "gateway spool full"}
    except OSError:
        pass
    token = secrets.token_hex(6)
    tmp = os.path.join(spool_dir, ".up-%s.part" % token)
    written = 0
    try:
        try:
            fh = open(tmp, "wb")
            try:
                buf = bytearray()
                async def flush_buf():
                    nonlocal buf
                    if buf:
                        data = bytes(buf)
                        buf.clear()
                        await asyncio.to_thread(fh.write, data)

                if is_chunked:
                    while True:
                        sz_line = await asyncio.wait_for(reader.readline(), 30)
                        if not sz_line.endswith(b"\r\n") or len(sz_line) > MAX_HEADER_LINE:
                            raise BadRequest("invalid chunk size line")
                        try:
                            sz = int(sz_line.strip().split(b";", 1)[0], 16)
                        except ValueError:
                            raise BadRequest("invalid chunk size")
                        if sz < 0:
                            raise BadRequest("invalid chunk size")
                        if sz == 0:
                            break
                        remaining = sz
                        while remaining:
                            piece = await asyncio.wait_for(reader.read(min(_IO_CHUNK, remaining)), 30)
                            if not piece:
                                raise BadRequest("body shorter than chunk size")
                            written += len(piece)
                            if written > FILES_MAX_BYTES:
                                return {"http": "413 Payload Too Large", "error": "file too large"}
                            buf.extend(piece)
                            if len(buf) >= _IO_CHUNK:
                                await flush_buf()
                            remaining -= len(piece)
                        if await asyncio.wait_for(reader.readexactly(2), 30) != b"\r\n":
                            raise BadRequest("invalid chunk terminator")
                    await flush_buf()
                elif content_length is not None:
                    remaining = content_length
                    while remaining:
                        chunk = await asyncio.wait_for(reader.read(min(_IO_CHUNK, remaining)), 30)
                        if not chunk:
                            raise BadRequest("body shorter than content-length")
                        written += len(chunk)
                        remaining -= len(chunk)
                        buf.extend(chunk)
                        if len(buf) >= _IO_CHUNK:
                            await flush_buf()
                    await flush_buf()
                else:
                    return {"http": "411 Length Required", "error": "content-length required"}
            finally:
                await asyncio.to_thread(fh.close)
        except (BadRequest, asyncio.TimeoutError, ValueError) as exc:
            return {"http": "400 Bad Request", "error": str(exc)[:200] or "transfer failed"}
        except (asyncio.IncompleteReadError, EOFError):
            return {"http": "400 Bad Request", "error": "connection closed mid-body"}
        except OSError as exc:
            return {"http": "502 Bad Gateway", "error": _scrub(str(exc))[:300]}

        await _push_spool_to_backend(kind, arg, tmp, rel_dir, name, token)
        _invalidate_ls_cache(target)
        return {"ok": True, "name": name, "dir": rel_dir, "size": written}
    except (FilesBackendError, OSError, ValueError) as exc:
        return {"http": "502 Bad Gateway",
                "error": _scrub(str(exc), arg if kind == "local" else None)[:300]}
    finally:
        try:
            os.remove(tmp)
        except OSError:
            pass


async def _push_spool_to_backend(kind: str, arg: str, tmp_path: str, rel_dir: str, name: str, token: str):
    if kind == "local":
        dest_dir = _join_local_safe(arg, rel_dir)
        os.makedirs(dest_dir, exist_ok=True)
        dest_path = _join_local_safe(arg, rel_dir, name)
        staged = os.path.join(dest_dir, ".%s.part" % token)
        try:
            await asyncio.to_thread(shutil.copyfile, tmp_path, staged)
            os.replace(staged, dest_path)
        finally:
            try:
                os.remove(staged)
            except OSError:
                pass
    else:
        rdir = _remote_dir(rel_dir)
        rpart = f"{rdir}/.{token}.part"
        rdest = f"{rdir}/{name}"
        mkdirs = '-mkdir "tailremote-files"\n'
        if rel_dir:
            acc = "tailremote-files"
            for seg in rel_dir.split("/"):
                acc = f"{acc}/{seg}"
                mkdirs += f'-mkdir "{acc}"\n'
        # Try fast single-batch put + atomic rename first
        try:
            await _sftp_batch(arg, (f'{mkdirs}put "{tmp_path}" "{rpart}"\nrename "{rpart}" "{rdest}"\n').encode())
            return
        except FilesBackendError:
            pass
        # Fallback for SFTP servers (e.g. Windows OpenSSH) that refuse rename-over-existing:
        # Check if rpart made it; if not, put then rm+rename.
        try:
            await _sftp_batch(arg, (f'-rm "{rdest}"\nrename "{rpart}" "{rdest}"\n').encode())
            return
        except FilesBackendError:
            try:
                await _sftp_batch(arg, (f'{mkdirs}put "{tmp_path}" "{rpart}"\n-rm "{rdest}"\nrename "{rpart}" "{rdest}"\n').encode())
                return
            except FilesBackendError:
                try:
                    await _sftp_batch(arg, (f'-rm "{rpart}"\n').encode())
                except FilesBackendError:
                    pass
                raise


async def _pull_backend_to_spool(target: str, backend, rel_dir: str, name: str) -> Tuple[Optional[str], Optional[dict], bool]:
    """Return (local_file_path, error_dict_or_none, should_delete_after)."""
    kind, arg = backend
    if kind == "local":
        try:
            path_local = _join_local_safe(arg, rel_dir, name)
        except ValueError as exc:
            return None, {"http": "400 Bad Request", "error": str(exc)}, False
        if not os.path.isfile(path_local) or os.path.islink(path_local):
            return None, {"http": "404 Not Found", "error": "not found"}, False
        return path_local, None, False

    spool_dir = os.path.join(SPOOL_ROOT, target)
    os.makedirs(spool_dir, exist_ok=True)
    try:
        if shutil.disk_usage(spool_dir).free < FILES_MAX_BYTES + FILES_DISK_MARGIN:
            return None, {"http": "507 Insufficient Storage", "error": "gateway spool full"}, False
    except OSError:
        pass
    token = secrets.token_hex(6)
    tmp = os.path.join(spool_dir, ".dl-%s.part" % token)
    rdir = _remote_dir(rel_dir)
    try:
        listing = await _sftp_batch(arg, (f'cd "{rdir}"\nls -ln\n').encode())
    except FilesBackendError as exc:
        low = str(exc).lower()
        if "not found" in low or "no such" in low:
            return None, {"http": "404 Not Found", "error": "not found"}, False
        return None, {"http": "502 Bad Gateway", "error": _scrub(str(exc))[:300]}, False
    rsize = None
    for line in listing.splitlines():
        line = line.strip()
        if line[:1] in ("-", "l"):
            fields = line.split(None, 8)
            if len(fields) >= 9 and fields[8].split(" -> ")[0] == name:
                if line.startswith("l"):
                    return None, {"http": "404 Not Found", "error": "not found"}, False
                rsize = int(fields[4])
                break
    if rsize is None:
        return None, {"http": "404 Not Found", "error": "not found"}, False
    if rsize > FILES_MAX_BYTES:
        return None, {"http": "413 Payload Too Large", "error": "file too large"}, False
    try:
        await _sftp_batch(arg, (f'get "{rdir}/{name}" "{tmp}"\n').encode())
    except FilesBackendError as exc:
        try:
            os.remove(tmp)
        except OSError:
            pass
        low = str(exc).lower()
        if "not found" in low or "no such" in low:
            return None, {"http": "404 Not Found", "error": "not found"}, False
        return None, {"http": "502 Bad Gateway", "error": _scrub(str(exc))[:300]}, False
    return tmp, None, True


async def files_download(target: str, backend, name: str, writer, rel_dir: str = "", inline: bool = False) -> dict:
    kind, arg = backend
    tmp, err, delete_after = await _pull_backend_to_spool(target, backend, rel_dir, name)
    if err:
        return err
    sent = 0
    try:
        size = os.path.getsize(tmp)
        if size > FILES_MAX_BYTES:
            return {"http": "413 Payload Too Large", "error": "file too large"}
        ext = _file_ext(name)
        if inline and ext in _PREVIEW_MIMES:
            ctype = _PREVIEW_MIMES[ext]
            disp = "inline"
            extra_sec = [
                "Content-Security-Policy: default-src 'none'; img-src 'self'; media-src 'self'; style-src 'none'; script-src 'none'; sandbox",
            ]
        else:
            ctype = "application/octet-stream"
            disp = ('attachment; filename="tr-download"; filename*=UTF-8\'\'%s' % urllib.parse.quote(name))
            extra_sec = []
        hdrs = [
            "HTTP/1.1 200 OK",
            f"Content-Type: {ctype}",
            f"Content-Length: {size}",
            "Connection: close",
            "Cache-Control: no-store",
            "X-Content-Type-Options: nosniff",
            f"Content-Disposition: {disp}",
        ] + extra_sec
        fh = open(tmp, "rb")
        try:
            try:
                writer.write(("\r\n".join(hdrs) + "\r\n\r\n").encode("latin1"))
                await writer.drain()
            except (ConnectionError, OSError):
                return {"streamed": 0}
            while True:
                try:
                    chunk = await asyncio.to_thread(fh.read, _IO_CHUNK)
                except OSError:
                    break
                if not chunk:
                    break
                try:
                    writer.write(chunk)
                    await writer.drain()
                except (ConnectionError, OSError):
                    break
                sent += len(chunk)
        finally:
            await asyncio.to_thread(fh.close)
        return {"streamed": sent}
    except OSError as exc:
        return {"http": "502 Bad Gateway",
                "error": _scrub(str(exc), arg if kind == "local" else None)[:300]}
    finally:
        if delete_after and tmp:
            try:
                os.remove(tmp)
            except OSError:
                pass


async def _sftp_delete_recursive(alias: str, remote_path: str, depth: int = 0):
    if depth > 8:
        raise FilesBackendError("directory too deep")
    # Try deleting as a file or empty dir first
    try:
        await _sftp_batch(alias, (f'rm "{remote_path}"\n').encode())
        return
    except FilesBackendError:
        pass
    try:
        await _sftp_batch(alias, (f'rmdir "{remote_path}"\n').encode())
        return
    except FilesBackendError:
        pass
    # Non-empty directory: list children via SFTP and remove recursively
    out = await _sftp_batch(alias, (f'cd "{remote_path}"\nls -ln\n').encode())
    file_cmds = []
    subdirs = []
    for line in out.splitlines():
        line = line.strip()
        if not line or line[0] not in ("-", "d", "l"):
            continue
        fields = line.split(None, 8)
        if len(fields) < 9:
            continue
        cname = fields[8].split(" -> ")[0]
        if cname in (".", ".."):
            continue
        child_path = f"{remote_path}/{cname}"
        if line.startswith("d"):
            subdirs.append(child_path)
        else:
            file_cmds.append(f'-rm "{child_path}"\n')
    if file_cmds:
        await _sftp_batch(alias, "".join(file_cmds).encode())
    for sd in subdirs:
        await _sftp_delete_recursive(alias, sd, depth + 1)
    await _sftp_batch(alias, (f'rmdir "{remote_path}"\n').encode())


async def files_delete(target: str, backend, name: str, rel_dir: str = "") -> dict:
    cand = _join_rel_guard_cand(rel_dir, name)
    if _files_protected_violation(str(name)) or _files_protected_violation(cand):
        return _files_forbidden_resp(cand if _files_protected_violation(cand) else str(name))
    kind, arg = backend
    _invalidate_ls_cache(target)
    if kind == "local":
        p = _join_local_safe(arg, rel_dir, name)
        if os.path.islink(p):
            return {"ok": True}
        if os.path.isfile(p):
            os.remove(p)
        elif os.path.isdir(p):
            await asyncio.to_thread(shutil.rmtree, p)
        return {"ok": True}
    await _sftp_delete_recursive(arg, f"{_remote_dir(rel_dir)}/{name}")
    return {"ok": True}


async def files_batch_delete(target: str, backend, names: List[str], rel_dir: str = "") -> dict:
    for raw_n in names[:100]:
        cand = _join_rel_guard_cand(rel_dir, raw_n)
        if _files_protected_violation(str(raw_n)) or _files_protected_violation(cand):
            return _files_forbidden_resp(cand if _files_protected_violation(cand) else str(raw_n))
    clean_names = [sanitize_file_name(n) for n in names[:100]]
    if not clean_names:
        return {"ok": True, "deleted": 0}
    kind, arg = backend
    _invalidate_ls_cache(target)
    if kind == "local":
        for n in clean_names:
            p = _join_local_safe(arg, rel_dir, n)
            if os.path.islink(p):
                continue
            if os.path.isfile(p):
                os.remove(p)
            elif os.path.isdir(p):
                await asyncio.to_thread(shutil.rmtree, p)
        return {"ok": True, "deleted": len(clean_names)}
    # Try single SFTP batch for files first, then fallback recursively for any directories
    rdir = _remote_dir(rel_dir)
    batch = "".join(f'-rm "{rdir}/{n}"\n-rmdir "{rdir}/{n}"\n' for n in clean_names)
    await _sftp_batch(arg, batch.encode())
    # Verify if any non-empty directories remain and remove recursively
    remaining = {e["name"] for e in await files_ls(target, backend, rel_dir, fresh=True)}
    for n in clean_names:
        if n in remaining:
            await _sftp_delete_recursive(arg, f"{rdir}/{n}")
    _invalidate_ls_cache(target)
    return {"ok": True, "deleted": len(clean_names)}


async def files_mkdir(target: str, backend, name: str, rel_dir: str = "") -> dict:
    kind, arg = backend
    _invalidate_ls_cache(target)
    if kind == "local":
        p = _join_local_safe(arg, rel_dir, name)
        os.makedirs(p, exist_ok=True)
        return {"ok": True, "name": name}
    rdir = _remote_dir(rel_dir)
    await _sftp_batch(arg, (f'-mkdir "tailremote-files"\nmkdir "{rdir}/{name}"\n').encode())
    return {"ok": True, "name": name}


async def files_rename(target: str, backend, old_name: str, new_name: str, rel_dir: str = "") -> dict:
    for raw_n in (old_name, new_name):
        cand = _join_rel_guard_cand(rel_dir, raw_n)
        if _files_protected_violation(str(raw_n)) or _files_protected_violation(cand):
            return _files_forbidden_resp(cand if _files_protected_violation(cand) else str(raw_n))
    kind, arg = backend
    _invalidate_ls_cache(target)
    if old_name == new_name:
        return {"ok": True, "name": new_name}
    if kind == "local":
        src = _join_local_safe(arg, rel_dir, old_name)
        dst = _join_local_safe(arg, rel_dir, new_name)
        if not os.path.exists(src):
            return {"http": "404 Not Found", "error": "not found"}
        if os.path.exists(dst):
            return {"http": "409 Conflict", "error": "target name already exists"}
        os.rename(src, dst)
        return {"ok": True, "name": new_name}
    rdir = _remote_dir(rel_dir)
    await _sftp_batch(arg, (f'rename "{rdir}/{old_name}" "{rdir}/{new_name}"\n').encode())
    return {"ok": True, "name": new_name}


async def files_copy_to(src_target: str, src_backend, rel_dir: str, name: str,
                        dest_target: str, dest_backend, dest_dir: str) -> dict:
    tmp, err, delete_after = await _pull_backend_to_spool(src_target, src_backend, rel_dir, name)
    if err:
        return err
    try:
        size = os.path.getsize(tmp)
        if size > FILES_MAX_BYTES:
            return {"http": "413 Payload Too Large", "error": "file too large"}
        token = secrets.token_hex(6)
        await _push_spool_to_backend(dest_backend[0], dest_backend[1], tmp, dest_dir, name, token)
        _invalidate_ls_cache(dest_target)
        return {"ok": True, "name": name, "destTarget": dest_target, "destDir": dest_dir, "size": size}
    finally:
        if delete_after and tmp:
            try:
                os.remove(tmp)
            except OSError:
                pass


async def files_spool_sweeper():
    while True:
        try:
            now = time.time()
            for root, _dirs, files in os.walk(SPOOL_ROOT):
                for f in files:
                    if not f.endswith(".part"):
                        continue
                    p = os.path.join(root, f)
                    try:
                        if now - os.stat(p).st_mtime > 3600:
                            os.remove(p)
                    except OSError:
                        pass
        except OSError:
            pass
        await asyncio.sleep(1800)


def files_ui_html(target: str, portal_port: int) -> bytes:
    tpl = _load_template("files_ui.html", "")
    max_mb = max(1, FILES_MAX_BYTES // (1024 * 1024))
    if tpl:
        page = (
            tpl.replace("__TARGET__", html.escape(target, quote=True))
               .replace("__PORTAL_PORT__", str(int(portal_port)))
               .replace("__MAX_MB__", str(max_mb))
        )
        return page.encode("utf-8")
    t_esc = html.escape(target, quote=True)
    return f"<!doctype html><html><body><h2>Files - {t_esc}</h2></body></html>".encode("utf-8")


# ---------------------------------------------------------------------------
# Haven-style full directory browser, text editor, chmod & cross-host clipboard
# ---------------------------------------------------------------------------
_WIN_PS_ENUM_B64 = base64.b64encode(
    (
        '[Console]::OutputEncoding=[System.Text.Encoding]::UTF8;'
        '$ProgressPreference="SilentlyContinue";'
        '$inObj=[Console]::In.ReadLine()|ConvertFrom-Json;'
        'if($inObj.mk){New-Item -ItemType Directory -Path $inObj.mk -Force -EA 0|Out-Null}'
        'if($inObj.p -eq "/"){'
        '  [Console]::WriteLine("CWD\t/");'
        '  foreach($dr in [System.IO.DriveInfo]::GetDrives()){'
        '    if($dr.IsReady){'
        '      $n=$dr.Name.TrimEnd("\\");'
        '      [Console]::WriteLine("1\t0\t0\t0\t0\t$n")'
        '    }'
        '  }'
        '  exit 0'
        '}'
        '$d=[System.IO.DirectoryInfo]::new($inObj.p);'
        'if(-not $d.Exists){[Console]::Error.WriteLine("directory not found");exit 2}'
        '$full="/" + ($d.FullName -replace "\\\\","/");'
        'if($full -match "^/[A-Za-z]:$"){$full+="/"}'
        '[Console]::WriteLine("CWD\t$full");'
        'foreach($f in $d.EnumerateFileSystemInfos()){'
        '  $a=[int]$f.Attributes;'
        '  $isD=if(($a -band 16) -ne 0){1}else{0};'
        '  $isL=if(($a -band 1024) -ne 0){1}else{0};'
        '  $isH=if(($a -band 2) -ne 0){1}else{0};'
        '  $sz=if($isD -eq 1){0}else{try{([System.IO.FileInfo]$f).Length}catch{0}};'
        '  $mt=try{[int][DateTimeOffset]::new($f.LastWriteTimeUtc).ToUnixTimeSeconds()}catch{0};'
        '  [Console]::WriteLine("$isD\t$isL\t$isH\t$sz\t$mt\t$($f.Name)")'
        '}'
    ).encode("utf-16le")
).decode("ascii")


async def _win_fast_ssh_ls(alias: str, req_path: str, home: str) -> Optional[Tuple[str, list]]:
    """Single-RTT Windows directory enumeration via SSH + DirectoryInfo (avoids 16-RTT SFTP ls -la)."""
    dropbox_sftp = (home.rstrip("/") + "/tailremote-files") if home != "/" else "/tailremote-files"
    mk_win = ""
    if req_path == "/":
        win_p = "/"
    else:
        stripped = req_path.lstrip("/")
        win_p = stripped.replace("/", "\\")
        if re.fullmatch(r"[A-Za-z]:", win_p):
            win_p += "\\"
        if req_path == dropbox_sftp:
            mk_win = win_p

    cmd = [
        "ssh", "-F", FILES_SSH_CONFIG, "-o", "BatchMode=yes",
        "-o", "ConnectTimeout=8", "-o", "ServerAliveInterval=15",
        alias, f"powershell -NoProfile -NonInteractive -EncodedCommand {_WIN_PS_ENUM_B64}",
    ]
    proc = await asyncio.create_subprocess_exec(
        *cmd,
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    stdin_payload = (json.dumps({"p": win_p, "mk": mk_win}) + "\n").encode("utf-8")
    try:
        out_b, err_b = await asyncio.wait_for(proc.communicate(stdin_payload), timeout=25)
    except asyncio.TimeoutError:
        proc.kill()
        await proc.wait()
        return None
    if proc.returncode == 2:
        raise FilesBackendError("directory not found")
    if proc.returncode != 0:
        return None

    actual_cwd = req_path
    entries = []
    for ln in out_b.decode("utf-8", "replace").splitlines():
        if not ln:
            continue
        if ln.startswith("CWD\t"):
            c_val = ln[4:].strip()
            if c_val:
                actual_cwd = c_val
            continue
        parts = ln.split("\t", 5)
        if len(parts) != 6:
            continue
        is_dir = parts[0] == "1"
        is_link = parts[1] == "1"
        is_hid_attr = parts[2] == "1"
        try:
            sz = 0 if is_dir else int(parts[3])
        except ValueError:
            sz = 0
        try:
            mtime = int(parts[4]) or None
        except ValueError:
            mtime = None
        name = parts[5].rstrip("\r")
        if not name or name in (".", ".."):
            continue
        ext = "" if is_dir else _file_ext(name)
        if actual_cwd == "/" and re.fullmatch(r"[A-Za-z]:", name):
            entry_path = f"/{name}/"
            is_dir = True
        else:
            entry_path = (actual_cwd.rstrip("/") + "/" + name) if actual_cwd != "/" else ("/" + name)
        entries.append({
            "name": name,
            "path": entry_path,
            "isDir": is_dir,
            "isLink": is_link,
            "hidden": is_hid_attr or name.startswith((".", "$")),
            "size": sz,
            "mtime": mtime,
            "mtimeText": "",
            "perms": "drwxr-xr-x" if is_dir else "-rw-r--r--",
            "mode": None,
            "ext": ext,
            "previewable": (not is_dir) and (not is_link) and (ext in _PREVIEW_MIMES),
            "editable": (not is_link) and _is_editable_entry(name, ext, sz, is_dir),
        })
    return actual_cwd, entries


async def _fetch_sftp_browse_uncached(target: str, alias: str, req_path: str,
                                      home: str, is_win: bool) -> dict:
    if is_win:
        fast = await _win_fast_ssh_ls(alias, req_path, home)
        if fast is not None:
            actual_cwd, entries = fast
            res = {
                "cwd": actual_cwd,
                "parent": _parent_of_path(actual_cwd),
                "home": home,
                "osKind": "windows",
                "canChmod": False,
                "bookmarks": _build_bookmarks("sftp", home, True),
                "entries": entries,
            }
            _FILES_LS_CACHE[(target, "browse:" + req_path)] = (time.monotonic(), res)
            return res

    dropbox_path = (home.rstrip("/") + "/tailremote-files") if home != "/" else "/tailremote-files"
    pre_mkdir = f'-mkdir "{dropbox_path}"\n' if req_path == dropbox_path else ""
    out = await _sftp_batch(alias, (f'{pre_mkdir}cd "{req_path}"\npwd\nls -la\n').encode("utf-8"))
    actual_cwd = req_path
    entries = []
    for raw_ln in out.splitlines():
        ln = raw_ln.strip()
        if not ln or ln.startswith("sftp>"):
            continue
        if "Remote working directory:" in ln:
            parsed_cwd = ln.split("Remote working directory:", 1)[1].strip()
            if parsed_cwd:
                if re.fullmatch(r"/[A-Za-z]:", parsed_cwd):
                    parsed_cwd += "/"
                actual_cwd = parsed_cwd
            continue
        m = _LS_LINE_RE.match(ln)
        if not m:
            continue
        perms, sz_s, mon_s, day_s, yr_tm, raw_name = m.groups()
        is_link = perms.startswith("l")
        name = raw_name.split(" -> ", 1)[0] if is_link else raw_name
        if name in (".", "..") or not name:
            continue
        is_dir = perms.startswith("d")
        if actual_cwd == "/" and is_win and re.fullmatch(r"[A-Za-z]:", name):
            is_dir = True
        try:
            sz = 0 if is_dir else int(sz_s)
        except ValueError:
            sz = 0
        mtime, mtime_txt = _parse_ls_mtime(mon_s, day_s, yr_tm)
        ext = "" if is_dir else _file_ext(name)
        octal_mode = _perms_to_octal(perms)
        if actual_cwd == "/" and re.fullmatch(r"[A-Za-z]:", name):
            entry_path = f"/{name}/"
        else:
            entry_path = (actual_cwd.rstrip("/") + "/" + name) if actual_cwd != "/" else ("/" + name)
        entries.append({
            "name": name,
            "path": entry_path,
            "isDir": is_dir,
            "isLink": is_link,
            "hidden": name.startswith(".") or (is_win and name.startswith("$")),
            "size": sz,
            "mtime": mtime,
            "mtimeText": mtime_txt,
            "perms": perms,
            "mode": octal_mode,
            "ext": ext,
            "previewable": (not is_dir) and (not is_link) and (ext in _PREVIEW_MIMES),
            "editable": (not is_link) and _is_editable_entry(name, ext, sz, is_dir),
        })

    res = {
        "cwd": actual_cwd,
        "parent": _parent_of_path(actual_cwd),
        "home": home,
        "osKind": "windows" if is_win else "linux",
        "canChmod": not is_win,
        "bookmarks": _build_bookmarks("sftp", home, is_win),
        "entries": entries,
    }
    _FILES_LS_CACHE[(target, "browse:" + req_path)] = (time.monotonic(), res)
    return res


def _spawn_sftp_browse_task(ck: Tuple[str, str], target: str, alias: str,
                            req_path: str, home: str, is_win: bool) -> asyncio.Task:
    existing = _FILES_INFLIGHT.get(ck)
    if existing is not None and not existing.done():
        return existing

    async def _runner():
        try:
            return await _fetch_sftp_browse_uncached(target, alias, req_path, home, is_win)
        finally:
            _FILES_INFLIGHT.pop(ck, None)

    t = asyncio.create_task(_runner())
    _FILES_INFLIGHT[ck] = t
    return t


async def files_browse_ls(target: str, backend, raw_path: str = "", fresh: bool = False) -> dict:
    kind, arg = backend
    now = time.monotonic()
    if kind == "local":
        fs_dir, vpath = _join_local_vpath(arg, raw_path)
        if not os.path.isdir(fs_dir):
            if vpath == "/":
                os.makedirs(fs_dir, exist_ok=True)
            else:
                raise FilesBackendError("directory not found")
        ck = (target, "browse:" + vpath)
        if not fresh:
            hit = _FILES_LS_CACHE.get(ck)
            if hit and now - hit[0] < _FILES_CACHE_FRESH_SEC:
                return hit[1]

        def _scan_local():
            out_list = []
            for name in sorted(os.listdir(fs_dir)):
                p = os.path.join(fs_dir, name)
                is_link = os.path.islink(p)
                if is_link:
                    continue
                try:
                    st = os.stat(p)
                except OSError:
                    continue
                is_dir = stat.S_ISDIR(st.st_mode)
                if not (is_dir or stat.S_ISREG(st.st_mode)):
                    continue
                perms, octal_mode = _stat_to_perms(st.st_mode)
                sz = 0 if is_dir else st.st_size
                ext = "" if is_dir else _file_ext(name)
                entry_path = (vpath.rstrip("/") + "/" + name) if vpath != "/" else ("/" + name)
                out_list.append({
                    "name": name,
                    "path": entry_path,
                    "isDir": is_dir,
                    "isLink": False,
                    "hidden": name.startswith("."),
                    "size": sz,
                    "mtime": int(st.st_mtime),
                    "mtimeText": "",
                    "perms": perms,
                    "mode": octal_mode,
                    "ext": ext,
                    "previewable": (not is_dir) and (ext in _PREVIEW_MIMES),
                    "editable": _is_editable_entry(name, ext, sz, is_dir),
                })
            return out_list

        entries = await asyncio.to_thread(_scan_local)
        res = {
            "cwd": vpath,
            "parent": _parent_of_path(vpath),
            "home": "/",
            "osKind": "local",
            "canChmod": True,
            "bookmarks": _build_bookmarks("local", "/", False),
            "entries": entries,
        }
        _FILES_LS_CACHE[ck] = (now, res)
        return res

    home, is_win = await _get_sftp_home(arg)
    req_path = normalize_sftp_path(raw_path, home)
    ck = (target, "browse:" + req_path)
    if not fresh:
        hit = _FILES_LS_CACHE.get(ck)
        if hit:
            age = now - hit[0]
            if age < _FILES_CACHE_FRESH_SEC:
                return hit[1]
            if age < _FILES_CACHE_STALE_SEC:
                t_bg = _spawn_sftp_browse_task(ck, target, arg, req_path, home, is_win)
                t_bg.add_done_callback(lambda fut: fut.exception() if not fut.cancelled() else None)
                return hit[1]

    task = _spawn_sftp_browse_task(ck, target, arg, req_path, home, is_win)
    return await asyncio.shield(task)


async def _push_spool_to_fullpath(backend, tmp_path: str, dest_full_path: str,
                                  token: str, ensure_parents: str = ""):
    kind, arg = backend
    if kind == "local":
        fs_dest, vpath = _join_local_vpath(arg, dest_full_path)
        if vpath == "/":
            raise ValueError("cannot overwrite root directory")
        dest_dir = os.path.dirname(fs_dest)
        os.makedirs(dest_dir, exist_ok=True)
        staged = os.path.join(dest_dir, f".{token}.part")
        try:
            await asyncio.to_thread(shutil.copyfile, tmp_path, staged)
            os.replace(staged, fs_dest)
        finally:
            try:
                os.remove(staged)
            except OSError:
                pass
        return

    home, _ = await _get_sftp_home(arg)
    rdest = _assert_safe_sftp_path(normalize_sftp_path(dest_full_path, home))
    if _is_protected_root(rdest) or _files_protected_violation(rdest, home=home):
        raise PermissionError(f"protected path: {rdest}")
    rdir = posixpath.dirname(rdest.rstrip("/")) or "/"
    if re.fullmatch(r"/[A-Za-z]:", rdir):
        rdir += "/"
    rpart = _assert_safe_sftp_path((rdir.rstrip("/") + f"/.{token}.part") if rdir != "/" else f"/.{token}.part")
    mkdirs = ""
    if ensure_parents:
        base_p = _assert_safe_sftp_path(normalize_sftp_path(ensure_parents, home).rstrip("/"))
        rel_rem = rdir[len(base_p):].strip("/") if rdir.startswith(base_p) else ""
        acc = base_p
        for seg in [s for s in rel_rem.split("/") if s]:
            acc = _assert_safe_sftp_path(f"{acc}/{seg}" if acc != "/" else f"/{seg}")
            mkdirs += f'-mkdir "{acc}"\n'

    try:
        await _sftp_batch(arg, (f'{mkdirs}put "{tmp_path}" "{rpart}"\nrename "{rpart}" "{rdest}"\n').encode("utf-8"))
        return
    except FilesBackendError:
        pass
    try:
        await _sftp_batch(arg, (f'-rm "{rdest}"\nrename "{rpart}" "{rdest}"\n').encode("utf-8"))
        return
    except FilesBackendError:
        try:
            await _sftp_batch(arg, (f'{mkdirs}put "{tmp_path}" "{rpart}"\n-rm "{rdest}"\nrename "{rpart}" "{rdest}"\n').encode("utf-8"))
            return
        except FilesBackendError:
            try:
                await _sftp_batch(arg, (f'-rm "{rpart}"\n').encode("utf-8"))
            except FilesBackendError:
                pass
            raise


async def _pull_fullpath_to_spool(target: str, backend, full_path: str,
                                  max_bytes: Optional[int] = None) -> Tuple[Optional[str], Optional[dict], bool, str]:
    """Return (local_file_path, error_dict_or_none, should_delete_after, basename)."""
    limit = max_bytes if max_bytes is not None else FILES_MAX_BYTES
    kind, arg = backend
    if kind == "local":
        try:
            path_local, vpath = _join_local_vpath(arg, full_path)
        except ValueError as exc:
            return None, {"http": "400 Bad Request", "error": str(exc)}, False, ""
        if vpath == "/" or not os.path.isfile(path_local) or os.path.islink(path_local):
            return None, {"http": "404 Not Found", "error": "not found"}, False, ""
        if os.path.getsize(path_local) > limit:
            return None, {"http": "413 Payload Too Large", "error": "file too large"}, False, ""
        return path_local, None, False, os.path.basename(path_local)

    home, _ = await _get_sftp_home(arg)
    rpath = normalize_sftp_path(full_path, home)
    if _is_protected_root(rpath):
        return None, {"http": "400 Bad Request", "error": "not a file"}, False, ""
    rdir = _parent_of_path(rpath) or "/"
    bname = posixpath.basename(rpath.rstrip("/"))
    spool_dir = os.path.join(SPOOL_ROOT, target)
    os.makedirs(spool_dir, exist_ok=True)
    try:
        if shutil.disk_usage(spool_dir).free < min(limit, FILES_MAX_BYTES) + FILES_DISK_MARGIN:
            return None, {"http": "507 Insufficient Storage", "error": "gateway spool full"}, False, bname
    except OSError:
        pass

    try:
        listing = await _sftp_batch(arg, (f'cd "{rdir}"\nls -la\n').encode("utf-8"))
    except FilesBackendError as exc:
        low = str(exc).lower()
        if "not found" in low or "no such" in low:
            return None, {"http": "404 Not Found", "error": "not found"}, False, bname
        return None, {"http": "502 Bad Gateway", "error": _scrub(str(exc))[:300]}, False, bname

    rsize = None
    for raw_ln in listing.splitlines():
        m = _LS_LINE_RE.match(raw_ln.strip())
        if not m:
            continue
        perms, sz_s, _mo, _da, _yt, raw_name = m.groups()
        cand = raw_name.split(" -> ", 1)[0] if perms.startswith("l") else raw_name
        if cand == bname:
            if perms.startswith(("l", "d")):
                return None, {"http": "404 Not Found", "error": "not a regular file"}, False, bname
            rsize = int(sz_s)
            break
    if rsize is None:
        return None, {"http": "404 Not Found", "error": "not found"}, False, bname
    if rsize > limit:
        return None, {"http": "413 Payload Too Large", "error": "file too large"}, False, bname

    token = secrets.token_hex(6)
    tmp = os.path.join(spool_dir, f".dl-{token}.part")
    try:
        await _sftp_batch(arg, (f'get "{rpath}" "{tmp}"\n').encode("utf-8"))
    except FilesBackendError as exc:
        try:
            os.remove(tmp)
        except OSError:
            pass
        low = str(exc).lower()
        if "not found" in low or "no such" in low:
            return None, {"http": "404 Not Found", "error": "not found"}, False, bname
        return None, {"http": "502 Bad Gateway", "error": _scrub(str(exc))[:300]}, False, bname
    return tmp, None, True, bname


async def files_upload_path(target: str, backend, base_dir_path: str,
                            name_or_rel: str, is_rel_subpath: bool,
                            reader, body_meta) -> dict:
    kind, arg = backend
    is_chunked, content_length = body_meta
    if content_length is not None and content_length > FILES_MAX_BYTES:
        return {"http": "413 Payload Too Large", "error": "file too large"}
    if is_rel_subpath:
        clean_rel = sanitize_rel_subpath(name_or_rel)
    else:
        clean_rel = sanitize_browse_name(name_or_rel)

    if kind == "local":
        _, base_v = _join_local_vpath(arg, base_dir_path)
        dest_full = (base_v.rstrip("/") + "/" + clean_rel) if base_v != "/" else ("/" + clean_rel)
        # Pre-validate before streaming body
        _join_local_vpath(arg, dest_full)
        if _files_protected_violation(dest_full):
            return _files_forbidden_resp(dest_full)
        ensure_base = base_v
    else:
        home, _ = await _get_sftp_home(arg)
        base_norm = normalize_sftp_path(base_dir_path, home)
        dest_full = _assert_safe_sftp_path(
            (base_norm.rstrip("/") + "/" + clean_rel) if base_norm != "/" else ("/" + clean_rel)
        )
        if _files_protected_violation(dest_full, home=home):
            return _files_forbidden_resp(dest_full)
        ensure_base = base_norm

    spool_dir = os.path.join(SPOOL_ROOT, target)
    os.makedirs(spool_dir, exist_ok=True)
    try:
        need = min(content_length or FILES_MAX_BYTES, FILES_MAX_BYTES) + FILES_DISK_MARGIN
        if shutil.disk_usage(spool_dir).free < need:
            return {"http": "507 Insufficient Storage", "error": "gateway spool full"}
    except OSError:
        pass
    token = secrets.token_hex(6)
    tmp = os.path.join(spool_dir, f".up-{token}.part")
    written = 0
    try:
        try:
            fh = open(tmp, "wb")
            try:
                buf = bytearray()

                async def flush_buf():
                    nonlocal buf
                    if buf:
                        data = bytes(buf)
                        buf.clear()
                        await asyncio.to_thread(fh.write, data)

                if is_chunked:
                    while True:
                        sz_line = await asyncio.wait_for(reader.readline(), 30)
                        if not sz_line.endswith(b"\r\n") or len(sz_line) > MAX_HEADER_LINE:
                            raise BadRequest("invalid chunk size line")
                        try:
                            sz = int(sz_line.strip().split(b";", 1)[0], 16)
                        except ValueError:
                            raise BadRequest("invalid chunk size")
                        if sz < 0:
                            raise BadRequest("invalid chunk size")
                        if sz == 0:
                            break
                        remaining = sz
                        while remaining:
                            piece = await asyncio.wait_for(reader.read(min(_IO_CHUNK, remaining)), 30)
                            if not piece:
                                raise BadRequest("body shorter than chunk size")
                            written += len(piece)
                            if written > FILES_MAX_BYTES:
                                return {"http": "413 Payload Too Large", "error": "file too large"}
                            buf.extend(piece)
                            if len(buf) >= _IO_CHUNK:
                                await flush_buf()
                            remaining -= len(piece)
                        if await asyncio.wait_for(reader.readexactly(2), 30) != b"\r\n":
                            raise BadRequest("invalid chunk terminator")
                    await flush_buf()
                elif content_length is not None:
                    remaining = content_length
                    while remaining:
                        chunk = await asyncio.wait_for(reader.read(min(_IO_CHUNK, remaining)), 30)
                        if not chunk:
                            raise BadRequest("body shorter than content-length")
                        written += len(chunk)
                        remaining -= len(chunk)
                        buf.extend(chunk)
                        if len(buf) >= _IO_CHUNK:
                            await flush_buf()
                    await flush_buf()
                else:
                    return {"http": "411 Length Required", "error": "content-length required"}
            finally:
                await asyncio.to_thread(fh.close)
        except (BadRequest, asyncio.TimeoutError, ValueError) as exc:
            return {"http": "400 Bad Request", "error": str(exc)[:200] or "transfer failed"}
        except (asyncio.IncompleteReadError, EOFError):
            return {"http": "400 Bad Request", "error": "connection closed mid-body"}
        except OSError as exc:
            return {"http": "502 Bad Gateway", "error": _scrub(str(exc))[:300]}

        await _push_spool_to_fullpath(backend, tmp, dest_full, token, ensure_parents=ensure_base)
        _invalidate_ls_cache(target)
        return {"ok": True, "path": dest_full, "name": posixpath.basename(dest_full), "size": written}
    except PermissionError:
        return _files_forbidden_resp(dest_full)
    except (FilesBackendError, OSError, ValueError) as exc:
        return {"http": "502 Bad Gateway",
                "error": _scrub(str(exc), arg if kind == "local" else None)[:300]}
    finally:
        try:
            os.remove(tmp)
        except OSError:
            pass


async def files_download_path(target: str, backend, full_path: str, writer, inline: bool = False) -> dict:
    kind, arg = backend
    tmp, err, delete_after, name = await _pull_fullpath_to_spool(target, backend, full_path)
    if err:
        return err
    sent = 0
    try:
        size = os.path.getsize(tmp)
        if size > FILES_MAX_BYTES:
            return {"http": "413 Payload Too Large", "error": "file too large"}
        ext = _file_ext(name)
        if inline and ext in _PREVIEW_MIMES:
            ctype = _PREVIEW_MIMES[ext]
            disp = "inline"
            extra_sec = [
                "Content-Security-Policy: default-src 'none'; img-src 'self'; media-src 'self'; style-src 'none'; script-src 'none'; sandbox",
            ]
        else:
            ctype = "application/octet-stream"
            disp = ('attachment; filename="tr-download"; filename*=UTF-8\'\'%s' % urllib.parse.quote(name))
            extra_sec = []
        hdrs = [
            "HTTP/1.1 200 OK",
            f"Content-Type: {ctype}",
            f"Content-Length: {size}",
            "Connection: close",
            "Cache-Control: no-store",
            "X-Content-Type-Options: nosniff",
            f"Content-Disposition: {disp}",
        ] + extra_sec
        fh = open(tmp, "rb")
        try:
            try:
                writer.write(("\r\n".join(hdrs) + "\r\n\r\n").encode("latin1"))
                await writer.drain()
            except (ConnectionError, OSError):
                return {"streamed": 0}
            while True:
                try:
                    chunk = await asyncio.to_thread(fh.read, _IO_CHUNK)
                except OSError:
                    break
                if not chunk:
                    break
                try:
                    writer.write(chunk)
                    await writer.drain()
                except (ConnectionError, OSError):
                    break
                sent += len(chunk)
        finally:
            await asyncio.to_thread(fh.close)
        return {"streamed": sent}
    except OSError as exc:
        return {"http": "502 Bad Gateway",
                "error": _scrub(str(exc), arg if kind == "local" else None)[:300]}
    finally:
        if delete_after and tmp:
            try:
                os.remove(tmp)
            except OSError:
                pass


async def files_read_text(target: str, backend, full_path: str) -> dict:
    tmp, err, delete_after, name = await _pull_fullpath_to_spool(
        target, backend, full_path, max_bytes=_TEXT_EDIT_MAX_BYTES)
    if err:
        return err
    try:
        raw = await asyncio.to_thread(Path(tmp).read_bytes)
        encoding = "utf-8"
        if raw.startswith((b"\xff\xfe", b"\xfe\xff")):
            text = raw.decode("utf-16")
            encoding = "utf-16"
        else:
            if b"\x00" in raw[:8192]:
                return {"http": "415 Unsupported Media Type", "error": "binary_file"}
            try:
                text = raw.decode("utf-8-sig")
            except UnicodeDecodeError:
                try:
                    text = raw.decode("gb18030")
                    encoding = "gb18030"
                except UnicodeDecodeError:
                    return {"http": "415 Unsupported Media Type", "error": "binary_file"}
        return {
            "ok": True,
            "path": full_path,
            "name": name,
            "size": len(raw),
            "encoding": encoding,
            "content": text,
        }
    finally:
        if delete_after and tmp:
            try:
                os.remove(tmp)
            except OSError:
                pass


async def files_write_text(target: str, backend, full_path: str, content: str,
                           create_only: bool = False) -> dict:
    kind, arg = backend
    raw = content.encode("utf-8")
    if len(raw) > _TEXT_EDIT_MAX_BYTES:
        return {"http": "413 Payload Too Large", "error": "text too large"}
    if kind == "local":
        fs_dest, dest_norm = _join_local_vpath(arg, full_path)
        if dest_norm == "/":
            raise ValueError("invalid file path")
        if _files_protected_violation(dest_norm):
            return _files_forbidden_resp(dest_norm)
        if create_only and os.path.exists(fs_dest):
            return {"http": "409 Conflict", "error": "file already exists"}
    else:
        home, _ = await _get_sftp_home(arg)
        dest_norm = _assert_safe_sftp_path(normalize_sftp_path(full_path, home))
        if _is_protected_root(dest_norm):
            raise ValueError("invalid file path")
        if _files_protected_violation(dest_norm, home=home):
            return _files_forbidden_resp(dest_norm)
        if create_only:
            pdir = _parent_of_path(dest_norm) or "/"
            bname = posixpath.basename(dest_norm.rstrip("/"))
            ls_res = await files_browse_ls(target, backend, pdir, fresh=True)
            if any(e["name"] == bname for e in ls_res["entries"]):
                return {"http": "409 Conflict", "error": "file already exists"}

    spool_dir = os.path.join(SPOOL_ROOT, target)
    os.makedirs(spool_dir, exist_ok=True)
    token = secrets.token_hex(6)
    tmp = os.path.join(spool_dir, f".ed-{token}.part")
    try:
        await asyncio.to_thread(Path(tmp).write_bytes, raw)
        await _push_spool_to_fullpath(backend, tmp, dest_norm, token)
        _invalidate_ls_cache(target)
        return {"ok": True, "path": dest_norm, "size": len(raw)}
    except PermissionError:
        return _files_forbidden_resp(dest_norm)
    finally:
        try:
            os.remove(tmp)
        except OSError:
            pass


async def files_chmod_paths(target: str, backend, paths: List[str], mode_str: str) -> dict:
    m_clean = (mode_str or "").strip()
    if not re.fullmatch(r"[0-7]{3,4}", m_clean):
        raise ValueError("invalid octal mode")
    if not paths:
        return {"ok": True, "updated": 0}
    mode_int = int(m_clean, 8)
    sftp_mode = f"{mode_int:o}"
    kind, arg = backend
    _invalidate_ls_cache(target)
    if kind == "local":
        updated = 0
        for p_raw in paths[:100]:
            fs_p, v_p = _join_local_vpath(arg, str(p_raw))
            if _files_protected_violation(v_p):
                return _files_forbidden_resp(v_p)
            if v_p == "/" or os.path.islink(fs_p) or not os.path.exists(fs_p):
                continue
            os.chmod(fs_p, mode_int)
            updated += 1
        return {"ok": True, "updated": updated, "mode": f"{mode_int:04o}"}

    home, is_win = await _get_sftp_home(arg)
    if is_win:
        return {"http": "409 Conflict", "error": "chmod unsupported on Windows"}
    cmds = []
    for p_raw in paths[:100]:
        rp = _assert_safe_sftp_path(normalize_sftp_path(str(p_raw), home))
        if _is_protected_root(rp) or _files_protected_violation(rp, home=home):
            return _files_forbidden_resp(rp)
        cmds.append(f'chmod {sftp_mode} "{rp}"\n')
    if cmds:
        await _sftp_batch(arg, "".join(cmds).encode("utf-8"))
    return {"ok": True, "updated": len(cmds), "mode": f"{mode_int:04o}"}


async def files_mkdir_path(target: str, backend, parent_path: str, name: str) -> dict:
    clean_name = sanitize_browse_name(name)
    kind, arg = backend
    _invalidate_ls_cache(target)
    if kind == "local":
        _, parent_v = _join_local_vpath(arg, parent_path)
        full_v = _join_browse_path(parent_v, clean_name)
        if _files_protected_violation(full_v):
            return _files_forbidden_resp(full_v)
        fs_p, _ = _join_local_vpath(arg, full_v)
        os.makedirs(fs_p, exist_ok=True)
        return {"ok": True, "name": clean_name, "path": full_v}
    home, _ = await _get_sftp_home(arg)
    parent_norm = normalize_sftp_path(parent_path, home)
    full_r = _assert_safe_sftp_path(_join_browse_path(parent_norm, clean_name))
    if _files_protected_violation(full_r, home=home):
        return _files_forbidden_resp(full_r)
    await _sftp_batch(arg, (f'mkdir "{full_r}"\n').encode("utf-8"))
    return {"ok": True, "name": clean_name, "path": full_r}


async def files_rename_path(target: str, backend, old_full_path: str, new_name: str) -> dict:
    if _files_protected_violation(old_full_path):
        return _files_forbidden_resp(old_full_path)
    clean_new = sanitize_browse_name(new_name)
    kind, arg = backend
    _invalidate_ls_cache(target)
    if kind == "local":
        fs_src, v_src = _join_local_vpath(arg, old_full_path)
        if _files_protected_violation(v_src):
            return _files_forbidden_resp(old_full_path)
        if not os.path.exists(fs_src):
            return {"http": "404 Not Found", "error": "not found"}
        parent_v = _parent_of_path(v_src) or "/"
        v_dst = _join_browse_path(parent_v, clean_new)
        if _files_protected_violation(v_dst):
            return _files_forbidden_resp(v_dst)
        if v_dst == v_src:
            return {"ok": True, "name": clean_new, "path": v_dst}
        fs_dst, _ = _join_local_vpath(arg, v_dst)
        if os.path.exists(fs_dst):
            return {"http": "409 Conflict", "error": "target name already exists"}
        os.rename(fs_src, fs_dst)
        return {"ok": True, "name": clean_new, "path": v_dst}

    home, _ = await _get_sftp_home(arg)
    r_src = normalize_sftp_path(old_full_path, home)
    if _files_protected_violation(r_src):
        return _files_forbidden_resp(r_src)
    if _is_protected_root(r_src, home):
        raise ValueError("refusing to rename protected root directory")
    parent_r = _parent_of_path(r_src) or "/"
    r_dst = _join_browse_path(parent_r, clean_new)
    if _files_protected_violation(r_dst):
        return _files_forbidden_resp(r_dst)
    if r_dst == r_src:
        return {"ok": True, "name": clean_new, "path": r_dst}
    await _sftp_batch(arg, (f'rename "{r_src}" "{r_dst}"\n').encode("utf-8"))
    return {"ok": True, "name": clean_new, "path": r_dst}


async def files_delete_paths(target: str, backend, raw_paths: List[str]) -> dict:
    if not raw_paths:
        return {"ok": True, "deleted": 0}
    for p_raw in raw_paths[:100]:
        if _files_protected_violation(str(p_raw)):
            return _files_forbidden_resp(str(p_raw))
    kind, arg = backend
    _invalidate_ls_cache(target)
    if kind == "local":
        resolved_local = []
        for p_raw in raw_paths[:100]:
            fs_p, v_p = _join_local_vpath(arg, str(p_raw))
            if _files_protected_violation(v_p):
                return _files_forbidden_resp(str(p_raw))
            resolved_local.append(fs_p)
        deleted = 0
        for fs_p in resolved_local:
            if os.path.islink(fs_p):
                continue
            if os.path.isfile(fs_p):
                os.remove(fs_p)
                deleted += 1
            elif os.path.isdir(fs_p):
                await asyncio.to_thread(shutil.rmtree, fs_p)
                deleted += 1
        return {"ok": True, "deleted": deleted}

    home, _ = await _get_sftp_home(arg)
    norm_list = []
    for p_raw in raw_paths[:100]:
        rp = normalize_sftp_path(str(p_raw), home)
        if _files_protected_violation(rp):
            return _files_forbidden_resp(rp)
        if _is_protected_root(rp, home):
            raise ValueError(f"refusing to delete protected root: {rp}")
        norm_list.append(rp)
    batch = "".join(f'-rm "{rp}"\n-rmdir "{rp}"\n' for rp in norm_list)
    await _sftp_batch(arg, batch.encode("utf-8"))
    by_parent: Dict[str, List[str]] = {}
    for rp in norm_list:
        by_parent.setdefault(_parent_of_path(rp) or "/", []).append(rp)
    for pdir, rps in by_parent.items():
        try:
            ls_res = await files_browse_ls(target, backend, pdir, fresh=True)
            rem = {e["path"] for e in ls_res["entries"]}
        except FilesBackendError:
            rem = set()
        for rp in rps:
            if rp in rem:
                await _sftp_delete_recursive(arg, rp)
    _invalidate_ls_cache(target)
    return {"ok": True, "deleted": len(norm_list)}


def _pick_keep_both_name(base_name: str, taken: set) -> str:
    if base_name not in taken:
        return base_name
    if "." in base_name and not base_name.startswith("."):
        stem, ext = base_name.rsplit(".", 1)
        dot_ext = "." + ext
    else:
        stem, dot_ext = base_name, ""
    for i in range(1, 500):
        cand = f"{stem} ({i}){dot_ext}"
        if cand not in taken:
            return cand
    return f"{stem}_{secrets.token_hex(3)}{dot_ext}"


async def _copy_tree_item(src_target: str, src_backend, src_path: str, is_dir: bool,
                          dest_target: str, dest_backend, dest_full_path: str,
                          conflict: str, depth: int = 0) -> int:
    if depth > 8:
        raise FilesBackendError("directory recursion depth exceeded")
    if not is_dir:
        tmp, err, delete_after, _ = await _pull_fullpath_to_spool(src_target, src_backend, src_path)
        if err:
            raise FilesBackendError(err.get("error", "read failed"))
        try:
            token = secrets.token_hex(6)
            await _push_spool_to_fullpath(dest_backend, tmp, dest_full_path, token)
            return 1
        finally:
            if delete_after and tmp:
                try:
                    os.remove(tmp)
                except OSError:
                    pass

    # Directory recursive copy
    d_kind, d_arg = dest_backend
    if d_kind == "local":
        fs_d, _ = _join_local_vpath(d_arg, dest_full_path)
        os.makedirs(fs_d, exist_ok=True)
    else:
        await _sftp_batch(d_arg, (f'-mkdir "{dest_full_path}"\n').encode("utf-8"))

    src_ls = await files_browse_ls(src_target, src_backend, src_path, fresh=True)
    dest_ls = await files_browse_ls(dest_target, dest_backend, dest_full_path, fresh=True)
    dest_taken = {e["name"]: e for e in dest_ls["entries"]}
    copied = 1
    for child in src_ls["entries"]:
        if child.get("isLink"):
            continue
        cname = child["name"]
        if cname in dest_taken:
            if conflict == "skip":
                continue
            if conflict == "keep_both":
                cname = _pick_keep_both_name(cname, set(dest_taken.keys()))
        c_dest = _join_browse_path(dest_full_path, cname)
        dest_taken[cname] = child
        copied += await _copy_tree_item(
            src_target, src_backend, child["path"], bool(child["isDir"]),
            dest_target, dest_backend, c_dest, conflict, depth + 1,
        )
    return copied


async def files_paste(src_target: str, src_backend, src_paths: List[str],
                      dest_target: str, dest_backend, dest_dir_raw: str,
                      op: str = "copy", conflict: str = "keep_both") -> dict:
    if op not in ("copy", "cut"):
        raise ValueError("op must be copy or cut")
    if conflict not in ("overwrite", "keep_both", "skip"):
        raise ValueError("invalid conflict policy")
    if not src_paths:
        return {"ok": True, "pasted": 0, "skipped": 0}

    d_kind, d_arg = dest_backend
    d_home = ""
    if d_kind == "sftp":
        d_home, _ = await _get_sftp_home(d_arg)
        dest_guard_norm = normalize_sftp_path(dest_dir_raw, d_home)
    else:
        _, dest_guard_norm = _join_local_vpath(d_arg, dest_dir_raw)

    if op == "cut":
        for raw_sp in src_paths[:100]:
            if _files_protected_violation(str(raw_sp)):
                return _files_forbidden_resp(str(raw_sp))
    if (dest_guard_norm and dest_guard_norm != "/"
            and not re.fullmatch(r"/[A-Z]:", dest_guard_norm)
            and _files_protected_violation(dest_guard_norm, home=d_home)):
        return _files_forbidden_resp(dest_guard_norm)
    for raw_sp in src_paths[:100]:
        raw_bn = posixpath.basename(str(raw_sp).replace("\\", "/").rstrip("/"))
        if raw_bn and dest_guard_norm:
            cand_dest = f"{dest_guard_norm.rstrip('/')}/{raw_bn}" if dest_guard_norm != "/" else f"/{raw_bn}"
            if _files_protected_violation(cand_dest, home=d_home):
                return _files_forbidden_resp(cand_dest)

    dest_ls = await files_browse_ls(dest_target, dest_backend, dest_dir_raw, fresh=True)
    dest_cwd = dest_ls["cwd"]
    taken = {e["name"]: e for e in dest_ls["entries"]}

    s_kind, s_arg = src_backend
    s_home = ""
    if s_kind == "sftp":
        s_home, _ = await _get_sftp_home(s_arg)
        if op == "cut":
            for raw_sp in src_paths[:100]:
                norm_chk = normalize_sftp_path(str(raw_sp), s_home)
                if _files_protected_violation(norm_chk):
                    return _files_forbidden_resp(norm_chk)

    pasted = 0
    skipped = 0
    for raw_sp in src_paths[:100]:
        if s_kind == "local":
            fs_src, norm_sp = _join_local_vpath(s_arg, str(raw_sp))
            if op == "cut" and _files_protected_violation(norm_sp):
                return _files_forbidden_resp(str(raw_sp))
            if norm_sp == "/" or not os.path.exists(fs_src) or os.path.islink(fs_src):
                skipped += 1
                continue
            is_dir = os.path.isdir(fs_src)
            bname = os.path.basename(fs_src)
        else:
            norm_sp = normalize_sftp_path(str(raw_sp), s_home)
            if op == "cut" and _files_protected_violation(norm_sp):
                return _files_forbidden_resp(norm_sp)
            if _is_protected_root(norm_sp, s_home):
                raise ValueError(f"refusing to copy/move protected root: {norm_sp}")
            sp_parent = _parent_of_path(norm_sp) or "/"
            bname = posixpath.basename(norm_sp.rstrip("/"))
            sp_ls = await files_browse_ls(src_target, src_backend, sp_parent, fresh=False)
            meta = next((e for e in sp_ls["entries"] if e["name"] == bname), None)
            if not meta or meta.get("isLink"):
                skipped += 1
                continue
            is_dir = bool(meta["isDir"])

        same_dir = (src_target == dest_target) and ((_parent_of_path(norm_sp) or "/") == dest_cwd)
        if same_dir and op == "cut":
            skipped += 1
            continue

        out_name = bname
        if out_name in taken:
            if same_dir and op == "copy":
                out_name = _pick_keep_both_name(out_name, set(taken.keys()))
            elif conflict == "skip":
                skipped += 1
                continue
            elif conflict == "keep_both":
                out_name = _pick_keep_both_name(out_name, set(taken.keys()))

        dest_item = _join_browse_path(dest_cwd, out_name)
        if _files_protected_violation(dest_item):
            return _files_forbidden_resp(dest_item)
        if src_target == dest_target and is_dir:
            sp_slash = norm_sp.rstrip("/") + "/"
            if dest_item == norm_sp or dest_item.startswith(sp_slash):
                return {"http": "400 Bad Request", "error": "cannot paste folder into itself"}

        # Fast same-host move when no overwrite collision exists
        moved_fast = False
        if op == "cut" and src_target == dest_target and out_name not in taken:
            if s_kind == "local":
                fs_dst, _ = _join_local_vpath(s_arg, dest_item)
                await asyncio.to_thread(shutil.move, fs_src, fs_dst)
                moved_fast = True
                pasted += 1
            else:
                try:
                    await _sftp_batch(s_arg, (f'rename "{norm_sp}" "{dest_item}"\n').encode("utf-8"))
                    moved_fast = True
                    pasted += 1
                except FilesBackendError:
                    moved_fast = False

        if not moved_fast:
            pasted += await _copy_tree_item(
                src_target, src_backend, norm_sp, is_dir,
                dest_target, dest_backend, dest_item, conflict,
            )
            if op == "cut":
                del_res = await files_delete_paths(src_target, src_backend, [norm_sp])
                if del_res.get("http"):
                    return del_res

        taken[out_name] = {"name": out_name, "isDir": is_dir}

    _invalidate_ls_cache(src_target)
    _invalidate_ls_cache(dest_target)
    return {"ok": True, "pasted": pasted, "skipped": skipped, "destDir": dest_cwd}


async def files_dispatch(proxy, method, path, headers, body_meta, reader, writer):
    p_clean = path.split("?", 1)[0]
    if not (p_clean == "/files" or p_clean == "/api/files" or p_clean.startswith("/api/files/")):
        return None

    target = proxy.name
    backend = proxy.file_backend
    accept_gz = client_accepts_gzip(headers)

    async def send(status_str, ctype, payload, extra_headers=None, cache_control="no-store", allow_gz=False):
        resp = build_response(status_str, ctype, payload, extra_headers,
                              keep_alive=False, cache_control=cache_control,
                              compress_gzip=(allow_gz and accept_gz))
        try:
            writer.write(resp)
            await writer.drain()
        except (ConnectionError, OSError):
            pass
        return len(resp)

    try:
        params = {}
        if "?" in path:
            params = {k: v[0] for k, v in urllib.parse.parse_qs(path.split("?", 1)[1]).items()}

        if method == "GET" and p_clean == "/files":
            display_name = proxy.get_display_name()
            size = await send(
                "200 OK", "text/html; charset=utf-8",
                files_ui_html(display_name, proxy.portal_port),
                extra_headers=[("Content-Security-Policy",
                                "default-src 'self'; style-src 'unsafe-inline'; "
                                "script-src 'unsafe-inline'; img-src 'self' data: blob:; "
                                "media-src 'self' blob:; frame-src 'self'; object-src 'none'")],
                allow_gz=True,
            )
            return (200, size)

        if method == "GET" and p_clean == "/api/files/targets":
            items = proxy.list_file_targets()
            payload = json.dumps({"targets": items, "portalPort": proxy.portal_port}).encode("utf-8")
            size = await send("200 OK", "application/json; charset=utf-8", payload, allow_gz=True)
            return (200, size)

        if backend is None:
            size = await send("503 Service Unavailable", "application/json", b'{"error":"files_disabled"}')
            return (503, size)

        if method == "GET" and p_clean == "/api/files":
            fresh = params.get("fresh") == "1"
            if "path" in params or params.get("browse") == "1":
                b_res = await files_browse_ls(target, backend, raw_path=params.get("path", ""), fresh=fresh)
                payload = json.dumps({
                    "cwd": b_res["cwd"],
                    "parent": b_res["parent"],
                    "home": b_res["home"],
                    "osKind": b_res["osKind"],
                    "canChmod": b_res["canChmod"],
                    "bookmarks": b_res["bookmarks"],
                    "dir": "",
                    "target": target,
                    "maxMb": max(1, FILES_MAX_BYTES // (1024 * 1024)),
                    "entries": b_res["entries"],
                }).encode("utf-8")
                size = await send("200 OK", "application/json; charset=utf-8", payload, allow_gz=True)
                return (200, size)

            rel_dir = sanitize_rel_dir(params.get("dir", ""))
            entries = await files_ls(target, backend, rel_dir=rel_dir, fresh=fresh)
            files_only = [e for e in entries if not e.get("isDir")]
            payload = json.dumps({
                "dir": rel_dir,
                "target": target,
                "maxMb": max(1, FILES_MAX_BYTES // (1024 * 1024)),
                "entries": entries,
                "files": files_only,
            }).encode("utf-8")
            size = await send("200 OK", "application/json; charset=utf-8", payload, allow_gz=True)
            return (200, size)

        if method == "GET" and p_clean == "/api/files/read":
            full_p = params.get("path", "")
            if not full_p:
                raise ValueError("path is required")
            if FILES_SEM_GLOBAL.locked() or _files_sem(target).locked():
                size = await send("429 Too Many Requests", "application/json", b'{"error":"too many transfers"}')
                return (429, size)
            async with FILES_SEM_GLOBAL, _files_sem(target):
                result = await files_read_text(target, backend, full_p)
            http = result.get("http")
            payload = json.dumps({k: v for k, v in result.items() if k != "http"}).encode("utf-8")
            if http:
                size = await send(http, "application/json", payload)
                return (int(http.split(" ", 1)[0]), size)
            size = await send("200 OK", "application/json; charset=utf-8", payload, allow_gz=True)
            return (200, size)

        csrf = _files_csrf_error(method, headers, expected_scheme=proxy.scheme)
        if csrf:
            size = await send("403 Forbidden", "application/json", json.dumps({"error": csrf}).encode("utf-8"))
            return (403, size)

        # JSON-body management routes
        if method == "POST" and p_clean in (
            "/api/files/rename", "/api/files/batch-del", "/api/files/copy-to",
            "/api/files/write", "/api/files/chmod", "/api/files/paste",
        ):
            is_chunked, content_length = body_meta
            body_cap = (8 * 1024 * 1024) if p_clean == "/api/files/write" else (512 * 1024)
            raw_body = await asyncio.wait_for(_read_body_from(reader, is_chunked, content_length, body_cap), timeout=30)
            try:
                jbody = json.loads(raw_body.decode("utf-8")) if raw_body else {}
                if not isinstance(jbody, dict):
                    raise ValueError("invalid json")
            except ValueError:
                size = await send("400 Bad Request", "application/json", b'{"error":"bad_json"}')
                return (400, size)

            if FILES_SEM_GLOBAL.locked() or _files_sem(target).locked():
                size = await send("429 Too Many Requests", "application/json", b'{"error":"too many transfers"}')
                return (429, size)

            if p_clean == "/api/files/write":
                w_path = str(jbody.get("path", "")).strip()
                if not w_path:
                    raise ValueError("path is required")
                w_content = str(jbody.get("content", ""))
                create_only = bool(jbody.get("createOnly", False))
                async with FILES_SEM_GLOBAL, _files_sem(target):
                    result = await files_write_text(target, backend, w_path, w_content, create_only=create_only)
            elif p_clean == "/api/files/chmod":
                c_paths = jbody.get("paths")
                if not isinstance(c_paths, list):
                    raise ValueError("paths must be a list")
                c_mode = str(jbody.get("mode", ""))
                async with FILES_SEM_GLOBAL, _files_sem(target):
                    result = await files_chmod_paths(target, backend, [str(x) for x in c_paths], c_mode)
            elif p_clean == "/api/files/paste":
                src_name = str(jbody.get("srcTarget", "") or target).strip()
                src_backend = backend if src_name == target else proxy.resolve_target_backend(src_name)
                if not src_backend:
                    size = await send("400 Bad Request", "application/json", b'{"error":"invalid source target"}')
                    return (400, size)
                src_paths = jbody.get("srcPaths")
                if not isinstance(src_paths, list):
                    raise ValueError("srcPaths must be a list")
                dest_dir = str(jbody.get("destDir", ""))
                op = str(jbody.get("op", "copy"))
                conflict = str(jbody.get("conflict", "keep_both"))
                if src_name == target:
                    async with FILES_SEM_GLOBAL, _files_sem(target):
                        result = await files_paste(
                            src_name, src_backend, [str(x) for x in src_paths],
                            target, backend, dest_dir, op=op, conflict=conflict)
                else:
                    t_first, t_second = sorted((target, src_name))
                    async with FILES_SEM_GLOBAL, _files_sem(t_first), _files_sem(t_second):
                        result = await files_paste(
                            src_name, src_backend, [str(x) for x in src_paths],
                            target, backend, dest_dir, op=op, conflict=conflict)
            elif p_clean == "/api/files/rename":
                if jbody.get("path"):
                    old_p = str(jbody.get("path", ""))
                    new_name = str(jbody.get("newName", ""))
                    async with FILES_SEM_GLOBAL, _files_sem(target):
                        result = await files_rename_path(target, backend, old_p, new_name)
                else:
                    rel_dir = sanitize_rel_dir(str(jbody.get("dir", "")))
                    old_name = sanitize_file_name(str(jbody.get("oldName", "")))
                    new_name = sanitize_file_name(str(jbody.get("newName", "")))
                    async with FILES_SEM_GLOBAL, _files_sem(target):
                        result = await files_rename(target, backend, old_name, new_name, rel_dir)
            elif p_clean == "/api/files/batch-del":
                if isinstance(jbody.get("paths"), list):
                    p_list = [str(x) for x in jbody["paths"]]
                    async with FILES_SEM_GLOBAL, _files_sem(target):
                        result = await files_delete_paths(target, backend, p_list)
                else:
                    rel_dir = sanitize_rel_dir(str(jbody.get("dir", "")))
                    names = jbody.get("names")
                    if not isinstance(names, list):
                        raise ValueError("names must be a list")
                    async with FILES_SEM_GLOBAL, _files_sem(target):
                        result = await files_batch_delete(target, backend, [str(x) for x in names], rel_dir)
            else:
                rel_dir = sanitize_rel_dir(str(jbody.get("dir", "")))
                name = sanitize_file_name(str(jbody.get("name", "")))
                dest_name = str(jbody.get("destTarget", "")).strip()
                dest_dir = sanitize_rel_dir(str(jbody.get("destDir", "")))
                dest_backend = proxy.resolve_target_backend(dest_name)
                if not dest_backend or dest_name == target:
                    size = await send("400 Bad Request", "application/json", b'{"error":"invalid destination target"}')
                    return (400, size)
                t_first, t_second = sorted((target, dest_name))
                async with FILES_SEM_GLOBAL, _files_sem(t_first), _files_sem(t_second):
                    result = await files_copy_to(target, backend, rel_dir, name, dest_name, dest_backend, dest_dir)
        else:
            if FILES_SEM_GLOBAL.locked() or _files_sem(target).locked():
                size = await send("429 Too Many Requests", "application/json", b'{"error":"too many transfers"}')
                return (429, size)
            async with FILES_SEM_GLOBAL, _files_sem(target):
                if "path" in params:
                    p_val = params.get("path", "")
                    if method == "POST" and p_clean == "/api/files/upload":
                        rel_sub = params.get("relPath", "")
                        if rel_sub:
                            result = await files_upload_path(
                                target, backend, p_val, rel_sub, True, reader, body_meta)
                        else:
                            up_name = params.get("name", "")
                            result = await files_upload_path(
                                target, backend, p_val, up_name, False, reader, body_meta)
                    elif method == "GET" and p_clean == "/api/files/download":
                        inline = params.get("inline") == "1"
                        result = await files_download_path(target, backend, p_val, writer, inline=inline)
                    elif method == "DELETE" and p_clean == "/api/files/del":
                        result = await files_delete_paths(target, backend, [p_val])
                    elif method == "POST" and p_clean == "/api/files/mkdir":
                        mk_name = params.get("name", "")
                        result = await files_mkdir_path(target, backend, p_val, mk_name)
                    else:
                        size = await send("404 Not Found", "application/json", b'{"error":"no route"}')
                        return (404, size)
                else:
                    rel_dir = sanitize_rel_dir(params.get("dir", ""))
                    name = sanitize_file_name(params.get("name", ""))
                    if method == "POST" and p_clean == "/api/files/upload":
                        result = await files_upload(target, backend, name, reader, body_meta, rel_dir=rel_dir)
                    elif method == "GET" and p_clean == "/api/files/download":
                        inline = params.get("inline") == "1"
                        result = await files_download(target, backend, name, writer, rel_dir=rel_dir, inline=inline)
                    elif method == "DELETE" and p_clean == "/api/files/del":
                        result = await files_delete(target, backend, name, rel_dir=rel_dir)
                    elif method == "POST" and p_clean == "/api/files/mkdir":
                        result = await files_mkdir(target, backend, name, rel_dir=rel_dir)
                    else:
                        size = await send("404 Not Found", "application/json", b'{"error":"no route"}')
                        return (404, size)

        if "streamed" in result:
            return (200, result["streamed"])
        http = result.get("http")
        payload = json.dumps({k: v for k, v in result.items() if k != "http"}).encode("utf-8")
        if http:
            size = await send(http, "application/json", payload)
            return (int(http.split(" ", 1)[0]), size)
        size = await send("200 OK", "application/json", payload)
        return (200, size)
    except ValueError as exc:
        size = await send("400 Bad Request", "application/json",
                          json.dumps({"error": str(exc)}).encode("utf-8"))
        return (400, size)
    except (FilesBackendError, OSError) as exc:
        size = await send("502 Bad Gateway", "application/json",
                          json.dumps({"error": _scrub(
                              str(exc), backend[1] if backend and backend[0] == "local" else None)[:300]}).encode("utf-8"))
        return (502, size)


class HelperScriptStore:
    """Auto-reloading cached helper JS with ETag & pre-compressed gzip bytes."""

    def __init__(self, path: str):
        self.path = path
        self._mtime_ns: Optional[int] = None
        self._raw: Optional[bytes] = None
        self._gz: Optional[bytes] = None
        self._etag: str = ""
        self._refresh()

    def _refresh(self):
        if not self.path:
            return
        try:
            st = os.stat(self.path)
            if self._raw is not None and self._mtime_ns == st.st_mtime_ns:
                return
            raw = Path(self.path).read_bytes()
            self._mtime_ns = st.st_mtime_ns
            self._raw = raw
            self._gz = gzip.compress(raw, compresslevel=5) if len(raw) >= GZIP_MIN_BYTES else None
            self._etag = make_etag(raw)
        except OSError:
            pass

    @property
    def available(self) -> bool:
        self._refresh()
        return self._raw is not None

    def get(self) -> Tuple[Optional[bytes], Optional[bytes], str]:
        self._refresh()
        return self._raw, self._gz, self._etag


class I18nStore:
    """Auto-reloading cached /i18n/<lang>.json assets for TailRemote v2.2.0+."""

    def __init__(self, i18n_dir: str):
        self.i18n_dir = i18n_dir
        self._cache: Dict[str, Tuple[int, bytes, Optional[bytes], str]] = {}

    def get(self, lang: str) -> Tuple[Optional[bytes], Optional[bytes], str]:
        if not self.i18n_dir or lang not in _I18N_LANGS:
            return None, None, ""
        p = os.path.join(self.i18n_dir, f"{lang}.json")
        try:
            st = os.stat(p)
            hit = self._cache.get(lang)
            if hit and hit[0] == st.st_mtime_ns:
                return hit[1], hit[2], hit[3]
            raw = Path(p).read_bytes()
            gz = gzip.compress(raw, compresslevel=5) if len(raw) >= GZIP_MIN_BYTES else None
            etag = make_etag(raw)
            self._cache[lang] = (st.st_mtime_ns, raw, gz, etag)
            return raw, gz, etag
        except OSError:
            return None, None, ""


def _is_native_tr_files_request(method: str, path: str, headers) -> bool:
    """Detect native TailRemote v2.2.0 desktop drag-drop upload & clipboard file download."""
    if any(k.lower() == "x-tr-files" and v.strip() == "1" for k, v in headers):
        return False
    p_clean = path.split("?", 1)[0]
    if p_clean == "/api/files/upload" and method == "POST":
        return bool(get_header_first(headers, "x-filename"))
    if p_clean == "/api/files/download" and method in ("GET", "HEAD") and "?" in path:
        qs = urllib.parse.parse_qs(path.split("?", 1)[1])
        if "token" in qs and "name" not in qs and "path" not in qs:
            return True
    return False


class TargetProxy:
    def __init__(self, target: dict, nets: List[ipaddress.IPv4Network],
                 helper_store: HelperScriptStore, i18n_store: I18nStore,
                 bind_ips: List[str], scheme: str,
                 portal_port: int, all_proxies_ref: dict, overrides_ref: dict):
        self.name = target["name"]
        self.role = target.get("role", "")
        self.listen_port = int(target["listen_port"])
        self.upstream_host = target["upstream_host"]
        self.upstream_port = int(target["upstream_port"])
        self.cookie_token = target.get("windows_token", "") or target.get("token", "")
        self.cookie_name = target.get("cookie_name", "tr_direct")
        self.session_mode = target.get("session_mode", "console")
        self.inject_helper = bool(target.get("inject_helper", False)) and helper_store.available
        self.helper_store = helper_store
        self.i18n_store = i18n_store
        self.nets = nets
        self.bind_ips = list(bind_ips)
        self.scheme = scheme
        self.portal_port = portal_port
        self.all_proxies = all_proxies_ref
        self.overrides = overrides_ref
        self.gateway_hosts = [f"{ip}:{self.listen_port}" for ip in self.bind_ips]
        self.gateway_origin = f"{scheme}://{self.gateway_hosts[0]}"
        if target.get("local_dir"):
            self.file_backend = ("local", str(target["local_dir"]))
        elif target.get("ssh_alias"):
            self.file_backend = ("sftp", str(target["ssh_alias"]))
        else:
            self.file_backend = None
        self.owned_cookie_names = ("tr_direct", "tr_token", self.cookie_name.lower())
        # Static asset cache: path -> (ts, ctype, raw_bytes, gz_bytes_or_none, etag)
        self._static_cache: Dict[str, Tuple[float, str, bytes, Optional[bytes], str]] = {}
        self._rdp_confirmed_at: float = 0.0

    def get_display_name(self) -> str:
        return self.overrides.get(str(self.listen_port), self.name)

    def resolve_target_backend(self, target_name: str):
        other = self.all_proxies.get(target_name)
        return other.file_backend if other else None

    def list_file_targets(self) -> list:
        out = []
        for p in self.all_proxies.values():
            if p.file_backend is None:
                continue
            out.append({
                "origName": p.name,
                "name": p.get_display_name(),
                "port": p.listen_port,
                "role": p.role,
                "isCurrent": p.name == self.name,
            })
        return out

    def owns_cookie(self, name: str) -> bool:
        return name.strip().lower() in self.owned_cookie_names

    def rewrite_location(self, value: str, req_host: Optional[str] = None) -> str:
        try:
            loc = urlsplit(value)
            loc_port = loc.port
        except ValueError:
            return value
        if not loc.scheme or not loc.netloc or loc.hostname is None:
            return value
        if loc_port is None:
            if loc.scheme == "http":
                loc_port = 80
            elif loc.scheme == "https":
                loc_port = 443
            else:
                return value
        if loc.hostname.lower() != str(self.upstream_host).lower() or loc_port != self.upstream_port:
            return value
        org = urlsplit(self.gateway_origin)
        netloc = req_host or org.netloc
        return urlunsplit((org.scheme, netloc, loc.path, loc.query, loc.fragment))

    async def _stream_upstream_passthrough(self, method: str, path: str, headers,
                                           is_chunked: bool, content_length: Optional[int],
                                           req_host: Optional[str],
                                           reader: asyncio.StreamReader,
                                           writer: asyncio.StreamWriter) -> Tuple[int, int]:
        """Stream arbitrarily large native v2.2.0 file uploads/downloads in 64 KB chunks."""
        upstream_origin = f"http://{self.upstream_host}:{self.upstream_port}"
        rewrite_origin = method not in ("GET", "HEAD")
        client_has_origin = any(k.lower() == "origin" for k, _ in headers)
        skip_hdrs = ("host", "connection", "accept-encoding", "forwarded", "x-real-ip", "if-none-match")
        out_headers = []
        client_cookie_headers = []
        for k, v in headers:
            kl = k.lower()
            if kl in skip_hdrs or kl.startswith("x-forwarded-"):
                continue
            if kl == "cookie":
                client_cookie_headers.append(v)
                continue
            if kl == "origin" and rewrite_origin:
                out_headers.append((k, upstream_origin))
                continue
            if kl == "referer":
                out_headers.append((k, rewrite_referer(v, upstream_origin)))
                continue
            out_headers.append((k, v))
        if rewrite_origin and not client_has_origin:
            out_headers.append(("Origin", upstream_origin))

        cookie_items = []
        for raw_cookie in client_cookie_headers:
            for item in raw_cookie.split(";"):
                item = item.strip()
                if not item:
                    continue
                cname = item.split("=", 1)[0].strip()
                if self.owns_cookie(cname):
                    continue
                cookie_items.append(item)
        if self.cookie_token:
            cookie_items.append(f"{self.cookie_name}={self.cookie_token}")
        if cookie_items:
            out_headers.append(("Cookie", "; ".join(cookie_items)))
        out_headers.append(("Host", f"{self.upstream_host}:{self.upstream_port}"))
        out_headers.append(("Connection", "close"))
        out_headers.append(("Accept-Encoding", "identity"))

        try:
            head_blob = (f"{method} {path} HTTP/1.1\r\n" +
                         "\r\n".join(f"{k}: {v}" for k, v in out_headers) +
                         "\r\n\r\n").encode("latin1")
        except UnicodeEncodeError:
            resp = build_response("400 Bad Request", "application/json", b'{"error":"bad_header"}')
            writer.write(resp)
            await writer.drain()
            return 400, len(resp)

        try:
            up_r, up_w = await asyncio.wait_for(
                asyncio.open_connection(self.upstream_host, self.upstream_port), timeout=5)
            set_tcp_nodelay(up_w)
        except Exception as exc:
            log.warning("target %s: upstream %s:%s unreachable: %s",
                        self.name, self.upstream_host, self.upstream_port, exc)
            resp = build_response("502 Bad Gateway", "application/json", b'{"error":"upstream_unreachable"}')
            writer.write(resp)
            await writer.drain()
            return 502, len(resp)

        try:
            up_w.write(head_blob)
            await up_w.drain()
            if is_chunked:
                while True:
                    sz_line = await asyncio.wait_for(reader.readline(), 60)
                    if not sz_line.endswith(b"\r\n") or len(sz_line) > MAX_HEADER_LINE:
                        raise BadRequest("invalid chunk size line")
                    sz = int(sz_line.strip().split(b";", 1)[0], 16)
                    up_w.write(sz_line)
                    if sz == 0:
                        while True:
                            tr = await asyncio.wait_for(reader.readline(), 30)
                            up_w.write(tr)
                            if tr in (b"\r\n", b"\n", b""):
                                break
                        await up_w.drain()
                        break
                    rem = sz
                    while rem > 0:
                        piece = await asyncio.wait_for(reader.read(min(65536, rem)), 60)
                        if not piece:
                            raise BadRequest("truncated chunk")
                        up_w.write(piece)
                        await up_w.drain()
                        rem -= len(piece)
                    crlf = await asyncio.wait_for(reader.readexactly(2), 30)
                    if crlf != b"\r\n":
                        raise BadRequest("bad chunk crlf")
                    up_w.write(crlf)
                    await up_w.drain()
            elif content_length:
                rem = content_length
                while rem > 0:
                    piece = await asyncio.wait_for(reader.read(min(65536, rem)), 60)
                    if not piece:
                        raise BadRequest("truncated body")
                    up_w.write(piece)
                    await up_w.drain()
                    rem -= len(piece)

            raw_resp_head = await asyncio.wait_for(up_r.readuntil(b"\r\n\r\n"), timeout=60)
            lines = raw_resp_head[:-4].decode("latin1").split("\r\n")
            status_part = lines[0].split(" ", 1)[1] if " " in lines[0] else "200 OK"
            try:
                status_code = int(status_part.split(" ", 1)[0])
            except ValueError:
                status_code = 200
            out_lines = [f"HTTP/1.1 {status_part}"]
            for line in lines[1:]:
                if ":" not in line:
                    continue
                k, v = line.split(":", 1)
                k_s, v_s = k.strip(), v.strip()
                kl = k_s.lower()
                if kl in ("connection", "keep-alive"):
                    continue
                if kl == "location":
                    v_s = self.rewrite_location(v_s, req_host)
                elif kl == "set-cookie":
                    pairs = [part.split(";", 1)[0] for part in v_s.split(",")]
                    if any(self.owns_cookie(pr.split("=", 1)[0].strip()) for pr in pairs):
                        continue
                out_lines.append(f"{k_s}: {v_s}")
            out_lines.append("Connection: close")
            head_out = ("\r\n".join(out_lines) + "\r\n\r\n").encode("latin1")
            writer.write(head_out)
            await writer.drain()
            total_sent = len(head_out)
            if method != "HEAD":
                while True:
                    chunk = await asyncio.wait_for(up_r.read(65536), timeout=120)
                    if not chunk:
                        break
                    writer.write(chunk)
                    await writer.drain()
                    total_sent += len(chunk)
            return status_code, total_sent
        except BadRequest:
            resp = build_response("400 Bad Request", "application/json", b'{"error":"bad_request"}')
            writer.write(resp)
            await writer.drain()
            return 400, len(resp)
        except Exception as exc:
            log.warning("target %s: passthrough %s failed: %s", self.name, path.split("?", 1)[0], exc)
            return 502, 0
        finally:
            up_w.close()

    @staticmethod
    def _is_cacheable_static(method: str, path: str) -> bool:
        if method != "GET" or "?" in path:
            return False
        low = path.lower()
        if low.startswith("/api/") or low == "/" or low.startswith("/files"):
            return False
        return any(low.endswith(ext) for ext in _STATIC_EXTS)

    async def handle(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        set_tcp_nodelay(writer)
        peer = writer.get_extra_info("peername")
        peer_ip = peer[0] if peer else ""

        if not ip_allowed(peer_ip, self.nets):
            started = time.monotonic()
            resp = build_response("403 Forbidden", "application/json", b'{"error":"cidr_denied"}')
            writer.write(resp)
            await writer.drain()
            log.info("[access] peer=%s srv=%s method=- path=- status=403 bytes=%s dur_ms=%.1f",
                     peer_ip, self.listen_port, len(resp), (time.monotonic() - started) * 1000.0)
            await close_connection(writer)
            return

        req_count = 0
        try:
            while req_count < KEEPALIVE_MAX_REQS:
                req_count += 1
                started = time.monotonic()
                method = "-"
                path = "-"
                status = 0
                resp_size = 0
                keep_alive = False
                try:
                    read_timeout = 15.0 if req_count == 1 else KEEPALIVE_IDLE_TIMEOUT
                    try:
                        start_line, headers, is_chunked, content_length, _ = await asyncio.wait_for(
                            read_http_message(reader, read_body=False), timeout=read_timeout)
                    except BadRequest:
                        resp = build_response("400 Bad Request", "application/json", b'{"error":"bad_request"}')
                        status, resp_size = 400, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return
                    except Exception:
                        return

                    parts = start_line.split(" ", 2)
                    if len(parts) < 2:
                        resp = build_response("400 Bad Request", "application/json", b'{"error":"bad_request"}')
                        status, resp_size = 400, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return
                    method, path = parts[0], parts[1]
                    want_ka = client_wants_keepalive(headers)
                    want_gz = client_accepts_gzip(headers)

                    host_values = [v for k, v in headers if k.lower() == "host"]
                    req_host = host_values[0] if host_values else None

                    source_error = check_request_source(method, headers, self.gateway_hosts)
                    if source_error:
                        resp = build_response("403 Forbidden", "application/json",
                                              json.dumps({"error": source_error}).encode("utf-8"))
                        status, resp_size = 403, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return

                    p_clean = path.split("?", 1)[0]

                    # Serve injected helper script with ETag, 304, gzip & short browser cache
                    if self.inject_helper and method in ("GET", "HEAD") and p_clean == "/tr-lan-helper.js":
                        raw_js, gz_js, etag = self.helper_store.get()
                        if raw_js is not None:
                            keep_alive = want_ka and (req_count < KEEPALIVE_MAX_REQS)
                            if method == "GET" and etag_matches(headers, etag):
                                resp = build_response("304 Not Modified", "", b"",
                                                      [("ETag", etag)], keep_alive=keep_alive,
                                                      cache_control="public, max-age=60")
                                status, resp_size = 304, len(resp)
                            else:
                                use_gz = want_gz and gz_js is not None and method == "GET"
                                body_out = gz_js if use_gz else raw_js
                                extra = [("ETag", etag)]
                                if use_gz:
                                    extra.extend([("Content-Encoding", "gzip"), ("Vary", "Accept-Encoding")])
                                resp = build_response("200 OK", "application/javascript; charset=utf-8",
                                                      body_out, extra, keep_alive=keep_alive,
                                                      cache_control="public, max-age=60",
                                                      compress_gzip=False, head_only=(method == "HEAD"))
                                status, resp_size = 200, len(resp)
                            writer.write(resp)
                            await writer.drain()
                            if not keep_alive:
                                return
                            continue

                    # Serve local /i18n/<lang>.json for TailRemote v2.2.0+ (avoids external dl.tailremote.com fetch)
                    if method in ("GET", "HEAD") and p_clean.startswith("/i18n/") and p_clean.endswith(".json"):
                        lang = p_clean[len("/i18n/"):-len(".json")]
                        raw_i18n, gz_i18n, etag_i18n = self.i18n_store.get(lang)
                        if raw_i18n is not None:
                            keep_alive = want_ka and (req_count < KEEPALIVE_MAX_REQS)
                            if method == "GET" and etag_matches(headers, etag_i18n):
                                resp = build_response("304 Not Modified", "", b"",
                                                      [("ETag", etag_i18n)], keep_alive=keep_alive,
                                                      cache_control="public, max-age=3600")
                                status, resp_size = 304, len(resp)
                            else:
                                use_gz = want_gz and gz_i18n is not None and method == "GET"
                                body_out = gz_i18n if use_gz else raw_i18n
                                extra = [("ETag", etag_i18n)]
                                if use_gz:
                                    extra.extend([("Content-Encoding", "gzip"), ("Vary", "Accept-Encoding")])
                                resp = build_response("200 OK", "application/json; charset=utf-8",
                                                      body_out, extra, keep_alive=keep_alive,
                                                      cache_control="public, max-age=3600",
                                                      compress_gzip=False, head_only=(method == "HEAD"))
                                status, resp_size = 200, len(resp)
                            writer.write(resp)
                            await writer.drain()
                            if not keep_alive:
                                return
                            continue

                    # Fast inline favicon so /files & viewer never burn an upstream round-trip on 404
                    if method in ("GET", "HEAD") and p_clean == "/favicon.ico":
                        keep_alive = want_ka and (req_count < KEEPALIVE_MAX_REQS)
                        resp = build_response("200 OK", "image/svg+xml", FAVICON_SVG,
                                              keep_alive=keep_alive, cache_control="public, max-age=86400",
                                              head_only=(method == "HEAD"))
                        status, resp_size = 200, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        if not keep_alive:
                            return
                        continue

                    # Native TailRemote v2.2.0 drag-drop upload & clipboard file download streaming pass-through
                    if _is_native_tr_files_request(method, path, headers):
                        status, resp_size = await self._stream_upstream_passthrough(
                            method, path, headers, is_chunked, content_length, req_host, reader, writer)
                        return

                    # File transfer interface (streams directly, closes after completion)
                    if p_clean == "/files" or p_clean == "/api/files" or p_clean.startswith("/api/files/"):
                        fstat = await files_dispatch(self, method, path, headers,
                                                     (is_chunked, content_length), reader, writer)
                        if fstat:
                            status, resp_size = fstat
                            return

                    # Gateway in-memory static asset cache hit (skips EasyTier upstream round-trip!)
                    cacheable = self._is_cacheable_static(method, path)
                    if cacheable:
                        hit = self._static_cache.get(path)
                        if hit and (time.monotonic() - hit[0]) < STATIC_CACHE_TTL:
                            _ts, c_ctype, c_raw, c_gz, c_etag = hit
                            keep_alive = want_ka and (req_count < KEEPALIVE_MAX_REQS)
                            if etag_matches(headers, c_etag):
                                resp = build_response("304 Not Modified", "", b"",
                                                      [("ETag", c_etag)], keep_alive=keep_alive,
                                                      cache_control="public, max-age=300")
                                status, resp_size = 304, len(resp)
                            else:
                                use_gz = want_gz and c_gz is not None
                                extra = [("ETag", c_etag)]
                                if use_gz:
                                    extra.extend([("Content-Encoding", "gzip"), ("Vary", "Accept-Encoding")])
                                resp = build_response("200 OK", c_ctype, c_gz if use_gz else c_raw,
                                                      extra, keep_alive=keep_alive,
                                                      cache_control="public, max-age=300")
                                status, resp_size = 200, len(resp)
                            writer.write(resp)
                            await writer.drain()
                            if not keep_alive:
                                return
                            continue

                    # Read bounded request body for proxied desktop routes
                    try:
                        body = await asyncio.wait_for(
                            _read_body_from(reader, is_chunked, content_length, 16 * 1024 * 1024), timeout=60)
                    except BadRequest:
                        resp = build_response("400 Bad Request", "application/json", b'{"error":"bad_request"}')
                        status, resp_size = 400, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return
                    except Exception:
                        return

                    # On-demand headless RDP hook (deduplicated single round-trip; also wakes on v2.2.0 HTML routes
                    # where __trInitialStatus is inlined and GET /api/status is skipped)
                    if self.session_mode == "on_demand_rdp":
                        now_m = time.monotonic()
                        if method == "POST" and p_clean == "/api/offer":
                            if now_m - self._rdp_confirmed_at > 3.0:
                                rdp_res = await _rdp_ondemand_signal("ensure", self.name, timeout=25.0)
                                if rdp_res and rdp_res.get("ok"):
                                    self._rdp_confirmed_at = time.monotonic()
                        elif method == "GET" and (
                            p_clean in ("/", "/index.html", "/api/status") or p_clean.startswith("/display/")
                        ):
                            if p_clean == "/api/status" or (now_m - self._rdp_confirmed_at > 3.0):
                                rdp_res = await _rdp_ondemand_signal("ensure_display", self.name, timeout=30.0)
                                if rdp_res and rdp_res.get("ok"):
                                    self._rdp_confirmed_at = time.monotonic()
                        elif method == "DELETE" and p_clean.startswith("/api/sessions/"):
                            self._rdp_confirmed_at = 0.0
                            asyncio.create_task(_rdp_ondemand_signal("release", self.name, timeout=2.0))
                        elif method == "GET" and p_clean.startswith("/api/sessions/"):
                            asyncio.create_task(_rdp_ondemand_signal("touch", self.name, timeout=1.0))

                    upstream_origin = f"http://{self.upstream_host}:{self.upstream_port}"
                    rewrite_origin = method not in ("GET", "HEAD")
                    client_has_origin = any(k.lower() == "origin" for k, _ in headers)

                    skip_request_headers = (
                        "host", "connection", "accept-encoding", "content-length",
                        "transfer-encoding", "forwarded", "x-real-ip", "if-none-match",
                    )
                    out_headers = []
                    client_cookie_headers = []
                    for k, v in headers:
                        kl = k.lower()
                        if kl in skip_request_headers or kl.startswith("x-forwarded-"):
                            continue
                        if kl == "cookie":
                            client_cookie_headers.append(v)
                            continue
                        if kl == "origin" and rewrite_origin:
                            out_headers.append((k, upstream_origin))
                            continue
                        if kl == "referer":
                            out_headers.append((k, rewrite_referer(v, upstream_origin)))
                            continue
                        out_headers.append((k, v))
                    if rewrite_origin and not client_has_origin:
                        out_headers.append(("Origin", upstream_origin))

                    cookie_items = []
                    for raw_cookie in client_cookie_headers:
                        for item in raw_cookie.split(";"):
                            item = item.strip()
                            if not item:
                                continue
                            cname = item.split("=", 1)[0].strip()
                            if self.owns_cookie(cname):
                                continue
                            cookie_items.append(item)
                    if self.cookie_token:
                        cookie_items.append(f"{self.cookie_name}={self.cookie_token}")
                    if cookie_items:
                        out_headers.append(("Cookie", "; ".join(cookie_items)))
                    out_headers.append(("Host", f"{self.upstream_host}:{self.upstream_port}"))
                    out_headers.append(("Connection", "close"))
                    out_headers.append(("Accept-Encoding", "identity"))
                    if body:
                        out_headers.append(("Content-Length", str(len(body))))

                    try:
                        req_blob = (f"{method} {path} HTTP/1.1\r\n" +
                                    "\r\n".join(f"{k}: {v}" for k, v in out_headers) +
                                    "\r\n\r\n").encode("latin1") + body
                    except UnicodeEncodeError:
                        resp = build_response("400 Bad Request", "application/json", b'{"error":"bad_header"}')
                        status, resp_size = 400, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return

                    try:
                        up_r, up_w = await asyncio.wait_for(
                            asyncio.open_connection(self.upstream_host, self.upstream_port),
                            timeout=5,
                        )
                        set_tcp_nodelay(up_w)
                    except Exception as exc:
                        log.warning("target %s: upstream %s:%s unreachable: %s",
                                    self.name, self.upstream_host, self.upstream_port, exc)
                        resp = build_response("502 Bad Gateway", "application/json",
                                              b'{"error":"upstream_unreachable"}')
                        status, resp_size = 502, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return

                    try:
                        up_w.write(req_blob)
                        await up_w.drain()
                        resp_line, resp_hdrs, _ic, _cl, resp_body = await asyncio.wait_for(
                            read_http_message(up_r, read_body=(method != "HEAD")), timeout=30)
                    except Exception as exc:
                        log.warning("target %s: upstream %s:%s response failed: %s",
                                    self.name, self.upstream_host, self.upstream_port, exc)
                        resp = build_response("502 Bad Gateway", "application/json",
                                              b'{"error":"upstream_error"}')
                        status, resp_size = 502, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return
                    finally:
                        up_w.close()

                    ctype = ""
                    has_content_encoding = False
                    has_set_cookie = False
                    pass_hdrs = []
                    for k, v in resp_hdrs:
                        kl = k.lower()
                        if kl in ("content-length", "transfer-encoding", "connection", "keep-alive"):
                            continue
                        if kl == "content-type":
                            ctype = v
                        elif kl == "content-encoding":
                            has_content_encoding = True
                        elif kl == "cache-control" and cacheable:
                            continue
                        elif kl == "location":
                            v = self.rewrite_location(v, req_host)
                        elif kl == "set-cookie":
                            has_set_cookie = True
                            pairs = [part.split(";", 1)[0] for part in v.split(",")]
                            if any(self.owns_cookie(pr.split("=", 1)[0].strip()) for pr in pairs):
                                continue
                        pass_hdrs.append((k, v))

                    if self.inject_helper and "text/html" in ctype.lower() and b"tr-lan-helper.js" not in resp_body:
                        tag = b'<script src="/tr-lan-helper.js"></script>\n'
                        if b"<script type=\"module\"" in resp_body:
                            resp_body = resp_body.replace(b"<script type=\"module\"", tag + b"<script type=\"module\"", 1)
                        elif b"</body>" in resp_body:
                            resp_body = resp_body.replace(b"</body>", tag + b"</body>", 1)

                    status_part = resp_line.split(" ", 1)[1] if " " in resp_line else "200 OK"
                    try:
                        status = int(status_part.split(" ", 1)[0])
                    except ValueError:
                        status = 0

                    # Populate static asset cache for 200 static responses
                    etag_added = None
                    out_body = resp_body
                    did_gzip = False
                    if (cacheable and status == 200 and not has_set_cookie
                            and not has_content_encoding and len(resp_body) <= STATIC_CACHE_MAX_BYTES):
                        etag_added = make_etag(resp_body)
                        gz_blob = (gzip.compress(resp_body, compresslevel=5)
                                   if (len(resp_body) >= GZIP_MIN_BYTES and is_compressible_ctype(ctype))
                                   else None)
                        if gz_blob is not None and len(gz_blob) >= len(resp_body):
                            gz_blob = None
                        if len(self._static_cache) >= STATIC_CACHE_MAX_ENTRIES:
                            self._static_cache.clear()
                        self._static_cache[path] = (time.monotonic(), ctype, resp_body, gz_blob, etag_added)
                        pass_hdrs.append(("Cache-Control", "public, max-age=300"))
                        pass_hdrs.append(("ETag", etag_added))
                        if want_gz and gz_blob is not None:
                            out_body = gz_blob
                            did_gzip = True
                    elif (method == "GET" and status == 200 and want_gz and not has_content_encoding
                          and len(resp_body) >= GZIP_MIN_BYTES and is_compressible_ctype(ctype)):
                        gz_blob = gzip.compress(resp_body, compresslevel=5)
                        if len(gz_blob) < len(resp_body):
                            out_body = gz_blob
                            did_gzip = True

                    keep_alive = want_ka and (req_count < KEEPALIVE_MAX_REQS) and (200 <= status < 500)
                    out_lines = [f"HTTP/1.1 {status_part}"]
                    for k, v in pass_hdrs:
                        out_lines.append(f"{k}: {v}")
                    if did_gzip:
                        out_lines.append("Content-Encoding: gzip")
                        out_lines.append("Vary: Accept-Encoding")
                    out_lines.append(f"Content-Length: {len(out_body)}")
                    if keep_alive:
                        out_lines.append("Connection: keep-alive")
                        out_lines.append(f"Keep-Alive: timeout={int(KEEPALIVE_IDLE_TIMEOUT)}, max={KEEPALIVE_MAX_REQS}")
                    else:
                        out_lines.append("Connection: close")
                    out_blob = ("\r\n".join(out_lines) + "\r\n\r\n").encode("latin1") + (b"" if method == "HEAD" else out_body)
                    resp_size = len(out_blob)
                    writer.write(out_blob)
                    await writer.drain()
                    if not keep_alive:
                        return
                finally:
                    if status:
                        log.info("[access] peer=%s srv=%s method=%s path=%s status=%s bytes=%s dur_ms=%.1f",
                                 peer_ip, self.listen_port, method, path.split("?", 1)[0],
                                 status, resp_size, (time.monotonic() - started) * 1000.0)
        except (ConnectionError, OSError):
            pass
        finally:
            await close_connection(writer)


def render_portal_html(req_host_raw: str, scheme: str, targets: List[dict],
                       allow_cidrs: List[str], portal_port: int) -> bytes:
    req_host = urlsplit("//" + req_host_raw).hostname or req_host_raw
    cards = []
    win_svg = (
        '<svg viewBox="0 0 24 24" fill="currentColor"><path d="M3 5.5 10.8 4.4v7.2H3V5.5zm0 13L10.8 19.6v-7.1H3v6zm8.9 1.3L21 21v-8.5h-9.1v7.3zm0-15.6v7.4H21V3l-9.1 1.2z"/></svg>'
    )
    linux_svg = (
        '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">'
        '<polyline points="4 17 10 11 4 5"/><line x1="12" y1="19" x2="20" y2="19"/></svg>'
    )
    for t in targets:
        url = "{}://{}:{}/".format(scheme, req_host, t["listen_port"])
        files_url = "{}://{}:{}/files".format(scheme, req_host, t["listen_port"])
        name = str(t.get("name", "host"))
        low = name.lower()
        is_win = "win" in low or "windows" in str(t.get("role", "")).lower()
        badge = "Windows" if is_win else "Linux"
        cls = "win" if is_win else "linux"
        port = html.escape(str(t["listen_port"]), quote=True)
        has_files = bool(t.get("local_dir") or t.get("ssh_alias"))
        files_btn = (
            '<a class="act" href="' + html.escape(files_url, quote=True) + '">\u6587\u4ef6</a>'
            if has_files else ""
        )
        cards.append(
            '<div class="card" data-port="' + port + '">'
            '<a class="card-main" href="' + html.escape(url, quote=True) + '">'
            '<span class="os-icon ' + cls + '" aria-hidden="true">' + (win_svg if is_win else linux_svg) + '</span>'
            '<span class="card-body">'
            '<span class="card-top">'
            '<span class="name">' + html.escape(name, quote=True) + '</span>'
            '<span class="badge ' + cls + '">' + badge + '</span>'
            '<span class="lat"><span class="dot checking"></span><span>\u68c0\u6d4b\u4e2d</span></span>'
            '</span>'
            '<span class="meta">:' + port + ' &rarr; '
            + html.escape(str(t["upstream_host"]), quote=True) + ':'
            + html.escape(str(t["upstream_port"]), quote=True) + '</span>'
            '<span class="specs"></span>'
            '</span>'
            '</a>'
            '<div class="card-foot">'
            '<a class="act primary" href="' + html.escape(url, quote=True) + '">\u8fdb\u5165\u684c\u9762</a>'
            + files_btn +
            '<button class="act cfg" type="button" data-port="' + port + '">\u8bbe\u7f6e</button>'
            '</div>'
            '</div>'
        )
    tpl = _load_template("portal_ui.html", "")
    if tpl:
        page = (
            tpl.replace("__CARDS__", "".join(cards))
               .replace("__SCHEME__", html.escape(scheme.upper(), quote=True))
               .replace("__CIDRS__", html.escape(", ".join(allow_cidrs), quote=True))
               .replace("__ENTRY__", html.escape(f"{req_host}:{portal_port}", quote=True))
        )
        return page.encode("utf-8")
    fallback = (
        '<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">'
        '<title>TailRemote EasyTier \u95e8\u6237</title></head><body>'
        + "".join(cards) + '</body></html>'
    )
    return fallback.encode("utf-8")


class ConnectionGuard:
    """Per-server concurrency cap plus a per-source-IP cap; over-limit gets 503."""

    def __init__(self, max_connections: int, max_per_ip: int, per_ip_counts: dict):
        self.sem = asyncio.Semaphore(max_connections)
        self.max_per_ip = max_per_ip
        self.per_ip = per_ip_counts

    @staticmethod
    async def refuse(writer):
        try:
            writer.write(build_response("503 Service Unavailable", "application/json",
                                        b'{"error":"busy"}', [("Retry-After", "1")]))
            await writer.drain()
        except (ConnectionError, OSError) as exc:
            log.debug("503 write failed: %s", exc)
        finally:
            await close_connection(writer)

    def wrap(self, handler):
        async def guarded(reader, writer):
            peer = writer.get_extra_info("peername")
            peer_ip = peer[0] if peer else ""
            if self.sem.locked():
                await self.refuse(writer)
                return
            await self.sem.acquire()
            count = self.per_ip.get(peer_ip, 0)
            if count >= self.max_per_ip:
                self.sem.release()
                await self.refuse(writer)
                return
            self.per_ip[peer_ip] = count + 1
            try:
                await handler(reader, writer)
            except Exception:
                log.debug("handler error", exc_info=True)
            finally:
                left = self.per_ip.get(peer_ip, 1) - 1
                if left > 0:
                    self.per_ip[peer_ip] = left
                else:
                    self.per_ip.pop(peer_ip, None)
                self.sem.release()
        return guarded


SETTINGS_PRESETS = [(1920, 1080), (1600, 900), (1280, 720), (2560, 1440), (1280, 800)]


def _json_bytes(obj) -> bytes:
    return json.dumps(obj, ensure_ascii=True).encode("utf-8")


def _valid_name(value) -> str:
    name = str(value if value is not None else "").strip()
    if not 1 <= len(name) <= 40:
        raise ValueError("name must be 1-40 characters")
    if any(ord(ch) < 32 or ord(ch) == 127 for ch in name):
        raise ValueError("name has control characters")
    return name


def _load_overrides(path: str) -> dict:
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _save_overrides(path: str, data: dict) -> bool:
    try:
        target = Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        tmp = target.with_name(target.name + ".tmp")
        tmp.write_text(json.dumps(data, ensure_ascii=False, indent=2), encoding="utf-8")
        tmp.replace(target)
        return True
    except OSError as exc:
        log.warning("settings: cannot save %s: %s", path, exc)
        return False


async def upstream_json(host: str, port: int, method: str, path: str, body=None,
                        cookie_name: str = "", cookie_token: str = "", timeout: float = 10.0):
    origin = "http://{}:{}".format(host, port)
    payload = b"" if body is None else json.dumps(body).encode("utf-8")
    headers = [
        "{} {} HTTP/1.1".format(method, path),
        "Host: {}:{}".format(host, port),
        "Connection: close",
        "Accept: application/json",
        "Origin: {}".format(origin),
    ]
    if cookie_name and cookie_token:
        headers.append("Cookie: {}={}".format(cookie_name, cookie_token))
    if payload:
        headers.append("Content-Type: application/json")
        headers.append("Content-Length: {}".format(len(payload)))
    try:
        reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), timeout)
        set_tcp_nodelay(writer)
        try:
            writer.write(("\r\n".join(headers) + "\r\n\r\n").encode("latin1") + payload)
            await writer.drain()
            head = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), timeout)
            lines = head[:-4].decode("latin1").split("\r\n")
            status = int(lines[0].split(" ", 2)[1])
            length = 0
            for line in lines[1:]:
                if line.lower().startswith("content-length:"):
                    length = int(line.split(":", 1)[1].strip())
            raw = b""
            if length > 0:
                raw = await asyncio.wait_for(reader.readexactly(length), timeout)
        finally:
            writer.close()
        if not raw:
            return status, None
        try:
            return status, json.loads(raw.decode("utf-8"))
        except ValueError:
            return status, raw.decode("utf-8", "replace")[:500]
    except Exception as exc:
        return 0, "upstream unreachable: {}".format(exc)


async def run_gateway(cfg: dict, cert: Optional[str], key: Optional[str]):
    bind_ip = cfg["bind_ip"]
    bind_ips = [b.strip() for b in cfg.get("bind_ips", []) if b.strip()] or [bind_ip]
    for b in bind_ips:
        if b in ("0.0.0.0", "::", ""):
            sys.exit("ERROR: wildcard bind addresses are refused")
    nets = load_networks(cfg)
    helper_js_path = cfg.get("helper_js_path", "")
    helper_store = HelperScriptStore(helper_js_path)
    default_i18n_dir = str(Path(helper_js_path).resolve().parent / "i18n") if helper_js_path else "/opt/tailremote/web-overlay/i18n"
    if not os.path.isdir(default_i18n_dir) and os.path.isdir("/opt/tailremote/web-overlay/i18n"):
        default_i18n_dir = "/opt/tailremote/web-overlay/i18n"
    i18n_store = I18nStore(str(cfg.get("i18n_dir", default_i18n_dir)))
    max_connections = int(cfg.get("max_connections", 64))
    max_per_ip = int(cfg.get("max_per_ip", 16))
    per_ip_counts: Dict[str, int] = {}

    targets = cfg.get("targets", [])
    for t in targets:
        token = t.get("windows_token", "") or t.get("token", "")
        if not token:
            continue
        host = t.get("upstream_host", "")
        try:
            upstream_ip = ipaddress.IPv4Address(str(host))
        except ValueError:
            sys.exit(f"ERROR: target {t.get('name', '?')!r} injects a token but "
                     f"upstream_host {host!r} is not an IPv4 literal")
        if not upstream_ip.is_loopback and not any(upstream_ip in n for n in nets):
            sys.exit(f"ERROR: target {t.get('name', '?')!r} injects a token but "
                     f"upstream_host {host} is outside allow_cidrs and not loopback")

    ssl_ctx = None
    scheme = "http"
    if cert and key:
        ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ssl_ctx.load_cert_chain(certfile=cert, keyfile=key)
        ssl_ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        scheme = "https"

    servers = []
    portal_port = int(cfg.get("portal_port", 7440))
    portal_authorities = [f"{ip}:{portal_port}" for ip in bind_ips]
    state_dir = (os.environ.get("STATE_DIRECTORY") or "/var/lib/tailremote-gateway").split(":")[0]
    overrides_path = os.path.join(state_dir, "overrides.json")
    overrides = _load_overrides(overrides_path)
    configure_files(os.path.join(state_dir, "spool"),
                    str(cfg.get("files_ssh_config", FILES_SSH_CONFIG)),
                    int(cfg.get("files_max_mb", 256)) * 1024 * 1024)
    _spool_sweeper_task = asyncio.create_task(files_spool_sweeper())

    # Portal /api/hosts cache (5s TTL so repeated portal refreshes are instant)
    hosts_cache = {"ts": 0.0, "payload": None}

    def display_targets():
        shown = []
        for t in targets:
            item = dict(t)
            item["name"] = overrides.get(str(t["listen_port"]), t["name"])
            shown.append(item)
        return shown

    async def portal_route(method, full_path, body, req_host=None):
        req_host = req_host or portal_authorities[0]
        p_clean = full_path.split("?", 1)[0]
        qs = urllib.parse.parse_qs(full_path.split("?", 1)[1]) if "?" in full_path else {}
        json_type = "application/json; charset=utf-8"

        if method in ("GET", "HEAD") and p_clean == "/":
            return "200 OK", "text/html; charset=utf-8", render_portal_html(
                req_host, scheme, display_targets(), cfg.get("allow_cidrs", []), portal_port), "no-store"

        if method in ("GET", "HEAD") and p_clean == "/favicon.ico":
            return "200 OK", "image/svg+xml", FAVICON_SVG, "public, max-age=86400"

        if method == "GET" and p_clean == "/api/hosts":
            fresh = qs.get("fresh", ["0"])[0] == "1"
            now_m = time.monotonic()
            if not fresh and hosts_cache["payload"] is not None and (now_m - hosts_cache["ts"]) < 5.0:
                return "200 OK", json_type, hosts_cache["payload"], "no-store"

            async def one(t):
                t0 = time.monotonic()
                st, data = await upstream_json(
                    str(t["upstream_host"]), int(t["upstream_port"]), "GET", "/api/status",
                    cookie_name=str(t.get("cookie_name", "tr_direct")),
                    cookie_token=str(t.get("windows_token", "") or t.get("token", "")),
                    timeout=2.5,
                )
                lat_ms = round((time.monotonic() - t0) * 1000.0, 1)
                item = {
                    "port": int(t["listen_port"]),
                    "origName": t["name"],
                    "name": overrides.get(str(t["listen_port"]), t["name"]),
                    "role": t.get("role", ""),
                    "upstream": "{}:{}".format(t["upstream_host"], t["upstream_port"]),
                    "online": st == 200,
                    "latencyMs": lat_ms if st == 200 else None,
                    "platform": None,
                    "encoder": None,
                    "codecs": [],
                    "display": None,
                    "sessionsCount": 0,
                    "canMode": False,
                    "virtualDisplays": False,
                    "virtual": False,
                    "hasFiles": bool(t.get("local_dir") or t.get("ssh_alias")),
                }
                if st == 200 and isinstance(data, dict):
                    upd = data.get("update")
                    ver = (upd.get("current") if isinstance(upd, dict) else None) or data.get("version")
                    item["version"] = str(ver) if ver else None
                    item["platform"] = data.get("platform")
                    item["hostName"] = data.get("name")
                    item["encoder"] = data.get("encoder")
                    item["codecs"] = data.get("codecs") or []
                    item["sessionsCount"] = int(data.get("connections") or len(data.get("sessions") or []))
                    screens = data.get("displays") or []
                    if screens:
                        first = screens[0]
                        item["display"] = {"id": first.get("id"), "width": first.get("width"),
                                           "height": first.get("height")}
                    item["canMode"] = bool(data.get("platform") in ("windows", "linux")
                                           and data.get("displayModes") and item["display"])
                    item["virtualDisplays"] = bool(data.get("virtualDisplays")) and not bool(data.get("virtualDisplayDriverDisabled"))
                    item["vddInstalled"] = bool(data.get("virtualDisplayDriverInstalled", True))
                    item["virtual"] = bool(item["display"] and screens[0].get("isVirtual"))
                return item

            items = await asyncio.gather(*(one(t) for t in targets))
            payload = _json_bytes({
                "hosts": list(items),
                "presets": [[w, h] for w, h in SETTINGS_PRESETS],
            })
            hosts_cache["ts"] = time.monotonic()
            hosts_cache["payload"] = payload
            return "200 OK", json_type, payload, "no-store"

        match = re.fullmatch(r"/api/hosts/([0-9]{2,5})/(name|mode|virtual)", p_clean)
        if not match or method != "POST":
            return "404 Not Found", json_type, b'{"error":"not_found"}', "no-store"
        port, action = int(match.group(1)), match.group(2)
        target = next((t for t in targets if int(t["listen_port"]) == port), None)
        if target is None:
            return "404 Not Found", json_type, b'{"error":"unknown_host"}', "no-store"
        try:
            data = json.loads(body.decode("utf-8")) if body else {}
            if not isinstance(data, dict):
                raise ValueError
        except ValueError:
            return "400 Bad Request", json_type, b'{"error":"bad_json"}', "no-store"

        if action == "name":
            try:
                name = _valid_name(data.get("name"))
            except ValueError as exc:
                return "400 Bad Request", json_type, _json_bytes({"error": str(exc)}), "no-store"
            key_s = str(port)
            if name == target["name"]:
                overrides.pop(key_s, None)
            else:
                overrides[key_s] = name
            if not _save_overrides(overrides_path, overrides):
                return "500 Internal Server Error", json_type, b'{"error":"cannot_save"}', "no-store"
            hosts_cache["ts"] = 0.0
            return "200 OK", json_type, _json_bytes({"ok": True, "name": name}), "no-store"

        if action == "virtual":
            try:
                width = int(data.get("width"))
                height = int(data.get("height"))
                if not (640 <= width <= 4096 and 480 <= height <= 2160):
                    raise ValueError
            except (TypeError, ValueError):
                return "400 Bad Request", json_type, b'{"error":"bad_size"}', "no-store"
            st, info = await upstream_json(
                str(target["upstream_host"]), int(target["upstream_port"]), "GET", "/api/status",
                cookie_name=str(target.get("cookie_name", "tr_direct")),
                cookie_token=str(target.get("windows_token", "") or target.get("token", "")),
                timeout=10.0)
            screens = (info or {}).get("displays") if isinstance(info, dict) else None
            can = (st == 200 and isinstance(info, dict) and info.get("platform") == "windows"
                   and info.get("virtualDisplays"))
            if not can:
                return "409 Conflict", json_type, b'{"ok":false,"error":"unsupported"}', "no-store"
            existing = next((s for s in (screens or []) if s.get("isVirtual")), None)
            up_path = "/api/displays/virtual/mode" if existing else "/api/displays"
            up_status, up_body = await upstream_json(
                str(target["upstream_host"]), int(target["upstream_port"]), "POST", up_path,
                body={"width": width, "height": height, "hiDPI": bool(data.get("hiDPI"))},
                cookie_name=str(target.get("cookie_name", "tr_direct")),
                cookie_token=str(target.get("windows_token", "") or target.get("token", "")),
                timeout=15.0)
            ok = 200 <= up_status < 300
            payload = {"ok": ok, "status": up_status}
            if isinstance(up_body, dict):
                if up_body.get("id"):
                    payload["id"] = up_body["id"]
                if not ok:
                    payload["error"] = up_body.get("error") or "upstream refused"
            hosts_cache["ts"] = 0.0
            return ("200 OK" if ok else "502 Bad Gateway"), json_type, _json_bytes(payload), "no-store"

        try:
            width = int(data.get("width"))
            height = int(data.get("height"))
            if not (640 <= width <= 4096 and 480 <= height <= 2160):
                raise ValueError
        except (TypeError, ValueError):
            return "400 Bad Request", json_type, b'{"error":"bad_size"}', "no-store"
        st, info = await upstream_json(
            str(target["upstream_host"]), int(target["upstream_port"]), "GET", "/api/status",
            cookie_name=str(target.get("cookie_name", "tr_direct")),
            cookie_token=str(target.get("windows_token", "") or target.get("token", "")),
            timeout=10.0)
        screens = (info or {}).get("displays") if isinstance(info, dict) else None
        can = (st == 200 and isinstance(info, dict) and info.get("platform") in ("windows", "linux")
               and info.get("displayModes") and screens)
        if not can:
            return "409 Conflict", json_type, b'{"ok":false,"error":"unsupported"}', "no-store"
        screen_id = str(screens[0].get("id", "DISPLAY1"))
        up_status, up_body = await upstream_json(
            str(target["upstream_host"]), int(target["upstream_port"]), "POST",
            "/api/displays/" + urllib.parse.quote(screen_id, safe="") + "/mode",
            body={"width": width, "height": height, "hiDPI": False},
            cookie_name=str(target.get("cookie_name", "tr_direct")),
            cookie_token=str(target.get("windows_token", "") or target.get("token", "")),
            timeout=15.0)
        ok = 200 <= up_status < 300
        payload = {"ok": ok, "status": up_status}
        if not ok:
            payload["error"] = up_body if isinstance(up_body, str) else (up_body.get("error") or "upstream refused")
        hosts_cache["ts"] = 0.0
        return ("200 OK" if ok else "502 Bad Gateway"), json_type, _json_bytes(payload), "no-store"

    async def handle_portal(reader, writer):
        set_tcp_nodelay(writer)
        peer = writer.get_extra_info("peername")
        peer_ip = peer[0] if peer else ""
        if not ip_allowed(peer_ip, nets):
            started = time.monotonic()
            resp = build_response("403 Forbidden", "application/json", b'{"error":"cidr_denied"}')
            writer.write(resp)
            await writer.drain()
            log.info("[access] peer=%s srv=portal method=- path=- status=403 bytes=%s dur_ms=%.1f",
                     peer_ip, len(resp), (time.monotonic() - started) * 1000.0)
            await close_connection(writer)
            return

        req_count = 0
        try:
            while req_count < KEEPALIVE_MAX_REQS:
                req_count += 1
                started = time.monotonic()
                method = "-"
                path = "-"
                status = 0
                resp_size = 0
                try:
                    read_timeout = 5.0 if req_count == 1 else KEEPALIVE_IDLE_TIMEOUT
                    try:
                        start_line, req_headers, _ic, _cl, _body = await asyncio.wait_for(
                            read_http_message(reader), timeout=read_timeout)
                        parts = start_line.split(" ", 2)
                        if len(parts) >= 2:
                            method, path = parts[0], parts[1]
                    except BadRequest:
                        resp = build_response("400 Bad Request", "application/json", b'{"error":"bad_request"}')
                        status, resp_size = 400, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return
                    except Exception:
                        return
                    want_ka = client_wants_keepalive(req_headers)
                    want_gz = client_accepts_gzip(req_headers)
                    req_host = next((v for k, v in req_headers if k.lower() == "host"), portal_authorities[0])
                    source_error = check_request_source(method, req_headers, portal_authorities)
                    if source_error:
                        resp = build_response("403 Forbidden", "application/json",
                                              json.dumps({"error": source_error}).encode("utf-8"))
                        status, resp_size = 403, len(resp)
                        writer.write(resp)
                        await writer.drain()
                        return
                    route_status, route_type, route_body, route_cc = await portal_route(
                        method, path, _body, req_host)
                    status = int(route_status.split(" ", 1)[0])
                    keep_alive = want_ka and (req_count < KEEPALIVE_MAX_REQS) and (200 <= status < 500)
                    resp = build_response(route_status, route_type, route_body,
                                          keep_alive=keep_alive, cache_control=route_cc,
                                          compress_gzip=want_gz, head_only=(method == "HEAD"))
                    resp_size = len(resp)
                    writer.write(resp)
                    await writer.drain()
                    if not keep_alive:
                        return
                finally:
                    if status:
                        log.info("[access] peer=%s srv=portal method=%s path=%s status=%s bytes=%s dur_ms=%.1f",
                                 peer_ip, method, path.split("?", 1)[0], status, resp_size,
                                 (time.monotonic() - started) * 1000.0)
        except (ConnectionError, OSError):
            pass
        finally:
            await close_connection(writer)

    portal_guard = ConnectionGuard(max_connections, max_per_ip, per_ip_counts)
    for ip in bind_ips:
        srv_portal = await asyncio.start_server(portal_guard.wrap(handle_portal), ip, portal_port,
                                                ssl=ssl_ctx, limit=MAX_HEAD_BYTES)
        servers.append(srv_portal)
        print(f"[gateway] portal listening on {scheme}://{ip}:{portal_port}/", flush=True)

    all_proxies: Dict[str, TargetProxy] = {}
    for t in targets:
        proxy = TargetProxy(t, nets, helper_store, i18n_store, bind_ips, scheme, portal_port, all_proxies, overrides)
        all_proxies[proxy.name] = proxy
        guard = ConnectionGuard(max_connections, max_per_ip, per_ip_counts)
        for ip in bind_ips:
            srv = await asyncio.start_server(guard.wrap(proxy.handle), ip, proxy.listen_port,
                                             ssl=ssl_ctx, limit=MAX_HEAD_BYTES)
            servers.append(srv)
            print(f"[gateway] {proxy.name}: {scheme}://{ip}:{proxy.listen_port}/ -> "
                  f"http://{proxy.upstream_host}:{proxy.upstream_port}/ "
                  f"(token_inject={'yes' if proxy.cookie_token else 'no'}, helper={'yes' if proxy.inject_helper else 'no'})",
                  flush=True)

    async def _prewarm_file_homes():
        await asyncio.sleep(0.3)
        while True:
            tasks = []
            for p in all_proxies.values():
                if p.file_backend and p.file_backend[0] == "sftp":
                    tasks.append(files_browse_ls(p.name, p.file_backend, raw_path="", fresh=True))
            if tasks:
                await asyncio.gather(*tasks, return_exceptions=True)
            await asyncio.sleep(180.0)

    _prewarm_task = asyncio.create_task(_prewarm_file_homes())
    await asyncio.gather(*(s.serve_forever() for s in servers))


def main():
    ap = argparse.ArgumentParser(description="EasyTier-only zero-token gateway for TailRemote")
    ap.add_argument("--config", required=True, help="Path to gateway JSON config")
    ap.add_argument("--cert", default=None, help="TLS cert PEM (required unless allow_plain_http)")
    ap.add_argument("--key", default=None, help="TLS private key PEM (required unless allow_plain_http)")
    args = ap.parse_args()
    logging.basicConfig(stream=sys.stdout, level=logging.INFO, format="%(message)s")
    cfg = json.loads(Path(args.config).read_text(encoding="utf-8"))

    raw_bind = cfg.get("bind_ip")
    if not isinstance(raw_bind, str):
        sys.exit("ERROR: bind_ip must be a specific IPv4 address of this host")
    try:
        bind = ipaddress.IPv4Address(raw_bind)
    except ipaddress.AddressValueError:
        sys.exit(f"ERROR: bind_ip {raw_bind!r} is not an IPv4 address")
    if bind.is_unspecified:
        sys.exit("ERROR: bind_ip must be your specific EasyTier IP (e.g. 10.144.144.10), not 0.0.0.0")
    cfg["bind_ip"] = str(bind)

    if bool(args.cert) != bool(args.key):
        sys.exit("ERROR: --cert and --key must be given together")
    if not args.cert and not args.key and cfg.get("allow_plain_http") is not True:
        sys.exit("ERROR: refusing plain HTTP; give --cert/--key or set allow_plain_http: true")
    asyncio.run(run_gateway(cfg, args.cert, args.key))


if __name__ == "__main__":
    main()

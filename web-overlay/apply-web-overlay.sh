#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# Idempotently install tr-lan-helper.js into an upstream TailRemote web/ directory.
# Usage: bash apply-web-overlay.sh /path/to/tailremote/web
set -euo pipefail

WEB_DIR="${1:-}"
if [ -z "${WEB_DIR}" ] || [ ! -f "${WEB_DIR}/index.html" ]; then
  echo "Usage: $0 /path/to/tailremote/web" >&2
  exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cp -f "${SCRIPT_DIR}/tr-lan-helper.js" "${WEB_DIR}/tr-lan-helper.js"

TAG='<script src="/tr-lan-helper.js"></script>'
if ! grep -q "tr-lan-helper.js" "${WEB_DIR}/index.html"; then
  # Insert right before <script type="module" so RTCPeerConnection hook installs before app.js runs.
  python3 - "${WEB_DIR}/index.html" "${TAG}" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1])
tag = sys.argv[2]
html = p.read_text(encoding="utf-8")
marker = '<script type="module"'
if marker in html:
    html = html.replace(marker, f"    {tag}\n    {marker}", 1)
elif "</body>" in html:
    html = html.replace("</body>", f"    {tag}\n  </body>", 1)
else:
    html += "\n" + tag + "\n"
p.write_text(html, encoding="utf-8")
PY
  echo "Injected tr-lan-helper.js into ${WEB_DIR}/index.html"
else
  echo "tr-lan-helper.js already present in ${WEB_DIR}/index.html (updated script)"
fi

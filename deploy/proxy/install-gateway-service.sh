#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# Install and enable tailremote-gateway.service on a Debian/Ubuntu EasyTier host.
#
# Usage: sudo bash install-gateway-service.sh [--dry-run]
#
# --dry-run only checks the inputs, prints the rendered unit and runs
# systemd-analyze verify on a temporary copy: it writes no unit, creates no
# account and starts nothing.
#
# Paths can be overridden for testing:
#   INSTALL_DIR (default /opt/tailremote)
#   GATEWAY_CONFIG (default /etc/tailremote/gateway.json)
#   GATEWAY_CERT (default /etc/tailremote/leaf.crt)
#   GATEWAY_KEY (default /etc/tailremote/leaf.key)
#   SERVICE_USER (default tailremote-gateway)
set -euo pipefail

DRY_RUN=0
for arg in "$@"; do
  case "$arg" in
    --dry-run) DRY_RUN=1 ;;
    -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

INSTALL_DIR="${INSTALL_DIR:-/opt/tailremote}"
CONFIG_FILE="${GATEWAY_CONFIG:-/etc/tailremote/gateway.json}"
CERT_FILE="${GATEWAY_CERT:-/etc/tailremote/leaf.crt}"
KEY_FILE="${GATEWAY_KEY:-/etc/tailremote/leaf.key}"
SERVICE_USER="${SERVICE_USER:-tailremote-gateway}"
UNIT_NAME=tailremote-gateway.service
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "$DRY_RUN" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
  echo "Please run as root (sudo)." >&2
  exit 1
fi

# ---- checks ---------------------------------------------------------------
if [ ! -r "$CONFIG_FILE" ]; then
  echo "ERROR: config $CONFIG_FILE not found or unreadable." >&2
  exit 1
fi
if ! python3 -c 'import json,sys; json.load(open(sys.argv[1], encoding="utf-8"))' "$CONFIG_FILE"; then
  echo "ERROR: $CONFIG_FILE is not valid JSON." >&2
  exit 1
fi
BIND_IP=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1], encoding="utf-8")).get("bind_ip", ""))' "$CONFIG_FILE")
PORTAL_PORT=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1], encoding="utf-8")).get("portal_port", 7440))' "$CONFIG_FILE")
if [ -z "$BIND_IP" ] || [ "$BIND_IP" = "0.0.0.0" ]; then
  echo "ERROR: bind_ip must be a specific local address, got '$BIND_IP'." >&2
  exit 1
fi
if command -v ip > /dev/null 2>&1; then
  LOCAL_ADDRS=$(ip -o addr show | awk '{print $4}' | cut -d/ -f1)
else
  LOCAL_ADDRS=$(hostname -I | tr ' ' '\n')
fi
if ! printf '%s\n' "$LOCAL_ADDRS" | grep -qx "$BIND_IP"; then
  echo "ERROR: bind_ip $BIND_IP is not an address of this host." >&2
  exit 1
fi
if [ ! -r "$CERT_FILE" ]; then
  echo "ERROR: TLS certificate $CERT_FILE not found." >&2
  exit 1
fi
if [ ! -r "$KEY_FILE" ]; then
  echo "ERROR: TLS private key $KEY_FILE not found." >&2
  exit 1
fi
if [ ! -x "$INSTALL_DIR/deploy/proxy/easytier_gateway.py" ]; then
  echo "ERROR: $INSTALL_DIR/deploy/proxy/easytier_gateway.py not found or not executable." >&2
  exit 1
fi

render_unit() {
  local install_dir=$1 config=$2 cert=$3 key=$4 user=$5
  local esc
  esc() { printf '%s' "$1" | sed -e 's/[\\&|]/\\&/g'; }
  sed -e "s|/opt/tailremote|$(esc "$install_dir")|g" \
      -e "s|/etc/tailremote/gateway.json|$(esc "$config")|g" \
      -e "s|/etc/tailremote/leaf.crt|$(esc "$cert")|g" \
      -e "s|/etc/tailremote/leaf.key|$(esc "$key")|g" \
      -e "s|^User=tailremote-gateway$|User=${user}|" \
      -e "s|^Group=tailremote-gateway$|Group=${user}|" \
      "${SCRIPT_DIR}/tailremote-gateway.service"
}

TMP_DIR=$(mktemp -d /tmp/tailremote-gateway.unit.XXXXXX)
TMP_UNIT="$TMP_DIR/tailremote-gateway.service"
trap 'rm -rf "$TMP_DIR"' EXIT
render_unit "$INSTALL_DIR" "$CONFIG_FILE" "$CERT_FILE" "$KEY_FILE" "$SERVICE_USER" > "$TMP_UNIT"

if [ "$DRY_RUN" -eq 1 ]; then
  echo "--- checks passed: config JSON, bind_ip $BIND_IP is local, cert and key present"
  echo "--- rendered unit (dry run: nothing installed) ---"
  cat "$TMP_UNIT"
  echo "--- systemd-analyze verify ---"
  systemd-analyze verify "$TMP_UNIT"
  echo "Portal: https://${BIND_IP}:${PORTAL_PORT}/"
  echo "Dry run only: no user, unit, daemon-reload or service start was performed."
  exit 0
fi

# ---- install --------------------------------------------------------------
if ! id "$SERVICE_USER" > /dev/null 2>&1; then
  useradd --system --no-create-home --shell /usr/sbin/nologin "$SERVICE_USER"
  echo "Created system user $SERVICE_USER."
fi
install -m 0644 "$TMP_UNIT" "/etc/systemd/system/${UNIT_NAME}"
systemd-analyze verify "/etc/systemd/system/${UNIT_NAME}"
systemctl daemon-reload
echo "Portal: https://${BIND_IP}:${PORTAL_PORT}/"
systemctl enable --now "$UNIT_NAME"
systemctl --no-pager status "$UNIT_NAME" || true

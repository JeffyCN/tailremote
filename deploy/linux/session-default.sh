#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# Default X11 session for the TailRemote Linux host (the --session hook).
#
# The host runs this script with DISPLAY set, in its own process group, and
# signals that group with SIGTERM when the session stops. Everything this
# script starts shares the group, so on exit it signals the whole group (or
# just its own children when it is not the group leader) and waits, leaving
# no orphans.
#
# What it starts:
#   1. a real desktop session when one is installed - LXDE (startlxde:
#      openbox + lxpanel + pcmanfm desktop + menu), else XFCE, else a bare
#      openbox with a terminal;
#   2. /etc/tailremote/autostart (owner hook), when present and executable.
set -u

: "${DISPLAY:?DISPLAY must be set by the host}"

AUTOSTART="/etc/tailremote/autostart"
CHILDREN=()

start_child() {
  "$@" &
  CHILDREN+=("${CHILDREN[@]+"${CHILDREN[@]}"}" "$!")
}

on_exit() {
  local rc=$?
  trap - EXIT INT TERM
  trap '' TERM INT HUP
  local pgid p
  pgid="$(ps -o pgid= -p "$$" 2>/dev/null | tr -d '[:space:]')"
  if [ -n "${pgid}" ] && [ "${pgid}" = "$$" ]; then
    # We lead our own process group: signal everyone in it, ourselves included.
    kill -TERM "-$$" 2>/dev/null || true
  else
    for p in ${CHILDREN[@]+"${CHILDREN[@]}"}; do
      kill -TERM "${p}" 2>/dev/null || true
    done
  fi
  wait 2>/dev/null || true
  exit "${rc}"
}
trap on_exit EXIT INT TERM

# A desktop needs a session bus; start one tied to this session when the host
# did not provide it.
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && command -v dbus-launch >/dev/null 2>&1; then
  eval "$(dbus-launch --sh-syntax --exit-with-session)"
fi

# Suppress lxpolkit in headless non-logind Xvfb sessions ("No session for pid" modal dialog).
if [ -z "${XDG_SESSION_ID:-}" ] && [ -n "${HOME:-}" ]; then
  mkdir -p "${HOME}/.config/lxsession/LXDE" "${HOME}/.config/autostart" 2>/dev/null || true
  if [ -f "${HOME}/.config/lxsession/LXDE/desktop.conf" ]; then
    sed -i 's/^polkit\/command=.*/polkit\/command=/' "${HOME}/.config/lxsession/LXDE/desktop.conf" 2>/dev/null || true
  else
    printf '[Session]\nwindow_manager=openbox-lxde\ndisable_autostart=no\npolkit/command=\n' > "${HOME}/.config/lxsession/LXDE/desktop.conf" 2>/dev/null || true
  fi
  printf '[Desktop Entry]\nType=Application\nName=LXPolKit\nHidden=true\n' > "${HOME}/.config/autostart/lxpolkit.desktop" 2>/dev/null || true
fi

# 1) The desktop session.
if command -v startlxde >/dev/null 2>&1; then
  start_child startlxde
elif command -v xfce4-session >/dev/null 2>&1; then
  start_child xfce4-session
else
  # Bare fallback: a window manager, one terminal and a non-black background.
  command -v xsetroot >/dev/null 2>&1 && xsetroot -solid "#1e2430"
  command -v openbox >/dev/null 2>&1 && start_child openbox
  if command -v xterm >/dev/null 2>&1; then
    start_child xterm -u8 -fa "Noto Sans CJK SC" -fs 12 -geometry 120x36+60+60
  elif command -v xfce4-terminal >/dev/null 2>&1; then
    start_child xfce4-terminal --disable-server
  else
    echo "session-default: no desktop environment and no terminal found" >&2
  fi
fi

# 2) Owner hook: custom autostart entry, run last.
if [ -x "${AUTOSTART}" ]; then
  start_child "${AUTOSTART}"
fi

# Stay alive until the host stops us (or the session's own leader is gone).
wait

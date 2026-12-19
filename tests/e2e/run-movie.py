#!/usr/bin/env python3
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Play a numbered movie on the host virtual display and measure it from a second Mac.

Build movie-fixture.swift and prepare a 720p60 clip using mark-movie.sh.
The viewer Mac needs Chrome, Node 22+, and SSH access. The runner copies its
browser test modules there and retrieves the Chromium RTC event log on exit.
"""
import argparse
import json
import math
import os
from pathlib import Path
import shlex
import subprocess
import threading
import time
import urllib.request


def remote(peer, *args):
    return ["ssh", "-o", "BatchMode=yes", peer, shlex.join(args)]


def sample_host(output, status_url, stop):
    with output.open("w") as log:
        while not stop.is_set():
            timestamp = time.time_ns() / 1e6
            with urllib.request.urlopen(status_url, timeout=3) as response:
                status = json.load(response)
            processes = subprocess.check_output(["ps", "-Aceo", "pcpu=,comm="], text=True)
            usage = []
            for line in processes.splitlines():
                cpu, name = line.strip().split(None, 1)
                usage.append((float(cpu), os.path.basename(name)))
            sample = dict(hostEpochMs=timestamp, active=status["connections"],
                          load=os.getloadavg(), top=sorted(usage, reverse=True)[:8])
            print(json.dumps(sample), file=log, flush=True)
            stop.wait(1)


def send(viewer, value):
    print(json.dumps(value), file=viewer.stdin, flush=True)


def calibrate(viewer):
    samples = []
    for _ in range(12):
        before = time.time_ns() / 1e6
        send(viewer, {"ping": True})
        line = viewer.stdout.readline()
        after = time.time_ns() / 1e6
        if not line.startswith("CLOCK "):
            raise RuntimeError(f"Viewer clock response was {line!r}")
        offset = (before + after) / 2 - float(line.split()[1])
        samples.append([round(after - before, 3), round(offset, 3)])
    low = max(offset - trip / 2 - 1 for trip, offset in samples)
    high = min(offset + trip / 2 + 1 for trip, offset in samples)
    if low > high:
        raise RuntimeError("Clock offset changed during calibration")
    return (low + high) / 2, (high - low) / 2, sorted(samples)


def wait_for_fixture(source, out):
    deadline = time.monotonic() + 10
    source_log = out / "source.jsonl"
    while time.monotonic() < deadline:
        if source.poll() is not None:
            raise RuntimeError((out / "source.out").read_text())
        if source_log.exists() and '"ready"' in source_log.read_text():
            return
        time.sleep(0.1)
    raise TimeoutError("Native movie fixture did not finish preroll")


def record(viewer, args, out):
    if viewer.stdout.readline().strip() != "MOVIE_READY":
        raise RuntimeError((out / "client.err").read_text() or "Viewer did not connect")
    offset, uncertainty, samples = calibrate(viewer)
    host_start = math.ceil(time.time_ns() / 1e6 + 2400)
    config = dict(playbackStartEpochMs=host_start - offset, hostOffsetMs=offset,
                  clockUncertaintyMs=uncertainty, calibration=samples, label=out.name)
    (out / "config.json").write_text(json.dumps(config))
    (out / "start").write_text(str(host_start))
    send(viewer, config)
    print("START", out.name, host_start, flush=True)
    stop = threading.Event()
    sampler = None
    if args.host_load:
        sampler = threading.Thread(target=sample_host, args=(out / "load.jsonl", args.status_url, stop))
        sampler.start()
    try:
        for line in viewer.stdout:
            if line.startswith("MOVIE_RESULT "):
                result = json.loads(line.partition(" ")[2])
                (out / "receiver.json").write_text(json.dumps(result, separators=(",", ":")))
                print("RESULT", out.name, len(result["stats"]), "samples,",
                      len(result["frames"]), "video callbacks,", result["visibility"], flush=True)
            else:
                print(line.rstrip(), flush=True)
        if viewer.wait() != 0 or not (out / "receiver.json").exists():
            raise RuntimeError((out / "client.err").read_text() or "Viewer measurement failed")
    finally:
        stop.set()
        if sampler:
            sampler.join()


def run(args):
    out = args.output.resolve()
    out.mkdir(parents=True)
    peer = args.ssh
    temp = subprocess.check_output(remote(peer, "mktemp", "-d", "/tmp/tailremote-movie.XXXXXXXX"),
                                   text=True).strip()
    rtc = temp + "/rtc"
    try:
        subprocess.run(remote(peer, "mkdir", rtc), check=True)
        viewer_path = args.remote_viewer
        if not viewer_path:
            sources = Path(__file__).resolve().parent
            modules = [sources / name for name in ("viewer.mjs", "movie-timeline.mjs", "chrome-window.mjs")]
            subprocess.run(["scp", "-q", "-o", "BatchMode=yes", *modules, f"{peer}:{temp}/"], check=True)
            viewer_path = temp + "/viewer.mjs"
        environment = ["HEADED=1", "RTC_EVENT_LOG=" + rtc]
        if args.launch_services:
            environment.append("LAUNCH_SERVICES=1")
        if args.codec:
            environment.append("FORCE_CODEC=" + args.codec)
        with (out / "source.out").open("w") as source_out, (out / "client.err").open("w") as client_err:
            source = subprocess.Popen([args.fixture, args.clip, out / "start", out / "source.jsonl"],
                                      stdout=source_out, stderr=subprocess.STDOUT)
            try:
                wait_for_fixture(source, out)
                command = remote(peer, "env", *environment, args.remote_node, viewer_path, args.url, "--movie")
                with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=client_err, text=True, bufsize=1) as viewer:
                    try:
                        record(viewer, args, out)
                    finally:
                        viewer.stdin.close()
            finally:
                if source.poll() is None:
                    source.terminate()
                source.wait()
        subprocess.run(["scp", "-rq", "-o", "BatchMode=yes", f"{peer}:{rtc}", str(out / "air-rtc")], check=True)
    finally:
        subprocess.run(remote(peer, "rm", "-r", temp), check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ssh", required=True, help="SSH destination of the viewer Mac")
    parser.add_argument("--url", required=True, help="Full TailRemote URL of the controlled virtual display")
    parser.add_argument("--clip", required=True, type=Path, help="Frame-numbered 720p60 movie")
    parser.add_argument("--output", required=True, type=Path, help="New directory for this run")
    parser.add_argument("--fixture", default="/tmp/tailremote-movie-fixture", help="Compiled native movie fixture")
    parser.add_argument("--remote-node", default="/usr/local/bin/node", help="Node executable on the viewer")
    parser.add_argument("--remote-viewer", help="Use an existing remote viewer.mjs and its sibling modules")
    parser.add_argument("--codec", choices=["H264", "H265", "VP8", "VP9", "AV1"], help="Override browser codec selection")
    parser.add_argument("--launch-services", action=argparse.BooleanOptionalAction,
                        default=os.environ.get("LAUNCH_SERVICES") == "1",
                        help="Open the test browser through macOS LaunchServices")
    parser.add_argument("--host-load", action=argparse.BooleanOptionalAction, default=True,
                        help="Sample active host sessions, CPU load and top process names each second")
    parser.add_argument("--status-url", default="http://127.0.0.1:17581/api/status", help="Local host status endpoint")
    run(parser.parse_args())


if __name__ == "__main__":
    main()

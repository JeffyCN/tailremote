#!/usr/bin/env python3
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Measure hover latency from the viewer's mouse event to the actual remote pixels."""
import argparse
import json
from pathlib import Path
import runpy
import subprocess
import time

from movie_native import NativeTrace, distribution

ROOT = Path(__file__).resolve().parent
MOVIE_RUNNER = runpy.run_path(str(ROOT / "run-movie.py"))
REMOTE = MOVIE_RUNNER["remote"]


def run(args):
    args.output.mkdir(parents=True)
    with (args.output / "fixture.jsonl").open("w") as events:
        fixture = subprocess.Popen([args.fixture], stdout=events)
        try:
            temp = subprocess.check_output(REMOTE(args.ssh, "mktemp", "-d", "/tmp/tailremote-hover.XXXXXXXX"),
                                           text=True).strip()
            try:
                modules = ["viewer.mjs", "movie-timeline.mjs", "chrome-window.mjs", "hover-timeline.mjs"]
                subprocess.run(["scp", "-q", "-o", "BatchMode=yes", *(ROOT / m for m in modules),
                                f"{args.ssh}:{temp}/"], check=True)
                if fixture.poll() is not None:
                    raise RuntimeError("Hover fixture exited")
                command = REMOTE(args.ssh, "env", "HEADED=1", "LAUNCH_SERVICES=1",
                                 f"HOVER_ROUNDS={args.rounds}", args.remote_node,
                                 f"{temp}/viewer.mjs", args.url, "--hover")
                with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      text=True, bufsize=1) as viewer:
                    line = viewer.stdout.readline()
                    if line.strip() != "HOVER_READY":
                        raise RuntimeError(f"Viewer could not find the hover fixture: {line!r}")
                    offset, error, _ = MOVIE_RUNNER["calibrate"](viewer)
                    MOVIE_RUNNER["send"](viewer, {"begin": True})
                    for line in viewer.stdout:
                        if line.startswith("HOVER_RESULT "):
                            result = json.loads(line.partition(" ")[2])
                            result.update(hostOffsetMs=offset, clockUncertaintyMs=error)
                            (args.output / "air.json").write_text(json.dumps(result, indent=2))
                    if viewer.wait() != 0:
                        raise RuntimeError("Viewer measurement failed")
            finally:
                subprocess.run(REMOTE(args.ssh, "rm", "-r", temp), check=True)
        finally:
            fixture.terminate()
            fixture.wait()


def analyze(args):
    run = json.loads((args.output / "air.json").read_text())
    clock = run["timeOrigin"]
    offset = run["hostOffsetMs"]
    session = run["before"]["sessionID"]
    stats = [{ "sender": run[when]["sender"], "receiver": run[when]} for when in ("before", "after")]
    trace_data = dict(stats=stats, hostOffsetMs=offset)
    native = None
    if args.trace_dir:
        traces = (NativeTrace(trace_data, args.trace_dir / f"{session}.capture.csv",
                              args.trace_dir / f"{session}.rtc", encoder)
                  for encoder in args.trace_dir.glob("encoder-*.csv"))
        native = max(traces, key=lambda trace: trace.match_count, default=None)
    host = [json.loads(line) for line in (args.output / "fixture.jsonl").read_text().splitlines()]
    rows = []
    for sent in run["sends"]:
        zone = 1 if sent["x"] < 0.5 else 2
        end = next((f for f in run["frames"] if f["zone"] == zone and f["expectedDisplayTime"] > sent["ms"]), None)
        if not end:
            continue
        t = clock + sent["ms"]
        event = next((m for m in host if m["kind"] == "event" and m["zone"] == zone
                      and m["hostMs"] >= t + offset - run["clockUncertaintyMs"]), None)
        draw = next((m for m in host if event and m["kind"] == "draw" and m["zone"] == zone
                     and m["hostMs"] >= event["hostMs"]), None)
        app = event["hostMs"] - offset if event else None
        inject = event["injectedMs"] - offset if event else None
        draw_time = draw["hostMs"] - offset if draw else None
        air = clock + end["expectedDisplayTime"]
        received = clock + end["receiveTime"] if "receiveTime" in end else None
        input_event = next((p for p in reversed(run["input"]) if p["ms"] <= sent["ms"]), None)
        timing, _ = native.frame_times(end) if native else ({}, None)
        submit = timing.get("encodeSubmit")
        display = timing.get("windowServerDisplay")
        capture = timing.get("captureCallback")
        if native and native.anchor is not None and submit is not None and capture is None:
            # libwebrtc retimes the frame PTS. On the static fixture, accept
            # only a unique successful capture handoff immediately before encoding.
            adjacent = [row for row in native.handoffs
                        if 0 <= submit - (row["returnedMs"] + native.anchor) <= 8]
            if len(adjacent) == 1:
                display = adjacent[0]["displayMs"] + native.anchor
                capture = adjacent[0]["callbackMs"] + native.anchor
        capture = capture if capture is not None else submit
        encoded = timing.get("encoded")
        packet = timing.get("firstPacket")
        last_packet = timing.get("lastPacket")
        values = {
            "browserInputToQueue": sent["ms"] - input_event["ms"] if input_event else None,
            "dataChannelSendToHostInject": inject - t if inject is not None else None,
            "CGEventToAppKit": app - inject if app is not None and inject is not None else None,
            "appEventToDraw": draw_time - app if draw_time is not None else None,
            "drawToWindowServerDisplay": display - draw_time if display is not None and draw_time is not None else None,
            "windowServerDisplayToCapture": capture - display if capture is not None and display is not None else None,
            "captureToEncodeSubmit": submit - capture if submit is not None and capture is not None else None,
            "drawToCapture": capture - draw_time if draw_time is not None and capture is not None else None,
            "captureToEncoded": encoded - capture if capture is not None and encoded is not None else None,
            "encodedToFirstPacket": packet - encoded if packet is not None and encoded is not None else None,
            "firstToLastRTPPacket": last_packet - packet if last_packet is not None and packet is not None else None,
            "lastPacketToReceiver": received - last_packet if received is not None and last_packet is not None else None,
            "decoderProcessing": end["processingDuration"] * 1_000 if "processingDuration" in end else None,
            "receiveToCompositor": air - received if received is not None else None,
            "inputToCompositor": air - (clock + input_event["ms"] if input_event else t),
        }
        rows.append({"zone": zone, "rtp": end.get("rtpTimestamp"), "queuedBytes": sent["queued"],
                     "timing": {k: round(v, 3) if v is not None else None for k, v in values.items()}})
        # Trials alternate and wait for the matching frame; one send per trial.
    if not rows:
        raise RuntimeError("No actual highlights matched the test input")
    summary = {key: distribution(r["timing"][key] for r in rows if r["timing"][key] is not None)
               for key in rows[0]["timing"]}
    output = dict(codec=run["after"]["codec"], context=run["context"], trials=len(rows),
                  rtpTraceMatches=native.match_count if native else 0, session=session,
                  clockUncertaintyMs=run["clockUncertaintyMs"], summary=summary, rows=rows)
    (args.output / "summary.json").write_text(json.dumps(output, indent=2))
    print(json.dumps({k: v for k, v in output.items() if k != "rows"}, indent=2))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("url")
    cli.add_argument("output", type=Path)
    cli.add_argument("--fixture", required=True)
    cli.add_argument("--ssh", required=True)
    cli.add_argument("--remote-node", default="/usr/local/bin/node")
    cli.add_argument("--trace-dir", type=Path)
    cli.add_argument("--rounds", type=int, default=20)
    args = cli.parse_args()
    run(args)
    time.sleep(0.2)  # Allow the host's peer-close handler to write its trace files.
    analyze(args)

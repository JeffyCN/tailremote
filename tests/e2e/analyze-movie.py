#!/usr/bin/env python3
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Compare the counters and timing of one synchronized movie run.

python3 Tests/E2E/analyze-movie.py air.json --source player.jsonl
Use --json for the complete series and intervals. All output times are milliseconds.
"""
import argparse
import bisect
import json
import math
from collections import Counter
from itertools import accumulate
from pathlib import Path


def number(value):
    return isinstance(value, (int, float)) and math.isfinite(value)


def rounded(value):
    return round(value, 2) if number(value) else None


def percentile(sorted_values, fraction):
    if not sorted_values:
        return None
    return rounded(sorted_values[max(0, math.ceil(len(sorted_values) * fraction) - 1)])


def distribution(values):
    values = sorted(v for v in values if number(v))
    return {
        "n": len(values), "p50": percentile(values, .50), "p95": percentile(values, .95),
        "max": rounded(values[-1]) if values else None,
    }


def difference(end, start, key):
    a, b = start.get(key), end.get(key)
    return b - a if number(a) and number(b) else None


def counters(before, after, group, keys):
    a, b = before.get(group, {}), after.get(group, {})
    return {k: d for k in keys if (d := difference(b, a, k)) is not None}


def nearest(rows, time):
    return min(rows, key=lambda r: abs(r["timeMs"] - time))


def pair_gaps(frames):
    """RVFC can skip callbacks. Only a +1 counter proves consecutive submissions."""
    result = []
    for a, b in zip(frames, frames[1:]):
        advance = difference(b, a, "presentedFrames")
        gap = difference(b, a, "expectedDisplayTime")
        if not number(advance) or advance <= 0 or not number(gap):
            continue
        capture = difference(b, a, "captureTime")
        receive = difference(b, a, "receiveTime")
        rtp = difference(b, a, "rtpTimestamp")
        if rtp is not None:
            rtp = (int(rtp) % (2 ** 32)) / 90
            # One session covers a single short clip. Ignore timestamp discontinuities.
            if rtp > 60_000:
                rtp = None
        result.append({
            "a": a, "b": b, "count": int(advance), "gap": max(0, gap),
            "predictionRegressed": gap < 0, "submit": difference(b, a, "presentationTime"),
            "rtp": rtp, "capture": capture, "receive": receive,
        })
    return result


def presentation(pairs):
    adjacent = [p for p in pairs if p["count"] == 1]
    # Each interval inside a missed callback span is between zero and the span.
    # The longest is at least the span divided by the number of submissions.
    upper, lower = [], []
    for p in pairs:
        n = p["count"]
        lower.extend([0.] * (n - 1))
        lower.append(p["gap"] / n)
        upper.extend([p["gap"]] * n)
    count = sum(p["count"] for p in pairs)
    return {
        "submitted": count,
        "observedIntervals": len(pairs),
        "consecutiveIntervals": len(adjacent),
        "consecutiveCoveragePct": rounded(100 * len(adjacent) / count) if count else None,
        "missedCallbacks": count - len(pairs),
        "regressedDisplayPredictions": sum(p["predictionRegressed"] for p in pairs),
        "submissionGapMsContinuousPairs": distribution(p["submit"] for p in adjacent),
        "expectedDisplayGapMsContinuousPairs": distribution(p["gap"] for p in adjacent),
        "rtpGapMsContinuousPairs": distribution(p["rtp"] for p in adjacent),
        "receiveGapMsContinuousPairs": distribution(p["receive"] for p in adjacent),
        "p95GapBoundsMs": [percentile(sorted(lower), .95), percentile(sorted(upper), .95)],
        "maxGapBoundsMs": [
            rounded(max((p["gap"] / p["count"] for p in pairs), default=None)),
            rounded(max((p["gap"] for p in pairs), default=None)),
        ],
    }


SENDER = ("sourceFrames", "framesEncoded", "keyFramesEncoded", "framesSent", "bytesSent", "retransmittedBytesSent",
          "packetsSent", "retransmittedPacketsSent", "nackCount", "pliCount", "firCount",
          "totalEncodeTime", "totalPacketSendDelay", "totalEncodedBytesTarget", "qpSum")
RECEIVER = ("framesReceived", "framesDecoded", "keyFramesDecoded", "framesRendered", "framesDropped", "packetsReceived", "packetsLost",
            "bytesReceived", "nackCount", "pliCount", "firCount", "freezeCount", "totalFreezesDuration",
            "jitterBufferEmittedCount", "jitterBufferDelay", "jitterBufferTargetDelay",
            "jitterBufferMinimumDelay", "totalDecodeTime", "totalProcessingDelay",
            "retransmittedPacketsReceived", "framesAssembledFromMultiplePackets",
            "totalAssemblyTime", "totalInterFrameDelay", "totalSquaredInterFrameDelay")
PLAYBACK = ("totalVideoFrames", "droppedVideoFrames")
LEVELS = {
    "sender": ("frameWidth", "frameHeight", "encoderImplementation", "powerEfficientEncoder",
               "qualityLimitationReason", "targetBitrate", "availableOutgoingBitrate", "currentRoundTripTime",
               "framesPerSecond", "sourceFramesPerSecond"),
    "receiver": ("frameWidth", "frameHeight", "decoderImplementation", "powerEfficientDecoder",
                 "framesPerSecond", "jitter"),
    "pair": ("currentRoundTripTime", "availableOutgoingBitrate", "availableIncomingBitrate"),
}


def ratio_ms(deltas, total_seconds, count):
    num, denom = deltas.get(total_seconds), deltas.get(count)
    return rounded(1000 * num / denom) if number(num) and number(denom) and denom > 0 else None


def sample_stats(stats, start, end):
    a, b = nearest(stats, start), nearest(stats, end)
    result = {
        "elapsedMs": rounded(b["timeMs"] - a["timeMs"]),
        "startBoundaryErrorMs": rounded(a["timeMs"] - start),
        "endBoundaryErrorMs": rounded(b["timeMs"] - end),
        "visibilitySamples": dict(Counter(row["visibility"] for row in stats
                                         if a["timeMs"] <= row["timeMs"] <= b["timeMs"] and "visibility" in row)),
    }
    groups = (("sender", SENDER), ("receiver", RECEIVER), ("playback", PLAYBACK))
    for group, keys in groups:
        result[group] = counters(a, b, group, keys)
    s, r, p = (result[k] for k in ("sender", "receiver", "playback"))
    if all(k in p for k in PLAYBACK):
        p["nonDropped"] = p["totalVideoFrames"] - p["droppedVideoFrames"]
    result["meanMs"] = {
        "encodePerFrame": ratio_ms(s, "totalEncodeTime", "framesEncoded"),
        "sendDelayPerPacket": ratio_ms(s, "totalPacketSendDelay", "packetsSent"),
        "jitterBufferPerFrame": ratio_ms(r, "jitterBufferDelay", "jitterBufferEmittedCount"),
        "decodePerFrame": ratio_ms(r, "totalDecodeTime", "framesDecoded"),
        "assemblyPerMultipacketFrame": ratio_ms(r, "totalAssemblyTime", "framesAssembledFromMultiplePackets"),
    }
    result["endSnapshot"] = {group: {k: b.get(group, {}).get(k) for k in keys
                                     if b.get(group, {}).get(k) is not None}
                             for group, keys in LEVELS.items()}
    return result


class PlayerSource:
    def __init__(self, file, offset):
        self.frames, self.by_index, self.times = [], {}, []
        if file:
            with Path(file).open() as stream:
                rows = [json.loads(line) for line in stream if line.strip()]
            for f in rows:
                if f.get("type") == "frame" and number(f.get("index")) and number(f.get("epochMs")):
                    self.frames.append((f["epochMs"] - offset, f["index"]))
            self.frames.sort()
            self.times = [t for t, _ in self.frames]
            for t, i in self.frames:
                self.by_index.setdefault(i, t)

    def measurements(self, start, end):
        left, right = bisect.bisect_left(self.times, start), bisect.bisect_left(self.times, end)
        points = self.frames[left:right]
        neighbors = self.frames[max(0, left-1):right]
        frame_times = [(t - q, i - j) for (q, j), (t, i) in zip(neighbors, neighbors[1:])]
        return {
            "samples": len(points), "uniqueIndices": len({i for _, i in points}),
            "skippedMovieIndices": sum(max(0, delta - 1) for _, delta in frame_times),
            "playerOutputGapMs": distribution(duration for duration, _ in frame_times),
        }

    def markers(self, frames, fps):
        observed = [(f["index"], f["expectedDisplayTime"]) for f in frames
                    if isinstance(f.get("index"), int) and f["index"] >= 0]
        matched = [(i, t, t - self.by_index[i]) for i, t in observed if i in self.by_index]
        return {
            "observed": len(observed), "matchedSourceOutput": len(matched),
            "backwardsIndices": sum(b[0] < a[0] for a, b in zip(observed, observed[1:])),
            "sourceOutputToExpectedDisplayMs": distribution(age for _, _, age in matched),
            "observedFilmRangeSec": [rounded(observed[0][0] / fps), rounded(observed[-1][0] / fps)] if observed else [],
        }


def content_window(frames, segment, fps):
    # A coded frame number identifies the movie itself across different clocks.
    # Interpolate only between observed marker reads and return their time bounds.
    markers = [(f["index"], f["expectedDisplayTime"]) for f in frames
               if isinstance(f.get("index"), int) and f["index"] >= 0]
    anchors = []
    for seconds in segment:
        idx = round(seconds * fps)
        for (ia, ta), (ib, tb) in zip(markers, markers[1:]):
            if ia < idx <= ib and tb >= ta:
                estimate = ta + (idx-ia) / (ib-ia) * (tb-ta)
                anchors.append({"index": idx, "airEpochMs": estimate, "earliestMs": ta, "latestMs": tb,
                                "precedingMarkerIndex": ia, "followingMarkerIndex": ib})
                break
    return anchors if len(anchors) == 2 else []


def observed_content_coverage(frames, segment, fps):
    markers = [f for f in frames if isinstance(f.get("index"), int) and f["index"] >= 0]
    if len(markers) < 2 or any(b["index"] < a["index"] for a, b in zip(markers, markers[1:])):
        return None
    first, stop = (round(t*fps) for t in segment)
    prior = [f for f in markers if f["index"] < first]
    inside = [f for f in markers if first <= f["index"] < stop]
    later = [f for f in markers if f["index"] >= stop]
    if not prior or not inside:
        return None
    # All intervening compositor submissions count, including those where JS
    # skipped its callback or the pixel marker was not sampled.
    lower = inside[-1]["presentedFrames"] - inside[0]["presentedFrames"] + 1
    last_possible = later[0]["presentedFrames"] - 1 if later else frames[-1]["presentedFrames"]
    upper = last_possible - prior[-1]["presentedFrames"]
    return {
        "filmSeconds": list(segment), "submittedBoundsInRecording": [lower, upper],
        "observedUpperBoundary": bool(later), "lastObservedMovieIndex": markers[-1]["index"],
        "lastMarkerWithinSegment": inside[-1]["index"],
        "unmarkedSubmissionsAfterFinalMarker": frames[-1]["presentedFrames"] - markers[-1]["presentedFrames"],
    }


def run_analysis(run, source_path, threshold, native, film_segment=(3, 15)):
    start, end = run["startEpochMs"], run["endEpochMs"]
    offset = run["hostOffsetMs"]
    source = PlayerSource(source_path, offset)
    frames = sorted((f for f in run["frames"] if number(f.get("expectedDisplayTime"))),
                    key=lambda f: f["presentedFrames"])
    gaps = pair_gaps(frames)

    # Predictions can move backwards by a fraction of a vsync even though the
    # compositor submission identifiers always move forward.
    times = list(accumulate((f["expectedDisplayTime"] for f in frames), max))
    def prefix_bounds(t):
        # Number submitted strictly before t. A missing callback close to a bin
        # boundary can hide submissions on either side of that boundary.
        i = bisect.bisect_left(times, t)
        if i == 0 or i == len(times):
            return None
        return frames[i-1]["presentedFrames"], frames[i]["presentedFrames"] - 1

    def count_bounds(left, right):
        lo, hi = prefix_bounds(left), prefix_bounds(right)
        if lo is None or hi is None:
            return None
        return [max(0, hi[0] - lo[1]), hi[1] - lo[0]]

    def window(left, right):
        pairs = [p for p in gaps if left <= p["b"]["expectedDisplayTime"] < right]
        visible = [f for f in frames if left <= f["expectedDisplayTime"] < right]
        output = {
            "fromMs": rounded(left - start), "toMs": rounded(right - start),
            "stats": sample_stats(run["stats"], left, right),
            "presentation": presentation(pairs),
        }
        if source_path:
            output["source"] = source.measurements(left, right)
            output["markers"] = source.markers(visible, run.get("fps", 60))
        if native:
            output["native"] = native.window(left, right)
        output["viewerFrameTimingMs"] = {
            "receiveToExpectedDisplay": distribution(f["expectedDisplayTime"] - f["receiveTime"] for f in visible if number(f.get("receiveTime"))),
            "decoderDuration": distribution(1000*f["processingDuration"] for f in visible if number(f.get("processingDuration"))),
            "submitToExpectedDisplay": distribution(f["expectedDisplayTime"] - f["presentationTime"] for f in visible if number(f.get("presentationTime"))),
        }
        output["markerReadMs"] = distribution(f.get("markerReadMs") for f in visible)
        output["presentation"]["submittedInWindowBounds"] = count_bounds(left, right)
        return output

    events = []
    anchors = content_window(frames, film_segment, run.get("fps", 60))
    long_start = min(start, anchors[0]["earliestMs"]) if anchors else start
    long_end = max(end, anchors[1]["latestMs"]) if anchors else end
    marker_frames = [f for f in frames if isinstance(f.get("index"), int)]
    marker_counts = [f["presentedFrames"] for f in marker_frames]
    for p in gaps:
        a, b, gap = p["a"], p["b"], p["gap"]
        if not (long_start <= b["expectedDisplayTime"] < long_end and gap >= threshold):
            continue
        timing = {
            "fromMs": rounded(a["expectedDisplayTime"] - start),
            "toMs": rounded(b["expectedDisplayTime"] - start),
            "intervalMs": rounded(gap), "submissionSpacingMs": rounded(p["submit"]), "submissions": p["count"],
            "longestGapBoundsMs": [rounded(gap / p["count"]), rounded(gap)],
            "rtpFrom": a.get("rtpTimestamp"), "rtpTo": b.get("rtpTimestamp"),
            "rtpSpacingMs": rounded(p["rtp"]), "receiveSpacingMs": rounded(p["receive"]),
            "captureSpacingMs": rounded(p["capture"]),
            "markerReadMsAtStart": rounded(a.get("markerReadMs")),
            "endReadMs": rounded(b.get("markerReadMs")),
            "decodeDurationMsAtEnd": rounded(1000*b["processingDuration"]) if number(b.get("processingDuration")) else None,
            "receiveMinusRtpSpacingMs": rounded(p["receive"]-p["rtp"]) if p["receive"] is not None and p["rtp"] is not None else None,
            "displayMinusReceiveSpacingMs": rounded(gap-p["receive"]) if p["receive"] is not None else None,
        }
        timing["endEpochMs"] = b["expectedDisplayTime"]
        marker_pos = bisect.bisect_left(marker_counts, b["presentedFrames"])
        if 0 < marker_pos < len(marker_counts):
            timing["endMovieIndexBounds"] = [marker_frames[marker_pos-1]["index"], marker_frames[marker_pos]["index"]]
        if number(b.get("index")):
            timing["endMovieIndexBounds"] = [b["index"], b["index"]]
            timing["endMovieIndex"] = b["index"]
            if b["index"] in source.by_index:
                timing["endMovieSourceToDisplayMs"] = rounded(b["expectedDisplayTime"] - source.by_index[b["index"]])
        before = [r for r in run["stats"] if r["timeMs"] <= a["expectedDisplayTime"]]
        after = [r for r in run["stats"] if r["timeMs"] >= b["expectedDisplayTime"]]
        if before and after:
            x, y = before[-1], after[0]
            timing["overlappingStatsWindow"] = {
                "fromMs": rounded(x["timeMs"] - start), "toMs": rounded(y["timeMs"] - start),
                "sender": counters(x, y, "sender", ("sourceFrames", "framesEncoded", "framesSent", "retransmittedPacketsSent")),
                "receiver": counters(x, y, "receiver", ("framesReceived","framesDecoded","framesDropped","packetsLost",
                                                      "nackCount","pliCount","keyFramesDecoded","freezeCount","totalFreezesDuration")),
                "playback": counters(x, y, "playback", PLAYBACK),
            }
        if native:
            timing["native"] = native.pair(a, b)
        events.append(timing)
    film = None
    if anchors:
        begin, finish = (a["airEpochMs"] for a in anchors)
        lower = count_bounds(anchors[0]["latestMs"], anchors[1]["earliestMs"])
        upper = count_bounds(anchors[0]["earliestMs"], anchors[1]["latestMs"])
        film = {"filmSeconds": list(film_segment), "markerBrackets": anchors,
                "submittedBoundsIncludingMarkerUncertainty": [lower[0], upper[1]] if lower and upper else None,
                "receiver": window(begin, finish),
                "longIntervals": [event for event in events if begin <= event["endEpochMs"] < finish]}
        # Remote window selects a film interval, so local output and native RTP
        # counts in that Air wall interval are contemporaneous, not content-matched.
        film["receiver"].pop("source", None)
        if "native" in film["receiver"]:
            film["receiver"]["contemporaneousNative"] = film["receiver"].pop("native")
        film["receiver"]["stats"]["contemporaneousSender"] = film["receiver"]["stats"].pop("sender")
        if native:
            film["nativeForMovie"] = native.movie(frames, film_segment, run.get("fps", 60))
        if source_path:
            first, last = (a["index"] for a in anchors)
            native_frames = [(t, i) for t, i in source.frames if first <= i < last]
            film["playerUniqueIndices"] = len({i for _, i in native_frames})
    coverage = observed_content_coverage(frames, film_segment, run.get("fps", 60))
    if coverage and source_path:
        start_index, stop_index = (round(t * run.get("fps", 60)) for t in film_segment)
        coded = [f for f in frames if isinstance(f.get("index"), int) and start_index <= f["index"] < stop_index]
        coverage["frameAgeMs"] = source.markers(coded, run.get("fps", 60))["sourceOutputToExpectedDisplayMs"]
    return {
        "observedContentCoverage": coverage,
        "contentAligned": film,
        "durationMs": rounded(end - start), "hostMinusAirClockMs": offset,
        "clockUncertaintyMs": run.get("clockUncertaintyMs"),
        "foreground": run.get("foreground"), "visibility": run.get("visibility"),
        "window": window(start, end),
        "seconds": [window(left, min(left+1000, end)) for left in
                    (start + i * 1000 for i in range(math.ceil((end-start)/1000)))],
        "longIntervalThresholdMs": threshold,
        "longIntervals": [event for event in events if start <= event["endEpochMs"] < end],
    }


def show(summary):
    overall = summary["window"]
    print("Seconds   Source   SCK/RTC   Encoded   Received   Decoded   HTML drops   Submitted   Max gap bounds ms")
    for row in summary["seconds"]:
        stats = row["stats"]
        s, r, p = (stats[k] for k in ("sender", "receiver", "playback"))
        present = row["presentation"]
        print(f'{row["fromMs"]/1000:5.1f}  '
              + '  '.join(f"{str(v):>8s}" for v in (
                  row.get("source", {}).get("uniqueIndices", "-"), s.get("sourceFrames", "-"),
                  s.get("framesEncoded", "-"), r.get("framesReceived", "-"), r.get("framesDecoded", "-"),
                  p.get("droppedVideoFrames", "-"), present["submitted"], present["maxGapBoundsMs"])))
    print()
    print(json.dumps({"window": overall, "longIntervals": summary["longIntervals"]}, indent=2))


def load_context(path, run):
    with path.open() as stream:
        samples = [json.loads(line) for line in stream if line.strip()]
    lo, hi = (run[k] + run["hostOffsetMs"] for k in ("startEpochMs", "endEpochMs"))
    samples = [s for s in samples if lo <= s["hostEpochMs"] < hi]
    peaks = Counter()
    for sample in samples:
        commands = Counter()
        for cpu, name in sample["top"]:
            commands[name] += cpu
        peaks |= commands
    return {
        "samples": len(samples),
        "activeConnections": dict(Counter(s["active"] for s in samples)),
        "meanOneMinuteLoad": rounded(sum(s["load"][0] for s in samples) / len(samples)) if samples else None,
        "peakCpuPctAmongRecordedProcesses": dict(peaks.most_common(5)),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", help="Air browser measurement JSON")
    parser.add_argument("--load", help="Host machine load JSONL recorded for this run")
    parser.add_argument("--source", help="AVPlayer output JSONL")
    parser.add_argument("--capture", help="ScreenCaptureKit trace CSV")
    parser.add_argument("--rtc", help="Native RTP event log or its per-frame JSONL")
    parser.add_argument("--air-rtc", help="Air Chromium incoming RTP event log")
    parser.add_argument("--encoder", help="Native encoder trace CSV")
    parser.add_argument("--film-window", type=float, nargs=2, default=(3,15), metavar=("START_SEC","END_SEC"),
                        help="Match the same source movie seconds via the visible frame number")
    parser.add_argument("--gap-ms", type=float, default=100)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    run = json.loads(Path(args.run).read_text())
    native = None
    if args.capture or args.rtc or args.encoder or args.air_rtc:
        from movie_native import NativeTrace
        native = NativeTrace(run, args.capture, args.rtc, args.encoder, args.air_rtc)
    result = run_analysis(run, args.source, args.gap_ms, native, args.film_window)
    load_path = Path(args.load) if args.load else Path(args.run).with_name("load.jsonl")
    if load_path.exists():
        result["hostLoad"] = load_context(load_path, run)
    if args.json:
        print(json.dumps(result, indent=2, allow_nan=False))
    else:
        show(result)


if __name__ == "__main__":
    main()

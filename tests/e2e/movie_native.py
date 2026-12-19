# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Join host capture, encoder, and RTP events with frames observed by the viewer."""

import csv
import json
import math
from bisect import bisect_left
from collections import Counter
from itertools import pairwise
from pathlib import Path
from statistics import median


def read_csv(path):
    if not path:
        return []
    with open(path, newline="") as stream:
        return [
            {k: (v if k == "phase" else float(v)) for k, v in row.items()}
            for row in csv.DictReader(stream)
        ]


def read_packets(path, incoming=False, ssrc=None):
    if not path:
        return []
    if Path(path).suffix in (".rtc", ".log"):
        from rtp_frames import frames
        return frames(path, ssrc, incoming=incoming)
    with open(path) as stream:
        return [json.loads(line) for line in stream if line.strip()]


def distribution(values):
    samples = sorted(values)
    if not samples:
        return None
    return {
        "samples": len(samples),
        "medianMs": round(median(samples), 2),
        "p95Ms": round(samples[math.ceil(0.95 * len(samples)) - 1], 2),
        "maxMs": round(samples[-1], 2),
    }


def gaps(times, start, end):
    # Bill each full gap to the bucket containing its second frame.
    return distribution(b - a for a, b in pairwise(sorted(times)) if start <= b < end)


def timestamp_offset(encoded, packets):
    """Find a constant RTP offset. Break periodic timing ties using payload size."""
    if not encoded or not packets:
        return None, 0
    modulus = 1 << 32
    by_stamp = {int(row["rtp"]): row for row in packets}
    offsets = {0} | {
        (int(w["rtp"]) - int(e["rtp"])) % modulus
        for w in packets[:48] for e in encoded[:48]
    }
    scores = []
    for offset in offsets:
        # A putative first-frame alignment must account for *the whole trace*.
        pairs = [(e, by_stamp[stamp]) for e in encoded
                 if (stamp := (int(e["rtp"]) + offset) % modulus) in by_stamp]
        if not pairs:
            continue
        size_error = median(
            abs(e["bytes"] - w["payloadBytes"]) / max(1, e["bytes"]) for e, w in pairs
        )
        scores.append((len(pairs), -size_error, offset))
    scores.sort(reverse=True)
    if not scores:
        return None, 0
    matches, neg_error, offset = scores[0]
    # A nonzero RTP offset needs repeated agreement. A single codeword or a
    # tie can be produced by several different frames of a periodic source.
    if matches < 3 or (len(scores) > 1 and scores[1][:2] == (matches, neg_error)):
        return None, 0
    return offset, matches


class NativeTrace:
    """Air epoch ms = host monotonic ms + wall/mono anchor - hostOffsetMs."""

    def __init__(self, run, capture_path=None, send_path=None, encoder_path=None, receive_path=None):
        self.presented = run.get("frames", [])
        self.capture = read_csv(capture_path)
        self.handoffs = [r for r in self.capture if r["returnedMs"] > 0]
        self.handoffs.sort(key=lambda r: r["ptsMs"])
        self.pts = [r["ptsMs"] for r in self.handoffs]
        events = read_csv(encoder_path)
        self.inputs = [r for r in events if r["phase"] == "in"]
        self.outputs = [r for r in events if r["phase"] == "out"]
        self.input_by_rtp = {int(r["rtp"]): r for r in self.inputs}
        # Select the same primary SSRC from both WebRTC event logs.
        ssrcs = {s["receiver"]["ssrc"] for s in run["stats"] if (s.get("receiver") or {}).get("ssrc") is not None}
        ssrc = next(iter(ssrcs)) if len(ssrcs) == 1 else None
        self.packets = read_packets(send_path, ssrc=ssrc)
        self.arrivals = read_packets(receive_path, incoming=True, ssrc=ssrc)
        if ssrc is not None:
            self.packets = [r for r in self.packets if r["ssrc"] == ssrc]
            self.arrivals = [r for r in self.arrivals if r["ssrc"] == ssrc]
        self.packet_by_rtp = {int(r["rtp"]): r for r in self.packets}
        self.arrival_by_rtp = {int(r["rtp"]): r for r in self.arrivals}
        self.rtp_offset, self.match_count = timestamp_offset(self.outputs, self.packets)
        self.output_by_wire_rtp = {}
        if self.rtp_offset is not None:
            self.output_by_wire_rtp = {
                (int(r["rtp"]) + self.rtp_offset) % (1 << 32): r for r in self.outputs
            }
        self.host_offset = run.get("hostOffsetMs")
        anchors = [s["sender"]["hostWallMs"] - s["sender"]["hostMonoMs"] for s in run["stats"]
                   if s.get("sender", {}).get("hostMonoMs") is not None and
                   s["sender"].get("hostWallMs") is not None]
        self.anchor = median(anchors) - self.host_offset if anchors and self.host_offset is not None else None

    def source_for(self, input_row):
        # C++ truncates capture timestamps to microseconds. If the encoder
        # translates the clock instead, leave this join unassigned.
        stamp = input_row.get("sckPtsMs") or input_row["captureMs"]
        pos = bisect_left(self.pts, stamp - 0.0011)
        if pos < len(self.pts) and abs(self.pts[pos] - stamp) < 0.0011:
            return self.handoffs[pos]
        return None

    def window(self, start, end):
        result = {}
        if self.anchor is not None:
            lo, hi = start - self.anchor, end - self.anchor
            if self.capture:
                handed = [r for r in self.handoffs if lo <= r["returnedMs"] < hi]
                result["capture"] = {
                    "callbacks": sum(lo <= r["callbackMs"] < hi for r in self.capture),
                    "handoffs": len(handed),
                    "statusCounts": dict(Counter(int(r["status"]) for r in self.capture if lo <= r["callbackMs"] < hi)),
                    "ptsGaps": gaps(self.pts, lo, hi),
                    "handoffGaps": gaps((r["returnedMs"] for r in self.handoffs), lo, hi),
                    "ptsToCallback": distribution(r["callbackMs"] - r["ptsMs"] for r in handed),
                    "callbackToHandoffReturn": distribution(r["returnedMs"] - r["callbackMs"] for r in handed),
                    "windowServerDisplayToCallback": distribution(r["callbackMs"] - r["displayMs"] for r in handed
                                                                  if r.get("displayMs", 0) > 0),
                }
            if self.inputs or self.outputs:
                inputs = [r for r in self.inputs if lo <= r["monoMs"] < hi]
                outputs = [r for r in self.outputs if lo <= r["monoMs"] < hi]
                result["encoder"] = {
                    "inputs": len(inputs), "outputs": len(outputs),
                    "encodedBytes": sum(int(r["bytes"]) for r in outputs),
                    "inputGaps": gaps((r["monoMs"] for r in self.inputs), lo, hi),
                    "outputGaps": gaps((r["monoMs"] for r in self.outputs), lo, hi),
                    "submitToEncoded": distribution(r["monoMs"] - i["monoMs"] for r in outputs
                                                    if (i := self.input_by_rtp.get(int(r["rtp"])))),
                    "captureCallbackToSubmit": distribution(r["monoMs"] - c["callbackMs"] for r in inputs
                                                            if (c := self.source_for(r))),
                }
        if self.packets and self.host_offset is not None:
            lo, hi = start + self.host_offset, end + self.host_offset
            sent = [r for r in self.packets if lo <= r["lastPacketEpochMs"] < hi]
            result["outbound"] = {
                "frames": len(sent),
                "rtpPackets": sum(r["packets"] for r in sent),
                "payloadBytes": sum(r["payloadBytes"] for r in sent),
                "rtxPacketsForFrames": sum(r["rtxPackets"] for r in sent),
                "lastPacketGaps": gaps((r["lastPacketEpochMs"] for r in self.packets), lo, hi),
                "firstToLastPacket": distribution(r["lastPacketMs"] - r["firstPacketMs"] for r in sent),
                "rtpSenderClockToFirstPacket": distribution(r["firstPacketMs"] - r["rtpHostMs"] for r in sent
                                                            if r.get("rtpHostMs") is not None),
                "encodedToFirstPacket": distribution(r["firstPacketEpochMs"] - self.host_offset - self.anchor - e["monoMs"]
                                                     for r in sent if self.anchor is not None and
                                                     (e := self.output_by_wire_rtp.get(r["rtp"]))),
                "lastLoggedSendToReceiveOnPresentedFrames": distribution(
                    f["receiveTime"] - (r["lastPacketEpochMs"] - self.host_offset)
                    for f in self.presented if start <= f.get("expectedDisplayTime", 0) < end
                    and f.get("receiveTime") is not None and (r := self.packet_by_rtp.get(f.get("rtpTimestamp")))
                ),
                "encoderToWireRtpOffset": self.rtp_offset,
                "encoderWireMatchesInTrace": self.match_count,
            }
        if self.arrivals:
            seen = [r for r in self.arrivals if start <= r["lastPacketEpochMs"] < end]
            exact = [(self.packet_by_rtp[r["rtp"]], r) for r in seen if self.matching_packets(r)]
            result["inboundPackets"] = {
                "framesWithPrimaryPackets": len(seen),
                "framesWithMarker": sum(r["markerMs"] is not None for r in seen),
                "matchingPrimaryPacketSets": len(exact),
                "lastPacketGaps": gaps((r["lastPacketEpochMs"] for r in self.arrivals), start, end),
                "lastIncomingToExpectedDisplayOnObservedFrames": distribution(
                    f["expectedDisplayTime"] - r["lastPacketEpochMs"] for f in self.presented
                    if start <= f.get("expectedDisplayTime", 0) < end and (r := self.arrival_by_rtp.get(f.get("rtpTimestamp")))
                ),
            }
            if self.host_offset is not None:
                result["inboundPackets"]["completeSendToCompleteReceive"] = distribution(
                    r["lastPacketEpochMs"] - (s["lastPacketEpochMs"] - self.host_offset) for s, r in exact
                )
        return result

    def matching_packets(self, received):
        sent = self.packet_by_rtp.get(received["rtp"])
        return bool(sent and sent["ssrc"] == received["ssrc"] and received.get("packetSignature") is not None
                    and sent.get("packetSignature") == received["packetSignature"])

    def movie(self, frames, segment, fps=60):
        """Bound native frame counts using two observed burned-in markers per boundary."""
        markers = sorted((f for f in frames if isinstance(f.get("index"), int)
                          and f.get("rtpTimestamp") is not None), key=lambda f: f["presentedFrames"])
        brackets = []
        for endpoint in segment:
            target = round(endpoint * fps)
            match = next(((a, b) for a, b in pairwise(markers)
                          if a["index"] < target <= b["index"]), None)
            if match is None:
                return {}
            brackets.append(match)
        (a, b), (c, d) = brackets
        # The start can lie anywhere after a and up to b. The end is after c
        # and up to d. The selected packets [b,c] therefore have known content.
        # Unsigned differences preserve sample order across RTP clock wraps.
        origin = a["rtpTimestamp"]
        mask = (1 << 32) - 1
        b_rtp, c_rtp, d_rtp = ((f["rtpTimestamp"] - origin) & mask for f in (b, c, d))
        if not 0 < b_rtp <= c_rtp < d_rtp < 1 << 31:
            return {}

        def bounds(stamps):
            return amount_bounds((stamp, 1) for stamp in stamps)

        def amount_bounds(stamp_amounts):
            distances = [((stamp - origin) & mask, amount) for stamp, amount in stamp_amounts]
            return [sum(n for dist, n in distances if b_rtp <= dist <= c_rtp),
                    sum(n for dist, n in distances if 0 < dist < d_rtp)]

        result = {
            "markerBrackets": [[f["index"] for f in pair] for pair in brackets],
            "wireRtpBrackets": [[f["rtpTimestamp"] for f in pair] for pair in brackets],
        }
        if self.packets:
            result["outboundFrames"] = bounds(self.packet_by_rtp)
            result["outboundPrimaryPayloadBytes"] = amount_bounds(
                (r["rtp"], r["payloadBytes"]) for r in self.packets
            )
        if self.arrivals:
            result["framesWithIncomingPrimaryPackets"] = bounds(self.arrival_by_rtp)
            result["matchingPrimaryPacketSets"] = bounds(r["rtp"] for r in self.arrivals if self.matching_packets(r))
        if self.rtp_offset is not None:
            result["encoderOutputs"] = bounds(self.output_by_wire_rtp)
            result["encodedBytes"] = amount_bounds(
                (rtp, int(r["bytes"])) for rtp, r in self.output_by_wire_rtp.items()
            )
            result["encoderInputs"] = bounds((rtp + self.rtp_offset) & mask for rtp in self.input_by_rtp)
            if self.anchor is not None and self.host_offset is not None:
                confirmed = [r for r in self.packets if b_rtp <= ((r["rtp"] - origin) & mask) <= c_rtp]
                result["encodedToFirstPacketOnCertainFrames"] = distribution(
                    r["firstPacketEpochMs"] - self.host_offset - self.anchor - e["monoMs"]
                    for r in confirmed if (e := self.output_by_wire_rtp.get(r["rtp"]))
                )
        return result

    def frame_times(self, frame):
        rtp = frame.get("rtpTimestamp")
        packet = self.packet_by_rtp.get(rtp)
        output = self.output_by_wire_rtp.get(rtp)
        times = {}
        if packet:
            if self.host_offset is not None:
                for name in ("firstPacket", "lastPacket", "marker", "rtp"):
                    epoch = packet.get(name + "EpochMs")
                    if epoch is not None:
                        times[name] = epoch - self.host_offset
        if output and self.anchor is not None:
            times["encoded"] = output["monoMs"] + self.anchor
            input_row = self.input_by_rtp.get(int(output["rtp"]))
            if input_row:
                times["encodeSubmit"] = input_row["monoMs"] + self.anchor
                cap = self.source_for(input_row)
                if cap:
                    times["capturePts"] = cap["ptsMs"] + self.anchor
                    if cap.get("displayMs", 0) > 0:
                        times["windowServerDisplay"] = cap["displayMs"] + self.anchor
                    times["captureCallback"] = cap["callbackMs"] + self.anchor
                    times["captureHandoffReturn"] = cap["returnedMs"] + self.anchor
        return times, packet

    def pair(self, first, second):
        a, packet_a = self.frame_times(first)
        b, packet_b = self.frame_times(second)
        result = {}
        if packet_a and packet_b:
            result["bothRtpFramesLogged"] = True
            # Number of other video frames that actually made it to the sender
            # packet log between this pair, irrespective of missed viewer callbacks.
            width = (packet_b["rtp"] - packet_a["rtp"]) % (1 << 32)
            if 0 < width < 1 << 31:
                in_pair = [p for p in self.packets if (p["rtp"] - packet_a["rtp"]) % (1 << 32) <= width]
                result["outboundFramesBetween"] = len(in_pair) - 2
                if self.rtp_offset is not None:
                    result["encoderOutputsBetween"] = sum(
                        0 < (rtp - packet_a["rtp"]) % (1 << 32) < width for rtp in self.output_by_wire_rtp
                    )
                result["maxLastPacketGapWithinPairMs"] = round(max(
                    b_ms - a_ms for a_ms, b_ms in pairwise(sorted(p["lastPacketMs"] for p in in_pair))
                ), 2)
            result["rtxPacketsForFrames"] = [packet_a["rtxPackets"], packet_b["rtxPackets"]]
        incoming_a = self.arrival_by_rtp.get(first.get("rtpTimestamp"))
        incoming_b = self.arrival_by_rtp.get(second.get("rtpTimestamp"))
        if incoming_a and incoming_b:
            ap, bp = incoming_a["rtp"], incoming_b["rtp"]
            width = (bp - ap) % (1 << 32)
            if 0 < width < 1 << 31:
                middle = [r for r in self.arrivals if 0 < (r["rtp"] - ap) % (1 << 32) < width]
                result["incomingFramesBetween"] = len(middle)
                result["completeMatchingPrimaryPacketSetsBetween"] = sum(self.matching_packets(r) for r in middle)
            result["incomingLastPacketGapMs"] = incoming_b["lastPacketMs"] - incoming_a["lastPacketMs"]
            result["secondIncomingLastPacketToExpectedDisplayMs"] = round(
                second["expectedDisplayTime"] - incoming_b["lastPacketEpochMs"], 2
            )
            if "lastPacket" in b and self.matching_packets(incoming_b):
                result["secondCompleteSendToCompleteReceiveMs"] = round(incoming_b["lastPacketEpochMs"] - b["lastPacket"], 2)
        for name in a.keys() & b.keys():
            result[name + "GapMs"] = round(b[name] - a[name], 2)
        if "lastPacket" in b and second.get("receiveTime") is not None:
            result["secondLastLoggedSendToBrowserReceiveMs"] = round(second["receiveTime"] - b["lastPacket"], 2)
        if "encoded" in b and "firstPacket" in b:
            result["secondEncodedToFirstPacketMs"] = round(b["firstPacket"] - b["encoded"], 2)
        return result

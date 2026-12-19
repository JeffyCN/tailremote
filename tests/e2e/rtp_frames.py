# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Extract outgoing or incoming video frames from a WebRTC v2 RTC event log.

Run with Python 3 and the host's .rtc file. For Chrome logs use --incoming
or --decode-events. Chrome captures with --webrtc-event-logging=<existing-directory>. The JSON lines can be joined to
requestVideoFrameCallback metadata using rtp (a 90 kHz RTP timestamp). Times
ending in Ms use the producer's monotonic clock unless marked Epoch.

Wire definitions: WebRTC logging/rtc_event_log/rtc_event_log2.proto and
logging/rtc_event_log/encoder/delta_encoding.cc.
"""
import argparse
import hashlib
import json
import struct
from collections import defaultdict
from pathlib import Path


def varint(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 127) << shift
        if byte < 128:
            return value, pos
        shift += 7


def proto_fields(data):
    pos = 0
    while pos < len(data):
        key, pos = varint(data, pos)
        field, wire = divmod(key, 8)
        if wire == 0:
            value, pos = varint(data, pos)
        elif wire == 2:
            n, pos = varint(data, pos)
            value = data[pos:pos + n]
            pos += n
        elif wire in (1, 5):
            n = 8 if wire == 1 else 4
            value = int.from_bytes(data[pos:pos + n], 'little')
            pos += n
        else:
            raise ValueError(f'Unknown protobuf wire type {wire}')
        yield field, value


def column(batch, field, count_field=11):
    base = batch[field]
    count = batch.get(count_field, 0)
    deltas = batch.get(100 + field)
    if not deltas:
        return [base] * (count + 1)

    # Every packet field used here is required. Values are packed MSB first.
    bit = 0

    def take(width):
        nonlocal bit
        start = bit // 8
        bit += width
        raw = int.from_bytes(deltas[start:(bit + 7) // 8], 'big')
        return (raw >> (-bit % 8)) & ((1 << width) - 1)

    scheme = take(2)
    width = take(6) + 1
    if scheme == 0:
        signed, value_bits = False, 64
    elif scheme == 1:
        signed = take(1)
        optional = take(1)
        value_bits = take(6) + 1
        if optional and take(count) != (1 << count) - 1:
            raise ValueError(f'Missing required RTP field {field}')
    else:
        raise ValueError(f'Unknown WebRTC delta scheme {scheme}')

    mask = (1 << value_bits) - 1
    values = [base]
    for _ in range(count):
        step = take(width)
        if signed and step >= (1 << (width - 1)):
            step -= 1 << width
        values.append((values[-1] + step) & mask)
    return values


def sender_reports(batch):
    data = batch.get(102, b'')
    pos = 0
    lengths = []
    for _ in range(batch.get(3, 0)):
        length, pos = varint(data, pos)
        lengths.append(length)
    packets = [batch[2]]
    for length in lengths:
        packets.append(data[pos:pos + length])
        pos += length
    for packet in packets:
        pos = 0
        while pos + 4 <= len(packet):
            _, kind, words = struct.unpack_from('!BBH', packet, pos)
            if kind == 200:  # RTCP SR (RFC 3550).
                ssrc, seconds, fraction, rtp = struct.unpack_from('!IIII', packet, pos + 4)
                epoch = (seconds - 2208988800) * 1000 + fraction * (1000 / 2**32)
                yield ssrc, (epoch, rtp)
            pos += (words + 1) * 4


def frames(path, primary_ssrc=None, incoming=False):
    groups = defaultdict(list)
    video_ssrc = set()
    audio_ssrc = set()
    rtx_ssrc = {}
    utc_offset = None
    reports = defaultdict(list)

    for field, encoded in proto_fields(Path(path).read_bytes()):
        if field == 16:
            start = dict(proto_fields(encoded))
            if start[2] != 2:
                raise ValueError('Expected a WebRTC v2 event log')
            utc_offset = start[3] - start[1]
        elif field == (4 if incoming else 5):
            for ssrc, report in sender_reports(dict(proto_fields(encoded))):
                reports[ssrc].append(report)
        elif field == (101 if incoming else 102):
            audio_ssrc.add(dict(proto_fields(encoded))[2])
        elif field == (103 if incoming else 104):
            stream = dict(proto_fields(encoded))
            if stream[2]:
                video_ssrc.add(stream[2])
            repair_ssrc = stream.get(4 if incoming else 3)
            if repair_ssrc:
                rtx_ssrc[repair_ssrc] = stream[2]
        elif field == (2 if incoming else 3):
            batch = dict(proto_fields(encoded))
            # Packet time, marker, sequence number, timestamp, SSRC, payload size.
            for sent, marker, seq, rtp, ssrc, size in zip(*(column(batch, f) for f in (1, 2, 4, 5, 6, 8))):
                if size:  # Padding probes carry no frame data.
                    groups[ssrc, rtp].append((sent, marker, size, seq))

    # The current SDK can log zero for the primary video SSRC even when its
    # negotiated RTX SSRC is known. TailRemote has one outgoing video stream.
    if primary_ssrc is not None:
        video_ssrc = {primary_ssrc}
    elif not video_ssrc:
        video_ssrc = {ssrc for ssrc, _ in groups} - set(rtx_ssrc) - audio_ssrc
        if len(video_ssrc) > 1:
            raise ValueError('Specify the primary video SSRC from receiver stats')

    rows = []
    for (ssrc, rtp), packets in groups.items():
        if ssrc not in video_ssrc:
            continue
        sent = [p[0] for p in packets]
        markers = [(t, seq) for t, marked, _, seq in packets if marked]
        marker, marker_seq = min(markers) if markers else (None, None)
        sequence_sizes = sorted((seq, size) for _, _, size, seq in packets)
        signature = hashlib.sha256(b''.join(struct.pack('!HI', seq, size)
                                            for seq, size in sequence_sizes)).hexdigest()
        first, last = min(sent), max(sent)
        rtx = [t for r, parent in rtx_ssrc.items() if parent == ssrc or (parent == 0 and len(video_ssrc) == 1)
               for t, _, _, _ in groups.get((r, rtp), ())]
        media_epoch = None
        if reports[ssrc]:
            epoch, anchor = min(reports[ssrc], key=lambda report: abs(report[0] - (first + utc_offset)))
            ticks = ((rtp - anchor + 2**31) % 2**32) - 2**31
            media_epoch = epoch + ticks / 90
        rows.append(dict(ssrc=ssrc, rtp=rtp, rtpEpochMs=media_epoch,
                         rtpHostMs=None if media_epoch is None else media_epoch - utc_offset, firstPacketMs=first, lastPacketMs=last,
                         markerMs=marker, markerSequence=marker_seq, packetSignature=signature,
                         firstPacketEpochMs=first + utc_offset,
                         lastPacketEpochMs=last + utc_offset,
                         markerEpochMs=None if marker is None else marker + utc_offset,
                         packets=len(packets), payloadBytes=sum(p[2] for p in packets),
                         rtxPackets=len(rtx), firstRtxMs=min(rtx, default=None),
                         lastRtxMs=max(rtx, default=None)))
    return sorted(rows, key=lambda row: row['firstPacketMs'])


def bandwidth_events(path):
    """Sender bandwidth estimates and delay-detector state, in event order."""
    events = []
    for field, encoded in proto_fields(Path(path).read_bytes()):
        if field == 19:
            batch = dict(proto_fields(encoded))
            for t, bps, state in zip(*(column(batch, f, 4) for f in (1, 2, 3))):
                events.append(dict(hostMs=t, bitrate=bps,
                                   detector=['unknown', 'normal', 'underusing', 'overusing'][state]))
    return sorted(events, key=lambda event: event['hostMs'])


def decode_events(path):
    events = []
    utc_offset = None
    for field, encoded in proto_fields(Path(path).read_bytes()):
        if field == 16:
            start = dict(proto_fields(encoded))
            utc_offset = start[3] - start[1]
        elif field == 7:
            batch = dict(proto_fields(encoded))
            # The SDK gives decoded and expected render times, without an RTP ID.
            for finished, ssrc, render, width, height in zip(
                *(column(batch, f, 15) for f in (1, 2, 3, 4, 5))
            ):
                events.append(dict(decodedMs=finished, decodedEpochMs=finished + utc_offset,
                                   renderMs=render, ssrc=ssrc, width=width, height=height))
    return sorted(events, key=lambda event: event['decodedMs'])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('file')
    parser.add_argument('--ssrc', type=int)
    parser.add_argument('--incoming', action='store_true')
    parser.add_argument('--decode-events', action='store_true')
    parser.add_argument('--bandwidth-events', action='store_true')
    args = parser.parse_args()
    if args.decode_events:
        records = decode_events(args.file)
    elif args.bandwidth_events:
        records = bandwidth_events(args.file)
    else:
        records = frames(args.file, args.ssrc, args.incoming)
    for record in records:
        print(json.dumps(record))

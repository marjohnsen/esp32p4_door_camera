"""Check H.264 packet delivery and NACK recovery at an independent WebRTC receiver.

From the repository root, in a Python 3.13 virtual environment:
    python -m pip install aiortc==1.17.2 pylibsrtp==1.1.0 websockets==17.4 av==19.0.2
    python test/srtp_probe.py --self-test --duration 3 --drop 12
    python test/srtp_probe.py --url ws://CAMERA/api/ws --duration 30 --drop 280 --drop 850

The camera serves one peer, so a direct test replaces its go2rtc session. The
local receiver matches go2rtc's H.264/PCMA offer and runs a real decoder. Loss
injection discards the specified arrivals before libsrtp checks their sequence
numbers. The repair must reach this receiver and pass SRTP authentication.
--force-nack allows a diagnostic request even when the answer omitted NACK.

Each JSON line records an event. Wire gaps include reordering. The final
missing count discounts packets that arrived late. SRTP rejects are grouped
by the exact libsrtp error, including replay and authentication failures.
Burst sizes and marker timing are observed in the host process and include
host scheduling jitter. The exit status is zero if video decoded and all
requested repairs authenticated. Use the HA/go2rtc stream to test its decoder
and downstream behavior separately.
"""
import argparse
import asyncio
import json
import re
import time
from collections import Counter, deque

import pylibsrtp
from aiortc import (
    RTCBundlePolicy, RTCConfiguration, RTCPeerConnection, RTCRtpReceiver,
    RTCSessionDescription, VideoStreamTrack,
)
from aiortc.codecs import CODECS
from aiortc.rtp import RtpPacket
from websockets.asyncio.client import connect


VIDEO_PT = 96
BASELINE = '42001f'


def nal_types(payload):
    if not payload:
        return []
    kind = payload[0] & 31
    if kind == 28:  # FU-A contributes a NAL only on its starting fragment.
        return [payload[1] & 31] if len(payload) >= 2 and payload[1] & 128 else []
    if kind == 24:  # STAP-A uses big-endian 16-bit lengths.
        pos, result = 1, []
        while pos + 2 < len(payload):
            size = int.from_bytes(payload[pos:pos + 2], 'big')
            if size == 0 or pos + size + 2 > len(payload):
                break
            result.append(payload[pos + 2] & 31)
            pos += size + 2
        return result
    return [kind]


class Probe:
    def __init__(self, drops):
        self.started = time.monotonic()
        self.drops = set(drops)
        self.injected = {}
        self.recovered = set()
        self.highest = None
        self.unique = set()
        self.window = deque()
        self.markers = []
        self.first_nals = []
        self.counts = Counter()
        self.errors = Counter()

    def report(self, event, **fields):
        print(json.dumps(dict(time_s=round(time.monotonic() - self.started, 4),
                              event=event, **fields)), flush=True)

    def record_arrival(self, seq, timestamp, marker, now):
        self.counts['wire_video'] += 1
        self.window.append(now)
        while now - self.window[0] > 0.010:
            self.window.popleft()
        self.counts['max_10ms_packets'] = max(self.counts['max_10ms_packets'], len(self.window))
        if self.highest is None:
            ext = seq
        else:
            # Map a 16-bit sequence number to the closest extended sequence.
            ext = self.highest + ((seq - self.highest + 32768) % 65536 - 32768)
            if ext > self.highest + 1:
                self.counts['wire_gap_packets'] += ext - self.highest - 1
        self.highest = ext if self.highest is None else max(self.highest, ext)
        if ext in self.unique:
            self.counts['wire_duplicates'] += 1
            return False
        self.unique.add(ext)
        if marker:
            self.markers.append((now, timestamp))
        return len(self.unique) in self.drops

    def unprotect(self, real_unprotect, data):
        if len(data) < 12 or (data[1] & 127) != VIDEO_PT:
            return real_unprotect(data)
        seq = int.from_bytes(data[2:4], 'big')
        stamp = int.from_bytes(data[4:8], 'big')
        ssrc = int.from_bytes(data[8:12], 'big')
        key = ssrc, seq, stamp
        now = time.monotonic()
        if self.record_arrival(seq, stamp, data[1] & 128, now):
            self.injected[key] = now, data
            self.report('discard_before_unprotect', seq=seq, ssrc=ssrc, ts=stamp, size=len(data))
            # DTLS drops rejected datagrams. Skipping real_unprotect here also
            # leaves the SRTP replay window untouched, just like network loss.
            raise pylibsrtp.Error('intentional probe discard')
        if key in self.injected:
            start, original = self.injected[key]
            self.report('wire_retransmission', seq=seq, same_ciphertext=original == data,
                        elapsed_ms=round((now - start) * 1000, 2))
        try:
            plain = real_unprotect(data)
        except pylibsrtp.Error as error:
            reason = str(error)
            self.errors[reason] += 1
            if self.errors[reason] <= 3:
                self.report('srtp_reject', seq=seq, reason=reason)
            raise
        self.counts['authenticated_video'] += 1
        if key in self.injected and key not in self.recovered:
            self.recovered.add(key)
            self.report('authenticated_retransmission', seq=seq,
                        elapsed_ms=round((now - self.injected[key][0]) * 1000, 2))
        if len(self.first_nals) < 12:
            self.first_nals.extend(nal_types(RtpPacket.parse(plain).payload))
        return plain

    def attach(self, receiver, nack_allowed):
        # Instrument the receiver session created after DTLS completes. These
        # aiortc internals are the reason this test pins its dependencies.
        transport = receiver.transport
        setup = transport._setup_srtp
        send_nack = receiver._send_rtcp_nack

        def setup_srtp():
            setup()
            if transport._rx_srtp is not None:
                real = transport._rx_srtp.unprotect
                transport._rx_srtp.unprotect = lambda data: self.unprotect(real, data)

        async def nack(ssrc, lost):
            if not nack_allowed:
                return
            self.counts['nack_messages'] += 1
            for key, (start, _) in self.injected.items():
                if key[0] == ssrc and key[1] in lost and key not in self.recovered:
                    self.report('requested_nack', seq=key[1], elapsed_ms=round((time.monotonic() - start) * 1000, 2))
            await send_nack(ssrc, lost)

        transport._setup_srtp = setup_srtp
        receiver._send_rtcp_nack = nack

    async def drain(self, track):
        while True:
            frame = await track.recv()
            self.counts['decoded_' + track.kind] += 1
            if track.kind == 'video' and self.counts['decoded_video'] == 1:
                self.report('first_decoded_video', width=frame.width, height=frame.height, nals=self.first_nals[:12])

    def finish(self, pc):
        if len(self.markers) > 1:
            gaps = sorted((b[0] - a[0]) * 1000 for a, b in zip(self.markers, self.markers[1:]))
            self.counts['marker_interarrival_p95_ms'] = round(gaps[int(0.95 * (len(gaps) - 1))], 2)
            self.counts['marker_interarrival_max_ms'] = round(gaps[-1], 2)
            self.counts['media_elapsed_s'] = round(((self.markers[-1][1] - self.markers[0][1]) & 0xffffffff) / 90000, 3)
            self.counts['marker_wall_elapsed_s'] = round(self.markers[-1][0] - self.markers[0][0], 3)
        self.report('metrics', connection=pc.connectionState, **self.counts,
                    wire_missing=(max(self.unique) - min(self.unique) + 1 - len(self.unique)) if self.unique else 0,
                    marked_video_frames=len(self.markers), injected=len(self.injected), recovered=len(self.recovered),
                    srtp_rejects=dict(self.errors))
        return self.counts['decoded_video'] > 0 and len(self.recovered) == len(self.drops)


async def run(opts):
    probe = Probe(opts.drop)
    # Offer go2rtc's baseline PT, two separate PCMA sections, and no RTX SSRC.
    next(c for c in CODECS['video'] if c.parameters.get('profile-level-id') == BASELINE).payloadType = VIDEO_PT
    config = RTCConfiguration(iceServers=[], bundlePolicy=RTCBundlePolicy.MAX_BUNDLE)
    pc = RTCPeerConnection(config)
    video = pc.addTransceiver('video', direction='recvonly')
    video.setCodecPreferences([c for c in RTCRtpReceiver.getCapabilities('video').codecs
                               if c.parameters.get('profile-level-id') == BASELINE])
    for direction in ('recvonly', 'sendonly'):
        audio = pc.addTransceiver('audio', direction=direction)
        audio.setCodecPreferences([c for c in RTCRtpReceiver.getCapabilities('audio').codecs
                                   if c.mimeType == 'audio/PCMA'])
    tasks = []
    pc.on('track', lambda t: tasks.append(asyncio.create_task(probe.drain(t))))
    sender = ws = None
    try:
        await pc.setLocalDescription(await pc.createOffer())
        if opts.self_test:
            sender = RTCPeerConnection(config)
            sender.addTrack(VideoStreamTrack())
            await sender.setRemoteDescription(pc.localDescription)
            await sender.setLocalDescription(await sender.createAnswer())
            answer = sender.localDescription.sdp
        else:
            ws = await connect(opts.url, compression=None, proxy=None, ping_interval=None)
            await ws.send(json.dumps({'type': 'webrtc/offer', 'value': pc.localDescription.sdp}))
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=8))
            if msg['type'] != 'webrtc/answer':
                raise ValueError('unexpected camera signaling message: ' + msg['type'])
            answer = msg['value']
        negotiated = bool(re.search(rf'^a=rtcp-fb:{VIDEO_PT} nack\s*$', answer, re.M))
        probe.attach(video.receiver, negotiated or opts.force_nack)
        await pc.setRemoteDescription(RTCSessionDescription(sdp=answer, type='answer'))
        probe.report('answer', nack_negotiated=negotiated, force_nack=opts.force_nack)
        while time.monotonic() - probe.started < opts.duration and pc.connectionState not in ('failed', 'closed'):
            await asyncio.sleep(0.2)
        return probe.finish(pc)
    finally:
        if ws is not None:
            await ws.close()
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        await pc.close()
        if sender is not None:
            await sender.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--url', help='camera WebSocket URL, e.g. ws://doorcam/api/ws')
    source.add_argument('--self-test', action='store_true', help='use a local software H.264 sender')
    parser.add_argument('--drop', action='append', default=[], type=int, help='1-based unique video packet to discard')
    parser.add_argument('--duration', type=float, default=15, help='total measurement time in seconds')
    parser.add_argument('--force-nack', action='store_true', help='diagnostic NACK even when omitted from the answer')
    args = parser.parse_args()
    if args.duration <= 0 or any(n < 1 for n in args.drop) or len(set(args.drop)) != len(args.drop):
        parser.error('duration must be positive and --drop ordinals must be distinct positive integers')
    raise SystemExit(0 if asyncio.run(run(args)) else 1)

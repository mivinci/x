#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Independent WebTransport /echo peer over HTTP/3 on 127.0.0.1.

    python peer.py server --cert cert.pem --key key.pem --port 0
    python peer.py client --ca cert.pem --port PORT
    python peer.py load --ca cert.pem --port PORT --mode bidi --duration 3 --repeat 5

Each load sample uses one session and a rolling window of outstanding echoes.
Timing excludes CONNECT, one warm-up echo and session close, and includes draining
the window. Throughput counts each verified payload once. Latencies are round
trips through the response FIN or datagram, in microseconds.
"""

import argparse
import asyncio
import json
import math
import random
import ssl
import sys
import time
from collections import defaultdict
from pathlib import Path

from aioquic.asyncio import QuicConnectionProtocol, connect
from aioquic.asyncio.server import QuicServer
from aioquic.buffer import Buffer, BufferReadError, encode_uint_var
from aioquic.h3.connection import H3_ALPN, ErrorCode, H3Connection, Setting
from aioquic.h3.events import (
    DataReceived,
    DatagramReceived,
    HeadersReceived,
    WebTransportStreamDataReceived,
)
from aioquic.h3.exceptions import H3Error
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.connection import stream_is_unidirectional
from aioquic.quic.events import ConnectionTerminated, StopSendingReceived, StreamReset
from aioquic.quic.exceptions import QuicError
from cryptography.x509 import load_pem_x509_certificates


HOST = "127.0.0.1"
MODES = ("bidi", "uni", "datagram")
ORIGIN = (b"origin", b"https://localhost")
DRAFT_OFFER = (b"sec-webtransport-http3-draft02", b"1")
DRAFT_ACCEPT = (b"sec-webtransport-http3-draft", b"draft02")
CLOSE_SESSION = 0x2843
SESSION_GONE = 0x170D7B68


def has_header(headers, field):
    name, value = field
    return [v for k, v in headers if k == name] == [value]


def supports_webtransport(http):
    # Draft-02 section 3.2 makes extended CONNECT implicit in ENABLE_WEBTRANSPORT.
    settings = http.received_settings
    return (settings.get(Setting.ENABLE_WEBTRANSPORT) == 1
            and settings.get(Setting.H3_DATAGRAM) == 1
            and http.quic_connection.get_datagram_frame_capacity() is not None)


class Capsules:
    """CONNECT DATA can split a capsule anywhere, including inside a varint."""

    def __init__(self):
        self.pending = b""
        self.skip = 0
        self.close = None

    def receive(self, event):
        buf = Buffer(data=self.pending + event.data)
        self.pending = b""
        while not buf.eof():
            if self.close is not None:
                raise ValueError("data after CLOSE_WEBTRANSPORT_SESSION")
            if self.skip:
                count = min(self.skip, buf.capacity - buf.tell())
                buf.seek(buf.tell() + count)
                self.skip -= count
                continue
            start = buf.tell()
            try:
                kind = buf.pull_uint_var()
                length = buf.pull_uint_var()
                if kind == CLOSE_SESSION:
                    if not 4 <= length <= 1028:
                        raise ValueError("invalid CLOSE_WEBTRANSPORT_SESSION length")
                    self.close = (buf.pull_uint32(), buf.pull_bytes(length - 4).decode())
                else:
                    # Skip extensions without buffering their bodies.
                    self.skip = length
            except BufferReadError:
                self.pending = buf.data_slice(start, buf.capacity)
                break
        if event.stream_ended and (self.pending or self.skip):
            raise ValueError("truncated capsule")


class EchoServer(QuicConnectionProtocol):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.http = H3Connection(self.quic_connection, enable_webtransport=True)
        self.sessions = {}
        self.streams = {}  # Incoming stream -> (CONNECT stream, outgoing stream).
        self.waiting = {}

    def quic_event_received(self, event):
        events = self.http.handle_event(event)
        if self.quic_connection.is_closing():
            return
        if isinstance(event, (StreamReset, StopSendingReceived)):
            self.cancel(event)
        # CONNECT and SETTINGS travel on independently ordered streams.
        if self.waiting and self.http.received_settings is not None:
            for request in self.waiting.values():
                self.accept(request)
            self.waiting.clear()
        for item in events:
            if isinstance(item, HeadersReceived) and not item.is_trailers:
                if self.http.received_settings is None:
                    self.waiting[item.stream_id] = item
                else:
                    self.accept(item)
            elif isinstance(item, WebTransportStreamDataReceived):
                self.echo(item)
            elif isinstance(item, DatagramReceived) and self.active(item.stream_id):
                capacity = self.http.get_datagram_capacity(item.stream_id)
                if capacity is not None and len(item.data) <= capacity:
                    self.http.send_datagram(item.stream_id, item.data)
            elif isinstance(item, DataReceived) and item.stream_id in self.sessions:
                self.control(item)

    def accept(self, request):
        sid = request.stream_id
        if not self.quic_connection.can_send_stream_data(sid):
            return
        fields = dict(request.headers)
        if (request.stream_ended or fields.get(b":method") != b"CONNECT"
                or fields.get(b":protocol") != b"webtransport"
                or fields.get(b":scheme") != b"https" or not fields.get(b":authority")
                or not has_header(request.headers, DRAFT_OFFER)
                or not supports_webtransport(self.http)):
            status = b"400"
        elif fields.get(b":path") != b"/echo":
            status = b"404"
        elif not has_header(request.headers, ORIGIN):
            status = b"403"
        else:
            self.sessions[sid] = Capsules()
            self.http.send_headers(sid, [(b":status", b"200"), DRAFT_ACCEPT])
            return
        self.http.send_headers(sid, [(b":status", status)], end_stream=True)

    def active(self, sid):
        return sid in self.sessions and self.sessions[sid].close is None

    def echo(self, event):
        sid, src = event.session_id, event.stream_id
        quic = self.quic_connection
        if sid % 4:
            quic.close(error_code=ErrorCode.H3_ID_ERROR, reason_phrase="invalid session ID")
            return
        if not self.active(sid):
            if not event.stream_ended:
                quic.stop_stream(src, SESSION_GONE)
            if quic.can_send_stream_data(src):
                quic.reset_stream(src, SESSION_GONE)
            return
        # aioquic consumes the 0x41/0x54 prefix. Only a new uni reply needs a
        # prefix of its own. Forward fragments immediately, including empty FINs.
        if src not in self.streams:
            dst = src
            if stream_is_unidirectional(src):
                dst = self.http.create_webtransport_stream(sid, is_unidirectional=True)
            self.streams[src] = (sid, dst)
        _, dst = self.streams[src]
        if quic.can_send_stream_data(dst):
            quic.send_stream_data(dst, event.data, end_stream=event.stream_ended)
        if event.stream_ended:
            del self.streams[src]

    def end_session(self, sid):
        for src, (session, dst) in list(self.streams.items()):
            if session == sid:
                del self.streams[src]
                self.quic_connection.stop_stream(src, SESSION_GONE)
                self.quic_connection.reset_stream(dst, SESSION_GONE)

    def control(self, event):
        sid = event.stream_id
        capsules = self.sessions[sid]
        try:
            capsules.receive(event)
        except ValueError:
            self.end_session(sid)
            del self.sessions[sid]
            self.http.terminate_request(sid, error_code=ErrorCode.H3_MESSAGE_ERROR)
            return
        if capsules.close is not None or event.stream_ended:
            self.end_session(sid)
        if event.stream_ended:
            del self.sessions[sid]
            if self.quic_connection.can_send_stream_data(sid):
                self.http.send_data(sid, b"", end_stream=True)

    def cancel(self, event):
        stream = event.stream_id
        self.waiting.pop(stream, None)
        if self.sessions.pop(stream, None) is not None:
            self.end_session(stream)
            self.http.terminate_request(stream)
        elif isinstance(event, StreamReset):
            pair = self.streams.pop(stream, None)
            if pair is not None:
                self.quic_connection.reset_stream(pair[1], event.error_code)
        else:
            # QUIC already reset the send half. Keep the mapping until FIN or
            # RESET so late input cannot accidentally open another uni reply.
            for src, (_, dst) in self.streams.items():
                if dst == stream:
                    self.quic_connection.stop_stream(src, event.error_code)
                    break


class Client(QuicConnectionProtocol):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.http = H3Connection(self.quic_connection, enable_webtransport=True)
        self.events = asyncio.Queue()
        self.serial = 0

    def quic_event_received(self, event):
        waiting = self.http.received_settings is None
        events = self.http.handle_event(event)
        if waiting and self.http.received_settings is not None:
            self.events.put_nowait(self.http.received_settings)
        if isinstance(event, (ConnectionTerminated, StreamReset, StopSendingReceived)):
            self.events.put_nowait(event)
        for item in events:
            self.events.put_nowait(item)

    async def receive(self):
        event = await self.events.get()
        if isinstance(event, ConnectionTerminated):
            raise ConnectionError(f"QUIC closed ({event.error_code:#x}): {event.reason_phrase}")
        if isinstance(event, (StreamReset, StopSendingReceived)):
            raise ConnectionError(f"stream cancelled: {event}")
        return event

    async def open_session(self, authority):
        self.transmit()
        settings = await self.receive()
        if not isinstance(settings, dict) or not supports_webtransport(self.http):
            raise ValueError(f"missing WebTransport or datagram support: {settings}")
        self.sid = self.quic_connection.get_next_available_stream_id()
        self.http.send_headers(self.sid, [
            (b":method", b"CONNECT"), (b":protocol", b"webtransport"), (b":scheme", b"https"),
            (b":authority", authority), (b":path", b"/echo"), ORIGIN, DRAFT_OFFER,
        ])
        self.transmit()
        response = await self.receive()
        if (not isinstance(response, HeadersReceived) or response.stream_id != self.sid
                or response.stream_ended or not has_header(response.headers, (b":status", b"200"))
                or not has_header(response.headers, DRAFT_ACCEPT)):
            raise ValueError(f"expected 200 and draft02 on open CONNECT, got {response}")

    async def close_session(self):
        # A zero application code and an empty UTF-8 reason, followed by FIN.
        self.http.send_data(self.sid, encode_uint_var(CLOSE_SESSION) + b"\x04" + bytes(4),
                            end_stream=True)
        self.transmit()
        capsules = Capsules()
        while True:
            event = await self.receive()
            if not isinstance(event, DataReceived) or event.stream_id != self.sid:
                raise ValueError(f"unexpected event at session close: {event}")
            capsules.receive(event)
            if event.stream_ended:
                if capsules.close and capsules.close[0]:
                    raise ConnectionError(f"peer closed with {capsules.close}")
                return

    def send(self, mode, payload):
        if mode == "datagram":
            self.http.send_datagram(self.sid, payload)
        else:
            stream = self.http.create_webtransport_stream(self.sid, is_unidirectional=mode == "uni")
            self.quic_connection.send_stream_data(stream, payload, end_stream=True)
            if mode == "bidi":
                return stream
        # Datagram and uni replies can arrive in any order on independent IDs.
        return payload

    async def reply(self, mode, size, fragments, pending):
        while True:
            event = await self.receive()
            if mode == "datagram":
                if isinstance(event, DatagramReceived) and event.stream_id == self.sid:
                    return event.data, event.data
                raise ValueError(f"expected a datagram for session {self.sid}, got {event}")
            if (not isinstance(event, WebTransportStreamDataReceived)
                    or event.session_id != self.sid):
                raise ValueError(f"expected a stream for session {self.sid}, got {event}")
            stream = event.stream_id
            if (mode == "bidi" and stream not in pending) or (mode == "uni" and stream % 4 != 3):
                raise ValueError(f"unexpected {mode} reply stream {stream}")
            data = fragments[stream]
            data.extend(event.data)
            if len(data) > size or len(fragments) > len(pending):
                raise ValueError(f"excess {mode} reply data on stream {stream}")
            if event.stream_ended:
                payload = bytes(fragments.pop(stream))
                return (stream if mode == "bidi" else payload), payload

    async def exchange(self, args, mode, window, *, count=None):
        """Issue up to window echoes at once, refilling only on verified completion."""
        pending = {}
        fragments = defaultdict(bytearray)
        latencies = []
        start = time.perf_counter()
        deadline = start + args.duration
        sent = 0
        while True:
            while len(pending) < window:
                if count is not None and sent >= count:
                    break
                if count is None and sent and time.perf_counter() >= deadline:
                    break
                self.serial += 1
                # Different offsets and different streams must be distinguishable,
                # even when a payload spans several flow-control windows.
                token = self.serial.to_bytes(8, "little")[:args.size]
                payload = token + random.randbytes(args.size - len(token))
                issued = time.perf_counter()
                key = self.send(mode, payload)
                if key in pending:
                    raise ValueError("increase --size for distinct concurrent payloads")
                pending[key] = (issued, payload)
                sent += 1
            if not pending:
                break
            self.transmit()
            oldest, _ = next(iter(pending.values()))
            remaining = oldest + args.timeout - time.perf_counter()
            try:
                key, data = await asyncio.wait_for(
                    self.reply(mode, args.size, fragments, pending), remaining)
            except asyncio.TimeoutError:
                message = f"{mode} echo timed out with {len(pending)} outstanding"
                raise TimeoutError(message) from None
            if key not in pending or pending[key][1] != data:
                raise ValueError(f"incorrect or duplicate {mode} echo ({len(data)} bytes)")
            issued, _ = pending.pop(key)
            latencies.append((time.perf_counter() - issued) * 1e6)
        return latencies, time.perf_counter() - start


def sample(args, times, elapsed):
    times.sort()
    count = len(times)
    total = count * args.size
    result = dict(mode=args.mode, size=args.size, concurrency=args.concurrency,
                  duration_s=args.duration, elapsed_s=elapsed, count=count, bytes=total,
                  ops_per_s=count / elapsed, mib_per_s=total / (1024 * 1024 * elapsed),
                  mean_us=sum(times) / count, max_us=times[-1])
    for key, q in (("p50_us", .5), ("p95_us", .95), ("p99_us", .99), ("p999_us", .999)):
        result[key] = times[math.ceil(count * q) - 1]
    return result


async def run_client(args, config):
    authority = f"{args.server_name}:{args.port}".encode("ascii")
    async with connect(HOST, args.port, configuration=config, create_protocol=Client,
                       wait_connected=False) as client:
        await asyncio.wait_for(client.open_session(authority), args.timeout)
        if args.command == "client":
            result = {}
            for mode in MODES if args.mode == "all" else [args.mode]:
                await client.exchange(args, mode, 1, count=args.count)
                await client.exchange(args, mode, args.concurrency, count=args.concurrency)
                result[mode] = args.count + args.concurrency
        else:
            await client.exchange(args, args.mode, 1, count=1)
            times, elapsed = await client.exchange(args, args.mode, args.concurrency)
            result = sample(args, times, elapsed)
        await asyncio.wait_for(client.close_session(), args.timeout)
        return result


async def run(args):
    config = QuicConfiguration(is_client=args.command != "server", alpn_protocols=H3_ALPN,
                               max_datagram_frame_size=65535, max_stream_data=65536)
    if args.command == "server":
        config.load_cert_chain(args.cert, args.key)
        transport, server = await asyncio.get_running_loop().create_datagram_endpoint(
            lambda: QuicServer(configuration=config, create_protocol=EchoServer),
            local_addr=(HOST, args.port))
        try:
            port = transport.get_extra_info("sockname")[1]
            print(f"listening on {HOST}:{port}", flush=True)
            await asyncio.Future()
        finally:
            server.close()
        return

    config.server_name = args.server_name
    config.verify_mode = ssl.CERT_REQUIRED
    # aioquic parses trust roots inside a UDP callback. Report malformed PEM
    # synchronously so a local file error cannot turn into a handshake timeout.
    roots = args.ca.read_bytes()
    load_pem_x509_certificates(roots)
    config.load_verify_locations(cadata=roots)
    for rep in range(1, args.repeat + 1):
        result = await run_client(args, config)
        if args.command == "load":
            result["repeat"] = rep
        print(json.dumps(result), flush=True)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    server = commands.add_parser("server", help="listen for echo sessions")
    server.add_argument("--cert", required=True)
    server.add_argument("--key", required=True)
    server.add_argument("--port", type=int, default=0)
    client = commands.add_parser("client", help="check sequential and simultaneous echoes")
    load = commands.add_parser("load", help="print one JSON line per timed run")
    for command in (client, load):
        command.add_argument("--ca", type=Path, required=True, help="trusted PEM CA or certificate")
        command.add_argument("--server-name", default="localhost", help="TLS name and HTTP host")
        command.add_argument("--port", type=int, required=True)
        command.add_argument("--size", type=int, default=1024, help="bytes per echo")
        command.add_argument("--concurrency", type=int, default=4, help="outstanding echoes")
        command.add_argument("--timeout", type=float, default=10, help="seconds per operation")
    client.add_argument("--mode", choices=(*MODES, "all"), default="all")
    client.add_argument("--count", type=int, default=2, help="sequential echoes before each burst")
    load.add_argument("--mode", choices=MODES, default="bidi")
    load.add_argument("--duration", type=float, default=3, help="seconds issuing echoes")
    load.add_argument("--repeat", type=int, default=1)
    parser.set_defaults(duration=0, repeat=1, count=1)
    args = parser.parse_args()
    if not 0 <= args.port <= 65535 or (args.command != "server" and args.port == 0):
        parser.error("use a valid port (zero selects an ephemeral server port)")
    if args.command != "server":
        if min(args.size, args.concurrency, args.count, args.repeat) < 1:
            parser.error("size, concurrency, count and repeat must be positive")
        if not 0 < args.timeout < math.inf or (
                args.command == "load" and not 0 < args.duration < math.inf):
            parser.error("timeout and duration must be finite positive seconds")
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        pass
    except (OSError, ValueError, H3Error, QuicError, asyncio.TimeoutError) as exc:
        sys.exit(f"{args.command}: {str(exc) or type(exc).__name__}")


if __name__ == "__main__":
    main()

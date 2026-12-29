#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Check XPP /echo recovery on loopback: python loss.py --port PORT --ca cert.pem

After CONNECT, drop every eighth large 1-RTT packet per direction and workload.
Packet counts and datagram survivors can vary with QUIC packetization and pacing.
"""

import argparse
import asyncio
import json
import random
import ssl
import sys
from collections import defaultdict
from contextlib import ExitStack
from pathlib import Path

from aioquic.h3.connection import H3_ALPN
from aioquic.h3.events import DatagramReceived
from aioquic.h3.exceptions import H3Error
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.connection import QuicConnection
from aioquic.quic.exceptions import QuicError
from cryptography.x509 import load_pem_x509_certificates

from peer import HOST, Client


DROP_EVERY = 8
MIN_UDP_BYTES = 256
DATAGRAMS = 64


class Relay(asyncio.DatagramProtocol):
    def __init__(self):
        self.routes = {}
        self.loss = None

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        if addr not in self.routes:
            return
        destination, direction = self.routes[addr]
        # Skip long headers and small control packets such as ACKs.
        if self.loss is not None and len(data) >= MIN_UDP_BYTES and data[0] & 0x80 == 0:
            counts = self.loss[direction]
            counts["eligible"] += 1
            if counts["eligible"] % DROP_EVERY == 0:
                counts["dropped"] += 1
                return
        self.transport.sendto(data, destination)


class LossClient(Client):
    def __init__(self, connection):
        super().__init__(connection)
        self.pending_datagrams = set()

    async def receive(self):
        # Datagram echoes can interleave with the final stream and session close.
        while True:
            event = await super().receive()
            if not isinstance(event, DatagramReceived):
                return event
            if event.data not in self.pending_datagrams or event.stream_id != self.sid:
                raise ValueError("incorrect or duplicate datagram echo")
            self.pending_datagrams.remove(event.data)

    async def stream(self, mode, payload):
        key = self.send(mode, payload)
        self.transmit()
        # Client.reply reassembles by stream ID and returns only on FIN.
        _, data = await self.reply(mode, len(payload), defaultdict(bytearray), {key})
        if data != payload:
            raise ValueError(f"incorrect {mode} echo ({len(data)} bytes)")
        return dict(verified_bytes=len(data), fin=True)


async def exercise(client, relay):
    rng = random.Random(0)
    result = dict(drop_every=DROP_EVERY, min_udp_bytes=MIN_UDP_BYTES)
    for mode in ("bidi", "uni", "datagram"):
        relay.loss = {d: dict(eligible=0, dropped=0) for d in ("to_server", "to_client")}
        if mode == "datagram":
            for i in range(DATAGRAMS):
                payload = bytes([i]) + rng.randbytes(899)
                client.pending_datagrams.add(client.send(mode, payload))
                # Pace sends by QUIC round trips without waiting for an unreliable echo.
                await client.ping()
            result[mode] = dict(sent=DATAGRAMS)
        else:
            result[mode] = await client.stream(mode, rng.randbytes(128 * 1024))
        if not all(counts["dropped"] for counts in relay.loss.values()):
            raise ValueError(f"insufficient {mode} loss: {relay.loss}")
        result[mode]["udp"] = relay.loss
    relay.loss = None
    result["after_loss"] = await client.stream("bidi", b"still connected")
    await client.close_session()
    verified = DATAGRAMS - len(client.pending_datagrams)
    if not 0 < verified < DATAGRAMS:
        raise ValueError(f"expected partial datagram delivery, verified {verified}/{DATAGRAMS}")
    result["datagram"]["verified"] = verified
    return result


async def run(args):
    roots = args.ca.read_bytes()
    load_pem_x509_certificates(roots)
    config = QuicConfiguration(alpn_protocols=H3_ALPN, server_name="localhost", cadata=roots,
                               verify_mode=ssl.CERT_REQUIRED, max_datagram_frame_size=65535,
                               max_stream_data=65536)
    loop = asyncio.get_running_loop()
    with ExitStack() as cleanup:
        proxy, relay = await loop.create_datagram_endpoint(Relay, local_addr=(HOST, 0))
        cleanup.callback(proxy.close)
        address = proxy.get_extra_info("sockname")
        transport, client = await loop.create_datagram_endpoint(
            lambda: LossClient(QuicConnection(configuration=config)),
            local_addr=(HOST, 0), remote_addr=address)
        cleanup.callback(transport.close)
        source = transport.get_extra_info("sockname")
        server = (HOST, args.port)
        relay.routes = {source: (server, "to_server"), server: (source, "to_client")}
        client.connect(address, transmit=False)
        try:
            await client.open_session(f"localhost:{args.port}".encode())
            return await exercise(client, relay)
        finally:
            relay.loss = None
            client.close()
            await asyncio.wait_for(client.wait_closed(), 2)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, type=int)
    parser.add_argument("--ca", required=True, type=Path)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("port must be between 1 and 65535")
    try:
        print(json.dumps(asyncio.run(asyncio.wait_for(run(args), 20))))
    except (OSError, ValueError, H3Error, QuicError, asyncio.TimeoutError) as exc:
        sys.exit(json.dumps({"error": str(exc) or type(exc).__name__}))

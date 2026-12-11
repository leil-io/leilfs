#!/usr/bin/env python3
"""Hold a zero-space pull registration open while checking allocation and repair."""

import argparse
from pathlib import Path
import struct
import time

from registration_proxy import (
    SAU_CSTOMA_REGISTER_SPACE,
    SAU_MATOCS_REGISTER_CHUNKS_START,
    SAU_MATOCS_REGISTER_CHUNKS_CREDIT,
    SAU_CSTOMA_REGISTER_CHUNKS_END,
    CSTOMA_SPACE,
    SAU_MATOCS_REPLICATE_CHUNK,
    SAU_MATOCS_QUERY_CHUNKS,
    accept_proxy,
    maintenance_loop_end,
    build_packet,
    proxy_listener,
    signal,
)


CLTOMA_CHUNKSTEST_INFO = 514
MATOCL_CHUNKSTEST_INFO = 515


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", required=True, type=int)
    parser.add_argument("--master-port", required=True, type=int)
    parser.add_argument("--zero-marker", required=True)
    parser.add_argument("--space-marker", required=True)
    parser.add_argument("--release-marker", required=True)
    parser.add_argument("--end-marker", required=True)
    parser.add_argument("--client-port", required=True, type=int)
    parser.add_argument("--maintenance-marker", required=True)
    parser.add_argument("--repair-marker", required=True)
    parser.add_argument("--query-marker")
    args = parser.parse_args()

    with proxy_listener(args.host, args.listen_port) as listener:
        with accept_proxy(listener, args.host, args.master_port) as proxy:
            chunkserver, master = proxy.client, proxy.master
            held_credits = []
            zero_sent = False
            released = False
            previous_loop = None
            completed_loops = 0
            next_probe = 0
            for source, packet in proxy.packets(timeout=0.1, ticks=True):
                if source is None:
                    if not released and Path(args.release_marker).exists():
                        for credit in held_credits:
                            chunkserver.sendall(credit)
                        held_credits.clear()
                        released = True
                    if previous_loop is not None and not released and time.monotonic() >= next_probe:
                        current_loop = maintenance_loop_end(args.host, args.client_port)
                        if current_loop != previous_loop:
                            completed_loops += 1
                            previous_loop = current_loop
                        if completed_loops >= 2:
                            signal(args.maintenance_marker)
                        next_probe = time.monotonic() + 0.2
                    continue

                if packet is None:
                    return
                packet_type, payload, wire = packet
                if source is chunkserver:
                    if packet_type == SAU_CSTOMA_REGISTER_SPACE:
                        if zero_sent or len(payload) != 44:
                            raise RuntimeError("unexpected registration-space packet")
                        payload = payload[:4] + bytes(16) + payload[20:]
                        wire = build_packet(packet_type, payload)
                        zero_sent = True
                        proxy.forward(source, wire)
                        signal(args.zero_marker)
                        continue
                    proxy.forward(source, wire)
                    if packet_type == CSTOMA_SPACE:
                        used, total = struct.unpack("!QQ", payload[:16])
                        if zero_sent and total > used:
                            signal(args.space_marker)
                            if previous_loop is None:
                                previous_loop = maintenance_loop_end(args.host, args.client_port)
                    if packet_type == SAU_CSTOMA_REGISTER_CHUNKS_END:
                        if not released:
                            raise RuntimeError("registration completed before credit release")
                        signal(args.end_marker)
                else:
                    if packet_type == SAU_MATOCS_REPLICATE_CHUNK and not released:
                        signal(args.repair_marker)
                    if packet_type == SAU_MATOCS_QUERY_CHUNKS and args.query_marker and not released:
                        signal(args.query_marker)
                    if packet_type == SAU_MATOCS_REGISTER_CHUNKS_START:
                        if len(payload) != 12 or struct.unpack("!I", payload[8:])[0] != 0:
                            raise RuntimeError("test requires a paced zero-credit start")
                    if packet_type == SAU_MATOCS_REGISTER_CHUNKS_CREDIT and not released:
                        held_credits.append(wire)
                    else:
                        proxy.forward(source, wire)


if __name__ == "__main__":
    main()

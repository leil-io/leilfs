#!/usr/bin/env python3
"""Exercise START-timeout fallback on the wire.

Forward early REGISTER_SPACE and drop the first connection's START to trigger
fallback. Forward START on later connections, while holding the target report
and push tail until the shell test finishes checking credits and repair.
"""

import argparse
from pathlib import Path
import time

from registration_proxy import (
    SAU_CSTOMA_REGISTER_CHUNKS,
    SAU_CSTOMA_QUERY_CHUNKS,
    SAU_CSTOMA_REGISTER_CHUNKS_END,
    SAU_CSTOMA_REGISTER_SPACE,
    SAU_MATOCS_REGISTER_CHUNKS_CREDIT,
    SAU_MATOCS_REGISTER_CHUNKS_START,
    SAU_MATOCS_QUERY_CHUNKS,
    SAU_MATOCS_REPLICATE_CHUNK,
    connected_proxy,
    maintenance_loop_end,
    proxy_listener,
    registration_contains_chunk,
    signal,
)


def proxy_connection(proxy, args, fallback):
    chunkserver, master = proxy.client, proxy.master
    # Markers survive reconnects; held packets and accounting are per socket.
    held = []
    saw_chunks = False
    forwarded_bulk = False
    holding_tail = False
    released = False
    previous_loop = None
    completed_loops = 0
    next_probe = 0
    for source, packet in proxy.packets(timeout=0.1, ticks=True):
        if source is None:
            if not released and Path(args.release_marker).exists():
                for packet_type, wire in held:
                    master.sendall(wire)
                    if packet_type == SAU_CSTOMA_REGISTER_CHUNKS_END:
                        signal(args.end_marker)
                held.clear()
                released = True
            # Track maintenance progress while the target report remains held.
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
        if source is master:
            if packet_type == SAU_MATOCS_REGISTER_CHUNKS_START:
                # The first socket times out. On the push retry, START confirms
                # support for END without launching another inventory sweep.
                if fallback:
                    proxy.forward(source, wire)
                continue
            if packet_type == SAU_MATOCS_REGISTER_CHUNKS_CREDIT:
                # Initial credits are legitimate. Regrants after a push bulk are not.
                # Drop both so no credit can accidentally release a pull sweep.
                if forwarded_bulk:
                    signal(args.credit_marker)
                else:
                    signal(args.opening_marker)
                continue
            if packet_type == SAU_MATOCS_REPLICATE_CHUNK and not released:
                signal(args.repair_marker)
            if packet_type == SAU_MATOCS_QUERY_CHUNKS and args.query_marker and not released:
                signal(args.query_marker)
            proxy.forward(source, wire)
            continue

        # A chunkserver sends query answers ahead of queued inventory packets.
        if not released and packet_type != SAU_CSTOMA_QUERY_CHUNKS:
            if packet_type == SAU_CSTOMA_REGISTER_CHUNKS:
                saw_chunks = True
                if registration_contains_chunk(payload, args.target_chunk):
                    # Keep an existing replica unknown while other bulks are forwarded.
                    held.append((packet_type, wire))
                    continue
            if packet_type == SAU_CSTOMA_REGISTER_SPACE and saw_chunks:
                holding_tail = True
            # Do not let ordinary space updates overtake held completion packets.
            if holding_tail:
                held.append((packet_type, wire))
                continue
        proxy.forward(source, wire)
        if packet_type == SAU_CSTOMA_REGISTER_SPACE and not saw_chunks:
            signal(args.space_marker)
        if packet_type == SAU_CSTOMA_REGISTER_CHUNKS and not forwarded_bulk:
            forwarded_bulk = True
            previous_loop = maintenance_loop_end(args.host, args.client_port)
            signal(args.bulk_marker)
        if packet_type == SAU_CSTOMA_REGISTER_CHUNKS_END:
            signal(args.end_marker)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", required=True, type=int)
    parser.add_argument("--master-port", required=True, type=int)
    parser.add_argument("--client-port", required=True, type=int)
    parser.add_argument("--target-chunk", required=True, type=lambda value: int(value, 0))
    for name in (
        "ready", "space", "opening", "bulk", "maintenance", "credit", "repair", "release", "end"
    ):
        parser.add_argument(f"--{name}-marker", required=True)
    parser.add_argument("--query-marker")
    args = parser.parse_args()

    with proxy_listener(args.host, args.listen_port, args.ready_marker) as listener:
        # Accept replacement sockets for the switch from pull to push registration.
        connections = 0
        while True:
            chunkserver, _ = listener.accept()
            connections += 1
            with connected_proxy(chunkserver, args.host, args.master_port) as proxy:
                proxy_connection(proxy, args, fallback=connections > 1)


if __name__ == "__main__":
    main()

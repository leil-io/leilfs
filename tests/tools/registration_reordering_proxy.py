#!/usr/bin/env python3
"""Force a registration packet to arrive after an on-demand query reply.

This is a test-only TCP proxy. It holds the pull-registration packet for one
chunk, forwards the master's query and the chunkserver's priority reply, then
releases that old registration packet immediately after forwarding the
set-version request. The resulting wire order is the one a priority reply
can create when it overtakes queued registration bulks.
"""

import argparse
import sys
from typing import List, Optional


from registration_proxy import (
    SAU_CSTOMA_REGISTER_CHUNKS,
    SAU_CSTOMA_QUERY_CHUNKS,
    SET_VERSION_PACKET_TYPES,
    accept_proxy,
    proxy_listener,
    registration_contains_chunk,
    set_version_targets_chunk,
    signal,
)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--listen-host", required=True)
    parser.add_argument("--listen-port", required=True, type=int)
    parser.add_argument("--master-host", required=True)
    parser.add_argument("--master-port", required=True, type=int)
    parser.add_argument(
        "--target-chunk", required=True, type=lambda value: int(value, 0)
    )
    parser.add_argument("--held-marker", required=True)
    args = parser.parse_args()

    held_registration: Optional[bytes] = None
    buffered_chunkserver_packets: List[bytes] = []
    query_reply_seen = False
    released = False

    with proxy_listener(args.listen_host, args.listen_port) as listener:
        with accept_proxy(listener, args.master_host, args.master_port) as proxy:
            chunkserver, master = proxy.client, proxy.master
            for source_socket, packet in proxy.packets(timeout=None):
                if packet is None:
                    return
                packet_type, payload, wire_packet = packet

                if source_socket is chunkserver:
                    if (
                        packet_type == SAU_CSTOMA_REGISTER_CHUNKS
                        and held_registration is None
                        and registration_contains_chunk(payload, args.target_chunk)
                    ):
                        held_registration = wire_packet
                        signal(args.held_marker)
                        print("held target registration packet", flush=True)
                        continue

                    if held_registration is not None and not released:
                        if packet_type == SAU_CSTOMA_QUERY_CHUNKS:
                            query_reply_seen = True
                            proxy.forward(source_socket, wire_packet)
                            print("forwarded priority query response", flush=True)
                        else:
                            buffered_chunkserver_packets.append(wire_packet)
                        continue

                    proxy.forward(source_socket, wire_packet)
                    continue

                proxy.forward(source_socket, wire_packet)
                if (
                    query_reply_seen
                    and not released
                    and packet_type in SET_VERSION_PACKET_TYPES
                    and set_version_targets_chunk(payload, args.target_chunk)
                ):
                    assert held_registration is not None
                    master.sendall(held_registration)
                    for buffered_packet in buffered_chunkserver_packets:
                        master.sendall(buffered_packet)
                    released = True
                    print("released stale registration after set-version", flush=True)


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"registration reordering proxy: {error}", file=sys.stderr, flush=True)
        raise

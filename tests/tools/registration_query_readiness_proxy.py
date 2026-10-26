#!/usr/bin/env python3
"""Hold inventory and vary query readiness to exercise mixed-version discovery.

The chunkserver has scanned the real files. Only its query reply is changed,
so an inconclusive reply still carries genuine positive locations for reads.
"""

import argparse
from pathlib import Path
import struct

from registration_proxy import (
    SAU_CSTOMA_REGISTER_CHUNKS,
    SAU_CSTOMA_QUERY_CHUNKS,
    SAU_CSTOMA_CHUNK_NEW,
    SAU_CSTOMA_REGISTER_CHUNKS_END,
    SET_VERSION_PACKET_TYPES,
    accept_proxy,
    build_packet,
    proxy_listener,
    query_reply,
    signal,
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', required=True)
    parser.add_argument('--listen-port', required=True, type=int)
    parser.add_argument('--master-port', required=True, type=int)
    parser.add_argument('--prefix', required=True)
    parser.add_argument('--mode', choices=('legacy', 'scanning', 'busy', 'ready'), required=True)
    args = parser.parse_args()

    with proxy_listener(args.host, args.listen_port, args.prefix + '-ready') as listener:
        with accept_proxy(listener, args.host, args.master_port) as proxy:
            client, master = proxy.client, proxy.master
            held = []
            holding = False
            released = False
            for source, packet in proxy.packets(timeout=0.05, ticks=True):
                if source is None:
                    if not released and Path(args.prefix + '-release').exists():
                        for packet in held:
                            master.sendall(packet)
                        held.clear()
                        released = True

                    continue

                if packet is None:
                    return
                kind, payload, wire = packet
                if source is master:
                    if kind in SET_VERSION_PACKET_TYPES:
                        signal(args.prefix + '-mutation')
                    proxy.forward(source, wire)
                    continue

                if kind == SAU_CSTOMA_QUERY_CHUNKS:
                    reply = query_reply(payload)
                    if reply.protocol != 1:
                        raise RuntimeError('expected query reply with scan readiness')
                    if args.mode == 'legacy':
                        payload = bytes(4) + payload[4:-1]
                    elif args.mode == 'scanning':
                        payload = payload[:-1] + bytes(1)
                    elif args.mode == 'busy':
                        offset = 16 + 8 * len(reply.ids)
                        part_count = len(reply.found)
                        # Convert the real available parts into busy keys, as if
                        # a worker held them when the lookup ran.
                        busy = b''.join(
                            struct.pack('!QH', chunk_id, part_type)
                            for chunk_id, _, part_type in reply.found
                        )
                        payload = (payload[:offset] + struct.pack('!II', 0, part_count)
                                   + busy + bytes([1]))
                    wire = build_packet(kind, payload)
                    proxy.forward(source, wire)
                    signal(args.prefix + '-query')
                    continue

                if kind == SAU_CSTOMA_REGISTER_CHUNKS and not released:
                    holding = True
                    signal(args.prefix + '-held')
                # Keep mutation acknowledgements and heartbeats flowing.
                # Only inventory reports and their END must wait here.
                inventory_packet = kind in (
                    SAU_CSTOMA_REGISTER_CHUNKS,
                    SAU_CSTOMA_CHUNK_NEW,
                    SAU_CSTOMA_REGISTER_CHUNKS_END,
                )
                if holding and not released and inventory_packet:
                    held.append(wire)
                else:
                    proxy.forward(source, wire)


if __name__ == '__main__':
    main()

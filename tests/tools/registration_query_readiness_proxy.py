#!/usr/bin/env python3
"""Hold inventory and vary query readiness to exercise mixed-version discovery.

The chunkserver has scanned the real files. Only its query reply is changed,
so an inconclusive reply still carries genuine positive locations for reads.
"""

import argparse
from pathlib import Path
import select
import socket
import struct

from registration_reordering_proxy import (
    receive_packet,
    signal,
    SAU_CSTOMA_REGISTER_CHUNKS,
    SAU_CSTOMA_QUERY_CHUNKS,
    SET_VERSION_PACKET_TYPES,
)


SAU_CSTOMA_CHUNK_NEW = 1000 + 107
SAU_CSTOMA_REGISTER_CHUNKS_END = 1000 + 184


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', required=True)
    parser.add_argument('--listen-port', required=True, type=int)
    parser.add_argument('--master-port', required=True, type=int)
    parser.add_argument('--prefix', required=True)
    parser.add_argument('--mode', choices=('legacy', 'scanning', 'busy', 'ready'), required=True)
    args = parser.parse_args()

    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((args.host, args.listen_port))
        listener.listen(1)
        signal(args.prefix + '-ready')
        client, _ = listener.accept()
        with client, socket.create_connection((args.host, args.master_port)) as master:
            held = []
            holding = False
            released = False
            while True:
                if not released and Path(args.prefix + '-release').exists():
                    for packet in held:
                        master.sendall(packet)
                    held.clear()
                    released = True

                readable, _, _ = select.select((client, master), (), (), 0.05)
                for source in readable:
                    packet = receive_packet(source)
                    if packet is None:
                        return
                    kind, payload, wire = packet
                    if source is master:
                        if kind in SET_VERSION_PACKET_TYPES:
                            signal(args.prefix + '-mutation')
                        client.sendall(wire)
                        continue

                    if kind == SAU_CSTOMA_QUERY_CHUNKS:
                        if struct.unpack('!I', payload[:4])[0] != 1:
                            raise RuntimeError('expected query reply with scan readiness')
                        if args.mode == 'legacy':
                            payload = bytes(4) + payload[4:-1]
                        elif args.mode == 'scanning':
                            payload = payload[:-1] + bytes(1)
                        elif args.mode == 'busy':
                            id_count = struct.unpack('!I', payload[12:16])[0]
                            offset = 16 + 8 * id_count
                            part_count = struct.unpack('!I', payload[offset:offset + 4])[0]
                            parts = payload[offset + 4:offset + 4 + part_count * 14]
                            # Convert the real available parts into busy keys, as if
                            # a worker held them when the lookup ran.
                            busy = b''.join(
                                parts[pos:pos + 8] + parts[pos + 12:pos + 14]
                                for pos in range(0, len(parts), 14)
                            )
                            payload = (payload[:offset] + struct.pack('!II', 0, part_count)
                                       + busy + bytes([1]))
                        wire = struct.pack('!II', kind, len(payload)) + payload
                        master.sendall(wire)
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
                        master.sendall(wire)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Hold a disk-removal reannouncement until a concurrent version change completes.

Forward chunkserver <-> master traffic and hold the first SAU_CSTOMA_CHUNK_NEW
that announces the target chunk with the to-delete flag, until the release
marker exists. Records a marker when the master closes a connection, then keeps
accepting reconnects as a plain forwarder.
"""

import argparse
from pathlib import Path

from registration_proxy import (
    SAU_CSTOMA_CHUNK_NEW as CHUNK_NEW,
    TO_DELETE,
    chunk_reports,
    connected_proxy,
    proxy_listener,
    signal,
)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", required=True, type=int)
    parser.add_argument("--master-port", required=True, type=int)
    parser.add_argument("--target-chunk", required=True, type=lambda value: int(value, 0))
    for marker in ("ready", "held", "release", "delivered", "master-closed"):
        parser.add_argument(f"--{marker}-marker", required=True)
    args = parser.parse_args()

    held_report = None
    delivered = False
    connection_count = 0
    with proxy_listener(args.host, args.listen_port, args.ready_marker, backlog=4) as listener:
        while True:
            chunkserver, _ = listener.accept()
            connection_count += 1
            print(f"connection {connection_count} accepted", flush=True)
            with connected_proxy(chunkserver, args.host, args.master_port) as proxy:
                chunkserver, master = proxy.client, proxy.master
                for source, packet in proxy.packets(timeout=0.1, ticks=True):
                    if source is None:
                        if held_report is not None and not delivered and Path(args.release_marker).exists():
                            master.sendall(held_report)
                            delivered = True
                            print("delivered held report", flush=True)
                            signal(args.delivered_marker)

                        continue

                    if packet is None:
                        side = "master" if source is master else "chunkserver"
                        print(f"connection {connection_count} closed by {side}", flush=True)
                        if source is master:
                            signal(args.master_closed_marker)
                        break
                    packet_type, payload, wire = packet
                    if source is master:
                        proxy.forward(source, wire)
                        continue
                    if packet_type == CHUNK_NEW and held_report is None:
                        _, records = chunk_reports(CHUNK_NEW, payload)
                        versions = [version for chunk_id, version, _ in records
                                    if chunk_id == args.target_chunk]
                        print(f"CHUNK_NEW target versions: {[hex(v) for v in versions]}",
                              flush=True)
                        if any(version & TO_DELETE for version in versions):
                            held_report = wire
                            print("held to-delete announcement", flush=True)
                            signal(args.held_marker)
                            continue
                    proxy.forward(source, wire)


if __name__ == "__main__":
    main()

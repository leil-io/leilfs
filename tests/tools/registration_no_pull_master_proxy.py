#!/usr/bin/env python3
"""Emulate a master advertising a pull-capable version without implementing it.

Forward the master's advertised version, suppress START/CREDIT, and close
the connection on REGISTER_CHUNKS_END to model rejection of an unknown packet.
Accept reconnects and log each event.
"""

import argparse

from registration_proxy import (
    SAU_MATOCS_REGISTER_CHUNKS_START as REGISTER_CHUNKS_START,
    SAU_MATOCS_REGISTER_CHUNKS_CREDIT as REGISTER_CHUNKS_CREDIT,
    SAU_CSTOMA_REGISTER_CHUNKS_END as REGISTER_CHUNKS_END,
    connected_proxy,
    proxy_listener,
)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", required=True, type=int)
    parser.add_argument("--master-port", required=True, type=int)
    parser.add_argument("--ready-marker", required=True)
    args = parser.parse_args()

    connection_count = 0
    with proxy_listener(args.host, args.listen_port, args.ready_marker, backlog=4) as listener:
        while True:
            chunkserver, _ = listener.accept()
            connection_count += 1
            print(f"connection {connection_count} accepted", flush=True)
            with connected_proxy(chunkserver, args.host, args.master_port) as proxy:
                chunkserver, master = proxy.client, proxy.master
                for source, packet in proxy.packets():
                    if packet is None:
                        side = "master" if source is master else "chunkserver"
                        print(f"connection {connection_count} closed by {side}", flush=True)
                        break
                    packet_type, _, wire = packet
                    if source is master:
                        if packet_type in (REGISTER_CHUNKS_START, REGISTER_CHUNKS_CREDIT):
                            print(f"connection {connection_count} dropped master packet "
                                  f"{packet_type}", flush=True)
                            continue
                        proxy.forward(source, wire)
                        continue
                    if packet_type == REGISTER_CHUNKS_END:
                        print(f"connection {connection_count} END received, killed",
                              flush=True)
                        break
                    proxy.forward(source, wire)


if __name__ == "__main__":
    main()

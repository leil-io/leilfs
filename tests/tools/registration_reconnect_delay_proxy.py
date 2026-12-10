#!/usr/bin/env python3
"""Delay one chunkserver reconnect after promotion without restarting it.

Before the arm marker, connections are forwarded normally. After promotion,
the next accepted chunkserver connection is held before connecting to the
master. The chunkserver process and its scanned in-memory inventory stay live.
The shell releases the held connection with the release marker.
"""

import argparse
from pathlib import Path
import select
import socket
import time

from registration_reordering_proxy import receive_packet, signal


def forward(client, master, control):
    while True:
        readable, _, _ = select.select((client, master), (), (), 0.1)
        for source in readable:
            packet = receive_packet(source)
            if packet is None:
                return
            kind, _, wire = packet
            (master if source is client else client).sendall(wire)
            if source is client and kind == 1184:  # REGISTER_CHUNKS_END
                signal(str(control / "registered"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", type=int, required=True)
    parser.add_argument("--master-port", type=int, required=True)
    parser.add_argument("--control", type=Path, required=True)
    args = parser.parse_args()

    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((args.host, args.listen_port))
        listener.listen(4)
        signal(str(args.control / "ready"))
        while True:
            client, _ = listener.accept()
            with client:
                if (args.control / "armed").exists():
                    (args.control / "registered").unlink(missing_ok=True)
                    print("holding reconnect", time.monotonic(), flush=True)
                    signal(str(args.control / "reconnect-held"))
                    while not (args.control / "release").exists():
                        time.sleep(0.05)
                    print("releasing reconnect", time.monotonic(), flush=True)
                    signal(str(args.control / "reconnect-released"))

                try:
                    with socket.create_connection(
                        (args.host, args.master_port), timeout=5
                    ) as master:
                        master.settimeout(None)
                        forward(client, master, args.control)
                except (ConnectionError, TimeoutError):
                    # Promotion closes old-master sockets; the chunkserver retries.
                    continue


if __name__ == "__main__":
    main()

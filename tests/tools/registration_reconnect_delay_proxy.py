#!/usr/bin/env python3
"""Delay one chunkserver reconnect after promotion without restarting it.

Before the arm marker, connections are forwarded normally. After promotion,
the next accepted chunkserver connection is held before connecting to the
master. The chunkserver process and its scanned in-memory inventory stay live.
The shell releases the held connection with the release marker.
"""

import argparse
from pathlib import Path
import time

from registration_proxy import (
    SAU_CSTOMA_REGISTER_CHUNKS_END,
    connected_proxy,
    proxy_listener,
    signal,
)


def forward(proxy, control):
    for source, incoming in proxy.packets():
        if incoming is None:
            return
        kind, _, wire = incoming
        proxy.forward(source, wire)
        if source is proxy.client and kind == SAU_CSTOMA_REGISTER_CHUNKS_END:
            signal(str(control / "registered"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", type=int, required=True)
    parser.add_argument("--master-port", type=int, required=True)
    parser.add_argument("--control", type=Path, required=True)
    args = parser.parse_args()

    with proxy_listener(args.host, args.listen_port, args.control / "ready", backlog=4) as listener:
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
                    with connected_proxy(client, args.host, args.master_port, timeout=5) as proxy:
                        forward(proxy, args.control)
                except (ConnectionError, TimeoutError):
                    # Promotion closes old-master sockets; the chunkserver retries.
                    continue


if __name__ == "__main__":
    main()

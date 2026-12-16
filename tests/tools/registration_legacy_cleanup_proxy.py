#!/usr/bin/env python3
"""Delay a real legacy inventory, then observe deletion of its stale extra copy.

Host registration and keepalives pass unchanged. Inventory packets wait for the
reports-release marker; SPACE waits separately for finish-release, so cleanup
can be checked while the master still considers this inventory incomplete.
The proxy never fabricates chunk reports, mutation results, or deletion replies.
"""

import argparse
from pathlib import Path
import struct

from registration_proxy import (
    SAU_CSTOMA_REGISTER_HOST as REGISTER_HOST,
    SAU_CSTOMA_REGISTER_CHUNKS as REGISTER_CHUNKS,
    SAU_CSTOMA_REGISTER_SPACE as REGISTER_SPACE,
    SAU_CSTOMA_CHUNK_NEW as CHUNK_NEW,
    SAU_MATOCS_DELETE_CHUNK as DELETE_CHUNK,
    SAU_CSTOMA_DELETE_CHUNK as DELETE_STATUS,
    SAU_MATOCS_QUERY_CHUNKS as QUERY_CHUNKS,
    SET_VERSION_PACKET_TYPES as VERSION_COMMANDS,
    accept_proxy,
    chunk_reports,
    delete_record,
    proxy_listener,
    signal,
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", required=True, type=int)
    parser.add_argument("--master-port", required=True, type=int)
    parser.add_argument("--target-chunk", required=True, type=lambda value: int(value, 0))
    parser.add_argument("--expected-version", required=True, type=int)
    parser.add_argument("--prefix", required=True)
    args = parser.parse_args()
    prefix = args.prefix

    held_reports = []
    held_space = []
    reports_released = False
    space_released = False
    target_seen = False
    delete_count = 0

    with proxy_listener(args.host, args.listen_port, prefix + "-ready") as listener:

        with accept_proxy(listener, args.host, args.master_port) as proxy:
            chunkserver, master = proxy.client, proxy.master
            print("real legacy connection accepted", flush=True)
            for source, packet in proxy.packets(timeout=0.05, ticks=True):
                if source is None:
                    if not reports_released and Path(prefix + "-reports-release").exists():
                        if not target_seen:
                            raise RuntimeError("released inventory before the old target was observed")
                        for wire in held_reports:
                            master.sendall(wire)
                        held_reports.clear()
                        reports_released = True
                        signal(prefix + "-reports-forwarded")

                    if not space_released and Path(prefix + "-finish-release").exists():
                        if not reports_released or not held_space:
                            raise RuntimeError("released SPACE before the inventory was delivered")
                        for wire in held_space:
                            master.sendall(wire)
                        held_space.clear()
                        space_released = True
                        signal(prefix + "-space-forwarded")

                    continue

                if packet is None:
                    raise RuntimeError("registration connection closed before test cleanup")
                packet_type, payload, wire = packet

                if source is master:
                    if packet_type == QUERY_CHUNKS:
                        raise RuntimeError("master queried a legacy chunkserver")
                    if packet_type in VERSION_COMMANDS:
                        if struct.unpack_from("!Q", payload, 4)[0] == args.target_chunk:
                            raise RuntimeError("master changed the unreported replica's version")
                    if packet_type == DELETE_CHUNK:
                        chunk_id, part_type, version = delete_record(payload)
                        if chunk_id != args.target_chunk or part_type != 0 or version != 0:
                            raise RuntimeError("unexpected deletion instead of stale-copy cleanup")
                        delete_count += 1
                        Path(prefix + "-delete-count").write_text(str(delete_count) + "\n")
                        print(
                            f"delete invalid target {chunk_id:016X}, count={delete_count}",
                            flush=True,
                        )
                    proxy.forward(source, wire)
                    continue

                if packet_type == REGISTER_HOST:
                    version = struct.unpack_from("!I", payload, 14)[0]
                    if version != (4 << 16 | 1 << 8):
                        raise RuntimeError(f"expected real 4.1.0 peer, got {version:#x}")
                    signal(prefix + "-legacy-host")

                if packet_type in (REGISTER_CHUNKS, CHUNK_NEW) and not reports_released:
                    _, records = chunk_reports(packet_type, payload)
                    versions = [version & 0x7FFFFFFF for chunk_id, version, _ in records
                                if chunk_id == args.target_chunk]
                    if versions:
                        if any(version != args.expected_version for version in versions):
                            raise RuntimeError("legacy target did not retain its original version")
                        target_seen = True
                        print(
                            f"held target {args.target_chunk:016X}, version={versions[0]}",
                            flush=True,
                        )
                        signal(prefix + "-target-held")
                    held_reports.append(wire)
                    continue

                if packet_type == REGISTER_SPACE and not space_released:
                    held_space.append(wire)
                    signal(prefix + "-space-held")
                    continue

                if packet_type == DELETE_STATUS:
                    chunk_id, part_type, status = delete_record(payload, reply=True)
                    if chunk_id != args.target_chunk or part_type != 0 or status != 0:
                        raise RuntimeError("legacy chunkserver failed stale-copy deletion")
                    print(f"real deletion acknowledged for {chunk_id:016X}, status=0", flush=True)
                    proxy.forward(source, wire)
                    signal(prefix + "-delete-acknowledged")
                    continue

                proxy.forward(source, wire)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Delay a real legacy inventory, then observe deletion of its stale extra copy.

Host registration and keepalives pass unchanged. Inventory packets wait for the
reports-release marker; SPACE waits separately for finish-release, so cleanup
can be checked while the master still considers this inventory incomplete.
The proxy never fabricates chunk reports, mutation results, or deletion replies.
"""

import argparse
from pathlib import Path
import select
import socket
import struct

from registration_reordering_proxy import receive_packet, signal


REGISTER_HOST = 1100
REGISTER_CHUNKS = 1101
REGISTER_SPACE = 1102
CHUNK_NEW = 1107
DELETE_CHUNK = 1120
DELETE_STATUS = 1121
QUERY_CHUNKS = 1180
VERSION_COMMANDS = (1140, 1142)


def target_versions(packet_type, payload, target):
    version, count = struct.unpack_from("!II", payload)
    sizes = {0: 13, 1: 12, 2: 14} if packet_type == REGISTER_CHUNKS else {0: 13, 1: 14}
    size = sizes.get(version)
    if size is None or len(payload) != 8 + count * size:
        raise RuntimeError("invalid inventory packet")
    versions = []
    for offset in range(8, len(payload), size):
        chunk_id, reported_version = struct.unpack_from("!QI", payload, offset)
        if chunk_id == target:
            versions.append(reported_version & 0x7FFFFFFF)
    return versions


def decode_delete(payload, reply=False):
    version, chunk_id = struct.unpack_from("!IQ", payload)
    if version not in (0, 1):
        raise RuntimeError("unexpected delete packet version")
    type_size = 1 if version == 0 else 2
    if len(payload) != 12 + type_size + (1 if reply else 4):
        raise RuntimeError("invalid delete packet size")
    part_type = struct.unpack_from("!B" if version == 0 else "!H", payload, 12)[0]
    value = payload[-1] if reply else struct.unpack_from("!I", payload, 12 + type_size)[0]
    return chunk_id, part_type, value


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

    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((args.host, args.listen_port))
        listener.listen(1)
        signal(prefix + "-ready")
        chunkserver, _ = listener.accept()

        with chunkserver, socket.create_connection((args.host, args.master_port)) as master:
            print("real legacy connection accepted", flush=True)
            while True:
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

                readable, _, _ = select.select((chunkserver, master), (), (), 0.05)
                for source in readable:
                    packet = receive_packet(source)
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
                            chunk_id, part_type, version = decode_delete(payload)
                            if chunk_id != args.target_chunk or part_type != 0 or version != 0:
                                raise RuntimeError("unexpected deletion instead of stale-copy cleanup")
                            delete_count += 1
                            Path(prefix + "-delete-count").write_text(str(delete_count) + "\n")
                            print(
                                f"delete invalid target {chunk_id:016X}, count={delete_count}",
                                flush=True,
                            )
                        chunkserver.sendall(wire)
                        continue

                    if packet_type == REGISTER_HOST:
                        version = struct.unpack_from("!I", payload, 14)[0]
                        if version != (4 << 16 | 1 << 8):
                            raise RuntimeError(f"expected real 4.1.0 peer, got {version:#x}")
                        signal(prefix + "-legacy-host")

                    if packet_type in (REGISTER_CHUNKS, CHUNK_NEW) and not reports_released:
                        versions = target_versions(packet_type, payload, args.target_chunk)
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
                        chunk_id, part_type, status = decode_delete(payload, reply=True)
                        if chunk_id != args.target_chunk or part_type != 0 or status != 0:
                            raise RuntimeError("legacy chunkserver failed stale-copy deletion")
                        print(f"real deletion acknowledged for {chunk_id:016X}, status=0", flush=True)
                        master.sendall(wire)
                        signal(prefix + "-delete-acknowledged")
                        continue

                    master.sendall(wire)


if __name__ == "__main__":
    main()

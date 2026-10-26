#!/usr/bin/env python3
"""Keep pull registration open while forwarding queries and disk-loss reports.

This test-only TCP proxy withholds credits, not inventory packets: each credit
permits one registration bulk. Forward one credit by default, then hold the rest
until the shell test releases them. Other traffic stays live, so successful
reads and loss notifications must work without a completed inventory.

Marker files synchronize the shell test: ready means listening, held means
credits were withheld, and end means registration completion was observed.
The shell creates release to resume registration. Optional query/lost markers
record proxy events; tests also check master-visible results separately.

Optional faults drop query replies to detect false-positive query tests, or
inject EC damage before inventory to verify that later registration preserves it.
"""

import argparse
from pathlib import Path
import struct

from registration_proxy import (
    SAU_MATOCS_REGISTER_CHUNKS_START,
    SAU_MATOCS_REGISTER_CHUNKS_CREDIT,
    SAU_CSTOMA_REGISTER_CHUNKS_END,
    SAU_CSTOMA_QUERY_CHUNKS,
    SAU_CSTOMA_REGISTER_CHUNKS,
    SAU_CSTOMA_CHUNK_DAMAGED,
    SAU_CSTOMA_CHUNK_LOST,
    accept_proxy,
    chunk_reports,
    build_packet,
    proxy_listener,
    signal,
)


def credit_packet(count):
    # Protocol version 0 followed by the number of bulk credits.
    payload = struct.pack("!II", 0, count)
    return build_packet(SAU_MATOCS_REGISTER_CHUNKS_CREDIT, payload)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True)
    parser.add_argument("--listen-port", required=True, type=int)
    parser.add_argument("--master-port", required=True, type=int)
    parser.add_argument("--initial-credits", type=int, default=1)
    for marker in ("ready", "held", "release", "end"):
        parser.add_argument(f"--{marker}-marker", required=True)
    parser.add_argument("--query-marker")
    parser.add_argument("--lost-marker")
    parser.add_argument("--drop-query-responses", action="store_true")
    parser.add_argument("--dropped-query-marker")
    parser.add_argument("--damage-first-bulk", action="store_true")
    args = parser.parse_args()
    if args.initial_credits < 0:
        parser.error("--initial-credits must be nonnegative")

    with proxy_listener(args.host, args.listen_port, args.ready_marker) as listener:
        with accept_proxy(listener, args.host, args.master_port) as proxy:
            chunkserver, master = proxy.client, proxy.master
            # Forward only the initial allowance; retain excess credits for release.
            credits_left = args.initial_credits
            held_credits = 0
            released = False
            damage_injected = False
            for source, packet in proxy.packets(timeout=0.1, ticks=True):
                if source is None:
                    # Return withheld credits once, then stop intercepting new credits.
                    if not released and Path(args.release_marker).exists():
                        if held_credits:
                            chunkserver.sendall(credit_packet(held_credits))
                        released = True
                        print("released registration credits", flush=True)

                    continue

                if packet is None:
                    return
                packet_type, payload, wire = packet
                if source is master:
                    if packet_type == SAU_MATOCS_REGISTER_CHUNKS_START:
                        # Credits embedded in START would bypass our allowance.
                        if len(payload) != 12 or struct.unpack("!I", payload[8:])[0] != 0:
                            raise RuntimeError("credit gate requires a paced zero-credit START")
                    if packet_type == SAU_MATOCS_REGISTER_CHUNKS_CREDIT and not released:
                        if len(payload) != 8 or struct.unpack("!I", payload[:4])[0] != 0:
                            raise RuntimeError("invalid registration credit packet")
                        count = struct.unpack("!I", payload[4:])[0]
                        # Split grants that exceed the remaining allowance.
                        allowed = min(count, credits_left)
                        if allowed:
                            chunkserver.sendall(credit_packet(allowed))
                            credits_left -= allowed
                        held_credits += count - allowed
                        if held_credits:
                            signal(args.held_marker)
                        continue
                    proxy.forward(source, wire)
                    continue

                if (
                    packet_type == SAU_CSTOMA_REGISTER_CHUNKS
                    and args.damage_first_bulk
                    and not damage_injected
                ):
                    # Require one version-2 record so injection uses the exact
                    # chunk ID and EC part type, without corrupting disk data.
                    version, records = chunk_reports(packet_type, payload)
                    if version != 2 or len(records) != 1:
                        raise RuntimeError("damage injection requires a single EC-format record")
                    chunk_id, _, part_type = records[0]
                    if part_type == 0:
                        raise RuntimeError("damage injection requires a nonstandard part")
                    # The master must see damage before the inventory record
                    # forwarded below; that record must not restore the part.
                    damage = struct.pack("!IIQH", 1, 1, chunk_id, part_type)
                    master.sendall(build_packet(SAU_CSTOMA_CHUNK_DAMAGED, damage))
                    damage_injected = True
                if packet_type == SAU_CSTOMA_QUERY_CHUNKS:
                    # Fault injection verifies the query test cannot pass via timeout recovery.
                    if args.drop_query_responses:
                        if args.dropped_query_marker:
                            signal(args.dropped_query_marker)
                        continue
                    if args.query_marker:
                        signal(args.query_marker)
                if packet_type == SAU_CSTOMA_REGISTER_CHUNKS_END:
                    if not released:
                        # Fail if the test's incomplete-inventory premise breaks.
                        raise RuntimeError(
                            "inventory completed while registration credits were held"
                        )
                    signal(args.end_marker)
                proxy.forward(source, wire)
                if packet_type == SAU_CSTOMA_CHUNK_LOST and args.lost_marker:
                    signal(args.lost_marker)


if __name__ == "__main__":
    main()

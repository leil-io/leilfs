"""Shared wire transport and record layouts for registration test proxies.

Policies stay in the individual proxies: they decide which bytes to forward,
hold or replace. A stream yields (socket, packet), including (socket, None)
on EOF. With ticks enabled it also yields (None, None) before each poll, so
marker-driven releases still run when both connections are idle.
"""

from contextlib import contextmanager
import select
import socket
import struct
from typing import NamedTuple, Optional


CSTOMA_SPACE = 101
CLTOMA_CHUNKSTEST_INFO = 514
MATOCL_CHUNKSTEST_INFO = 515
SAU_CSTOMA_REGISTER_HOST = 1100
SAU_CSTOMA_REGISTER_CHUNKS = 1101
SAU_CSTOMA_REGISTER_SPACE = 1102
SAU_CSTOMA_CHUNK_DAMAGED = 1104
SAU_CSTOMA_CHUNK_LOST = 1105
SAU_CSTOMA_CHUNK_NEW = 1107
SAU_MATOCS_DELETE_CHUNK = 1120
SAU_CSTOMA_DELETE_CHUNK = 1121
SAU_MATOCS_SET_VERSION = 1140
SAU_CSTOMA_SET_VERSION = 1141
SAU_MATOCS_SET_VERSION_AND_LOCK = 1142
SAU_MATOCS_REPLICATE_CHUNK = 1150
SAU_MATOCS_REGISTER_HOST = 1175
SAU_MATOCS_QUERY_CHUNKS = 1180
SAU_CSTOMA_QUERY_CHUNKS = 1181
SAU_MATOCS_REGISTER_CHUNKS_START = 1182
SAU_MATOCS_REGISTER_CHUNKS_CREDIT = 1183
SAU_CSTOMA_REGISTER_CHUNKS_END = 1184
SAU_CLTOMA_FUSE_WRITE_CHUNK = 1434
SAU_MATOCL_FUSE_WRITE_CHUNK = 1435
SAU_MATOCL_FUSE_TRUNCATE = 1465
SAU_CLTOMA_FUSE_TRUNCATE_END = 1497
SAU_MATOCL_FUSE_TRUNCATE_END = 1498
TO_DELETE = 0x80000000
SET_VERSION_PACKET_TYPES = (SAU_MATOCS_SET_VERSION, SAU_MATOCS_SET_VERSION_AND_LOCK)


def build_packet(kind, payload):
    return struct.pack("!II", kind, len(payload)) + payload


def receive_exact(connection, size):
    data = bytearray()
    while len(data) < size:
        chunk = connection.recv(size - len(data))
        if not chunk:
            return None
        data.extend(chunk)
    return bytes(data)


def receive_packet(connection):
    header = receive_exact(connection, 8)
    if header is None:
        return None
    kind, length = struct.unpack("!II", header)
    payload = receive_exact(connection, length)
    if payload is None:
        return None
    return kind, payload, header + payload


def signal(path):
    with open(path, "w", encoding="utf-8") as marker:
        marker.write("ready\n")


@contextmanager
def proxy_listener(host, port, ready=None, backlog=1):
    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((host, port))
        listener.listen(backlog)
        if ready is not None:
            signal(ready)
        yield listener


@contextmanager
def connected_proxy(client, host, port, timeout=None):
    # Own the accepted socket even if connecting to the upstream fails.
    with client, socket.create_connection((host, port), timeout=timeout) as master:
        master.settimeout(None)
        yield PacketProxy(client, master)


@contextmanager
def accept_proxy(listener, host, port):
    client, _ = listener.accept()
    with connected_proxy(client, host, port) as proxy:
        yield proxy


class PacketProxy:
    def __init__(self, client, master):
        self.client = client
        self.master = master

    def packets(self, timeout=0.1, ticks=False):
        while True:
            if ticks:
                yield None, None
            readable, _, _ = select.select((self.client, self.master), (), (), timeout)
            for source in readable:
                incoming = receive_packet(source)
                yield source, incoming
                if incoming is None:
                    return

    def forward(self, source, wire):
        if source is not self.client and source is not self.master:
            raise ValueError("packet source is not a proxy endpoint")
        destination = self.master if source is self.client else self.client
        destination.sendall(wire)


def chunk_reports(kind, payload):
    """Return packet version and (id, version/flags, raw part type) records.

    REGISTER_CHUNKS version 1 has no part field; its records are standard
    copies. Legacy 8-bit part types are preserved rather than translated.
    """
    if kind not in (SAU_CSTOMA_REGISTER_CHUNKS, SAU_CSTOMA_CHUNK_NEW):
        raise ValueError("not a chunk-report packet")
    if len(payload) < 8:
        raise RuntimeError("short chunk-report packet")
    version, count = struct.unpack_from("!II", payload)
    layouts = ({0: "!QIB", 1: "!QI", 2: "!QIH"}
               if kind == SAU_CSTOMA_REGISTER_CHUNKS else {0: "!QIB", 1: "!QIH"})
    layout = layouts.get(version)
    if layout is None or len(payload) != 8 + count * struct.calcsize(layout):
        raise RuntimeError("invalid chunk-report version or size")
    records = [tuple(record) if len(record) == 3 else (*record, 0)
               for record in struct.iter_unpack(layout, payload[8:])]
    return version, records


def registration_contains_chunk(payload, chunk_id):
    if len(payload) < 8:
        return False
    _, records = chunk_reports(SAU_CSTOMA_REGISTER_CHUNKS, payload)
    return any(record[0] == chunk_id for record in records)


def set_version_targets_chunk(payload, chunk_id):
    return len(payload) >= 12 and struct.unpack_from("!Q", payload, 4)[0] == chunk_id


def version_command(kind, payload):
    protocol, chunk_id, part_type, old, new = struct.unpack("!IQHII", payload)
    expected = 1 if kind == SAU_MATOCS_SET_VERSION else 0
    if kind not in SET_VERSION_PACKET_TYPES or protocol != expected:
        raise RuntimeError("unexpected version-command protocol")
    return chunk_id, part_type, old, new


def version_status(payload):
    protocol, chunk_id, part_type, status = struct.unpack("!IQHB", payload)
    if protocol != 1:
        raise RuntimeError("unexpected version-status protocol")
    return chunk_id, part_type, status


def delete_record(payload, reply=False):
    version, chunk_id = struct.unpack_from("!IQ", payload)
    if version not in (0, 1):
        raise RuntimeError("unexpected delete packet version")
    type_size = 1 if version == 0 else 2
    if len(payload) != 12 + type_size + (1 if reply else 4):
        raise RuntimeError("invalid delete packet size")
    part_type = struct.unpack_from("!B" if version == 0 else "!H", payload, 12)[0]
    value = payload[-1] if reply else struct.unpack_from("!I", payload, 12 + type_size)[0]
    return chunk_id, part_type, value


class QueryReply(NamedTuple):
    protocol: int
    generation: int
    ids: tuple
    found: list
    busy: list
    ready: Optional[int]  # None for version 0, otherwise the original readiness byte.


def query_reply(payload):
    """Validate both query reply formats, including busy parts and readiness."""
    if len(payload) < 24:
        raise RuntimeError("short query reply")
    protocol, generation, count = struct.unpack_from("!IQI", payload)
    offset = 16 + count * 8
    if protocol not in (0, 1) or offset + 4 > len(payload):
        raise RuntimeError("invalid query reply header")
    found_count = struct.unpack_from("!I", payload, offset)[0]
    found_end = offset + 4 + found_count * 14
    if found_end + 4 > len(payload):
        raise RuntimeError("short found-parts vector")
    busy_count = struct.unpack_from("!I", payload, found_end)[0]
    expected_size = found_end + 4 + busy_count * 10 + (1 if protocol == 1 else 0)
    if len(payload) != expected_size:
        raise RuntimeError("invalid query reply size")
    ids = struct.unpack(f"!{count}Q", payload[16:offset])
    found = list(struct.iter_unpack("!QIH", payload[offset + 4:found_end]))
    busy = list(struct.iter_unpack("!QH", payload[found_end + 4:expected_size - protocol]))
    return QueryReply(protocol, generation, ids, found, busy, payload[-1] if protocol else None)


def maintenance_loop_end(host, port):
    with socket.create_connection((host, port), timeout=5) as connection:
        connection.sendall(build_packet(CLTOMA_CHUNKSTEST_INFO, b""))
        reply = receive_packet(connection)
        if reply is None or reply[0] != MATOCL_CHUNKSTEST_INFO or len(reply[1]) != 52:
            raise RuntimeError("invalid chunk-maintenance statistics reply")
        return struct.unpack_from("!II", reply[1])[1]

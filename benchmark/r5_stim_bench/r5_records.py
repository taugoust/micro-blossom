#!/usr/bin/env python3
"""QShell records of the circuit-level d9 R5 service: request builder and response parser.

Mirrors the layout of research session lib circuit_model.py (build_request, parse_response),
with the constants taken from the contract headers of the d9 offloading service:
  MICROBLOSSOM_REQUEST_PACKET_BYTES 808 = 48 B QShell header + 40 B payload + 2 x 360 defect slots
  MICROBLOSSOM_RESPONSE_PACKET_BYTES 3566 = 92 B header + 2 x 1737 edge slots
  QSHELL_MAGIC 0x32485351, class syndrome 1 / correction 2, schema 0x00020003 / 0x00020004
A request holds up to MICROBLOSSOM_MAX_DEFECTS = 360 defects; the defect count is in the payload.

The route fields are the ones the session's golden records carry (context, round, source,
destination, capability, version all 1, sequence 0).
"""
import struct

GRAPH_SHA256 = "9582b1c0539c72a7ea76e1a7ca7290df36ff89f8e84f53f65f77d86899bba41a"
MAX_DEFECTS = 360
MAX_EDGES = 1737
REQUEST_BYTES = 808
RESPONSE_BYTES = 3566
HEADER_BYTES = 48
REQUEST_MAGIC = 0x314A424D  # payload magic "MBJ1"
RESULT_MAGIC = 0x3152424D   # "MBR1"
QSHELL_MAGIC = 0x32485351
QSHELL_ABI_VERSION = 2
CLASS_SYNDROME, CLASS_CORRECTION = 1, 2
SCHEMA_REQUEST, SCHEMA_RESULT = 0x00020003, 0x00020004
SERVICE_VERSION = 1
STATUS_ACCELERATOR_INCOMPLETE = 4  # MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE (service.h)
INCOMPLETE_CRC = 0xFFFFFFFF      # expected.bin marker for a shot the service answers with status 4
ROUTE = 1  # context, round, source, destination, capability, version
END_OF_ROUND = 1
ROUND_OFFSET = 20
SEQUENCE_OFFSET = 44


def build_request(defects, round_id=1):
    """The 808-byte request record for a sorted or unsorted list of non-virtual vertex indices."""
    if len(defects) > MAX_DEFECTS:
        raise ValueError(f"{len(defects)} defects exceed the request capacity {MAX_DEFECTS}")
    header = bytearray(HEADER_BYTES)
    header[0:4] = QSHELL_MAGIC.to_bytes(4, "little")
    header[4] = QSHELL_ABI_VERSION
    header[5] = CLASS_SYNDROME
    header[6:8] = END_OF_ROUND.to_bytes(2, "little")
    header[8:10] = HEADER_BYTES.to_bytes(2, "little")
    payload_len = 40 + 2 * MAX_DEFECTS
    header[12:16] = payload_len.to_bytes(4, "little")
    header[16:20] = ROUTE.to_bytes(4, "little")                  # context
    header[20:24] = round_id.to_bytes(4, "little")               # round
    header[24:28] = SCHEMA_REQUEST.to_bytes(4, "little")
    header[28:32] = ROUTE.to_bytes(4, "little")                  # source
    header[32:36] = ROUTE.to_bytes(4, "little")                  # destination
    header[36:40] = ROUTE.to_bytes(4, "little")                  # capability
    header[40:44] = ROUTE.to_bytes(4, "little")                  # version
    payload = bytearray(payload_len)
    payload[0:4] = REQUEST_MAGIC.to_bytes(4, "little")
    payload[4:6] = SERVICE_VERSION.to_bytes(2, "little")
    payload[6:8] = len(defects).to_bytes(2, "little")
    payload[8:40] = bytes.fromhex(GRAPH_SHA256)
    for i, d in enumerate(defects):
        payload[40 + 2 * i:42 + 2 * i] = int(d).to_bytes(2, "little")
    packet = bytes(header) + bytes(payload)
    assert len(packet) == REQUEST_BYTES
    return packet


def parse_response(packet):
    """Fields of a 3566-byte correction record: magic/class/schema, status, graph identity,
    operations (bytes 90-91) and the edge list. Raises ValueError on a malformed record."""
    if len(packet) != RESPONSE_BYTES:
        raise ValueError(f"response is {len(packet)} bytes, expected {RESPONSE_BYTES}")

    def u16(o):
        return int.from_bytes(packet[o:o + 2], "little")

    def u32(o):
        return int.from_bytes(packet[o:o + 4], "little")

    count = u16(88)
    if count > MAX_EDGES:
        raise ValueError("edge count above capacity")
    return {
        "magic_ok": u32(48) == RESULT_MAGIC,
        "class": packet[5],
        "schema": u32(24),
        "status": u16(54),
        "graph_sha256": packet[56:88].hex(),
        "operations": u16(90),
        "edges": [u16(92 + 2 * i) for i in range(count)],
        "padding_zero": all(b == 0 for b in packet[92 + 2 * count:]),
    }


def correction_payload(edges):
    """Canonical bytes of a correction: u16 edge count, then u16 edge indices (little-endian)."""
    return struct.pack(f"<H{len(edges)}H", len(edges), *edges)

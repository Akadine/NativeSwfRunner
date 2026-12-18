"""Add stack-balanced AVM1 ActionTrace markers to disposable SWF copies."""

from __future__ import annotations

import argparse
import hashlib
import json
import lzma
import pathlib
import re
import struct
import sys
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from swf_builder import addActionTrace


def swf_body(data: bytes) -> tuple[bytes, bytes, int]:
    """Return normalized header, uncompressed body, and SWF version."""
    if len(data) < 8:
        raise ValueError("SWF header is truncated")
    signature, version = data[:3], data[3]
    declared_length = int.from_bytes(data[4:8], "little")
    if declared_length < 8:
        raise ValueError("SWF declares a file shorter than its header")
    if signature == b"FWS":
        body = data[8:]
    elif signature == b"CWS":
        body = zlib.decompress(data[8:])
    elif signature == b"ZWS":
        if len(data) < 17:
            raise ValueError("ZWS header is truncated")
        compressed_length = int.from_bytes(data[8:12], "little")
        properties = data[12:17]
        compressed = data[17:]
        if compressed_length != len(compressed):
            raise ValueError("ZWS compressed length does not match its payload")
        packed = properties[0]
        lc = packed % 9
        remainder = packed // 9
        lp = remainder % 5
        pb = remainder // 5
        if pb > 4:
            raise ValueError("ZWS LZMA properties are invalid")
        dictionary_size = int.from_bytes(properties[1:5], "little")
        filters = [{"id": lzma.FILTER_LZMA1, "dict_size": dictionary_size,
                    "lc": lc, "lp": lp, "pb": pb}]
        body = lzma.decompress(compressed, format=lzma.FORMAT_RAW, filters=filters)
    else:
        raise ValueError(f"unknown SWF signature {signature!r}")
    return b"FWS" + bytes((version,)), body, version


def swf_frame_header_end(body: bytes) -> int:
    """Locate the first SWF tag after RECT, frame rate, and frame count."""
    if not body:
        raise ValueError("SWF body is empty")
    nbits = body[0] >> 3
    rect_bytes = (5 + 4 * nbits + 7) // 8
    offset = rect_bytes + 4
    if offset > len(body):
        raise ValueError("SWF stage/frame header is truncated")
    return offset


def marker_action(label: str) -> bytes:
    """Encode ActionPush(string) + ActionTrace with a balanced stack effect."""
    return addActionTrace(label)


def encode_tag(code: int, payload: bytes) -> bytes:
    """Encode one SWF tag with a short or long payload length."""
    if len(payload) < 63:
        return struct.pack("<H", (code << 6) | len(payload)) + payload
    return struct.pack("<HI", (code << 6) | 63, len(payload)) + payload


def parse_tag(data: bytes, offset: int) -> tuple[int, bytes, int]:
    if offset + 2 > len(data):
        raise ValueError("truncated SWF tag header")
    header = int.from_bytes(data[offset:offset + 2], "little")
    code, length = header >> 6, header & 0x3F
    offset += 2
    if length == 63:
        if offset + 4 > len(data):
            raise ValueError("truncated long SWF tag length")
        length = int.from_bytes(data[offset:offset + 4], "little")
        offset += 4
    end = offset + length
    if end > len(data):
        raise ValueError(f"SWF tag {code} extends past its containing timeline")
    return code, data[offset:end], end


def selected_point(points: set[str] | None, scope: str, frame: int, script: int,
                   all_actions: bool) -> bool:
    if all_actions:
        return True
    if not points:
        return False
    candidates = {
        f"{scope}:{frame}",
        f"{scope}:{frame}:{script}",
    }
    return bool(candidates & points)


def instrument_tag_stream(data: bytes, version: int, scope: str, markers: list[str],
                          points: set[str] | None, all_actions: bool,
                          depth: int = 0) -> bytes:
    if depth > 64:
        raise ValueError("nested DefineSprite depth exceeds 64")
    output = bytearray()
    offset = 0
    frame = 1
    script_number = 0
    while offset < len(data):
        code, payload, end = parse_tag(data, offset)
        offset = end
        if code == 12:  # DoAction
            script_number += 1
            if version >= 4 and selected_point(points, scope, frame, script_number, all_actions):
                label = f"NSRDBG:{scope}:frame{frame}:action{script_number}:entry"
                insertion = marker_action(label)
                payload = insertion + payload
                markers.append(label)
        elif code == 39 and len(payload) >= 4:  # DefineSprite: id, frame count, nested tags
            sprite_id = int.from_bytes(payload[:2], "little")
            nested_scope = f"{scope}/sprite:{sprite_id}"
            nested = instrument_tag_stream(payload[4:], version, nested_scope, markers,
                                           points, all_actions, depth + 1)
            payload = payload[:4] + nested
        output.extend(encode_tag(code, payload))
        if code == 1:  # ShowFrame
            frame += 1
            script_number = 0
        if code == 0:  # End
            output.extend(data[offset:])
            break
    return bytes(output)


def instrument_swf_bytes(data: bytes, points: set[str] | None = None,
                         all_actions: bool = False) -> tuple[bytes, list[str]]:
    """Instrument selected DoAction blocks and return (SWF, marker labels)."""
    header, body, version = swf_body(data)
    if version < 4:
        return data, []
    tag_start = swf_frame_header_end(body)
    markers: list[str] = []
    tags = instrument_tag_stream(body[tag_start:], version, "root", markers,
                                 points, all_actions)
    instrumented_body = body[:tag_start] + tags
    uncompressed_length = 8 + len(instrumented_body)
    if uncompressed_length > 0xFFFFFFFF:
        raise ValueError("instrumented SWF exceeds the format's 32-bit file-size field")
    raw = header + struct.pack("<I", uncompressed_length) + instrumented_body
    if data[:3] == b"CWS":
        return b"CWS" + raw[3:8] + zlib.compress(instrumented_body), markers
    if data[:3] == b"ZWS":
        properties = data[12:17]
        packed = properties[0]
        remainder = packed // 9
        filters = [{"id": lzma.FILTER_LZMA1,
                    "dict_size": int.from_bytes(properties[1:5], "little"),
                    "lc": packed % 9, "lp": remainder % 5, "pb": remainder // 5}]
        compressed = lzma.compress(instrumented_body, format=lzma.FORMAT_RAW,
                                   filters=filters)
        return (b"ZWS" + raw[3:8] + struct.pack("<I", len(compressed)) +
                properties + compressed), markers
    return raw, markers


def parse_point(value: str) -> str:
    parts = value.split(":")
    if any(not part for part in parts):
        raise argparse.ArgumentTypeError(
            "point must be root:FRAME[:SCRIPT] or root/sprite:ID:FRAME[:SCRIPT]"
        )
    if parts[0] == "root" and len(parts) in (2, 3):
        pass
    elif parts[0] == "root/sprite" and len(parts) in (3, 4):
        if not parts[1].isdigit():
            raise argparse.ArgumentTypeError("sprite point requires a numeric character ID")
    else:
        raise argparse.ArgumentTypeError("point scope must start with root or root/sprite:ID")
    return value


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("swf", type=pathlib.Path)
    parser.add_argument("--point", action="append", default=[], type=parse_point,
                        help="root:FRAME[:SCRIPT] or root/sprite:ID:FRAME[:SCRIPT]")
    parser.add_argument("--all", action="store_true", help="instrument each DoAction block")
    parser.add_argument("--list", action="store_true", help="list available DoAction points")
    parser.add_argument("--output", type=pathlib.Path)
    args = parser.parse_args()
    try:
        source = args.swf.read_bytes()
        if args.list:
            _movie, markers = instrument_swf_bytes(source, all_actions=True)
            print("\n".join(markers))
            return 0
        points = set(args.point)
        if not args.all and not points:
            parser.error("choose --all or at least one --point")
        instrumented, markers = instrument_swf_bytes(source, points, args.all)
        destination = args.output or args.swf.with_name(args.swf.stem + ".adobe-debug.swf")
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(instrumented)
        source_hash = hashlib.sha256(source).hexdigest()
        output_hash = hashlib.sha256(instrumented).hexdigest()
        metadata = {
            "source": str(args.swf.resolve()),
            "source_sha256": source_hash,
            "instrumented": str(destination.resolve()),
            "instrumented_sha256": output_hash,
            "markers": markers,
        }
        metadata_path = destination.with_suffix(destination.suffix + ".instrumentation.json")
        metadata_path.write_text(json.dumps(metadata, indent=2) + "\n")
        print(f"instrumented={destination}")
        print(f"markers={len(markers)}")
        print(f"manifest={metadata_path}")
        return 0
    except (OSError, ValueError, zlib.error) as error:
        print(f"instrumentation failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

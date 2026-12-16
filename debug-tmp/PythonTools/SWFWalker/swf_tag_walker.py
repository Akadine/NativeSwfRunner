#!/usr/bin/env python3
"""Print a recursive, byte-complete tag listing for an FWS, CWS, or ZWS movie."""
from __future__ import annotations
import argparse
import hashlib
import lzma
import struct
import sys
import zlib
from pathlib import Path

TAG_NAMES = {
    0: "End", 1: "ShowFrame", 2: "DefineShape", 3: "FreeCharacter",
    4: "PlaceObject", 5: "RemoveObject", 6: "DefineBits", 7: "DefineButton",
    8: "JPEGTables", 9: "SetBackgroundColor", 10: "DefineFont", 11: "DefineText",
    12: "DoAction", 13: "DefineFontInfo", 14: "DefineSound", 15: "StartSound",
    16: "DefineButtonSound", 17: "SoundStreamHead", 18: "SoundStreamBlock",
    19: "DefineBitsLossless", 20: "DefineBitsJPEG2", 21: "DefineShape2",
    22: "DefineButtonCxform", 23: "Protect", 24: "PathsArePostscript", 25: "Reserved",
    26: "PlaceObject2", 28: "RemoveObject2", 32: "DefineShape3", 33: "DefineText2",
    34: "DefineButton2", 35: "DefineBitsJPEG3", 36: "DefineBitsLossless2",
    37: "DefineEditText", 39: "DefineSprite", 41: "ProductInfo", 43: "FrameLabel",
    45: "SoundStreamHead2", 46: "DefineMorphShape", 48: "DefineFont2",
    56: "ExportAssets", 57: "ImportAssets", 58: "EnableDebugger", 59: "DoInitAction",
    60: "DefineVideoStream", 61: "VideoFrame", 62: "DefineFontInfo2", 63: "DebugID",
    64: "EnableDebugger2", 65: "ScriptLimits", 66: "SetTabIndex", 69: "FileAttributes",
    70: "PlaceObject3", 71: "ImportAssets2", 73: "DefineFontAlignZones", 74: "CSMTextSettings",
    75: "DefineFont3", 76: "SymbolClass", 77: "Metadata", 78: "DefineScalingGrid",
    82: "DoABC", 83: "DefineShape4", 84: "DefineMorphShape2", 86: "DefineSceneAndFrameLabelData",
    87: "DefineBinaryData", 88: "DefineFontName", 89: "StartSound2", 90: "DefineBitsJPEG4",
    91: "DefineFont4", 93: "EnableTelemetry",
}

class WalkError(Exception):
    """Malformed or truncated SWF structure."""


def need(data: bytes, pos: int, count: int, context: str) -> None:
    if pos < 0 or count < 0 or pos > len(data) or count > len(data) - pos:
        raise WalkError(f"{context}: need {count} bytes at offset 0x{pos:x}, "
                        f"only {max(0, len(data) - pos)} remain")


def read_rect(data: bytes, pos: int) -> tuple[tuple[int, int, int, int], int]:
    need(data, pos, 1, "header RECT")
    nbits = data[pos] >> 3
    if not 1 <= nbits <= 31:
        raise WalkError(f"invalid RECT coordinate width {nbits}")
    bit_pos = pos * 8 + 5

    def signed_bits(width: int) -> int:
        nonlocal bit_pos
        value = 0
        for _ in range(width):
            byte_pos, in_byte = divmod(bit_pos, 8)
            need(data, byte_pos, 1, "header RECT")
            value = (value << 1) | ((data[byte_pos] >> (7 - in_byte)) & 1)
            bit_pos += 1
        return value - (1 << width) if value & (1 << (width - 1)) else value

    coords = tuple(signed_bits(nbits) for _ in range(4))
    return coords, (bit_pos + 7) // 8


def expand_swf(raw: bytes) -> tuple[bytes, str, int]:
    if len(raw) < 8 or raw[1:3] != b"WS":
        raise WalkError("not a valid SWF header")
    signature, version = raw[:3], raw[3]
    declared_size = struct.unpack_from("<I", raw, 4)[0]
    if declared_size < 8:
        raise WalkError(f"invalid declared file size {declared_size}")
    expected = declared_size - 8
    if signature == b"FWS":
        body, compression = raw[8:], "none"
    elif signature == b"CWS":
        try:
            body = zlib.decompress(raw[8:])
        except zlib.error as exc:
            raise WalkError(f"CWS zlib decompression failed: {exc}") from exc
        compression = "zlib"
    elif signature == b"ZWS":
        if version < 13:
            raise WalkError(f"ZWS compression is unexpected for SWF version {version}")
        need(raw, 8, 9, "ZWS header")
        compressed_len = struct.unpack_from("<I", raw, 8)[0]
        props, compressed = raw[12:17], raw[17:]
        if compressed_len and compressed_len != len(compressed):
            raise WalkError(f"ZWS compressed length says {compressed_len}; found {len(compressed)}")
        prop = props[0]
        if prop >= 225:
            raise WalkError(f"invalid ZWS LZMA properties byte {prop}")
        lc, rem = prop % 9, prop // 9
        lp, pb = rem % 5, rem // 5
        dictionary = struct.unpack_from("<I", props, 1)[0]
        try:
            body = lzma.decompress(compressed, format=lzma.FORMAT_RAW, filters=[
                {"id": lzma.FILTER_LZMA1, "dict_size": dictionary, "lc": lc, "lp": lp, "pb": pb}])
        except lzma.LZMAError as exc:
            raise WalkError(f"ZWS LZMA decompression failed: {exc}") from exc
        compression = "lzma"
    else:
        raise WalkError(f"unsupported SWF signature {signature!r}")
    if len(body) != expected:
        raise WalkError(f"expanded body size is {len(body)}, expected {expected}")
    return body, compression, version


def print_payload(payload: bytes, indent: str) -> None:
    for offset in range(0, len(payload), 32):
        print(f"{indent}payload+{offset:08x}: {payload[offset:offset + 32].hex(' ')}")


def walk_tags(body: bytes, start: int, end: int, scope: str, indent: str = "") -> tuple[int, int]:
    pos = start
    tag_count = frame_count = 0
    saw_end = False
    while pos < end:
        tag_start = pos
        if end - pos < 2:
            print(f"{indent}TRUNCATED tag header at body+0x{pos:08x}")
            break
        header = struct.unpack_from("<H", body, pos)[0]
        pos += 2
        code, length = header >> 6, header & 0x3f
        if length == 0x3f:
            if end - pos < 4:
                print(f"{indent}TRUNCATED long tag length at body+0x{pos:08x}")
                break
            length = struct.unpack_from("<I", body, pos)[0]
            pos += 4
        payload_start, payload_end = pos, pos + length
        if payload_end > end:
            print(f"{indent}TRUNCATED tag at body+0x{tag_start:08x}: length={length}, "
                  f"available={end - payload_start}")
            break
        payload = body[payload_start:payload_end]
        name = TAG_NAMES.get(code, "Unknown")
        print(f"{indent}tag #{tag_count:05d} scope={scope} swfOffset=0x{tag_start + 8:08x} "
              f"code={code:3d} name={name} headerBytes={payload_start-tag_start} "
              f"length={length} payloadSwfOffset=0x{payload_start + 8:08x}")
        if code == 39:
            if len(payload) < 4:
                print(f"{indent}  INVALID DefineSprite payload shorter than 4 bytes")
            else:
                sprite_id, declared_frames = struct.unpack_from("<HH", payload)
                print(f"{indent}  spriteId={sprite_id} declaredFrames={declared_frames}")
                nested_frames, _ = walk_tags(body, payload_start + 4, payload_end,
                                             f"sprite:{sprite_id}", indent + "  ")
                if nested_frames != declared_frames:
                    print(f"{indent}  WARNING observed sprite frames={nested_frames}, "
                          f"declared={declared_frames}")
        print_payload(payload, indent + "  ")
        tag_count += 1
        if code == 1:
            frame_count += 1
        pos = payload_end
        if code == 0:
            if length:
                print(f"{indent}  WARNING End tag has nonempty payload")
            saw_end = True
            break
    if not saw_end:
        print(f"{indent}WARNING {scope} stream has no End tag")
    return frame_count, tag_count


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("swf", type=Path, help="input SWF file")
    args = parser.parse_args()
    try:
        raw = args.swf.read_bytes()
        body, compression, version = expand_swf(raw)
        rect, pos = read_rect(body, 0)
        need(body, pos, 4, "frame header")
        fps_fixed, declared_frames = struct.unpack_from("<HH", body, pos)
        pos += 4
        x0, x1, y0, y1 = rect
        print("SWF Tag Walker (full hexadecimal tag payloads)")
        print(f"file={args.swf.resolve()}")
        print(f"sha256={hashlib.sha256(raw).hexdigest()}")
        print(f"signature={raw[:3].decode('ascii')} version={version} compression={compression} "
              f"fileBytes={len(raw)} bodyBytes={len(body)}")
        print(f"stageTwips=({x0},{y0})..({x1},{y1}) "
              f"stagePixels={(x1-x0)/20:g}x{(y1-y0)/20:g} "
              f"fps={fps_fixed / 256:g} declaredFrames={declared_frames}")
        frames, tags = walk_tags(body, pos, len(body), "root")
        print(f"SUMMARY rootTags={tags} rootFrames={frames} declaredFrames={declared_frames}")
        return 0
    except (OSError, WalkError, struct.error) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

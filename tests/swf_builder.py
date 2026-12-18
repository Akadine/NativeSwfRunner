"""SWF v1-v36 byte builders for NativeSwfRunner fixtures.

The module includes the SWF container and compression formats, primitive and
bit-field encoders, the standard tag catalog, structured helpers for common
records, and generic tag payload support for every tag and extension. Public
builders return ``bytes`` unless documented otherwise.
"""

import struct
import zlib
import lzma
import math
try:  # Script import from tests/ and package import from the repository root.
    from .logger import Logger
except ImportError:
    from logger import Logger


_LOGGER = Logger.global_logger().scoped("swf_builder")


class SWFBuildError(ValueError):
    """Invalid SWF data with a field-specific correction hint."""

    def __init__(self, message):
        _LOGGER.error(message)
        super().__init__(message)


def _pack(fmt, value, field, bounds, suggestion):
    low, high = bounds
    if isinstance(value, bool) or not isinstance(value, int) or not low <= value <= high:
        raise SWFBuildError(
            f"{field}={value!r} is invalid; expected an integer from {low} to {high}. "
            f"{suggestion}"
        )
    return struct.pack(fmt, value)


def u8(value):
    return _pack("<B", value, "UI8", (0, 0xFF), "Use a value from 0 to 255.")


def u16(value):
    return _pack("<H", value, "UI16", (0, 0xFFFF), "Use a value from 0 to 65535.")


def s16(value):
    return _pack("<h", value, "SI16", (-0x8000, 0x7FFF), "Use a signed 16-bit value.")


def u32(value):
    return _pack("<I", value, "UI32", (0, 0xFFFFFFFF), "Use a value from 0 to 4294967295.")


def s32(value):
    return _pack("<i", value, "SI32", (-0x80000000, 0x7FFFFFFF), "Use a signed 32-bit value.")


def u30(value):
    """Encode an unsigned 30-bit variable-length integer used by ABC data."""
    if isinstance(value, bool) or not isinstance(value, int) or not 0 <= value <= 0x3FFFFFFF:
        raise SWFBuildError(
            f"U30 value {value!r} is outside 0..1073741823. "
            "Use a nonnegative ABC index or value that fits in 30 bits."
        )
    result = bytearray()
    while value > 0x7F:
        result.append((value & 0x7F) | 0x80)
        value >>= 7
    result.append(value)
    return bytes(result)


def c_string(value, encoding="utf-8"):
    try:
        data = value.encode(encoding) if isinstance(value, str) else bytes(value)
    except (AttributeError, TypeError, UnicodeError) as exc:
        raise SWFBuildError(
            f"SWF STRING must be text or bytes encodable as {encoding}. "
            "Pass a string or a byte sequence in the SWF file's expected encoding."
        ) from exc
    if b"\0" in data:
        raise SWFBuildError(
            "SWF STRING contains an embedded NUL. Remove it; the terminator is added automatically."
        )
    return data + b"\0"


def _signed_bits(value):
    if isinstance(value, bool) or not isinstance(value, int):
        raise SWFBuildError(
            f"Signed bit-field value {value!r} is not an integer. "
            "Use an integer measured in the field's documented units."
        )
    return max(1, value.bit_length() + 1 if value >= 0 else (~value).bit_length() + 1)


def _bits(fields):
    stream = "".join(format(value & ((1 << width) - 1), f"0{width}b")
                     for value, width in fields)
    stream += "0" * (-len(stream) % 8)
    return bytes(int(stream[index:index + 8], 2) for index in range(0, len(stream), 8))


def rect(xmin, xmax, ymin, ymax):
    """Encode a RECT; coordinates use twips and are signed bit fields."""
    for name, value in (("xmin", xmin), ("xmax", xmax), ("ymin", ymin), ("ymax", ymax)):
        if isinstance(value, bool) or not isinstance(value, int):
            raise SWFBuildError(f"RECT.{name}={value!r} is not an integer. Fix: pass signed twip coordinates.")
    values = (xmin, xmax, ymin, ymax)
    if xmax < xmin or ymax < ymin:
        raise SWFBuildError(
            f"RECT bounds are reversed: xmin={xmin}, xmax={xmax}, ymin={ymin}, ymax={ymax}. "
            "Set each maximum coordinate at or above its corresponding minimum."
        )
    nbits = max(_signed_bits(value) for value in values)
    if nbits > 31:
        raise SWFBuildError("RECT coordinate needs more than 31 bits. Fix: keep twip coordinates within the signed RECT range.")
    return _bits([(nbits, 5)] + [(value, nbits) for value in values])


def matrix(x=0, y=0, scale_x=None, scale_y=None, rotate_skew_0=None,
           rotate_skew_1=None):
    """Encode a MATRIX. Translation is in twips; scale/skew are signed 16.16."""
    fields = []
    has_scale = scale_x is not None or scale_y is not None
    fields.append((int(has_scale), 1))
    if has_scale:
        if scale_x is None or scale_y is None:
            raise SWFBuildError("MATRIX scale_x and scale_y must be supplied together. Fix: provide both scale coefficients or neither.")
        n = max(_signed_bits(scale_x), _signed_bits(scale_y))
        if n > 31:
            raise SWFBuildError("MATRIX.NScaleBits exceeds 31. Fix: keep scale coefficients within signed 31-bit range.")
        fields.extend([(n, 5), (scale_x, n), (scale_y, n)])
    has_rotate = rotate_skew_0 is not None or rotate_skew_1 is not None
    fields.append((int(has_rotate), 1))
    if has_rotate:
        if rotate_skew_0 is None or rotate_skew_1 is None:
            raise SWFBuildError("MATRIX rotate_skew_0 and rotate_skew_1 must be supplied together. Fix: provide both coefficients or neither.")
        n = max(_signed_bits(rotate_skew_0), _signed_bits(rotate_skew_1))
        if n > 31:
            raise SWFBuildError("MATRIX.NRotateBits exceeds 31. Fix: keep rotate/skew coefficients within signed 31-bit range.")
        fields.extend([(n, 5), (rotate_skew_0, n), (rotate_skew_1, n)])
    n = max(_signed_bits(x), _signed_bits(y))
    if n > 31:
        raise SWFBuildError("MATRIX.NTranslateBits exceeds 31. Fix: keep translation coordinates within signed 31-bit range.")
    fields.extend([(n, 5), (x, n), (y, n)])
    return _bits(fields)


def color_transform(multipliers=None, addends=None, alpha=False):
    """Encode CXFORM/CXFORMWITHALPHA. Values are signed 8.8 channel terms."""
    channels = 4 if alpha else 3
    mult = list(multipliers) if multipliers is not None else [256] * channels
    add = list(addends) if addends is not None else [0] * channels
    if len(mult) != channels or len(add) != channels:
        raise SWFBuildError(f"CXFORM expects {channels} multiplier and addend values. Fix: supply {channels} channel terms for this transform.")
    has_mult = multipliers is not None
    has_add = addends is not None
    values = (mult if has_mult else []) + (add if has_add else [])
    if any(isinstance(value, bool) or not isinstance(value, int) for value in values):
        raise SWFBuildError("CXFORM terms must be integers in signed 8.8 units. Fix: pass integer channel multipliers/addends.")
    n = max((_signed_bits(value) for value in values), default=0)
    if n > 15:
        raise SWFBuildError("CXFORM term needs more than 15 signed bits. Fix: reduce the multiplier/addend magnitude.")
    fields = [(int(has_add), 1), (int(has_mult), 1), (n, 4)]
    if has_mult:
        fields.extend((value, n) for value in mult)
    if has_add:
        fields.extend((value, n) for value in add)
    return _bits(fields)


def addHeader(width=13000, height=11000, frame_rate=30, frame_count=1,
              xmin=0, ymin=0):
    """Encode the movie-body header: stage RECT, 8.8 FPS and frame count."""
    if isinstance(width, bool) or not isinstance(width, int) or isinstance(height, bool) or not isinstance(height, int) or width < 0 or height < 0:
        raise SWFBuildError(
            f"Stage dimensions must be nonnegative, got {width}x{height}. "
            "Pass width and height in twips as nonnegative integers."
        )
    if xmin != 0 or ymin != 0:
        raise SWFBuildError(
            f"SWF stage RECT minimum must be (0, 0), got ({xmin}, {ymin}). "
            "Pass only width and height; the movie header origin is fixed at zero."
        )
    if isinstance(frame_rate, bool) or not isinstance(frame_rate, (int, float)) or not math.isfinite(frame_rate):
        raise SWFBuildError(f"frame_rate={frame_rate!r} is not a finite number. Fix: pass a numeric frames-per-second value.")
    fps = round(frame_rate * 256)
    if not 0 <= fps <= 0xFFFF:
        raise SWFBuildError(
            f"frame_rate={frame_rate!r} encodes to {fps}, outside UI16 8.8 range. "
            "Choose a frames-per-second value from 0 through 255.996."
        )
    return (rect(0, width, 0, height) + u16(fps)
            + u16(frame_count))


# Tag codes with known minimum SWF versions. Unknown/extension tags remain
# encodable through addTag; callers choose an adequate file version themselves.
TAG_MIN_VERSION = {
    0: 1, 1: 1, 2: 1, 4: 1, 5: 1, 6: 1, 7: 1, 8: 1, 9: 1, 10: 1,
    11: 1, 12: 1, 13: 1, 14: 1, 15: 1, 17: 1, 18: 1, 19: 1,
    20: 2, 21: 2, 22: 2, 23: 2, 24: 2, 26: 3, 28: 3, 32: 3,
    33: 3, 34: 3, 35: 3, 36: 3, 37: 4, 39: 3, 43: 3, 45: 4,
    46: 3, 48: 3, 56: 5, 57: 5, 58: 5, 59: 6, 60: 6, 61: 6,
    40: 1, 41: 6, 62: 6, 63: 6, 64: 6, 65: 7, 66: 7, 69: 8,
    70: 8, 71: 8, 72: 9, 73: 8, 74: 8, 75: 8, 76: 9, 77: 8,
    78: 8, 82: 9, 83: 8, 84: 8, 86: 8, 87: 8, 88: 9, 89: 9,
    90: 10, 91: 10, 93: 10, 94: 19,
}

TAG_CODES = {
    "End": 0, "ShowFrame": 1, "DefineShape": 2,
    "PlaceObject": 4, "RemoveObject": 5, "DefineBits": 6,
    "DefineButton": 7, "JPEGTables": 8, "SetBackgroundColor": 9,
    "DefineFont": 10, "DefineText": 11, "DoAction": 12,
    "DefineFontInfo": 13, "DefineSound": 14, "StartSound": 15,
    "DefineButtonSound": 17, "SoundStreamHead": 18,
    "SoundStreamBlock": 19, "DefineBitsLossless": 20,
    "DefineBitsJPEG2": 21, "DefineShape2": 22,
    "DefineButtonCxform": 23, "Protect": 24, "PlaceObject2": 26,
    "RemoveObject2": 28, "DefineShape3": 32, "DefineText2": 33,
    "DefineButton2": 34, "DefineBitsJPEG3": 35,
    "DefineBitsLossless2": 36, "DefineEditText": 37,
    "DefineSprite": 39, "NameCharacter": 40, "ProductInfo": 41,
    "FrameLabel": 43, "SoundStreamHead2": 45,
    "DefineMorphShape": 46, "DefineFont2": 48,
    "ExportAssets": 56, "ImportAssets": 57, "EnableDebugger": 58,
    "DoInitAction": 59, "DefineVideoStream": 60, "VideoFrame": 61,
    "DefineFontInfo2": 62, "DebugID": 63, "EnableDebugger2": 64,
    "ScriptLimits": 65, "SetTabIndex": 66, "FileAttributes": 69,
    "PlaceObject3": 70, "ImportAssets2": 71, "DoABCNoFlags": 72,
    "DefineFontAlignZones": 73, "CSMTextSettings": 74,
    "DefineFont3": 75, "SymbolClass": 76, "Metadata": 77,
    "DefineScalingGrid": 78, "DoABC": 82, "DoABC2": 82, "DefineShape4": 83,
    "DefineMorphShape2": 84, "DefineSceneAndFrameLabelData": 86,
    "DefineBinaryData": 87, "DefineFontName": 88, "StartSound2": 89,
    "DefineBitsJPEG4": 90, "DefineFont4": 91, "EnableTelemetry": 93,
    "PlaceObject4": 94,
}

TAG_NAMES = {code: name for name, code in TAG_CODES.items()}
TAG_NAMES[72] = "DoABCNoFlags"
TAG_NAMES[82] = "DoABC"


def addTag(code, payload=b"", validate_payload=True, swf_version=19):
    """Encode a generic tag from a code/name and caller-encoded payload bytes."""
    if isinstance(code, str):
        if code not in TAG_CODES:
            raise SWFBuildError(
                f"Unknown SWF tag name {code!r}. Use one of TAG_CODES or pass its numeric code."
            )
        code = TAG_CODES[code]
    if isinstance(code, bool) or not isinstance(code, int) or not 0 <= code <= 1023:
        raise SWFBuildError(
            f"Tag code {code!r} does not fit the 10-bit RECORDHEADER field. "
            "Use a code from 0 to 1023."
        )
    if isinstance(swf_version, bool) or not isinstance(swf_version, int) or not 1 <= swf_version <= 36:
        raise SWFBuildError(f"SWF version {swf_version!r} is outside the supported 1..36 range. Fix: pass a supported version.")
    minimum = TAG_MIN_VERSION.get(code)
    if minimum is not None and swf_version < minimum:
        raise SWFBuildError(f"{TAG_NAMES.get(code, code)} requires SWF {minimum}, got {swf_version}. Fix: raise swf_version or choose a compatible tag.")
    if code == 57 and swf_version > 7:
        raise SWFBuildError(f"ImportAssets is obsolete after SWF 7, got {swf_version}. Fix: use ImportAssets2 (tag 71).")
    if code == 58 and swf_version != 5:
        raise SWFBuildError(f"EnableDebugger is only supported in SWF 5, got {swf_version}. Fix: use EnableDebugger2 (tag 64) from SWF 6 onward.")
    try:
        payload = bytes(payload)
    except (TypeError, ValueError) as exc:
        raise SWFBuildError(
            f"Tag {TAG_NAMES.get(code, code)} payload must be bytes-like. "
            "Encode fields first with the primitive helpers, then pass the result."
        ) from exc
    if len(payload) > 0x7FFFFFFF:
        raise SWFBuildError(
            f"Tag {TAG_NAMES.get(code, code)} payload is {len(payload)} bytes; "
            "SWF long tag lengths are signed 32-bit values. Split the data across supported tags."
        )
    if len(payload) < 63:
        record = u16((code << 6) | len(payload)) + payload
    else:
        record = u16((code << 6) | 63) + u32(len(payload)) + payload
    if validate_payload:
        validateTagPayload(code, payload, version=swf_version)
    return record


def addButton(button_id, record_parts, type=1, actions=b"", swf_version=19):
    """Encode DefineButton/DefineButton2 around complete BUTTONRECORD byte parts.

    `type=1` selects legacy BUTTONRECORD and tag 7; `type=2` selects
    BUTTONRECORD2 and tag 34. Each supplied part is one complete record,
    including its matrix and, for type 2, CXFORMWITHALPHA and optional fields.
    The helper adds CharacterEndFlag and computes DefineButton2.ActionOffset.
    `actions` is the already encoded action tail: ACTIONRECORDs for type 1 or
    BUTTONCONDACTIONs for type 2.
    """
    if type not in (1, 2):
        raise SWFBuildError(f"Button type must be 1 or 2, got {type!r}. Fix: select BUTTONRECORD or BUTTONRECORD2.")
    if isinstance(button_id, bool) or not isinstance(button_id, int) or not 1 <= button_id <= 0xFFFF:
        raise SWFBuildError(f"ButtonId must be a nonzero UI16, got {button_id!r}. Fix: use an ID from 1 through 65535.")
    records = b"".join(bytes(part) for part in record_parts)
    if not records:
        raise SWFBuildError("Button requires at least one record. Fix: supply one complete BUTTONRECORD part.")
    tail = bytes(actions)
    if type == 1:
        return addTag(7, u16(button_id) + records + b"\0" + tail,
                      swf_version=swf_version)
    offset = 3 + len(records) if tail else 0
    payload = u16(button_id) + b"\0" + u16(offset) + records + b"\0" + tail
    return addTag(34, payload, swf_version=swf_version)


def actionBlock(action_bytes, terminate=True, version=19):
    """Return an AVM1 ACTIONBLOCK, closed by ActionEnd (0x00) when it lacks one.

    A trailing 0x00 is not proof of a terminator: an action's operand can end in
    NUL (a string constant) without closing the block, so the block is scanned and
    closed only when that scan reports `missing ActionEnd` (docs/swf-spec-19.txt
    terminates ACTIONBLOCK with ActionEnd; ../RuffleTrace/swf/src/read.rs:896-908
    read_button_action takes CondActionSize - 4 bytes, or the rest of the tag when
    CondActionSize is 0). Set terminate=False to ship an unterminated block, which
    only the malformed-input fixtures do.
    """
    try:
        payload = bytes(action_bytes)
    except (TypeError, ValueError) as exc:
        raise SWFBuildError("ACTIONBLOCK must be bytes-like. Fix: encode the AVM1 records as bytes.") from exc
    if not terminate:
        return payload
    try:
        validateTagPayload(12, payload, version=version)
    except SWFBuildError as exc:
        if "missing ActionEnd" not in str(exc):
            raise
        return payload + b"\x00"
    return payload


def addDoAction(action_bytes, swf_version=19, terminate=True):
    """Encode a DoAction (tag 12) from an ACTIONBLOCK closed by ActionEnd (0x00).

    See actionBlock() for the terminator rule; the tag framing is the only thing
    this helper adds.
    """
    return addTag(12, actionBlock(action_bytes, terminate, swf_version),
                  validate_payload=False, swf_version=swf_version)


def addActionTrace(message):
    """Encode AVM1 ActionPush(string) followed by ActionTrace (0x26).

    The returned bytes are action records for a DoAction or DoInitAction body;
    callers can place the marker at any execution point without making a new
    fixture solely to test trace dispatch.
    """
    if not isinstance(message, str):
        raise SWFBuildError("ActionTrace message must be a string. Fix: pass a text marker.")
    try:
        encoded = message.encode("utf-8")
    except UnicodeEncodeError as exc:
        raise SWFBuildError("ActionTrace message is not valid UTF-8. Fix: use a valid Unicode string.") from exc
    if b"\0" in encoded:
        raise SWFBuildError("ActionTrace message contains NUL. Fix: use a marker without embedded NUL characters.")
    payload = b"\x00" + encoded + b"\0"
    if len(payload) > 0xFFFF:
        raise SWFBuildError("ActionTrace string exceeds ActionPush's UI16 payload limit. Fix: shorten the marker.")
    return b"\x96" + u16(len(payload)) + payload + b"\x26"


def addPlaceObject(depth, character_id=None, transform=None, color=None,
                   type=1, **options):
    """Encode PlaceObject tag 4, 26, or 70 according to `type`.

    Type 1 retains the legacy `transform`/`color` arguments. Types 2 and 3
    forward their supported optional fields to the dedicated PlaceObject2/3
    encoders; those functions remain available for callers that prefer them.
    """
    if type == 1:
        if character_id is None:
            raise SWFBuildError("PlaceObject needs a character_id. Fix: supply the character to place.")
        if options:
            raise SWFBuildError("PlaceObject tag 4 does not support extended fields. Fix: select type=2 or type=3.")
        payload = u16(character_id) + u16(depth) + (transform or matrix())
        if color is not None:
            payload += color
        return addTag(4, payload)
    if type not in (2, 3):
        raise SWFBuildError(f"PlaceObject type must be 1, 2, or 3, got {type!r}. Fix: select a SWF placement tag.")
    if transform is not None:
        options.setdefault("transform", transform)
    if color is not None:
        options.setdefault("color_transform", color)
    encoder = addPlaceObject2 if type == 2 else addPlaceObject3
    return encoder(depth, character_id, **options)


def addPlaceObject2(depth, character_id=None, x=0, y=0, move=False,
                    transform=None, color_transform=None, ratio=None, name=None,
                    clip_depth=None, clip_actions=None):
    """Encode PlaceObject2 (tag 26; SWF 3) with optional fields."""
    if character_id is None and not move:
        raise SWFBuildError("PlaceObject2 needs a character_id unless move=True. Fix: supply character_id or set move=True.")
    transform = matrix(x=x, y=y) if transform is None else bytes(transform)
    flags = ((0x01 if move else 0) | (0x02 if character_id is not None else 0)
             | 0x04)
    if color_transform is not None:
        flags |= 0x08
    if ratio is not None:
        flags |= 0x10
    if name is not None:
        flags |= 0x20
    if clip_depth is not None:
        flags |= 0x40
    if clip_actions is not None:
        flags |= 0x80
    payload = bytes([flags]) + u16(depth)
    if character_id is not None:
        payload += u16(character_id)
    payload += transform
    if color_transform is not None:
        payload += bytes(color_transform)
    if ratio is not None:
        payload += u16(ratio)
    if name is not None:
        payload += c_string(name)
    if clip_depth is not None:
        payload += u16(clip_depth)
    if clip_actions is not None:
        payload += bytes(clip_actions)
    return addTag(26, payload)


def addPlaceObject3(depth, character_id=None, x=0, y=0, move=False,
                    transform=None, color_transform=None, ratio=None, name=None,
                    clip_depth=None, filters=None, blend_mode=None,
                    bitmap_cache=None, visible=None, opaque_background=None,
                    clip_actions=None, class_name=None, has_image=False,
                    _tag_code=70, _amf_data=None):
    """Encode PlaceObject3 (tag 70; SWF 8+), including SWF 11+ fields.

    ``filters`` is a sequence of already encoded FILTER records. Clip actions
    and opaque RGBA are raw field bytes. ``class_name`` and ``has_image`` use
    the SWF 8 class/bitmap placement flags.
    """
    if character_id is None and not move:
        raise SWFBuildError(
            "PlaceObject3 has no character and Move is clear. Supply character_id, "
            "or set move=True for a modify-only record."
        )
    if has_image and character_id is None and class_name is None:
        raise SWFBuildError(
            "PlaceObject3 sets HasImage without HasCharacter but has no implied ClassName. "
            "Supply class_name so the player can resolve the bitmap class."
        )
    transform = matrix(x=x, y=y) if transform is None else bytes(transform)
    f1 = (0x01 if move else 0) | (0x02 if character_id is not None else 0) | 0x04
    f2 = 0
    if color_transform is not None: f1 |= 0x08
    if ratio is not None: f1 |= 0x10
    if name is not None: f1 |= 0x20
    if clip_depth is not None: f1 |= 0x40
    if clip_actions is not None: f1 |= 0x80
    if filters is not None: f2 |= 0x01
    if blend_mode is not None: f2 |= 0x02
    if bitmap_cache is not None: f2 |= 0x04
    if class_name is not None: f2 |= 0x08
    if has_image: f2 |= 0x10
    if visible is not None: f2 |= 0x20
    if opaque_background is not None: f2 |= 0x40
    payload = bytes([f1, f2]) + u16(depth)
    if character_id is not None: payload += u16(character_id)
    if class_name is not None: payload += c_string(class_name)
    payload += transform
    if color_transform is not None: payload += bytes(color_transform)
    if ratio is not None: payload += u16(ratio)
    if name is not None: payload += c_string(name)
    if clip_depth is not None: payload += u16(clip_depth)
    if filters is not None:
        if isinstance(filters, (bytes, bytearray, memoryview)):
            # Raw FILTERLIST form includes its own NumberOfFilters byte.
            payload += bytes(filters)
        else:
            filters = [bytes(item) for item in filters]
            if len(filters) > 255:
                raise SWFBuildError(
                    f"PlaceObject3.FilterList has {len(filters)} filters; UI8 supports at most 255. "
                    "Remove filters or encode an appropriate supported filter list."
                )
            payload += u8(len(filters)) + b"".join(filters)
    if blend_mode is not None: payload += u8(blend_mode)
    if bitmap_cache is not None: payload += u8(bitmap_cache)
    if visible is not None: payload += u8(int(bool(visible)))
    if opaque_background is not None:
        opaque_background = bytes(opaque_background)
        if len(opaque_background) != 4:
            raise SWFBuildError(
                f"PlaceObject3 opaque background needs 4 RGBA bytes, got {len(opaque_background)}. "
                "Pass red, green, blue, alpha bytes."
            )
        payload += opaque_background
    if clip_actions is not None: payload += bytes(clip_actions)
    if _amf_data is not None:
        payload += bytes(_amf_data)
    return addTag(_tag_code, payload)


def addPlaceObject4(*args, amf_data=b"", **kwargs):
    """Encode undocumented PlaceObject4 (tag 94; SWF 19) with AMF data."""
    return addPlaceObject3(*args, _tag_code=94, _amf_data=amf_data, **kwargs)


def addRemoveObject(depth, character_id):
    return addTag(5, u16(character_id) + u16(depth))


def addRemoveObject2(depth):
    return addTag(28, u16(depth))


def addSetBackgroundColor(red, green, blue):
    return addTag(9, u8(red) + u8(green) + u8(blue))


def addFrameLabel(label, anchor=False):
    if not isinstance(anchor, bool):
        raise SWFBuildError(f"FrameLabel.anchor={anchor!r} is not boolean. Fix: pass True or False.")
    return addTag(43, c_string(label) + (b"\x01" if anchor else b""))


def addProtect(password=None):
    """Encode Protect; an optional password is the legacy encrypted string."""
    return addTag(24, b"" if password is None else b"\0\0" + c_string(password))


def addNameCharacter(character_id, name):
    return addTag(40, u16(character_id) + c_string(name))


def addScriptLimits(max_recursion_depth=256, timeout_seconds=15):
    return addTag(65, u16(max_recursion_depth) + u16(timeout_seconds))


def addSetTabIndex(depth, tab_index):
    return addTag(66, u16(depth) + u16(tab_index))


def addMetadata(xml):
    return addTag(77, c_string(xml))


def addDefineBinaryData(character_id, data):
    return addTag(87, u16(character_id) + u32(0) + bytes(data))


def addExportAssets(assets):
    assets = list(assets)
    payload = u16(len(assets))
    for character_id, name in assets:
        payload += u16(character_id) + c_string(name)
    return addTag(56, payload)


def addImportAssets(url, assets, version=8):
    """Encode ImportAssets (SWF 5-7) or ImportAssets2 (SWF 8+)."""
    assets = list(assets)
    payload = c_string(url)
    if version >= 8:
        payload += b"\x01\x00"
        code = 71
    else:
        code = 57
    payload += u16(len(assets))
    for character_id, name in assets:
        payload += u16(character_id) + c_string(name)
    return addTag(code, payload, swf_version=version)


def addDefineVideoStream(character_id, frame_count, width, height, codec_id=2,
                         deblocking=0, smoothing=False):
    if deblocking not in range(6):
        raise SWFBuildError(f"DefineVideoStream.deblocking={deblocking!r} is reserved. Fix: use a value from 0 through 5.")
    if not isinstance(smoothing, bool):
        raise SWFBuildError(f"DefineVideoStream.smoothing={smoothing!r} is not boolean. Fix: pass True or False.")
    flags = (deblocking << 1) | int(smoothing)
    return addTag(60, u16(character_id) + u16(frame_count) + u16(width) + u16(height)
                  + u8(flags) + u8(codec_id))


def addVideoFrame(stream_id, frame_number, video_data):
    return addTag(61, u16(stream_id) + u16(frame_number) + bytes(video_data))


def addDoInitAction(sprite_id, action_bytes):
    return addTag(59, u16(sprite_id) + bytes(action_bytes))


def addDefineMorphShape(character_id, start_points, end_points, start_color,
                       end_color, line_styles=None, gradients=None, shape2=True,
                       line_select=False):
    """Encode DefineMorphShape; gradient descriptors replace the solid fill (colors are then ignored)."""
    if not isinstance(shape2, bool):
        raise SWFBuildError(f"DefineMorphShape.shape2={shape2!r} is not boolean. Fix: pass True for tag 84 or False for tag 46.")
    if not isinstance(line_select, bool):
        raise SWFBuildError(f"DefineMorphShape.line_select={line_select!r} is not boolean. Fix: pass True or False.")
    start_points = list(start_points)
    end_points = list(end_points)
    if len(start_points) != len(end_points):
        raise ValueError("StartPoints and EndPoints must have equal lengths")
    try:
        line_styles = [] if line_styles is None else list(line_styles)
    except (TypeError, ValueError) as exc:
        raise SWFBuildError("DefineMorphShape.line_styles must be a sequence. Fix: pass line-style descriptor tuples.") from exc
    if len(line_styles) > (0xffff if shape2 else 254):
        limit = "65535" if shape2 else "254"
        raise SWFBuildError(f"DefineMorphShape.line_styles has {len(line_styles)} styles. Fix: use at most {limit} line styles for this grammar.")
    if line_select and not line_styles:
        raise SWFBuildError("DefineMorphShape.line_select requires at least one line style. Fix: provide a line-style descriptor.")
    if gradients is not None:
        try:
            gradients = list(gradients)
        except (TypeError, ValueError) as exc:
            raise SWFBuildError("DefineMorphShape.gradients must be a sequence. Fix: pass gradient descriptor tuples.") from exc
    fill_count = len(gradients) if gradients is not None else (0 if start_color is None and end_color is None else 1)
    fill_bits = fill_count.bit_length()
    line_bits = len(line_styles).bit_length()
    if not start_points:
        raise ValueError("Morph point lists must contain at least one point")

    def edge_stream(points, styled):
        fields = [((1 if fill_count else 0) if styled else 0, 4),
                  (line_bits if styled and line_select else 0, 4)]
        x0, y0 = points[0]
        if styled:
            n = max(_signed_bits(x0), _signed_bits(y0))
            style_flags = 9 if line_select else 3
            style_width = line_bits if line_select else fill_bits
            fields += [(0, 1), (style_flags, 5), (n, 5), (x0, n), (y0, n), (1, style_width)]
        px, py = x0, y0
        for x, y in points[1:]:
            dx, dy = x - px, y - py
            n = max(_signed_bits(dx), _signed_bits(dy))
            fields += [(1, 1), (1, 1), (n - 2, 4), (1, 1), (dx, n), (dy, n)]
            px, py = x, y
        fields.append((0, 6))
        return _bits(fields)

    def bounds(points):
        xs = [point[0] for point in points]
        ys = [point[1] for point in points]
        return rect(min(xs), max(xs), min(ys), max(ys))

    start_edges = edge_stream(start_points, True)
    end_edges = edge_stream(end_points, False)
    if gradients is None:
        if fill_count:
            styles = b"\x01\x00" + bytes(start_color) + bytes(end_color)
        else:
            styles = b"\x00"
    else:
        if not 1 <= len(gradients) <= 255:
            raise SWFBuildError("DefineMorphShape.gradients must contain 1..255 styles. Fix: provide at least one gradient descriptor.")
        style_data = bytearray()
        type_codes = {"linear": 0x10, "radial": 0x12, "focal": 0x13}
        for index, descriptor in enumerate(gradients):
            field = f"DefineMorphShape.gradients[{index}]"
            if not isinstance(descriptor, (tuple, list)) or not 4 <= len(descriptor) <= 8:
                raise SWFBuildError(f"{field} has invalid shape. Fix: use (kind, start_matrix, end_matrix, stops, spread=0, interpolation=0[, start_focal, end_focal]).")
            kind, start_matrix, end_matrix, stops = descriptor[:4]
            spread = descriptor[4] if len(descriptor) >= 5 else 0
            interpolation = descriptor[5] if len(descriptor) >= 6 else 0
            focal = descriptor[6:] if len(descriptor) > 6 else ()
            if kind not in type_codes:
                raise SWFBuildError(f"{field}.kind={kind!r} is unsupported. Fix: use 'linear', 'radial', or 'focal'.")
            if kind == "focal" and not shape2:
                raise SWFBuildError(f"{field}.kind='focal' is not supported by the v1 morph grammar. Fix: use 'linear' or 'radial' when shape2=False.")
            for name, value in (("start_matrix", start_matrix), ("end_matrix", end_matrix)):
                if not isinstance(value, bytes):
                    raise SWFBuildError(f"{field}.{name} must be bytes. Fix: encode it with matrix(...).")
            if spread not in (0, 1, 2):
                raise SWFBuildError(f"{field}.spread={spread!r} is invalid. Fix: use 0, 1, or 2.")
            if interpolation not in (0, 1):
                raise SWFBuildError(f"{field}.interpolation={interpolation!r} is invalid. Fix: use 0 or 1.")
            if (kind == "focal" and len(focal) != 2) or (kind != "focal" and focal):
                raise SWFBuildError(f"{field}.focal requires exactly two values only for focal gradients. Fix: append start_focal and end_focal after interpolation for focal.")
            if any(not isinstance(v, int) or not -32768 <= v <= 32767 for v in focal):
                raise SWFBuildError(f"{field}.focal values must be signed Fixed8 raw i16 patterns. Fix: pass integers from -32768 through 32767.")
            try:
                stops = list(stops)
            except (TypeError, ValueError) as exc:
                raise SWFBuildError(f"{field}.stops must be a sequence. Fix: provide one through eight stop tuples.") from exc
            if not 1 <= len(stops) <= 8:
                raise SWFBuildError(f"{field}.stops must contain 1..8 entries. Fix: provide one through eight stop tuples.")
            style_data.append(type_codes[kind])
            style_data += start_matrix + end_matrix
            style_data.append((spread << 6) | (interpolation << 4) | len(stops))
            for si, stop in enumerate(stops):
                sf = f"{field}.stops[{si}]"
                if not isinstance(stop, (tuple, list)) or len(stop) != 4:
                    raise SWFBuildError(f"{sf} has invalid shape. Fix: use (start_ratio, start_rgba, end_ratio, end_rgba).")
                sr, sc, er, ec = stop
                for name, ratio in (("start_ratio", sr), ("end_ratio", er)):
                    if not isinstance(ratio, int) or not 0 <= ratio <= 255:
                        raise SWFBuildError(f"{sf}.{name}={ratio!r} is invalid. Fix: use an integer from 0 through 255.")
                for name, color in (("start_rgba", sc), ("end_rgba", ec)):
                    if not isinstance(color, (bytes, bytearray, tuple, list)) or len(color) != 4 or any(not isinstance(c, int) or not 0 <= c <= 255 for c in color):
                        raise SWFBuildError(f"{sf}.{name} is invalid. Fix: provide four integer channels from 0 through 255.")
                style_data.append(sr)
                style_data.extend(sc)
                style_data.append(er)
                style_data.extend(ec)
            if kind == "focal":
                style_data += int(focal[0]).to_bytes(2, "little", signed=True)
                style_data += int(focal[1]).to_bytes(2, "little", signed=True)
        styles = ((b"\xff" + u16(len(gradients))) if len(gradients) >= 0xff else bytes((len(gradients),))) + bytes(style_data)
    line_data = bytearray()
    for index, descriptor in enumerate(line_styles):
        field = f"DefineMorphShape.line_styles[{index}]"
        if not isinstance(descriptor, (tuple, list)) or len(descriptor) not in ((4, 5) if shape2 else (4,)):
            expected = "(start_width, end_width, start_rgba, end_rgba[, flags])" if shape2 else "(start_width, end_width, start_rgba, end_rgba)"
            raise SWFBuildError(f"{field} has invalid shape. Fix: use {expected}.")
        sw, ew, start_rgba, end_rgba = descriptor[:4]
        for name, width in (("start_width", sw), ("end_width", ew)):
            if not isinstance(width, int) or not 0 <= width <= 0xffff:
                raise SWFBuildError(f"{field}.{name}={width!r} is invalid. Fix: use an integer from 0 through 65535.")
        for name, color in (("start_rgba", start_rgba), ("end_rgba", end_rgba)):
            if not isinstance(color, (bytes, bytearray, tuple, list)) or len(color) != 4 or any(not isinstance(c, int) or not 0 <= c <= 255 for c in color):
                raise SWFBuildError(f"{field}.{name} is invalid. Fix: provide four integer channels from 0 through 255.")
        line_data += u16(sw) + u16(ew)
        if shape2:
            flags = descriptor[4] if len(descriptor) == 5 else 0
            if not isinstance(flags, int) or not 0 <= flags <= 0xffff:
                raise SWFBuildError(f"{field}.flags={flags!r} is invalid. Fix: use a UI16 MorphLineStyle2 flags value.")
            if flags & 0x0008:
                raise SWFBuildError(f"{field}.flags requests HAS_FILL but this descriptor has no nested fill. Fix: clear bit 3 of flags.")
            line_data += u16(flags)
            if ((flags >> 4) & 3) == 2:
                line_data += u16(0)
        line_data += bytes(start_rgba) + bytes(end_rgba)
    line_count = len(line_styles)
    if line_count >= 0xff:
        styles += b"\xff" + u16(line_count)
    else:
        styles += bytes((line_count,))
    styles += bytes(line_data)
    offset = len(styles) + len(start_edges)
    # Tag 84 (SHAPE version 2) adds edge bounds and flags; tag 46 (version 1)
    # proceeds directly from the two shape bounds to Offset.
    payload = u16(character_id) + bounds(start_points) + bounds(end_points)
    if shape2:
        payload += bounds(start_points) + bounds(end_points) + b"\x00"
    payload += u32(offset) + styles + start_edges + end_edges
    return addTag(84 if shape2 else 46, payload, validate_payload=True)


def addEnableTelemetry(password_hash=None):
    if password_hash is None:
        data = b""
    else:
        data = bytes(password_hash)
        if len(data) != 32:
            raise SWFBuildError(f"EnableTelemetry.PasswordHash has {len(data)} bytes. Fix: pass a 32-byte SHA-256 hash or None.")
    return addTag(93, b"\0\0" + data)


def addFileAttributes(action_script3=False, use_network=True,
                      use_gpu=False, use_direct_blit=False, has_metadata=False,
                      no_cross_domain_cache=False, relative_urls=False):
    """Encode FileAttributes (tag 69), including the SWF 10 flag bits."""
    for name, value in (("action_script3", action_script3), ("use_network", use_network),
                        ("use_gpu", use_gpu), ("use_direct_blit", use_direct_blit),
                        ("has_metadata", has_metadata), ("no_cross_domain_cache", no_cross_domain_cache),
                        ("relative_urls", relative_urls)):
        if not isinstance(value, bool):
            raise SWFBuildError(f"FileAttributes.{name}={value!r} is not boolean. Fix: pass True or False.")
    flags = ((int(use_direct_blit) << 6) | (int(use_gpu) << 5)
             | (int(has_metadata) << 4) | (int(action_script3) << 3)
             | (int(no_cross_domain_cache) << 2) | (int(relative_urls) << 1)
             | int(use_network))
    return addTag(69, u32(flags))


def addDoABC(abc, name="", lazy_initialize=False):
    """Encode DoABC (tag 82; SWF 9) with supplied ABC bytes."""
    if not isinstance(lazy_initialize, bool):
        raise SWFBuildError(f"DoABC.lazy_initialize={lazy_initialize!r} is not boolean. Fix: pass True or False.")
    return addTag(82, u32(int(bool(lazy_initialize))) + c_string(name) + bytes(abc))


def addSymbolClass(symbols):
    """Encode SymbolClass (tag 76; SWF 9); symbols is iterable of (id, name)."""
    symbols = list(symbols)
    payload = u16(len(symbols))
    for character_id, name in symbols:
        payload += u16(character_id) + c_string(name)
    return addTag(76, payload)


def addDefineSprite(character_id, frame_count, tags=b""):
    """Encode a DefineSprite with already encoded nested tag records."""
    return addTag(39, u16(character_id) + u16(frame_count) + bytes(tags))


def addShowFrame():
    return addTag(1)


def addEnd():
    return addTag(0)

def addPlay():
    """AVM1 `Play` as one byte: the short ACTIONRECORD (ActionCode < 0x80) has NO length
    field, per docs/swf-spec-19.txt ACTIONRECORD ("many actions ... only consist of a single
    byte value"), and a DoAction block ends with one ActionEndFlag UI8 = 0 (added by the mo
    vie framing), so a `Play` record must never be written as `bytes([0x06, 0])` - the t
    railing 0 byte truncates the block. Same shape rabbitkiller emits (SWFWalker forms:
    code=0x06 flags=0x0 x15)."""
    return bytes([0x06])

def addStop():
    """AVM1 `Stop` as one byte; see addPlay for why there is no length field."""
    return bytes([0x07])



class _PayloadReader:
    """Bounds-checking reader for validation errors tied to a payload field."""

    def __init__(self, code, payload):
        self.code = code
        self.name = TAG_NAMES.get(code, f"tag {code}")
        self.data = bytes(payload)
        self.pos = 0

    def fail(self, field, detail, suggestion):
        raise SWFBuildError(
            f"{self.name}.{field}: {detail}. Fix: {suggestion}"
        )

    def take(self, size, field, suggestion="include the complete field in the tag payload"):
        if size < 0 or self.pos + size > len(self.data):
            self.fail(field, f"needs {size} byte(s), only {len(self.data) - self.pos} remain", suggestion)
        result = self.data[self.pos:self.pos + size]
        self.pos += size
        return result

    def byte(self, field, suggestion=None):
        return self.take(1, field, suggestion or "supply the required UI8 field")[0]

    def word(self, field, suggestion=None):
        return int.from_bytes(self.take(2, field, suggestion or "supply the required UI16 field"), "little")

    def dword(self, field, suggestion=None):
        return int.from_bytes(self.take(4, field, suggestion or "supply the required UI32 field"), "little")

    def string(self, field, required=True):
        end = self.data.find(b"\0", self.pos)
        if end < 0:
            self.fail(field, "is not NUL-terminated", "append a 0x00 string terminator")
        value = self.data[self.pos:end]
        self.pos = end + 1
        if required and not value:
            self.fail(field, "must not be empty", "supply a nonempty string")
        return value

    def finish(self, allow_trailing=False):
        if self.pos != len(self.data) and not allow_trailing:
            self.fail("payload", f"has {len(self.data) - self.pos} unexpected trailing byte(s)",
                      "remove the extra bytes or set the corresponding optional-field flag")


def validateTagPayload(code, payload, version=19, strict=True):
    """Validate the known top-level fields in a tag payload.

    Complex definition records whose inner formats vary by tag version are
    length-checked here and validated further by their dedicated encoders.
    Unknown extension codes remain opaque by design.
    """
    if isinstance(code, str):
        if code not in TAG_CODES:
            raise SWFBuildError(f"Unknown SWF tag name {code!r}. Fix: use a name from TAG_CODES or a numeric tag code.")
        code = TAG_CODES[code]
    if isinstance(code, bool) or not isinstance(code, int) or not 0 <= code <= 1023:
        raise SWFBuildError(f"SWF tag code {code!r} is outside 0..1023. Fix: pass a valid 10-bit tag code.")
    if isinstance(version, bool) or not isinstance(version, int) or not 1 <= version <= 36:
        raise SWFBuildError(f"SWF version {version!r} is outside the supported 1..36 range. Fix: pass a supported version.")
    try:
        payload = bytes(payload)
    except (TypeError, ValueError) as exc:
        raise SWFBuildError(f"{TAG_NAMES.get(code, code)} payload must be bytes-like. Fix: encode its fields and pass the resulting bytes.") from exc
    r = _PayloadReader(code, payload)
    if code not in TAG_NAMES:
        return

    # Zero-payload control records and exact-size scalar records.
    exact_sizes = {0: 0, 1: 0, 5: 4, 9: 3, 28: 2, 41: 26, 63: 16,
                   65: 4, 66: 4, 69: 4, 74: 12}
    if code in exact_sizes:
        expected = exact_sizes[code]
        if len(r.data) != expected:
            if expected == 0:
                # End (0) and ShowFrame (1) carry no fields, so a payload can never be
                # a missing optional field: it is a stray record. A hand-written marker
                # such as bytes([1]) leaves 0x01 followed by the End header, which decodes
                # as an End header whose low length bits are 1, i.e. an End tag with a
                # one-byte payload. NSR refuses that file the same way the spec does.
                stray = int.from_bytes(r.data[:2], "little")
                r.fail("payload", f"must be empty: {r.name} carries no fields, and {len(r.data)} "
                                  f"byte(s) are present (decoded RECORDHEADER 0x{stray:04x} "
                                  f"is code {stray >> 6} with length {stray & 0x3f})",
                       f"emit the {r.name} record with add{r.name}() or tag({code}) inside the "
                       f"timeline and let movie()/buildSWF() close the file; never append bare "
                       f"marker bytes such as bytes([{code}])")
            else:
                r.fail("payload", f"has {len(r.data)} byte(s), expected exactly {expected}",
                       f"encode all required fields for {r.name}; omit any extra bytes")
        if code == 69:
            flags = int.from_bytes(r.data, "little")
            if flags & ~0x7F:
                if strict:
                    r.fail("Reserved", f"reserved FileAttributes bits are set (0x{flags & ~0x7F:08x})",
                           "clear reserved bits and use addFileAttributes for the defined flags")
                _LOGGER.warn(f"FileAttributes has reserved bits set (0x{flags & ~0x7f:08x}); continuing to inspect this authored file.")
        elif code == 74 and r.data[11] != 0:
            r.fail("Reserved", f"must be 0, got {r.data[11]}", "write 0 to the final reserved byte")
        elif code == 74:
            grid_fit = (r.data[2] >> 3) & 0x03
            if grid_fit == 3:
                r.fail("GridFit", "reserved value 3", "use 0 (none), 1 (pixel), or 2 (subpixel)")
            if r.data[2] & 0xA7:
                r.fail("Flags.Reserved", f"reserved bits are set (0x{r.data[2] & 0xA7:02x})", "clear all flag bits except advanced rendering and grid fit")
            _validate_finite_floats(r, r.data[3:11], "TextSettings.ThicknessSharpness")
        return

    # Fixed prefix fields plus NUL-terminated strings or variable data.
    if code in (4, 6, 7, 10, 11, 13, 14, 15, 17, 20, 21, 22, 23,
                24, 32, 33, 34, 35, 36, 37, 39, 46, 48, 56, 57, 58,
                59, 60, 61, 62, 64, 70, 71, 72, 73, 75, 76, 77, 82,
                83, 84, 86, 87, 88, 89, 90, 91, 93, 94):
        minimums = {
            4: 5, 6: 2, 7: 3, 10: 4, 11: 4, 13: 5, 14: 7, 15: 3,
            17: 7, 20: 7, 21: 2, 22: 2, 23: 2, 24: 0, 32: 2, 33: 4,
            34: 3, 35: 6, 36: 7, 37: 2, 39: 4, 46: 6, 48: 4, 56: 2,
            57: 4, 58: 1, 59: 3, 60: 10, 61: 4, 62: 6, 64: 2,
            70: 4, 71: 5, 72: 1, 73: 3, 75: 4, 76: 2, 77: 1, 82: 5,
            83: 2, 84: 6, 86: 2, 87: 6, 88: 5, 89: 2, 90: 10,
            91: 2, 93: 2, 94: 4,
        }
        minimum = minimums.get(code, 0)
        if len(r.data) < minimum:
            r.fail("payload", f"is {len(r.data)} byte(s); requires at least {minimum}",
                   "supply the tag's required fixed fields before its variable data")

    if code == 4:  # PlaceObject (SWF 1)
        r.word("CharacterID")
        r.word("Depth")
        _read_matrix_field(r)
        if r.pos < len(r.data):
            _read_color_transform_field(r, alpha=False)
        r.finish()
    elif code in (6, 21):  # DefineBits / DefineBitsJPEG2
        r.word("CharacterID")
        if r.pos == len(r.data):
            r.fail("ImageData", "is empty", "append the encoded JPEG image bytes")
    elif code == 8:  # JPEGTables
        # Empty tables are used by some encoders when every JPEG carries its
        # own headers; retain the record and let image decoding decide later.
        pass
    elif code == 19:  # SoundStreamBlock (codec-specific opaque data)
        if not r.data:
            r.fail("StreamSoundData", "is empty", "append the encoded stream packet")
    elif code in (20, 36):  # DefineBitsLossless / DefineBitsLossless2
        r.word("CharacterID")
        format_id = r.byte("BitmapFormat")
        allowed_formats = (3, 5) if code == 36 else (3, 4, 5)
        if format_id not in allowed_formats:
            r.fail("BitmapFormat", f"reserved value {format_id}", "use a format supported by this lossless bitmap tag")
        width = r.word("BitmapWidth")
        height = r.word("BitmapHeight")
        if width == 0 or height == 0:
            r.fail("BitmapDimensions", f"must be positive, got {width}x{height}", "set nonzero width and height")
        table_count = r.byte("BitmapColorTableSize") + 1 if format_id == 3 else 0
        if r.pos == len(r.data):
            r.fail("ZlibBitmapData", "is empty", "append the compressed lossless bitmap data")
        bytes_per_pixel = 4 if code == 36 or format_id == 5 else 3
        if format_id == 3:
            expected_size = table_count * bytes_per_pixel + ((width + 3) & ~3) * height
        elif format_id == 4:
            expected_size = ((width * 2 + 3) & ~3) * height
        else:
            expected_size = width * height * bytes_per_pixel
        if expected_size > 128 * 1024 * 1024:
            r.fail("BitmapDimensions", f"decoded bitmap needs {expected_size} bytes", "reduce dimensions so the lossless image stays within 128 MiB")
        try:
            decoder = zlib.decompressobj()
            decoded = decoder.decompress(r.data[r.pos:], expected_size + 1)
            if len(decoded) > expected_size or decoder.unconsumed_tail:
                r.fail("ZlibBitmapData", f"expands beyond the expected {expected_size} bytes", "rebuild the image data with matching dimensions and pixel format")
            decoded += decoder.flush()
        except zlib.error as exc:
            r.fail("ZlibBitmapData", f"cannot be decompressed ({exc})", "encode the bitmap data as a valid zlib stream")
        if len(decoded) != expected_size:
            r.fail("ZlibBitmapData", f"decodes to {len(decoded)} bytes, expected {expected_size}", "make the compressed pixel data match its format and dimensions")
    elif code in (35, 90):  # DefineBitsJPEG3 / DefineBitsJPEG4
        r.word("CharacterID")
        image_alpha_offset = r.dword("AlphaDataOffset")
        if code == 90:
            r.word("DeblockingParameter")
        image_length = len(r.data) - r.pos
        if image_alpha_offset > image_length:
            r.fail("AlphaDataOffset", f"is {image_alpha_offset}, but only {image_length} image/alpha bytes remain", "set it to the JPEG image byte count")
        if image_alpha_offset == 0 or image_alpha_offset == image_length:
            r.fail("ImageData/AlphaData", "JPEG image or compressed alpha data is empty", "include both JPEG data and compressed alpha data")
    elif code == 46:  # DefineMorphShape
        _validate_morph_shape(r, version, shape2=False, strict=strict)
    elif code == 84:  # DefineMorphShape2
        _validate_morph_shape(r, version, shape2=True, strict=strict)
    elif code == 10:  # DefineFont
        _validate_define_font1(r)
    elif code in (48, 75):  # DefineFont2 / DefineFont3
        _validate_define_font2(r, version, code == 75, strict=strict)
    elif code == 91:  # DefineFont4
        _validate_define_font4(r)
    elif code == 24:  # Protect
        if r.data:
            reserved = r.word("Reserved")
            if reserved != 0:
                r.fail("Reserved", f"must be 0, got {reserved}", "write the required zero UI16 before the password")
            r.string("Password", required=False)
            r.finish()
    elif code == 23:  # DefineButtonCxform
        r.word("ButtonID")
        if r.pos == len(r.data):
            r.fail("ColorTransforms", "must contain at least one CXFORM", "append a button color transform")
        index = 0
        while r.pos < len(r.data):
            _read_color_transform_field(r, f"ColorTransforms[{index}]", alpha=False)
            index += 1
        r.finish()
    elif code in (13, 62):  # DefineFontInfo / DefineFontInfo2
        _validate_font_info(r, version, with_language=(code == 62))
    elif code == 73:  # DefineFontAlignZones
        r.word("FontID")
        hint = r.byte("CSMTableHint")
        if hint >> 6 == 3:
            r.fail("CSMTableHint.Thickness", "reserved value 3", "use 0 (thin), 1 (medium), or 2 (thick)")
        if hint & 0x3F:
            r.fail("CSMTableHint.Reserved", f"must be 0, got 0x{hint & 0x3F:02x}", "clear the lower six reserved bits")
        index = 0
        while r.pos < len(r.data):
            count = r.byte(f"Zone[{index}].NumZoneData")
            if count != 2:
                r.fail(f"Zone[{index}].NumZoneData", f"must be 2, got {count}", "encode the horizontal and vertical zone pair")
            r.take(8, f"Zone[{index}].Data")
            reserved = r.byte(f"Zone[{index}].Reserved")
            # Authored SWFs in the corpus use both 0x00 and 0x03 here; players
            # ignore these reserved bits. Reject only bits outside the field.
            if reserved & 0xFC:
                r.fail(f"Zone[{index}].Reserved", f"reserved high bits are set (0x{reserved:02x})", "clear the upper six bits")
            index += 1
    elif code in (11, 33):  # DefineText / DefineText2
        _validate_static_text(r, alpha=(code == 33))
    elif code in (2, 22, 32, 83):  # DefineShape generations 1-4
        shape_version = {2: 1, 22: 2, 32: 3, 83: 4}[code]
        _validate_shape(r, shape_version, version, strict=strict)
    elif code == 37:  # DefineEditText
        _validate_edit_text(r, version, strict=strict)
    elif code == 40:  # NameCharacter
        r.word("CharacterID")
        r.string("Name")
        r.finish()
    elif code in (56, 57, 71):
        _validate_asset_import_export(r, code)
    elif code == 12:  # DoAction
        _validate_avm1_actions(r.data, r.name, "Actions")
    elif code == 59:  # DoInitAction
        r.word("SpriteID")
        _validate_avm1_actions(r.data[r.pos:], r.name, "Actions")
    elif code == 14:  # DefineSound
        r.word("SoundID")
        sound_format = r.byte("SoundFormat")
        _validate_sound_format(r, sound_format, "SoundFormat")
        r.dword("SoundSampleCount")
        if r.pos == len(r.data):
            r.fail("SoundData", "is empty", "append encoded audio bytes")
    elif code == 15:  # StartSound
        r.word("SoundID")
        _validate_sound_info(r)
        r.finish()
    elif code == 17:  # DefineButtonSound
        r.word("ButtonID")
        for index in range(4):
            sound_id = r.word(f"ButtonSound[{index}].SoundID")
            if sound_id:
                _validate_sound_info(r)
        r.finish()
    elif code == 7:  # DefineButton
        r.word("ButtonID")
        record_index = 0
        while True:
            flags = r.byte(f"ButtonRecord[{record_index}].Flags")
            if flags == 0:
                break
            if flags & 0xF0:
                r.fail(f"ButtonRecord[{record_index}].Flags.Reserved", f"reserved bits set (0x{flags & 0xf0:02x})", "clear the upper four bits")
            if flags & 0x0F == 0:
                r.fail(f"ButtonRecord[{record_index}].Flags.State", "no button state is set", "set at least one of Up, Over, Down, or HitTest")
            r.word(f"ButtonRecord[{record_index}].CharacterID")
            r.word(f"ButtonRecord[{record_index}].PlaceDepth")
            _read_matrix_field(r, f"ButtonRecord[{record_index}].Matrix")
            # A legacy BUTTONRECORD carries no COLORTRANSFORM: DefineButton's color
            # comes from the separate DefineButtonCxform (tag 22). urinal.swf and
            # communicate.swf are FWS SWFv1 files with 87 and 118 tag-7 payloads, and
            # reading the record as Flags/CharacterID/PlaceDepth/Matrix lands every one
            # of them exactly on its zero CharacterEndFlag (the tail then begins with
            # the authored action bytes, e.g. 81 02 00 20 00 00), while demanding a
            # color transform consumes a record's terminator and leaves the following
            # record's first bytes as garbage. ../RuffleTrace/swf/src/read.rs:858-871
            # reads the color transform only for BUTTONRECORD2 (version >= 2).
            record_index += 1
        if record_index == 0:
            r.fail("ButtonRecords", "must contain at least one BUTTONRECORD", "add at least one character state before the zero terminator")
        if r.pos < len(r.data):
            _validate_avm1_actions(r.data[r.pos:], r.name, "Actions")
            r.pos = len(r.data)
        r.finish()
    elif code == 34:  # DefineButton2
        _validate_define_button2(r, version, strict=strict)
    elif code in (18, 45):  # SoundStreamHead / SoundStreamHead2
        playback = r.byte("PlaybackSoundFormat")
        _validate_sound_format(r, playback, "PlaybackSoundFormat")
        stream = r.byte("StreamSoundFormat")
        compression = _validate_sound_format(r, stream, "StreamSoundFormat")
        r.word("StreamSoundSampleCount")
        if compression == 2:
            r.take(2, "MP3LatencySeek", "include the signed UI16 MP3 seek value")
        r.finish()
    elif code == 60:  # DefineVideoStream
        r.word("CharacterID")
        r.word("NumFrames")
        width = r.word("Width")
        height = r.word("Height")
        if width == 0 or height == 0:
            r.fail("Dimensions", f"must be positive, got {width}x{height}", "set nonzero pixel dimensions")
        flags = r.byte("VideoFlags")
        if flags & 0xF0:
            r.fail("VideoFlags.Reserved", f"must be 0, got 0x{flags & 0xF0:02x}", "clear the high four reserved bits")
        if ((flags >> 1) & 7) >= 6:
            r.fail("VideoFlags.Deblocking", f"reserved value {(flags >> 1) & 7}", "use deblocking values 0 through 5")
        codec = r.byte("CodecID")
        if codec not in (2, 3, 4, 5, 6):
            r.fail("CodecID", f"unsupported value {codec}", "use a defined codec ID from 2 through 6")
        if codec == 3 and version < 7 or codec in (4, 5) and version < 8:
            r.fail("CodecID", f"codec {codec} is not supported in SWF {version}", "raise the SWF version or choose an older video codec")
        r.finish()
    elif code == 61:  # VideoFrame
        r.word("StreamID")
        r.word("FrameNum")
        if r.pos == len(r.data):
            r.fail("VideoData", "is empty", "append the encoded video packet")
    elif code == 89:  # StartSound2
        r.string("SoundClassName")
        _validate_sound_info(r)
        r.finish()
    elif code == 43:  # FrameLabel
        r.string("Name")
        if r.pos < len(r.data):
            anchor = r.byte("NamedAnchorFlag")
            if anchor not in (0, 1):
                r.fail("NamedAnchorFlag", f"must be 0 or 1, got {anchor}", "use 0 or 1")
        r.finish()
    elif code == 58:  # EnableDebugger
        # Some authored SWFs include the two zero bytes used by Protect before
        # the password, although Adobe describes this as a bare STRING.
        if r.data.startswith(b"\0\0") and len(r.data) > 2:
            r.pos = 2
        r.string("Password", required=False)
        r.finish()
    elif code == 64:  # EnableDebugger2
        reserved = r.word("Reserved")
        if reserved != 0:
            if strict:
                r.fail("Reserved", f"must be 0, got {reserved}", "write 0 to the reserved UI16")
            _LOGGER.warn(f"{r.name}.Reserved is {reserved}, not zero; continuing to inspect this authored tag for reader compatibility.")
        r.string("Password", required=False)
        r.finish()
    elif code == 65:  # ScriptLimits
        pass  # Both fields are unrestricted UI16 values.
    elif code == 69:  # FileAttributes
        pass
    elif code == 72:  # DoABC (raw ABC data)
        if not r.data:
            r.fail("ABCData", "is empty", "supply a complete ABC file after the tag header")
    elif code == 76:  # SymbolClass
        count = r.word("NumSymbols")
        for index in range(count):
            r.word(f"Symbol[{index}].CharacterID")
            r.string(f"Symbol[{index}].ClassName")
        r.finish()
    elif code == 77:  # Metadata
        r.string("Metadata", required=False)
        r.finish()
    elif code == 78:  # DefineScalingGrid
        r.word("CharacterID")
        _read_rect_field(r, "Splitter")
        r.finish()
    elif code == 82:  # DoABC2
        flags = r.dword("Flags")
        if flags & ~1:
            r.fail("Flags", f"reserved bits are set (0x{flags & ~1:x})", "only bit 0 (lazy initialize) is defined")
        r.string("Name", required=False)
        if r.pos == len(r.data):
            r.fail("ABCData", "is empty", "append the encoded ABC bytecode")
    elif code == 86:  # Scene/frame-label data, encoded U32 arrays
        _validate_scene_frame_labels(r)
    elif code == 87:  # DefineBinaryData
        r.word("CharacterID")
        reserved = r.dword("Reserved")
        if reserved != 0:
            r.fail("Reserved", f"must be 0, got {reserved}", "write 0 to the reserved UI32")
    elif code == 88:  # DefineFontName
        r.word("FontID")
        r.string("FontName", required=False)
        r.string("Copyright", required=False)
        r.finish()
    elif code == 93:  # EnableTelemetry
        if len(r.data) not in (2, 34):
            r.fail("PasswordHash", f"payload length is {len(r.data)}; expected 2 or 34 bytes",
                   "provide the 2-byte reserved field and optional 32-byte SHA-256 hash")
        if r.data[:2] != b"\0\0":
            r.fail("Reserved", "must be 0", "write 0 to both reserved bytes")
    elif code == 94:  # PlaceObject4
        _validate_place_object3_fields(r, has_amf=True, version=version, strict=strict)
    elif code == 70:  # PlaceObject3
        _validate_place_object3_fields(r, has_amf=False, version=version, strict=strict)
    elif code == 26:  # PlaceObject2
        _validate_place_object2_fields(r, version=version)
    elif code == 39:  # DefineSprite: recursively validate its child tag stream.
        r.word("SpriteID")
        frame_count = r.word("FrameCount")
        _validate_nested_tags(r.data, r.pos, expected_frames=frame_count, version=version, strict=strict)
        r.pos = len(r.data)
    elif code in (5, 28, 9, 1, 0, 41, 63, 65, 66, 69, 74, 78):
        pass  # Already fully validated above.


def _validate_asset_import_export(r, code):
    if code == 56:  # ExportAssets
        count = r.word("Count")
    else:
        r.string("URL")
        if code == 71:
            reserved = r.take(2, "Reserved")
            if reserved != b"\x01\x00":
                r.fail("Reserved", f"must be 01 00, got {reserved.hex(' ')}", "write the ImportAssets2 reserved bytes as 0x01, 0x00")
        count = r.word("Count")
    for index in range(count):
        r.word(f"Asset[{index}].CharacterID")
        r.string(f"Asset[{index}].Name")
    r.finish()


def _validate_morph_shape(r, version, shape2, strict=True):
    r.word("CharacterID")
    _read_rect_field(r, "StartBounds")
    _read_rect_field(r, "EndBounds")
    if shape2:
        _read_rect_field(r, "StartEdgeBounds")
        _read_rect_field(r, "EndEdgeBounds")
        flags = r.byte("MorphShapeFlags")
        if flags & 0xFC:
            r.fail("MorphShapeFlags.Reserved", f"reserved bits set (0x{flags & 0xfc:02x})", "clear bits 2 through 7")
    offset = r.dword("Offset")
    remaining = len(r.data) - r.pos
    if offset > remaining:
        if strict:
            r.fail("Offset", f"points {offset} byte(s) forward with only {remaining} bytes remaining", "include both morph edge streams and correct the EndEdges offset")
        _LOGGER.warn(f"{r.name}.Offset points beyond the payload; locating EndEdges from the StartEdges terminator for authored-file compatibility.")
    offset_base = r.pos
    end_edges = offset_base + offset
    fill_count = _read_morph_style_count(r, shape2, "MorphFillStyles.Count")
    for index in range(fill_count):
        _read_morph_fill_style(r, shape2, version, f"MorphFillStyles[{index}]", strict=strict)
    line_count = _read_morph_style_count(r, shape2, "MorphLineStyles.Count")
    for index in range(line_count):
        _read_morph_line_style(r, shape2, version, f"MorphLineStyles[{index}]", strict=strict)
    if end_edges < r.pos or end_edges > len(r.data):
        if strict:
            r.fail("Offset", f"EndEdges offset resolves to {end_edges}, before style tables end at {r.pos}", "recalculate Offset from the byte after the UI32 Offset field")
        _LOGGER.warn(f"{r.name}.Offset points inside the style tables; locating EndEdges from the StartEdges terminator for authored-file compatibility.")
        start_count, start_length = _validate_glyph_shape(r.data[r.pos:], r.name, "StartEdges", return_length=True, allow_trailing=True)
        end_edges = r.pos + start_length
    else:
        start_edges_data = r.data[r.pos:end_edges]
        start_count, start_length = _validate_glyph_shape(start_edges_data, r.name, "StartEdges", return_length=True, allow_trailing=not strict)
        if start_length != len(start_edges_data):
            if strict:
                r.fail("Offset", f"StartEdges terminates after {start_length} byte(s), but Offset spans {len(start_edges_data)}", "recalculate Offset to point at the EndEdges bit-width byte")
            _LOGGER.warn(f"{r.name}.Offset does not match the StartEdges terminator; using the parsed edge boundary for compatibility.")
            end_edges = r.pos + start_length
    end_edges_data = r.data[end_edges:]
    try:
        end_count = _validate_glyph_shape(end_edges_data, r.name, "EndEdges", only_edges=strict, allow_trailing=not strict)
    except SWFBuildError:
        if strict:
            raise
        _LOGGER.warn(f"{r.name}.EndEdges contains non-spec records; accepting the complete shape stream for reader compatibility.")
        end_count = _validate_glyph_shape(end_edges_data, r.name, "EndEdges", only_edges=False, allow_trailing=True)
    if start_count != end_count:
        r.fail("EdgeCount", f"StartEdges has {start_count} edge(s), EndEdges has {end_count}", "encode matching edge record counts for both morph states")
    r.pos = len(r.data)


def _read_morph_style_count(r, extended, field):
    count = r.byte(field)
    if count == 0xFF and extended:
        count = r.word(field + ".Extended")
    return count


def _read_morph_fill_style(r, shape2, version, field, strict=True):
    kind = r.byte(field + ".Type")
    if kind == 0:
        r.take(8, field + ".StartEndColor", "include both start and end RGBA colors")
    elif kind in (0x10, 0x12, 0x13):
        if kind == 0x13 and (not shape2 or version < 8):
            if strict:
                r.fail(field + ".Type", "focal gradients require DefineMorphShape2 in SWF 8+", "use a linear/radial gradient or raise both versions")
            _LOGGER.warn(f"{r.name}.{field}: focal gradient predates its SWF version gate; accepting for authored-file compatibility.")
        _read_matrix_field(r, field + ".StartMatrix")
        _read_matrix_field(r, field + ".EndMatrix")
        flags = r.byte(field + ".GradientFlags")
        spread = flags >> 6
        interpolation = (flags >> 4) & 3
        count = flags & 0x0F
        if spread == 3 or interpolation > 1:
            r.fail(field + ".GradientFlags", f"reserved spread/interpolation values in 0x{flags:02x}", "use defined spread and interpolation modes")
        if not 1 <= count <= 8:
            r.fail(field + ".GradientFlags.NumGradients", f"must be 1..8, got {count}", "include one through eight gradient records")
        for index in range(count):
            r.take(10, f"{field}.Gradient[{index}]", "include start ratio/RGBA and end ratio/RGBA")
        if kind == 0x13:
            r.take(4, field + ".StartEndFocalPoint", "include both signed 8.8 focal points")
    elif 0x40 <= kind <= 0x43:
        r.word(field + ".BitmapID")
        _read_matrix_field(r, field + ".StartMatrix")
        _read_matrix_field(r, field + ".EndMatrix")
    else:
        r.fail(field + ".Type", f"unknown morph fill type 0x{kind:02x}", "use solid, gradient, focal gradient, or bitmap fill type")


def _read_morph_line_style(r, shape2, version, field, strict=True):
    r.word(field + ".StartWidth")
    r.word(field + ".EndWidth")
    if not shape2:
        r.take(8, field + ".StartEndColor", "include both start and end RGBA colors")
        return
    flags = r.word(field + ".Flags")
    if flags & 0xF800:
        r.fail(field + ".Flags.Reserved", f"reserved bits set (0x{flags & 0xF800:04x})", "clear reserved bits 11 through 15")
    start_cap = (flags >> 6) & 3
    join = (flags >> 4) & 3
    end_cap = (flags >> 8) & 3
    if start_cap == 3 or end_cap == 3 or join == 3:
        r.fail(field + ".Flags.Style", "reserved cap or join style", "use cap and join values from 0 through 2")
    if join == 2:
        r.word(field + ".MiterLimitFactor")
    if flags & 0x08:
        _read_morph_fill_style(r, True, version, field + ".FillStyle", strict=strict)
    else:
        r.take(8, field + ".StartEndColor", "include both start and end RGBA colors")


def _validate_font_info(r, version, with_language):
    r.word("FontID")
    name_length = r.byte("FontName.Length")
    r.take(name_length, "FontName.Bytes", "make the UI8 byte length match the encoded font name")
    flags = r.byte("FontFlags")
    if flags & 0xC0:
        r.fail("FontFlags.Reserved", f"reserved bits set (0x{flags & 0xC0:02x})", "clear bits 6 and 7")
    if with_language:
        r.byte("LanguageCode")
    code_width = 2 if flags & 0x01 else 1
    remaining = len(r.data) - r.pos
    if remaining % code_width:
        r.fail("CodeTable", f"{remaining} byte(s) is not divisible by code width {code_width}", "set HasWideCodes correctly and provide complete code entries")
    r.pos = len(r.data)


def _validate_define_font1(r):
    r.word("FontID")
    offsets_start = r.pos
    first = r.word("GlyphOffset[0]")
    if first & 1:
        r.fail("GlyphOffset[0]", f"offset {first} is not divisible by two", "use a glyph count times the two-byte offset width")
    glyph_count = first // 2
    if glyph_count == 0:
        r.finish()
        return
    if first != glyph_count * 2 or offsets_start + first > len(r.data):
        r.fail("GlyphOffsetTable", f"first offset {first} does not fit a {glyph_count}-entry table", "make the first offset equal the complete UI16 offset-table size")
    offsets = [first]
    for index in range(1, glyph_count):
        offsets.append(r.word(f"GlyphOffset[{index}]"))
    table_end = r.pos - offsets_start
    previous = table_end
    for index, offset in enumerate(offsets):
        if offset < table_end or offset < previous or offsets_start + offset >= len(r.data):
            r.fail(f"GlyphOffset[{index}]", f"offset {offset} is out of range or precedes the previous glyph", "use increasing offsets from the start of the offset table")
        end = offsets[index + 1] if index + 1 < glyph_count else len(r.data) - offsets_start
        _validate_glyph_shape(r.data[offsets_start + offset:offsets_start + end], r.name, f"Glyph[{index}]")
        previous = offset
    r.pos = len(r.data)


def _validate_define_font2(r, version, font3, strict=True):
    r.word("FontID")
    flags = r.byte("FontFlags")
    language = r.byte("LanguageCode")
    name_length = r.byte("FontName.Length")
    r.take(name_length, "FontName.Bytes", "make the UI8 length match the encoded font name")
    glyph_count = r.word("NumGlyphs")
    wide_offsets = bool(flags & 0x08)
    wide_codes = bool(flags & 0x04)
    has_layout = bool(flags & 0x80)
    if flags & 0x20 and version < 7:
        if strict:
            r.fail("FontFlags.SmallText", f"requires SWF 7+, got {version}", "raise the SWF version or clear SmallText")
        _LOGGER.warn(f"{r.name}.FontFlags.SmallText: field predates SWF 7; accepting for authored-file compatibility.")
    offset_width = 4 if wide_offsets else 2
    offsets_start = r.pos
    if glyph_count:
        offsets = [r.dword(f"OffsetTable[{i}]") if wide_offsets else r.word(f"OffsetTable[{i}]")
                   for i in range(glyph_count)]
        code_table_offset = r.dword("CodeTableOffset") if wide_offsets else r.word("CodeTableOffset")
        minimum_data_offset = (glyph_count + 1) * offset_width
        if offsets[0] < minimum_data_offset:
            r.fail("OffsetTable[0]", f"offset {offsets[0]} overlaps the {minimum_data_offset}-byte offset table", "set glyph offsets relative to the start of the offset table")
        if code_table_offset < minimum_data_offset or offsets[-1] >= code_table_offset:
            r.fail("CodeTableOffset", f"offset {code_table_offset} does not follow the glyph shape table", "place the code table after every glyph shape")
        for i, offset in enumerate(offsets):
            end = offsets[i + 1] if i + 1 < glyph_count else code_table_offset
            if offset >= end or offsets_start + end > len(r.data):
                r.fail(f"OffsetTable[{i}]", f"glyph span {offset}..{end} is invalid", "use increasing in-range glyph offsets")
            _validate_glyph_shape(r.data[offsets_start + offset:offsets_start + end], r.name, f"Glyph[{i}]")
        code_width = 2 if wide_codes else 1
        code_start = offsets_start + code_table_offset
        code_end = code_start + glyph_count * code_width
        if code_end > len(r.data):
            r.fail("CodeTable", f"needs {glyph_count * code_width} bytes, only {len(r.data) - code_start} remain", "include one code per glyph")
        codes = [int.from_bytes(r.data[code_start + i * code_width:code_start + (i + 1) * code_width], "little")
                 for i in range(glyph_count)]
        if codes != sorted(codes):
            r.fail("CodeTable", "character codes are not sorted in ascending order", "sort the code table to match glyph order")
        r.pos = code_end
    else:
        # Producers differ on whether the empty-font offset field is present.
        if r.pos + offset_width <= len(r.data):
            r.take(offset_width, "CodeTableOffset")

    if has_layout:
        r.take(6, "FontAscentDescentLeading")
        r.take(glyph_count * 2, "FontAdvanceTable", "include one SI16 advance for each glyph")
        if r.pos < len(r.data):
            for index in range(glyph_count):
                _read_rect_field(r, f"FontBoundsTable[{index}]")
            if r.pos < len(r.data):
                count = r.word("KerningCount")
                code_width = 2 if wide_codes else 1
                r.take(count * (2 * code_width + 2), "FontKerningTable", "include both character codes and the SI16 adjustment for each pair")
    if r.pos < len(r.data) and not strict:
        _LOGGER.warn(f"{r.name}: ignoring {len(r.data) - r.pos} trailing byte(s) after the declared font fields for reader compatibility.")
        r.pos = len(r.data)
    r.finish()


def _validate_define_font4(r):
    r.word("FontID")
    flags = r.byte("FontFlags")
    if flags & 0xF8:
        r.fail("FontFlags.Reserved", f"reserved bits set (0x{flags & 0xf8:02x})", "clear bits 3 through 7")
    r.string("FontName", required=False)
    if flags & 0x04 and r.pos == len(r.data):
        r.fail("FontData", "is empty although HasFontData is set", "append the embedded CFF/OpenType font data")
    if not flags & 0x04:
        r.finish()


def _validate_define_button2(r, version, strict=True):
    r.word("ButtonID")
    flags = r.byte("ButtonFlags")
    if flags & 0xFE:
        r.fail("ButtonFlags.Reserved", f"reserved bits set (0x{flags & 0xfe:02x})", "retain only TrackAsMenu in bit 0")
    action_offset_pos = r.pos
    action_offset = r.word("ActionOffset")
    record_index = 0
    while True:
        button_flags = r.byte(f"ButtonRecord[{record_index}].Flags")
        if button_flags == 0:
            break
        if button_flags & 0xC0:
            r.fail(f"ButtonRecord[{record_index}].Flags.Reserved", f"reserved bits set (0x{button_flags & 0xc0:02x})", "clear bits 6 and 7")
        if button_flags & 0x0F == 0:
            r.fail(f"ButtonRecord[{record_index}].Flags.State", "no button state is set", "set at least one of Up, Over, Down, or HitTest")
        r.word(f"ButtonRecord[{record_index}].CharacterID")
        r.word(f"ButtonRecord[{record_index}].PlaceDepth")
        _read_matrix_field(r, f"ButtonRecord[{record_index}].Matrix")
        _read_color_transform_field(r, f"ButtonRecord[{record_index}].ColorTransform", alpha=True)
        if button_flags & 0x10:
            count = r.byte(f"ButtonRecord[{record_index}].FilterList.Count")
            for filter_index in range(count):
                filter_id = r.byte(f"ButtonRecord[{record_index}].FilterList[{filter_index}].ID")
                if filter_id > 7:
                    r.fail(f"ButtonRecord[{record_index}].FilterList[{filter_index}].ID", f"unknown filter ID {filter_id}", "use a filter ID from 0 through 7")
                _validate_filter_payload(r, filter_id, filter_index)
        if button_flags & 0x20:
            blend = r.byte(f"ButtonRecord[{record_index}].BlendMode")
            if blend > 14:
                r.fail(f"ButtonRecord[{record_index}].BlendMode", f"reserved value {blend}", "use a blend mode from 0 through 14")
        record_index += 1
    if record_index == 0:
        if strict:
            r.fail("ButtonRecords", "must contain at least one BUTTONRECORD", "add at least one character state before the zero terminator")
        _LOGGER.warn(f"{r.name}.ButtonRecords is empty; retaining this authored button for reader compatibility.")
    if action_offset == 0:
        r.finish()
        return
    action_start = action_offset_pos + action_offset
    if action_start != r.pos:
        r.fail("ActionOffset", f"points to byte {action_start}, but button records end at byte {r.pos}", "recalculate ActionOffset from the start of its UI16 field")
    action_index = 0
    while r.pos < len(r.data):
        record_start = r.pos
        length = r.word(f"ButtonAction[{action_index}].CondActionSize")
        conditions = r.word(f"ButtonAction[{action_index}].Conditions")
        if conditions == 0:
            r.fail(f"ButtonAction[{action_index}].Conditions", "has no transition or key condition", "set at least one button transition bit")
        if length == 0:
            action_bytes = r.data[r.pos:]
            _validate_avm1_actions(action_bytes, r.name, f"ButtonAction[{action_index}].Actions")
            r.pos = len(r.data)
            break
        if length < 4:
            r.fail(f"ButtonAction[{action_index}].CondActionSize", f"must be 0 or at least 4, got {length}", "use 0 for the last action or include the four-byte header")
        record_end = record_start + length
        if record_end > len(r.data):
            r.fail(f"ButtonAction[{action_index}].CondActionSize", f"ends at byte {record_end}, beyond payload size {len(r.data)}", "correct the action size or append the complete action record")
        action_bytes = r.data[r.pos:record_end]
        _validate_avm1_actions(action_bytes, r.name, f"ButtonAction[{action_index}].Actions")
        r.pos = record_end
        action_index += 1
    r.finish()


def _validate_glyph_shape(data, tag_name, field, only_edges=False, return_length=False, allow_trailing=False):
    if not data:
        raise SWFBuildError(f"{tag_name}.{field}: glyph shape is empty. Fix: include its initial fill/line bit widths and EndShapeRecord.")
    fill_bits = data[0] >> 4
    line_bits = data[0] & 0x0F
    if only_edges and data[0] != 0:
        raise SWFBuildError(f"{tag_name}.{field}.NumFillBits/NumLineBits: must both be zero, got 0x{data[0]:02x}. Fix: write the EndEdges bit-width byte as 0.")
    bit = 8
    record_index = 0
    edge_count = 0
    while record_index <= min(len(data) * 8, 250000):
        edge, bit = _read_unsigned_bits(data, bit, 1, f"{field}.Record[{record_index}].TypeFlag", tag_name)
        if not edge:
            flags, bit = _read_unsigned_bits(data, bit, 5, f"{field}.Record[{record_index}].StateFlags", tag_name)
            if flags == 0:
                byte_end = (bit + 7) // 8
                if any(data[byte_end:]):
                    if not allow_trailing:
                        raise SWFBuildError(f"{tag_name}.{field}: nonzero bytes follow EndShapeRecord. Fix: trim the glyph stream at its terminator.")
                    _LOGGER.warn(f"{tag_name}.{field}: retaining {len(data) - byte_end} authored byte(s) after EndShapeRecord for reader compatibility.")
                return (edge_count, byte_end) if return_length else edge_count
            if only_edges:
                raise SWFBuildError(f"{tag_name}.{field}.StateChangeRecord: style changes are not permitted in EndEdges. Fix: encode only edge records in the end state.")
            if flags & 0x10:
                raise SWFBuildError(f"{tag_name}.{field}.StateNewStyles: is not valid in a font glyph SHAPE. Fix: remove NewStyles from the glyph records.")
            if flags & 1:
                move_bits, bit = _read_unsigned_bits(data, bit, 5, f"{field}.Record[{record_index}].MoveBits", tag_name)
                _, bit = _read_signed_bits(data, bit, move_bits, f"{field}.Record[{record_index}].MoveX", tag_name)
                _, bit = _read_signed_bits(data, bit, move_bits, f"{field}.Record[{record_index}].MoveY", tag_name)
            if flags & 2: _, bit = _read_unsigned_bits(data, bit, fill_bits, f"{field}.Record[{record_index}].FillStyle0", tag_name)
            if flags & 4: _, bit = _read_unsigned_bits(data, bit, fill_bits, f"{field}.Record[{record_index}].FillStyle1", tag_name)
            if flags & 8: _, bit = _read_unsigned_bits(data, bit, line_bits, f"{field}.Record[{record_index}].LineStyle", tag_name)
        else:
            edge_count += 1
            straight, bit = _read_unsigned_bits(data, bit, 1, f"{field}.Record[{record_index}].StraightFlag", tag_name)
            width_bits, bit = _read_unsigned_bits(data, bit, 4, f"{field}.Record[{record_index}].NumBits", tag_name)
            width = width_bits + 2
            if straight:
                general, bit = _read_unsigned_bits(data, bit, 1, f"{field}.Record[{record_index}].GeneralLineFlag", tag_name)
                if general:
                    _, bit = _read_signed_bits(data, bit, width, f"{field}.Record[{record_index}].DeltaX", tag_name)
                    _, bit = _read_signed_bits(data, bit, width, f"{field}.Record[{record_index}].DeltaY", tag_name)
                else:
                    vertical, bit = _read_unsigned_bits(data, bit, 1, f"{field}.Record[{record_index}].VertLineFlag", tag_name)
                    _, bit = _read_signed_bits(data, bit, width, f"{field}.Record[{record_index}].Delta{'Y' if vertical else 'X'}", tag_name)
            else:
                for label in ("ControlDeltaX", "ControlDeltaY", "AnchorDeltaX", "AnchorDeltaY"):
                    _, bit = _read_signed_bits(data, bit, width, f"{field}.Record[{record_index}].{label}", tag_name)
        record_index += 1
    raise SWFBuildError(f"{tag_name}.{field}: record count exceeds the glyph payload. Fix: repair the shape stream and include EndShapeRecord.")


# Fixtures that deliberately encode a bad If/Jump delta or an out-of-range target (the branch
# recovery and mid-record negatives prove NSR's own diagnosis, so the corpus gate skips only the
# action-jump check for them; every other payload check still runs).
VALIDATOR_EXCLUDE = {'avm1-branch-recovery-demo', 'avm1-branch-mid-record-demo'}
_VALIDATION_TARGET = ['']


def setValidationTarget(name):
    """Name the fixture being validated so name-keyed exclusions (VALIDATOR_EXCLUDE) can apply."""
    _VALIDATION_TARGET[0] = str(name)


def _validate_avm1_actions(data, tag_name, field):
    pos = 0
    index = 0
    saw_end = False
    record_offsets = []
    boundaries = set()
    while pos < len(data):
        opcode = data[pos]
        pos += 1
        if opcode == 0:
            saw_end = True
            if pos != len(data):
                _LOGGER.warn(f"{tag_name}.{field}[{index}]: ignoring {len(data) - pos} byte(s) after ActionEnd for reader compatibility. Fix: omit bytes after the terminal 0x00 action.")
            break
        if opcode < 0x80:
            boundaries.add(pos - 1)
            index += 1
            continue
        if pos + 2 > len(data):
            raise SWFBuildError(f"{tag_name}.{field}[{index}].Length: truncated UI16 action length. Fix: include both length bytes after opcode 0x{opcode:02x}.")
        length = int.from_bytes(data[pos:pos + 2], "little")
        pos += 2
        if pos + length > len(data):
            raise SWFBuildError(f"{tag_name}.{field}[{index}].Payload: declares {length} bytes, only {len(data) - pos} remain. Fix: correct this action's UI16 length or append its full payload.")
        record_offsets.append((pos - 3, length))
        boundaries.add(pos - 3)
        _validate_avm1_action_operands(data, pos, length, opcode, index, tag_name, field)
        pos += length
        index += 1
    if not saw_end:
        raise SWFBuildError(f"{tag_name}.{field}: missing ActionEnd. Fix: append the 0x00 terminator after the final action.")
    boundaries.add(pos - 1)
    _validate_avm1_jump_targets(data, record_offsets, boundaries, tag_name, field)


def _validate_avm1_action_operands(data, pos, length, opcode, index, tag_name, field):
    """Check the typed operands a long action carries (docs/swf-spec-19.txt:1923-1937).

    ActionPush (0x96) is the one place a fixture can silently author a bad operand: its payload is
    a run of Type/value pairs, and a Python octal escape such as b'\\020\\0' (0o20 = 0x10) hides a
    type marker NSR then rejects as an invalid operand shape ("action 150 violates its resolved
    operand shape", src/session_avm1_actions.cpp:1297).
    """
    if opcode != 0x96:
        return
    # Like the jump-target check, this runs only when the corpus gate has named the fixture,
    # so the negative Push fixtures can be excluded by name.
    if not _VALIDATION_TARGET[0] or _VALIDATION_TARGET[0] in VALIDATOR_EXCLUDE:
        return
    typed = pos
    while typed < pos + length:
        kind = data[typed]
        typed += 1
        if kind == 0:
            end = data.find(b"\0", typed, pos + length)
            if end < 0:
                raise SWFBuildError(f"{tag_name}.{field}[{index}].ActionPush.String: the literal is not NUL-terminated inside the {length}-byte payload. Fix: write b'\x00' + b'20\x00'; the shorthand b'\020\0' is Python octal 0o20 = 0x10, which decodes as a stray type marker.")
            typed = end + 1
        elif kind == 1:
            typed += 4
        elif kind in (2, 3):
            continue
        elif kind in (4, 5, 8):
            typed += 1
        elif kind == 6:
            typed += 8
        elif kind == 7:
            typed += 4
        elif kind == 9:
            typed += 2
        else:
            raise SWFBuildError(f"{tag_name}.{field}[{index}].ActionPush.Type: type marker 0x{kind:02x} is outside the defined 0..9 set (docs/swf-spec-19.txt:1923-1937: 0 string, 1 float, 2 null, 3 undefined, 4 register, 5 boolean, 6 double, 7 integer, 8 constant8, 9 constant16). Fix: write b'\\0' + b'<value>\\0' for a string literal; b'\\020\\0' is Python octal 0o20.")
    if typed != pos + length:
        raise SWFBuildError(f"{tag_name}.{field}[{index}].ActionPush: operands overrun the declared {length}-byte payload by {typed - pos - length} byte(s). Fix: make the ACTIONRECORD length cover every Type/value pair.")


def _validate_avm1_jump_targets(data, record_offsets, boundaries, tag_name, field):
    """Require every If/Jump delta to land on a record boundary (src/session_avm1_actions.cpp branch()).

    NSR computes target = record offset + 3 + payload size + delta and stops the frame script when
    that lands mid-record ("branch target is not an action boundary" log line), which is what a
    hand-authored limiter fixture hits after any payload edit. Fixtures that deliberately encode a
    bad target (tests/make_fixtures.py VALIDATOR_EXCLUDE) are skipped by name instead.
    """
    # Authoring-time calls (actionBlock/addDoAction inside make_fixtures) have no fixture name yet,
    # and the negative branch fixtures are excluded by name; the whole-file corpus gate supplies
    # the name via setValidationTarget() and enforces this strictly.
    if not _VALIDATION_TARGET[0] or _VALIDATION_TARGET[0] in VALIDATOR_EXCLUDE:
        return
    for offset, length in record_offsets:
        opcode = data[offset]
        if (opcode not in (0x9d, 0x99)) or length != 2:
            continue
        delta = int.from_bytes(data[offset + 3:offset + 5], "little")
        target = offset + 3 + length + delta
        if target in boundaries:
            continue
        nearest = min(boundaries, key=lambda b: abs(b - target))
        raise SWFBuildError(f"[{_VALIDATION_TARGET[0] or '?'}] {tag_name}.{field} at action offset {offset}: delta {delta} targets byte {target}, "
                            f"mid-record (nearest boundary is {nearest}). Fix: set the delta to {nearest - offset - 3 - length} "
                            "so the branch lands on the next action header (src/session_avm1_actions.cpp branch()).")


def _validate_sound_format(r, flags, field):
    compression = flags >> 4
    if compression not in (0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11):
        r.fail(field + ".Compression", f"reserved value {compression}", "use a defined SWF audio compression ID")
    return compression


def _validate_sound_info(r):
    flags = r.byte("SoundInfo.Flags")
    if flags & 0xC0:
        r.fail("SoundInfo.Reserved", f"reserved bits are set (0x{flags & 0xC0:02x})", "clear the top two bits")
    # Bits 4 and 5 are independent SyncStop and SyncNoMultiple flags; both
    # may be set and Ruffle maps the combined value to its Stop event.
    if flags & 0x01: r.dword("SoundInfo.InPoint")
    if flags & 0x02: r.dword("SoundInfo.OutPoint")
    if flags & 0x04: r.word("SoundInfo.LoopCount")
    if flags & 0x08:
        count = r.byte("SoundInfo.EnvelopePointCount")
        for index in range(count):
            r.dword(f"SoundInfo.Envelope[{index}].Position")
            r.word(f"SoundInfo.Envelope[{index}].LeftLevel")
            r.word(f"SoundInfo.Envelope[{index}].RightLevel")


def _read_encoded_u32(data, pos, field, tag_name):
    value = 0
    for index in range(5):
        if pos >= len(data):
            raise SWFBuildError(f"{tag_name}.{field}: truncated EncodedU32. Fix: provide all bytes for this count or offset.")
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7F) << (index * 7)
        if byte & 0x80 == 0:
            return value, pos
    raise SWFBuildError(f"{tag_name}.{field}: EncodedU32 exceeds five bytes. Fix: use a valid U32 value.")


def _validate_scene_frame_labels(r):
    tag = r.name
    count, pos = _read_encoded_u32(r.data, r.pos, "SceneCount", tag)
    for i in range(count):
        _, pos = _read_encoded_u32(r.data, pos, f"Scene[{i}].Offset", tag)
        end = r.data.find(b"\0", pos)
        if end < 0:
            r.fail(f"Scene[{i}].Name", "is not NUL-terminated", "append a 0x00 terminator")
        pos = end + 1
    count, pos = _read_encoded_u32(r.data, pos, "FrameLabelCount", tag)
    for i in range(count):
        _, pos = _read_encoded_u32(r.data, pos, f"FrameLabel[{i}].FrameNumber", tag)
        end = r.data.find(b"\0", pos)
        if end < 0:
            r.fail(f"FrameLabel[{i}].Name", "is not NUL-terminated", "append a 0x00 terminator")
        pos = end + 1
    if pos != len(r.data):
        r.fail("payload", f"has {len(r.data) - pos} trailing byte(s)", "remove bytes after the final frame label")


def _validate_nested_tags(data, pos, expected_frames=None, version=19, strict=True):
    frame_count = 0
    while pos < len(data):
        if pos + 2 > len(data):
            raise SWFBuildError("DefineSprite.Tags: truncated tag header. Fix: append a complete child tag record and End tag.")
        header = int.from_bytes(data[pos:pos + 2], "little")
        pos += 2
        code, length = header >> 6, header & 0x3F
        if length == 63:
            if pos + 4 > len(data):
                raise SWFBuildError("DefineSprite.Tags: truncated long tag length. Fix: add the complete UI32 length field.")
            length = int.from_bytes(data[pos:pos + 4], "little")
            pos += 4
        end = pos + length
        if end > len(data):
            raise SWFBuildError(f"DefineSprite.Tags[{TAG_NAMES.get(code, code)}]: payload runs past the sprite. Fix: correct its tag length.")
        validateTagPayload(code, data[pos:end], version=version, strict=strict)
        if code == 1:
            frame_count += 1
        pos = end
        if code == 0:
            if pos != len(data):
                padding = data[pos:]
                if any(padding):
                    raise SWFBuildError("DefineSprite.Tags: nonzero bytes follow End. Fix: remove records after End and correct the sprite tag length.")
                _LOGGER.warn(
                    f"DefineSprite.Tags: ignoring {len(padding)} zero padding byte(s) after End "
                    "for compatibility with authored SWFs. Fix: omit bytes after the nested End tag."
                )
            if expected_frames is not None and frame_count != expected_frames:
                _LOGGER.warn(f"DefineSprite.FrameCount declares {expected_frames}, but its tag stream has {frame_count} ShowFrame tag(s); retaining this authored stream for reader compatibility. Fix: make the count and child timeline agree.")
            return
    raise SWFBuildError("DefineSprite.Tags: missing End tag. Fix: append addEnd() to the sprite's tag list.")


def _read_unsigned_bits(data, bit_pos, width, field, tag_name):
    if bit_pos + width > len(data) * 8:
        raise SWFBuildError(f"{tag_name}.{field}: bit field is truncated. Fix: add the full encoded field.")
    if width == 0:
        return 0, bit_pos
    start_byte = bit_pos >> 3
    shift = bit_pos & 7
    byte_count = (shift + width + 7) >> 3
    chunk = int.from_bytes(data[start_byte:start_byte + byte_count], "big")
    extra_bits = byte_count * 8 - shift - width
    value = (chunk >> extra_bits) & ((1 << width) - 1)
    return value, bit_pos + width


def _read_signed_bits(data, bit_pos, width, field, tag_name):
    if width == 0:
        return 0, bit_pos
    value, bit_pos = _read_unsigned_bits(data, bit_pos, width, field, tag_name)
    if value & (1 << (width - 1)):
        value -= 1 << width
    return value, bit_pos


def _validate_static_text(r, alpha):
    r.word("CharacterID")
    _read_rect_field(r, "TextBounds")
    _read_matrix_field(r, "TextMatrix")
    glyph_bits = r.byte("GlyphBits")
    advance_bits = r.byte("AdvanceBits")
    if glyph_bits > 32:
        r.fail("GlyphBits", f"must be at most 32, got {glyph_bits}", "use a 0..32 bit width")
    if advance_bits > 32:
        r.fail("AdvanceBits", f"must be at most 32, got {advance_bits}", "use a 0..32 bit width")
    record_number = 0
    while True:
        flags = r.byte(f"TextRecord[{record_number}].Flags")
        if flags == 0:
            break
        if flags & 0x80 == 0:
            r.fail(f"TextRecord[{record_number}].TextRecordType", "must be 1", "set the high TextRecordType bit")
        if flags & 0x70:
            r.fail(f"TextRecord[{record_number}].Reserved", f"reserved bits set (0x{flags & 0x70:02x})", "clear bits 4 through 6")
        has_font = bool(flags & 0x08)
        if has_font:
            r.word(f"TextRecord[{record_number}].FontID")
        if flags & 0x04:
            r.take(4 if alpha else 3, f"TextRecord[{record_number}].Color")
        if flags & 0x01:
            r.take(2, f"TextRecord[{record_number}].XOffset")
        if flags & 0x02:
            r.take(2, f"TextRecord[{record_number}].YOffset")
        if has_font:
            r.word(f"TextRecord[{record_number}].TextHeight")
        glyph_count = r.byte(f"TextRecord[{record_number}].GlyphCount")
        bit = r.pos * 8
        for glyph in range(glyph_count):
            _, bit = _read_unsigned_bits(r.data, bit, glyph_bits,
                                         f"TextRecord[{record_number}].Glyph[{glyph}].Index", r.name)
            _, bit = _read_signed_bits(r.data, bit, advance_bits,
                                       f"TextRecord[{record_number}].Glyph[{glyph}].Advance", r.name)
        r.pos = (bit + 7) // 8
        record_number += 1
    r.finish()


def _validate_shape(r, shape_version, swf_version, strict=True):
    r.word("CharacterID")
    _read_rect_field(r, "ShapeBounds")
    if shape_version >= 4:
        _read_rect_field(r, "EdgeBounds")
        shape_flags = r.byte("ShapeFlags")
        if shape_flags & 0xF8:
            r.fail("ShapeFlags.Reserved", f"reserved bits set (0x{shape_flags & 0xF8:02x})", "clear bits 3 through 7")
    fill_count, line_count = _read_shape_styles(r, shape_version, swf_version, "Styles", strict=strict)
    bit = r.pos * 8
    fill_bits, bit = _read_unsigned_bits(r.data, bit, 4, "ShapeRecords.NumFillBits", r.name)
    line_bits, bit = _read_unsigned_bits(r.data, bit, 4, "ShapeRecords.NumLineBits", r.name)
    record_index = 0
    while True:
        # Every shape record consumes at least one bit. This also bounds work
        # on malformed files with a long run of meaningless edge flags.
        if record_index > min(len(r.data) * 8, 250000):
            r.fail("ShapeRecords", "record count exceeds the remaining payload bits", "repair the shape record stream and include an EndShapeRecord")
        is_edge, bit = _read_unsigned_bits(r.data, bit, 1, f"ShapeRecord[{record_index}].TypeFlag", r.name)
        if not is_edge:
            flags, bit = _read_unsigned_bits(r.data, bit, 5, f"ShapeRecord[{record_index}].StateFlags", r.name)
            if flags == 0:
                r.pos = (bit + 7) // 8
                r.finish()
                return
            if flags & 0x10 and shape_version < 2:
                r.fail(f"ShapeRecord[{record_index}].StateNewStyles", "is not supported in DefineShape v1", "use DefineShape2 or later")
            if flags & 0x01:
                move_bits, bit = _read_unsigned_bits(r.data, bit, 5, f"ShapeRecord[{record_index}].MoveBits", r.name)
                if move_bits > 31:
                    r.fail(f"ShapeRecord[{record_index}].MoveBits", "exceeds 31", "use a valid signed coordinate width")
                _, bit = _read_signed_bits(r.data, bit, move_bits, f"ShapeRecord[{record_index}].MoveX", r.name)
                _, bit = _read_signed_bits(r.data, bit, move_bits, f"ShapeRecord[{record_index}].MoveY", r.name)
            if flags & 0x02:
                style, bit = _read_unsigned_bits(r.data, bit, fill_bits, f"ShapeRecord[{record_index}].FillStyle0", r.name)
                if style > fill_count:
                    r.fail(f"ShapeRecord[{record_index}].FillStyle0", f"index {style} exceeds style count {fill_count}", "use 0 or a declared fill-style index")
            if flags & 0x04:
                style, bit = _read_unsigned_bits(r.data, bit, fill_bits, f"ShapeRecord[{record_index}].FillStyle1", r.name)
                if style > fill_count:
                    r.fail(f"ShapeRecord[{record_index}].FillStyle1", f"index {style} exceeds style count {fill_count}", "use 0 or a declared fill-style index")
            if flags & 0x08:
                style, bit = _read_unsigned_bits(r.data, bit, line_bits, f"ShapeRecord[{record_index}].LineStyle", r.name)
                if style > line_count:
                    r.fail(f"ShapeRecord[{record_index}].LineStyle", f"index {style} exceeds style count {line_count}", "use 0 or a declared line-style index")
            if flags & 0x10:
                bit = ((bit + 7) // 8) * 8
                r.pos = bit // 8
                new_fills, new_lines = _read_shape_styles(r, shape_version, swf_version,
                                                          f"ShapeRecord[{record_index}].NewStyles", strict=strict)
                fill_count += new_fills
                line_count += new_lines
                bit = r.pos * 8
                fill_bits, bit = _read_unsigned_bits(r.data, bit, 4, f"ShapeRecord[{record_index}].NumFillBits", r.name)
                line_bits, bit = _read_unsigned_bits(r.data, bit, 4, f"ShapeRecord[{record_index}].NumLineBits", r.name)
        else:
            straight, bit = _read_unsigned_bits(r.data, bit, 1, f"ShapeRecord[{record_index}].StraightFlag", r.name)
            raw_width, bit = _read_unsigned_bits(r.data, bit, 4, f"ShapeRecord[{record_index}].NumBits", r.name)
            width = raw_width + 2
            if straight:
                general, bit = _read_unsigned_bits(r.data, bit, 1, f"ShapeRecord[{record_index}].GeneralLineFlag", r.name)
                if general:
                    _, bit = _read_signed_bits(r.data, bit, width, f"ShapeRecord[{record_index}].DeltaX", r.name)
                    _, bit = _read_signed_bits(r.data, bit, width, f"ShapeRecord[{record_index}].DeltaY", r.name)
                else:
                    vertical, bit = _read_unsigned_bits(r.data, bit, 1, f"ShapeRecord[{record_index}].VertLineFlag", r.name)
                    axis = "DeltaY" if vertical else "DeltaX"
                    _, bit = _read_signed_bits(r.data, bit, width, f"ShapeRecord[{record_index}].{axis}", r.name)
            else:
                for axis in ("ControlDeltaX", "ControlDeltaY", "AnchorDeltaX", "AnchorDeltaY"):
                    _, bit = _read_signed_bits(r.data, bit, width, f"ShapeRecord[{record_index}].{axis}", r.name)
        record_index += 1


def _read_shape_styles(r, shape_version, swf_version, field, strict=True):
    fill_count = r.byte(field + ".FillStyleCount")
    if fill_count == 0xFF and shape_version >= 2:
        fill_count = r.word(field + ".FillStyleCountExtended")
    for index in range(fill_count):
        _read_fill_style(r, shape_version, swf_version, f"{field}.FillStyle[{index}]")
    line_count = r.byte(field + ".LineStyleCount")
    if line_count == 0xFF and shape_version >= 2:
        line_count = r.word(field + ".LineStyleCountExtended")
    for index in range(line_count):
        _read_line_style(r, shape_version, swf_version, f"{field}.LineStyle[{index}]", strict=strict)
    return fill_count, line_count


def _read_fill_style(r, shape_version, swf_version, field):
    kind = r.byte(field + ".Type")
    if kind == 0:
        r.take(4 if shape_version >= 3 else 3, field + ".Color")
    elif kind in (0x10, 0x12, 0x13):
        if kind == 0x13 and (shape_version < 4 or swf_version < 8):
            r.fail(field + ".Type", "focal gradient requires DefineShape4 in SWF 8+", "use a linear/radial gradient or raise both versions")
        _read_matrix_field(r, field + ".GradientMatrix")
        flags = r.byte(field + ".GradientFlags")
        count = flags & 0x0F
        if count == 0:
            r.fail(field + ".GradientFlags.NumGradients", "must be nonzero", "include at least one gradient record")
        for index in range(count):
            r.byte(f"{field}.Gradient[{index}].Ratio")
            r.take(4 if shape_version >= 3 else 3, f"{field}.Gradient[{index}].Color")
        if kind == 0x13:
            r.take(2, field + ".FocalPoint")
    elif 0x40 <= kind <= 0x43:
        r.word(field + ".BitmapID")
        _read_matrix_field(r, field + ".BitmapMatrix")
    else:
        r.fail(field + ".Type", f"unknown fill style 0x{kind:02x}", "use solid, gradient, or bitmap fill type 0x00, 0x10, 0x12, 0x13, or 0x40..0x43")


def _read_line_style(r, shape_version, swf_version, field, strict=True):
    r.word(field + ".Width")
    if shape_version < 4:
        r.take(4 if shape_version >= 3 else 3, field + ".Color")
        return
    flags = r.word(field + ".Flags")
    if flags & 0xF800:
        if strict:
            r.fail(field + ".Flags.Reserved", f"reserved bits set (0x{flags & 0xF800:04x})", "clear bits 11 through 15")
        _LOGGER.warn(f"{r.name}.{field}.Flags has reserved bits set (0x{flags & 0xf800:04x}); continuing to inspect this authored shape.")
    start_cap = (flags >> 6) & 3
    join = (flags >> 4) & 3
    end_cap = (flags >> 8) & 3
    if start_cap == 3 or end_cap == 3 or join == 3:
        if strict:
            r.fail(field + ".Flags.Style", "reserved cap or join style value", "use cap styles 0..2 and join styles 0..2")
        _LOGGER.warn(f"{r.name}.{field}.Flags uses a reserved cap or join value; continuing to inspect this authored shape.")
    if join == 2:
        r.take(2, field + ".MiterLimit")
    if flags & 0x08:
        _read_fill_style(r, shape_version, swf_version, field + ".FillStyle")
    else:
        r.take(4, field + ".Color")


def _validate_edit_text(r, version, strict=True):
    r.word("CharacterID")
    _read_rect_field(r, "Bounds")
    flags = r.word("Flags")
    if flags & 0x4000 and version < 6:
        if strict:
            r.fail("Flags.AutoSize", f"requires SWF 6+, got {version}", "raise the SWF version or clear AutoSize")
        _LOGGER.warn(f"{r.name}.Flags.AutoSize: field predates SWF 6; accepting for authored-file compatibility.")
    has_font = bool(flags & 0x0001)
    has_font_class = bool(flags & 0x8000)
    if has_font and has_font_class:
        if strict:
            r.fail("Flags.Font", "HasFont and HasFontClass are mutually exclusive", "set only one of the two font selectors")
        _LOGGER.warn(f"{r.name}.Flags: both HasFont and HasFontClass are set; accepting authored-file compatibility.")
    if has_font_class and version < 9:
        if strict:
            r.fail("Flags.HasFontClass", f"requires SWF 9+, got {version}", "raise the SWF version or clear HasFontClass")
        _LOGGER.warn(f"{r.name}.Flags.HasFontClass: field predates SWF 9; accepting for authored-file compatibility.")
    if has_font:
        r.word("FontID")
    if has_font_class:
        r.string("FontClass")
    if has_font or has_font_class:
        r.word("FontHeight")
    if flags & 0x0004:
        r.take(4, "TextColor")
    if flags & 0x0002:
        r.word("MaxLength")
    if flags & 0x2000:
        alignment = r.byte("Layout.Align")
        if alignment > 3:
            r.fail("Layout.Align", f"reserved value {alignment}", "use 0=left, 1=right, 2=center, or 3=justify")
        r.take(8, "Layout.MarginsIndentLeading")
    r.string("VariableName", required=False)
    if flags & 0x0080:
        r.string("InitialText", required=False)
    if r.pos < len(r.data) and not strict:
        _LOGGER.warn(f"{r.name}: ignoring {len(r.data) - r.pos} trailing byte(s) after EditText fields for reader compatibility.")
        r.pos = len(r.data)
    r.finish()


def _read_matrix_field(r, field="Matrix"):
    bit = r.pos * 8
    has_scale, bit = _read_unsigned_bits(r.data, bit, 1, f"{field}.HasScale", r.name)
    if has_scale:
        n, bit = _read_unsigned_bits(r.data, bit, 5, f"{field}.NScaleBits", r.name)
        if not 1 <= n <= 31:
            r.fail(f"{field}.NScaleBits", f"must be 1..31 when scale is present, got {n}", "use the minimum signed width needed for ScaleX and ScaleY")
        for label in ("ScaleX", "ScaleY"):
            _, bit = _read_signed_bits(r.data, bit, n, f"{field}.{label}", r.name)
    has_rotate, bit = _read_unsigned_bits(r.data, bit, 1, f"{field}.HasRotate", r.name)
    if has_rotate:
        n, bit = _read_unsigned_bits(r.data, bit, 5, f"{field}.NRotateBits", r.name)
        if not 1 <= n <= 31:
            r.fail(f"{field}.NRotateBits", f"must be 1..31 when rotate/skew is present, got {n}", "use the minimum signed width needed for both rotate/skew values")
        for label in ("RotateSkew0", "RotateSkew1"):
            _, bit = _read_signed_bits(r.data, bit, n, f"{field}.{label}", r.name)
    n, bit = _read_unsigned_bits(r.data, bit, 5, f"{field}.NTranslateBits", r.name)
    if n > 31:
        r.fail(f"{field}.NTranslateBits", f"must be at most 31, got {n}", "use a valid translation width")
    for label in ("TranslateX", "TranslateY"):
        _, bit = _read_signed_bits(r.data, bit, n, f"{field}.{label}", r.name)
    r.pos = (bit + 7) // 8


def _read_rect_field(r, field="Bounds"):
    bit = r.pos * 8
    n, bit = _read_unsigned_bits(r.data, bit, 5, f"{field}.NBits", r.name)
    if n > 31:
        r.fail(f"{field}.NBits", f"must be at most 31, got {n}", "use the minimum signed width required by the four RECT coordinates")
    coordinates = []
    for label in ("Xmin", "Xmax", "Ymin", "Ymax"):
        value, bit = _read_signed_bits(r.data, bit, n, f"{field}.{label}", r.name)
        coordinates.append(value)
    r.pos = (bit + 7) // 8
    if coordinates[1] < coordinates[0] or coordinates[3] < coordinates[2]:
        r.fail(field, f"reversed coordinates {tuple(coordinates)}", "ensure Xmax >= Xmin and Ymax >= Ymin")
    return tuple(coordinates)


def _read_color_transform_field(r, field="ColorTransform", alpha=True):
    bit = r.pos * 8
    has_add, bit = _read_unsigned_bits(r.data, bit, 1, f"{field}.HasAddTerms", r.name)
    has_mult, bit = _read_unsigned_bits(r.data, bit, 1, f"{field}.HasMultTerms", r.name)
    n, bit = _read_unsigned_bits(r.data, bit, 4, f"{field}.NBits", r.name)
    if (has_add or has_mult) and not 1 <= n <= 15:
        r.fail(f"{field}.NBits", f"must be 1..15 when terms are present, got {n}", "encode the smallest signed width that fits all terms")
    channels = 4 if alpha else 3
    for kind, present in (("Mult", has_mult), ("Add", has_add)):
        if present:
            for channel in ("Red", "Green", "Blue", "Alpha")[:channels]:
                _, bit = _read_signed_bits(r.data, bit, n, f"{field}.{channel}{kind}Term", r.name)
    r.pos = (bit + 7) // 8


def _validate_place_object2_fields(r, version=19):
    flags = r.byte("PlaceFlag")
    r.word("Depth")
    if flags & 0x02: r.word("CharacterID")
    if flags & 0x04: _read_matrix_field(r)
    if flags & 0x08: _read_color_transform_field(r)
    if flags & 0x10: r.take(2, "Ratio")
    if flags & 0x20: r.string("Name")
    if flags & 0x40: r.take(2, "ClipDepth")
    if flags & 0x80: _validate_clip_actions(r, version)
    r.finish()


def _validate_place_object3_fields(r, has_amf, version=19, strict=True):
    flags1 = r.byte("PlaceFlag1")
    flags2 = r.byte("PlaceFlag2")
    if flags2 & 0x80:
        r.fail("PlaceFlag2.Reserved", "must be 0", "clear the high reserved flag bit")
    r.word("Depth")
    has_character = bool(flags1 & 0x02)
    has_image = bool(flags2 & 0x10)
    if flags2 & 0x08 or (has_image and not has_character):
        r.string("ClassName")
    if flags1 & 0x02: r.word("CharacterID")
    if flags1 & 0x04: _read_matrix_field(r)
    if flags1 & 0x08: _read_color_transform_field(r)
    if flags1 & 0x10: r.take(2, "Ratio")
    if flags1 & 0x20: r.string("Name")
    if flags1 & 0x40: r.take(2, "ClipDepth")
    if flags2 & 0x01:
        count = r.byte("FilterList.Count")
        # Detailed filter structures are encoded by the FILTERLIST helpers;
        # count is retained as a named field for the diagnostics.
        for i in range(count):
            filter_id = r.byte(f"FilterList.Filter[{i}].ID")
            if filter_id > 7:
                r.fail(f"FilterList.Filter[{i}].ID", f"unknown filter ID {filter_id}", "use a FILTER ID from 0 through 7")
            _validate_filter_payload(r, filter_id, i)
    if flags2 & 0x02:
        blend = r.byte("BlendMode")
        if blend > 14:
            r.fail("BlendMode", f"reserved value {blend}", "use a defined blend mode from 0 through 14")
    if flags2 & 0x04:
        if r.pos == len(r.data) and not strict:
            _LOGGER.warn(f"{r.name}.BitmapCache byte is missing; Ruffle treats this authored placement as cached.")
        else:
            r.byte("BitmapCache")
    if flags2 & 0x20:
        visible = r.byte("Visible")
        if visible not in (0, 1): r.fail("Visible", f"must be 0 or 1, got {visible}", "write 0 or 1")
    if flags2 & 0x40:
        r.take(4, "BackgroundColor", "append an RGBA color (four bytes)")
    if flags1 & 0x80:
        _validate_clip_actions(r, version)
    if not has_amf and r.pos != len(r.data):
        r.fail("payload", f"has {len(r.data) - r.pos} unexpected trailing byte(s)", "check field flags and field ordering")


def _validate_filter_payload(r, filter_id, index):
    field = f"FilterList.Filter[{index}]"
    if filter_id == 0:  # DropShadowFilter
        data = r.take(23, field, "include RGBA, four FIXED values, FIXED8 strength and flags")
    elif filter_id == 1:  # BlurFilter
        data = r.take(9, field, "include BlurX, BlurY and the filter flags byte")
        if data[-1] & 0x07:
            r.fail(field + ".Flags.Reserved", f"reserved bits set (0x{data[-1] & 7:02x})", "clear the low three bits")
    elif filter_id == 2:  # GlowFilter
        data = r.take(15, field, "include RGBA, BlurX, BlurY, strength and flags")
    elif filter_id == 3:  # BevelFilter
        data = r.take(27, field, "include both RGBA colors, four FIXED values, strength and flags")
    elif filter_id in (4, 7):  # GradientGlowFilter / GradientBevelFilter
        count = r.byte(field + ".NumColors")
        r.take(count * 5 + 19, field, "provide one RGBA and ratio per color, then filter parameters and flags")
    elif filter_id == 5:  # ConvolutionFilter
        width = r.byte(field + ".MatrixX")
        height = r.byte(field + ".MatrixY")
        if width == 0 or height == 0:
            r.fail(field + ".MatrixSize", f"must be nonzero, got {width}x{height}", "use positive matrix dimensions")
        values = r.take(8 + 4 * width * height + 5, field, "provide divisor, bias, all FLOAT matrix values, default color and flags")
        _validate_finite_floats(r, values[:8 + 4 * width * height], field + ".Values")
        if values[-1] & 0xFC:
            r.fail(field + ".Flags.Reserved", f"reserved bits set (0x{values[-1] & 0xfc:02x})", "clear the upper six bits")
    elif filter_id == 6:  # ColorMatrixFilter
        values = r.take(80, field + ".Matrix", "append exactly 20 IEEE-754 FLOAT values")
        _validate_finite_floats(r, values, field + ".Matrix")


def _validate_finite_floats(r, data, field):
    for index in range(0, len(data), 4):
        value = struct.unpack_from("<f", data, index)[0]
        if not math.isfinite(value):
            r.fail(f"{field}[{index // 4}]", f"must be finite, got {value}", "replace NaN or infinity with a finite IEEE-754 value")


def _validate_clip_actions(r, version):
    reserved = r.word("ClipActions.Reserved")
    if reserved != 0:
        r.fail("ClipActions.Reserved", f"must be 0, got {reserved}", "write 0 to the reserved UI16")
    width = 4 if version >= 6 else 2
    all_flags = int.from_bytes(r.take(width, "ClipActions.AllEventFlags"), "little")
    keypress_flag = 0x00020000 if version >= 6 else 0x0200
    index = 0
    event_union = 0
    while True:
        flags = int.from_bytes(r.take(width, f"ClipActions.Record[{index}].EventFlags"), "little")
        if flags == 0:
            break
        event_union |= flags
        size = r.dword(f"ClipActions.Record[{index}].ActionRecordSize")
        if size == 0:
            r.fail(f"ClipActions.Record[{index}].ActionRecordSize", "must be nonzero when event flags are set", "include the action bytes for this event")
        if flags & keypress_flag:
            if size < 1:
                r.fail(f"ClipActions.Record[{index}].KeyCode", "missing from a KeyPress action", "include a UI8 key code")
            r.take(1, f"ClipActions.Record[{index}].KeyCode")
            size -= 1
        r.take(size, f"ClipActions.Record[{index}].Actions", "make ActionRecordSize match the encoded action bytes")
        index += 1
    if all_flags == 0 and index:
        r.fail("ClipActions.AllEventFlags", "is zero although event records are present", "set the union of all record event flags")
    if all_flags != event_union:
        r.fail("ClipActions.AllEventFlags", f"0x{all_flags:x} does not match record event union 0x{event_union:x}", "set this field to the bitwise OR of the ClipActionRecord event flags")


def _check_tag_versions(body, version, strict_frames=False, strict_versions=False):
    """Check tag boundaries, versions, ordering, required tags and frame counts."""
    if not body:
        raise SWFBuildError("MovieBody.Header: missing RECT/FPS/frame-count fields. Fix: prepend addHeader(...).")
    nbits = body[0] >> 3
    rect_bytes = (5 + 4 * nbits + 7) // 8
    offset = rect_bytes + 4
    if offset > len(body):
        raise SWFBuildError("MovieBody.Header: truncated RECT/FPS/frame-count. Fix: use addHeader() to encode a complete header.")
    header_reader = _PayloadReader(-1, body)
    bounds = _read_rect_field(header_reader, "FrameSize")
    if bounds[0] != 0 or bounds[2] != 0:
        header_reader.fail("FrameSize.Origin", f"must be (0, 0), got ({bounds[0]}, {bounds[2]})", "set stage minimum coordinates to zero")
    header_reader.take(4, "FrameRateAndCount")
    expected_frames = int.from_bytes(body[rect_bytes + 2:rect_bytes + 4], "little")

    def scan(data, start, end, expected=None, root=False):
        pos = start
        frames = 0
        ended = False
        seen_file_attributes = False
        metadata_seen = False
        attributes_metadata = False
        first_tag = True
        while pos < end:
            if pos + 2 > end:
                raise SWFBuildError("Movie.Tags.Header: truncated RECORDHEADER. Fix: append a full two-byte tag header.")
            tag_header = int.from_bytes(data[pos:pos + 2], "little")
            pos += 2
            code, length = tag_header >> 6, tag_header & 0x3F
            if length == 0x3F:
                if pos + 4 > end:
                    raise SWFBuildError("Movie.Tags.Length: truncated long UI32 length. Fix: include all four length bytes.")
                length = int.from_bytes(data[pos:pos + 4], "little")
                pos += 4
            tag_end = pos + length
            if tag_end > end:
                name = TAG_NAMES.get(code, f"tag {code}")
                raise SWFBuildError(f"{name}.Payload: declared length {length} overruns its enclosing stream. Fix: correct the tag length or payload bytes.")
            if ended:
                raise SWFBuildError("Movie.Tags: a record follows End. Fix: remove bytes after End.")
            minimum = TAG_MIN_VERSION.get(code)
            if minimum is not None and version < minimum:
                name = TAG_NAMES.get(code, f"tag {code}")
                message = f"{name}: requires SWF {minimum}, requested SWF {version}. Fix: raise the movie version or use a tag supported by SWF {version}."
                if strict_versions:
                    raise SWFBuildError(message)
                _LOGGER.warn(message + " Continuing to inspect this authored payload for reader compatibility.")
            if code == 57 and version > 7:
                message = "ImportAssets: obsolete after SWF 7. Fix: use ImportAssets2 (tag 71) for SWF 8 and later."
                if strict_versions:
                    raise SWFBuildError(message)
                _LOGGER.warn(message + " Continuing to inspect this authored payload for reader compatibility.")
            if code == 58 and version != 5:
                message = f"EnableDebugger: only supported in SWF 5, requested SWF {version}. Fix: use EnableDebugger2 (tag 64) for SWF 6 and later."
                if strict_versions:
                    raise SWFBuildError(message)
                _LOGGER.warn(message + " Continuing to inspect this authored payload for reader compatibility.")
            payload = data[pos:tag_end]
            validateTagPayload(code, payload, version=version, strict=strict_versions)
            if code == 69:
                if not root:
                    if strict_versions:
                        raise SWFBuildError("FileAttributes: is only valid on the root timeline. Fix: remove it from DefineSprite tags.")
                    _LOGGER.warn("FileAttributes appears inside a sprite; continuing to inspect this authored file.")
                if seen_file_attributes:
                    if strict_versions:
                        raise SWFBuildError("FileAttributes: duplicate tag. Fix: include exactly one FileAttributes tag.")
                    _LOGGER.warn("Duplicate FileAttributes tag; continuing to inspect this authored file.")
                if not first_tag:
                    if strict_versions:
                        raise SWFBuildError("FileAttributes: must be the first tag. Fix: move it directly after the movie header.")
                    _LOGGER.warn("FileAttributes is not the first root tag; continuing to inspect this authored file.")
                seen_file_attributes = True
                attributes_metadata = bool(int.from_bytes(payload, "little") & 0x10)
            if code == 77:
                metadata_seen = True
            if code in (70, 94) and len(payload) >= 2 and payload[1] & 0x60:
                if version < 11:
                    raise SWFBuildError("PlaceObject3.Visible/BackgroundColor: these flags require SWF 11+. Fix: set version>=11 or clear those flags.")
            if code == 26 and payload and payload[0] & 0x80 and version < 5:
                raise SWFBuildError("PlaceObject2.ClipActions: clip actions require SWF 5+. Fix: set version>=5 or remove clip actions.")
            if code == 43 and payload.endswith(b"\x01") and version < 6:
                raise SWFBuildError("FrameLabel.NamedAnchorFlag: named anchors require SWF 6+. Fix: set version>=6 or omit anchor=True.")
            if code == 39:
                if length < 4:
                    raise SWFBuildError("DefineSprite.Header: requires SpriteID and FrameCount. Fix: add both UI16 fields before nested tags.")
                sprite_frames = int.from_bytes(payload[2:4], "little")
                scan(data, pos + 4, tag_end, expected=sprite_frames)
            if code == 1:
                frames += 1
            pos = tag_end
            first_tag = False
            if code == 0:
                ended = True
                if length != 0:
                    raise SWFBuildError("End.Payload: must be empty. Fix: encode End with addEnd().")
                if pos < end:
                    padding = data[pos:end]
                    if any(padding):
                        raise SWFBuildError("Movie.Tags: nonzero bytes follow End. Fix: remove records after End and correct the declared file length.")
                    _LOGGER.warn(f"Movie.Tags: ignoring {len(padding)} zero padding byte(s) after End for compatibility with authored SWFs. Fix: omit bytes after the End tag.")
                    pos = end
        if not ended:
            raise SWFBuildError("Movie.Tags: missing End tag. Fix: append addEnd() after all tags.")
        if expected is not None and frames != expected:
            if strict_frames:
                raise SWFBuildError(f"DefineSprite.FrameCount declares {expected}, but contains {frames} ShowFrame tags. Fix: make the count match its timeline.")
            _LOGGER.warn(f"DefineSprite.FrameCount declares {expected}, but contains {frames} ShowFrame tags; retaining this authored stream for reader compatibility. Fix: make the count match its timeline.")
        if root:
            if pos < end:
                padding = data[pos:end]
                if any(padding):
                    raise SWFBuildError("Movie.Tags: nonzero bytes follow End. Fix: remove records after End and correct the declared file length.")
                _LOGGER.warn(f"Movie.Tags: ignoring {len(padding)} zero padding byte(s) after End for compatibility with authored SWFs. Fix: omit bytes after the root End tag.")
            if frames != expected_frames:
                if strict_frames:
                    raise SWFBuildError(f"MovieHeader.FrameCount declares {expected_frames}, but contains {frames} root ShowFrame tags. Fix: update addHeader(frame_count=...) or the timeline.")
                _LOGGER.warn(f"MovieHeader.FrameCount declares {expected_frames}, but contains {frames} root ShowFrame tags; retaining this authored stream for reader compatibility. Fix: update addHeader(frame_count=...) or the timeline.")
            if version >= 8 and not seen_file_attributes:
                message = "FileAttributes: required in SWF 8 and later. Fix: add addFileAttributes() as the first tag."
                if strict_versions:
                    raise SWFBuildError(message)
                _LOGGER.warn(message + " Continuing to inspect this authored file.")
            if attributes_metadata != metadata_seen:
                _LOGGER.warn("FileAttributes.HasMetadata does not match Metadata tag presence; retaining this authored-file combination for reader compatibility. Fix: set has_metadata=True with Metadata, or clear it when Metadata is absent.")
        return frames

    scan(body, offset, len(body), expected=expected_frames, root=True)


def buildSWF(movie_body, version=19, compression="FWS", validate_tags=True):
    """Wrap a movie body in an SWF v1-v36 file header.

    ``movie_body`` starts with the RECT/FPS/frame-count bytes from addHeader,
    followed by encoded tags. Compression may be ``FWS`` (none), ``CWS``
    (zlib), or ``ZWS`` (LZMA). CWS requires SWF 6; ZWS requires SWF 13.
    """
    if isinstance(version, bool) or not isinstance(version, int) or not 1 <= version <= 36:
        raise SWFBuildError(f"SWF version {version!r} is outside the supported 1..36 range. Fix: choose a corpus-supported version from 1 through 36.")
    if compression not in ("FWS", "CWS", "ZWS"):
        raise SWFBuildError(f"SWF compression {compression!r} is unsupported. Fix: choose FWS, CWS, or ZWS.")
    if compression == "CWS" and version < 6:
        raise SWFBuildError(f"CWS compression requires SWF 6 or later, got {version}. Fix: raise version or use FWS.")
    if compression == "ZWS" and version < 13:
        raise SWFBuildError(f"ZWS compression requires SWF 13 or later, got {version}. Fix: raise version or use FWS/CWS.")
    body = bytes(movie_body)
    if validate_tags:
        _check_tag_versions(body, version, strict_frames=True, strict_versions=True)
    declared_length = 8 + len(body)
    header = compression.encode("ascii") + bytes([version]) + u32(declared_length)
    if compression == "CWS":
        encoded_body = zlib.compress(body)
    elif compression == "ZWS":
        packed = lzma.compress(body, format=lzma.FORMAT_ALONE)
        # ZWS stores the LZMA properties and raw stream, but not FORMAT_ALONE's
        # eight-byte uncompressed-size field. Its compressed length includes
        # the five properties bytes.
        encoded_body = u32(len(packed) - 13) + packed[:5] + packed[13:]
    else:
        encoded_body = body
    result = header + encoded_body
    if validate_tags:
        validateSWF(result)
    return result


def validateSWF(swf_bytes):
    """Validate a complete FWS/CWS/ZWS file, including container and tag fields.

    Returns ``True`` when valid. Raises :class:`SWFBuildError` with a field and
    correction hint on failure; each raised error is sent to the shared logger.
    """
    try:
        data = bytes(swf_bytes)
    except (TypeError, ValueError) as exc:
        raise SWFBuildError("SWFFile: expected bytes-like input. Fix: pass the result of buildSWF() or a byte sequence.") from exc
    if len(data) < 8:
        raise SWFBuildError(f"SWFFile.Header: only {len(data)} byte(s). Fix: provide the 8-byte signature/version/length header.")
    signature = data[:3]
    if signature not in (b"FWS", b"CWS", b"ZWS"):
        raise SWFBuildError(f"SWFFile.Signature: {signature!r} is invalid. Fix: use FWS, CWS, or ZWS.")
    version = data[3]
    if not 1 <= version <= 36:
        raise SWFBuildError(f"SWFFile.Version: {version} is outside this module's supported 1..36 range. Fix: choose a supported version.")
    declared = int.from_bytes(data[4:8], "little")
    if declared < 8:
        raise SWFBuildError(f"SWFFile.FileLength: {declared} is smaller than the 8-byte header. Fix: set it to 8 plus the uncompressed movie-body size.")
    if declared - 8 > 128 * 1024 * 1024:
        raise SWFBuildError(f"SWFFile.FileLength: uncompressed body is larger than the 128 MiB reader limit ({declared - 8} bytes). Fix: reduce the movie size or split its assets.")
    if signature == b"FWS":
        if declared > len(data):
            raise SWFBuildError(f"SWFFile.FileLength: declares {declared} bytes, actual file is {len(data)} bytes. Fix: append the missing bytes or correct the declared length.")
        body = data[8:declared]
        if declared < len(data):
            _LOGGER.warn(f"SWFFile: ignoring {len(data) - declared} physical trailing byte(s) beyond FileLength for reader compatibility. Fix: trim bytes after the declared file end.")
    elif signature == b"CWS":
        if version < 6:
            raise SWFBuildError(f"SWFFile.Signature: CWS requires SWF 6+, got version {version}. Fix: set version>=6 or use FWS.")
        try:
            decompressor = zlib.decompressobj()
            body = decompressor.decompress(data[8:], max(1, declared - 7))
            if len(body) > declared - 8 or decompressor.unconsumed_tail:
                raise SWFBuildError(f"SWFFile.CWSBody: expands beyond declared FileLength {declared}. Fix: correct the length or provide a valid compressed body.")
            body += decompressor.flush()
        except zlib.error as exc:
            raise SWFBuildError(f"SWFFile.CWSBody: zlib decompression failed ({exc}). Fix: generate a complete zlib stream from the uncompressed movie body.") from exc
        if decompressor.unused_data:
            _LOGGER.warn(f"SWFFile.CWSBody: ignoring {len(decompressor.unused_data)} compressed trailing byte(s) after the zlib stream for reader compatibility. Fix: trim data after the zlib stream.")
        if declared != len(body) + 8:
            raise SWFBuildError(f"SWFFile.FileLength: declares {declared} uncompressed bytes, decoded size is {len(body) + 8}. Fix: recalculate from the uncompressed body.")
    else:
        if version < 13:
            raise SWFBuildError(f"SWFFile.Signature: ZWS requires SWF 13+, got version {version}. Fix: set version>=13 or use FWS/CWS.")
        if len(data) < 17:
            raise SWFBuildError("SWFFile.ZWSHeader: missing compressed length and LZMA properties. Fix: include the 4-byte length and 5-byte properties before compressed data.")
        compressed_len = int.from_bytes(data[8:12], "little")
        compressed = data[17:]
        if compressed_len != len(compressed):
            raise SWFBuildError(f"SWFFile.CompressedLength: declares {compressed_len} bytes, found {len(compressed)}. Fix: count LZMA data bytes only; exclude the 5 properties bytes.")
        properties = data[12:17]
        prop = properties[0]
        if prop >= 9 * 5 * 5:
            raise SWFBuildError(f"SWFFile.LZMAProperties: invalid property byte {prop}. Fix: use LZMA lc/lp/pb values allowed by LZMA1.")
        lc = prop % 9
        rem = prop // 9
        lp = rem % 5
        pb = rem // 5
        dictionary_size = int.from_bytes(properties[1:5], "little")
        if dictionary_size == 0:
            raise SWFBuildError("SWFFile.LZMAProperties.DictionarySize: must be nonzero. Fix: use a valid LZMA1 dictionary size.")
        if dictionary_size > 128 * 1024 * 1024:
            raise SWFBuildError(f"SWFFile.LZMAProperties.DictionarySize: {dictionary_size} bytes exceeds the 128 MiB reader limit. Fix: encode with a smaller LZMA dictionary.")
        try:
            decoder = lzma.LZMADecompressor(
                format=lzma.FORMAT_RAW,
                filters=[{"id": lzma.FILTER_LZMA1, "dict_size": dictionary_size,
                          "lc": lc, "lp": lp, "pb": pb}],
            )
            body = decoder.decompress(compressed, max_length=max(1, declared - 7))
            if len(body) > declared - 8 or not decoder.eof:
                raise SWFBuildError(f"SWFFile.ZWSBody: stream exceeds or does not finish within declared FileLength {declared}. Fix: repair the compressed data or correct the length.")
        except lzma.LZMAError as exc:
            raise SWFBuildError(f"SWFFile.ZWSBody: LZMA decompression failed ({exc}). Fix: regenerate the raw LZMA stream with the properties in the ZWS header.") from exc
        if declared != len(body) + 8:
            raise SWFBuildError(f"SWFFile.FileLength: declares {declared} uncompressed bytes, decoded size is {len(body) + 8}. Fix: recalculate from the uncompressed body.")
    _check_tag_versions(body, version, strict_versions=False)
    return True


class SWFBuilder:
    """Stateful builder with a root timeline and version-aware file attributes."""

    def __init__(self, width=13000, height=11000, frame_rate=30, frame_count=1,
                 version=19, compression="FWS", xmin=0, ymin=0,
                 file_attributes=True):
        if isinstance(version, bool) or not isinstance(version, int) or not 1 <= version <= 36:
            raise SWFBuildError(f"SWFBuilder.version={version!r} is outside the supported 1..36 range. Fix: choose a supported version.")
        if compression not in ("FWS", "CWS", "ZWS"):
            raise SWFBuildError(f"SWFBuilder.compression={compression!r} is unsupported. Fix: choose FWS, CWS, or ZWS.")
        if (compression == "CWS" and version < 6) or (compression == "ZWS" and version < 13):
            raise SWFBuildError(f"SWFBuilder.compression={compression} is incompatible with version {version}. Fix: use CWS from SWF 6 or ZWS from SWF 13, or use FWS.")
        self.version = version
        self.compression = compression
        self.body = bytearray(addHeader(width, height, frame_rate, frame_count, xmin, ymin))
        self._expected_frames = frame_count
        self._frames = 0
        self._ended = False
        self._file_attributes_seen = False
        self._root_tag_count = 0
        if version >= 8 and file_attributes is not None:
            if isinstance(file_attributes, bool):
                flags = addFileAttributes() if file_attributes else None
                if flags is not None:
                    self.body.extend(flags)
                    self._file_attributes_seen = True
                    self._root_tag_count += 1
            elif isinstance(file_attributes, int):
                self.body.extend(addTag(69, u32(file_attributes), swf_version=version))
                self._file_attributes_seen = True
                self._root_tag_count += 1
            else:
                raw = bytes(file_attributes)
                record = self._read_record(raw, 0)
                if record[0] != 69 or record[3] != len(raw):
                    raise SWFBuildError("SWFBuilder.file_attributes: expected one complete FileAttributes record. Fix: pass a flag integer, True, or addFileAttributes() record.")
                self.body.extend(raw)
                self._file_attributes_seen = True
                self._root_tag_count += 1
        elif file_attributes not in (None, 0, False, True):
            raise SWFBuildError("SWFBuilder.file_attributes: pass None/0 for SWF versions below 8. Fix: omit FileAttributes before SWF 8 unless intentionally targeting a legacy file.")

    @staticmethod
    def _read_record(stream, offset):
        if offset + 2 > len(stream):
            raise SWFBuildError("SWFBuilder.add: tag record is missing its two-byte header. Fix: pass one complete record from addTag().")
        header = int.from_bytes(stream[offset:offset + 2], "little")
        code, length = header >> 6, header & 0x3F
        pos = offset + 2
        if length == 63:
            if pos + 4 > len(stream):
                raise SWFBuildError("SWFBuilder.add: long tag header is missing its UI32 length. Fix: pass the complete addTag() result.")
            length = int.from_bytes(stream[pos:pos + 4], "little")
            pos += 4
        end = pos + length
        if end > len(stream):
            raise SWFBuildError(f"SWFBuilder.add: {TAG_NAMES.get(code, code)} declares {length} bytes but only {len(stream) - pos} are present. Fix: correct the payload or re-encode with addTag().")
        if end != len(stream):
            raise SWFBuildError(f"SWFBuilder.add: input contains {len(stream) - end} extra byte(s) after its first tag. Fix: add one complete tag record at a time.")
        return code, length, pos, end

    def add(self, tag_record):
        if self._ended:
            raise SWFBuildError("SWFBuilder: cannot add a tag after End. Fix: add all content before addEnd().")
        try:
            tag_record = bytes(tag_record)
        except (TypeError, ValueError) as exc:
            raise SWFBuildError("SWFBuilder.add: expected a bytes-like tag record. Fix: pass the bytes returned by a tag helper.") from exc
        code, length, payload_start, end = self._read_record(tag_record, 0)
        payload = tag_record[payload_start:end]
        validateTagPayload(code, payload, version=self.version)
        minimum = TAG_MIN_VERSION.get(code)
        if minimum is not None and self.version < minimum:
            raise SWFBuildError(f"{TAG_NAMES.get(code, code)} requires SWF {minimum}, builder is set to SWF {self.version}. Fix: raise the builder version or choose a compatible tag.")
        if code == 69:
            if self._file_attributes_seen:
                raise SWFBuildError("SWFBuilder: FileAttributes is already present. Fix: provide custom file_attributes in the constructor or omit this record.")
            if self._root_tag_count:
                raise SWFBuildError("SWFBuilder: FileAttributes must be the first root tag. Fix: pass its flag bits through the constructor or add it before other tags.")
            self._file_attributes_seen = True
        if code == 1:
            self._frames += 1
            if self._frames > self._expected_frames:
                raise SWFBuildError(f"SWFBuilder.FrameCount: received ShowFrame {self._frames} but declared {self._expected_frames}. Fix: increase frame_count or remove the extra ShowFrame.")
        if code == 0:
            self._ended = True
        self.body.extend(tag_record)
        self._root_tag_count += 1
        return self

    def tag(self, code, payload=b""):
        return self.add(addTag(code, payload, swf_version=self.version))

    def addActionTrace(self, message):
        """Append a root-timeline DoAction that emits one ActionTrace marker."""
        return self.add(addDoAction(addActionTrace(message), swf_version=self.version))

    def frame(self, *tag_records):
        """Append tag records followed by one ShowFrame marker."""
        for record in tag_records:
            self.add(record)
        return self.add(addShowFrame())

    def build(self, add_end=True):
        if self._frames != self._expected_frames:
            raise SWFBuildError(f"SWFBuilder.FrameCount: declared {self._expected_frames}, received {self._frames} ShowFrame tag(s). Fix: use frame_count matching the number of frame() calls.")
        body = bytes(self.body)
        if add_end and not self._ended:
            body += addEnd()
        elif not self._ended:
            raise SWFBuildError("SWFBuilder: missing End tag. Fix: call build(add_end=True) or append addEnd().")
        return buildSWF(body, self.version, self.compression)

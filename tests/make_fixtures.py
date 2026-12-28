"""Original, generated test movies; no third-party game assets.

Prefer the encoders in tests/swf_builder.py (its helpers: addTag, addDoAction, addShowFrame,
addEnd, addPlay, addStop, addPlaceObject2, ...) over hand-rolled byte literals in this file:
the helpers encode the framing rules the players actually implement, e.g. AVM1 short ACTIONRE
CORDS (opcode < 0x80) are a single byte with NO length field, so `Play` is addPlay() == b"\x06"
and a trailing b"\x00" there is an ActionEndFlag that truncates the block. A fixture whose fr
aming disagrees with docs/swf-spec-19.txt is a fixture bug to fix here, not an engine rule to
copy (see also the header-frame-count rule: the ShowFrame count must match the header).
"""
from pathlib import Path
import argparse
import struct, zlib, lzma, math, json, shutil, subprocess, sys
import tempfile
# tests/swf_builder.py carries the corpus-tested tag encoders and payload
# validator (imported here so generated fixtures can be cross-checked), and
# tests/logger.py is the Python port of src/logger.cpp that the builder
# reports through. Both sit in this same tests/ directory on sys.path[0].
# Hand-authored scalar pins and imported Ruffle trace expectations are emitted by
# tests/emit_assertions.py. Never edit generated assertion JSON by hand.
import swf_builder
from fixture_outputs import retire_fixtures
from logger import Logger
fixture_dir = Path(__file__).resolve().parent / 'fixtures'
fixture_dir.mkdir(exist_ok=True)
out = fixture_dir
_FIXTURE_LOGGER = Logger.global_logger().scoped("fixtures")
_validation_log = Path(__file__).resolve().parent.parent/'debug-tmp'/'fixture-validation.log'
_validation_log.parent.mkdir(exist_ok=True)
_generation = None
options = None
_parser = None
if __name__ == '__main__':
    _parser = argparse.ArgumentParser(
        description='Generate the SWF fixture corpus by source-version group.')
    _parser.add_argument('--onlyVer', '--only-ver', dest='onlyVer', type=int, metavar='N',
                         help='install only the source group whose SWF header version is N')
    _parser.add_argument('--asVer', '--target-ver', dest='asVer', type=int, metavar='N',
                         help='write the selected source group with SWF header version N')
    _parser.add_argument('--output-dir', type=Path,
                         help='install an --onlyVer group here instead of tests/fixtures')
    options = _parser.parse_args()
    if options.onlyVer is not None and not 1 <= options.onlyVer <= 13:
        _parser.error('--onlyVer must be between 1 and 13')
    if options.asVer is not None and options.onlyVer is None:
        _parser.error('--asVer requires --onlyVer')
    if options.output_dir is not None and options.onlyVer is None:
        _parser.error('--output-dir requires --onlyVer')
    if options.onlyVer is not None and not options.onlyVer <= (
            options.onlyVer if options.asVer is None else options.asVer) <= 19:
        _parser.error('--asVer must be at least --onlyVer and at most 19')
    # A clean output directory makes the validation and count independent
    # of files left by previous generator revisions.
    _generation = tempfile.TemporaryDirectory(dir=_validation_log.parent, prefix='make-fixtures-')
    out = Path(_generation.name)
_validation_log.unlink(missing_ok=True)
_FIXTURE_LOGGER.setFile(_validation_log)
def u16(v):return struct.pack('<H',v)
def u32(v):return struct.pack('<I',v)
def var(v):
    b=[]
    while True:
        byte=v&127;v>>=7;b.append(byte|(128 if v else 0))
        if not v:return bytes(b)
class Bits:
    # SWF bit fields are written MSB-first (big-endian bit order): the first bit of
    # a field is the HIGH bit of the first byte, matching the reference reader's
    # read_bit (../RuffleTrace/swf/src/read.rs:2722-2734 test vector).
    def __init__(self):self.bits=''
    def put(self,v,n):self.bits+=format(v&((1<<n)-1),f'0{n}b') if n else ''
    def data(self):
        s=self.bits+'0'*((-len(self.bits))%8)
        return bytes(int(s[i:i+8],2) for i in range(0,len(s),8))
def rect(x0,x1,y0,y1):
    b=Bits();n=max(abs(v).bit_length()+1 for v in (x0,x1,y0,y1));b.put(n,5)
    for v in (x0,x1,y0,y1):b.put(v,n)
    return b.data()
def matrix(x,y):
    b=Bits();b.put(0,1);b.put(0,1);n=max(abs(x).bit_length()+1,abs(y).bit_length()+1);b.put(n,5);b.put(x,n);b.put(y,n);return b.data()
def matrix_scale(sx,sy,x,y):
    b=Bits();b.put(1,1);n=max(abs(sx).bit_length()+1,abs(sy).bit_length()+1);b.put(n,5);b.put(sx,n);b.put(sy,n);b.put(0,1);nt=max(abs(x).bit_length()+1,abs(y).bit_length()+1);b.put(nt,5);b.put(x,nt);b.put(y,nt);return b.data()
# The rotate/skew pair shares one bit width and carries matrix coefficients, not
# angles, written RotateSkew0 (m21) first and RotateSkew1 (m12) second.
def matrix_skew(sx,sy,s0,s1,x,y):
    b=Bits();b.put(1,1);n=max(abs(sx).bit_length()+1,abs(sy).bit_length()+1);b.put(n,5);b.put(sx,n);b.put(sy,n)
    b.put(1,1);m=max(abs(s0).bit_length()+1,abs(s1).bit_length()+1);b.put(m,5);b.put(s0,m);b.put(s1,m)
    nt=max(abs(x).bit_length()+1,abs(y).bit_length()+1);b.put(nt,5);b.put(x,nt);b.put(y,nt);return b.data()
def alpha_transform(alpha=128):
    b=Bits();b.put(0,1);b.put(1,1);b.put(10,4)
    for value in (256,256,256,alpha): b.put(value,10)
    return b.data()
def rgb_transform():
    b=Bits();b.put(1,1);b.put(1,1);b.put(10,4)
    for value in (128,256,256,256): b.put(value,10)
    for value in (32,0,0,0): b.put(value,10)
    return b.data()
# Minimum SWF version per tag value (Appendix B numbering, docs/swf-spec-19.txt:6485+).
# Values come from the spec's "The minimum file format version is SWF N" statements
# (PlaceObject2/RemoveObject2/FrameLabel/DefineSprite/DefineFont2/DefineButton2 are
# SWF 3 per the spec; ScriptLimits and SetTabIndex are SWF 7; DefineBitsJPEG3 and
# DefineBitsLossless2 are SWF 3). Tags without a spec statement use their documented
# introduction version. Feature gates (PlaceObject2 clip actions, DefineEditText
# AutoSize) are applied while walking the tag stream.
TAG_MIN_VERSION={0:1,1:1,2:1,4:1,5:1,6:1,7:1,8:1,9:1,10:1,11:1,12:1,13:1,14:1,15:1,
    17:1,18:1,19:1,20:2,21:2,22:2,23:2,24:2,
    26:3,28:3,32:3,33:3,34:3,35:3,36:3,37:4,39:3,43:3,45:4,46:3,48:3,
    58:5,56:5,57:5,59:6,60:6,61:6,62:6,64:6,65:7,66:7,
    69:8,70:8,71:8,73:8,74:8,75:8,76:8,77:8,78:8,83:8,84:8,86:8,87:8,
    82:9,88:9,89:9,93:9,90:10,91:10}
# AVM1 opcode minimums merged from schemas/avm1/swf*.json (introducedVersion).
AVM1_MIN_VERSION={}
AVM1_PUSH_VARIANTS={}
for _schemaPath in sorted((Path(__file__).parent.parent/'schemas'/'avm1').glob('swf*.json')):
    for _action in json.loads(_schemaPath.read_text())['actions']:
        AVM1_MIN_VERSION[_action['opcode']]=_action.get('introducedVersion',1)
        if _action['opcode']==0x96:
            for _variant in _action['operandShape'].get('variants',[]):
                AVM1_PUSH_VARIANTS[_variant['tag']]=_variant.get('introducedVersion',1)
# Extended-body AVM1 opcodes: metadata then a nested action body (swf-spec-19.txt
# "ActionDefineFunction2"/"ActionTry"/"ActionWith"/"ActionDefineFunction").
AVM1_BODY_OPCODES={0x8e,0x8b,0x94,0x9b}
def avm1MinVersion(stream):
    # Walk an AVM1 action stream: short opcodes (<0x80) carry no operands, long
    # opcodes carry a U16LE payload length. Function/Try/With bodies recurse.
    versions=set()
    i=0
    def cstringEnd(buf,j):
        k=buf.find(b'\0',j)
        return len(buf) if k<0 else k+1
    while i<len(stream):
        opcode=stream[i]; i+=1
        versions.add(AVM1_MIN_VERSION.get(opcode,1))
        if opcode<0x80: continue
        if i+2>len(stream): break
        length=int.from_bytes(stream[i:i+2],'little'); i+=2
        payload=stream[i:i+length]; i+=length
        if opcode in AVM1_BODY_OPCODES:
            j=0
            if opcode==0x8e:  # name, paramCount, registerCount, flags, params, codeSize
                nameEnd=cstringEnd(payload,0)
                j=nameEnd+5
                for _ in range(int.from_bytes(payload[nameEnd:nameEnd+2],'little')):
                    j=cstringEnd(payload,j+1)
                codeSize=int.from_bytes(payload[j:j+2],'little'); j+=2
            elif opcode==0x8b:  # flags, try/catch/finally sizes, catch destination
                flags=payload[0] if payload else 0
                sizes=[int.from_bytes(payload[1+2*k:3+2*k],'little') for k in range(3)]
                j=7
                j=j+1 if flags&0x04 else cstringEnd(payload,j)
                codeSize=sum(sizes)
            elif opcode==0x94:  # codeSize
                codeSize=int.from_bytes(payload[0:2],'little'); j=2
            else:  # 0x9b DefineFunction: name, paramCount, names, codeSize
                nameEnd=cstringEnd(payload,0)
                j=nameEnd+2
                for _ in range(int.from_bytes(payload[nameEnd:nameEnd+2],'little')):
                    j=cstringEnd(payload,j)
                codeSize=int.from_bytes(payload[j:j+2],'little'); j+=2
            versions|=avm1MinVersion(payload[j:j+codeSize])
        elif opcode==0x96:  # Push: tagged value sequence
            j=0
            while j<len(payload):
                kind=payload[j]; j+=1
                size={0:cstringEnd(payload,j)-j,1:4,2:0,3:0,4:1,5:1,6:8,7:4,8:1,9:2}.get(kind)
                if size is None: break  # malformed Push: stop the walk
                versions.add(AVM1_PUSH_VARIANTS.get(kind,1))
                j+=size
    return versions
def tag(code,data=b''):
    # Encoding only; the corpus gate validates every generated file with validateSWF,
    # which validates each tag payload at the file's own version. Payload checks here
    # would refuse the malformed-input fixtures before they reach that gate.
    # ImportAssets is intentionally present in legacy and malformed fixtures.
    return swf_builder.addTag(code,data,validate_payload=False,swf_version=7 if code==57 else 19)
def doAction(actions, terminate=True):return swf_builder.addDoAction(actions, terminate=terminate)
def clip_actions(records, version=6):
    """Encode CLIPACTIONS with AllEventFlags derived from its records."""
    width = 2 if version <= 5 else 4
    flags = 0
    for record_flags, _actions in records:
        flags |= record_flags
    encoded = bytearray(u16(0) + flags.to_bytes(width, 'little'))
    for record_flags, actions in records:
        encoded += record_flags.to_bytes(width, 'little') + u32(len(actions)) + actions
    encoded += bytes(width)
    return bytes(encoded)
def movie(tags,frames=1):return swf_builder.addHeader(13000,11000,30,frames)+bytes(tags)+swf_builder.addEnd()  # header FPS is fixed 8.8 (swf-spec-19.txt:6178-6181)
def minVersionFor(body,kind):
    # Compute the minimum SWF version that legally carries this movie body: every
    # tag (recursing into DefineSprite bodies), every AVM1 opcode inside DoAction/
    # DoInitAction (recursing into function bodies), plus header-level gates such
    # as CWS compression (swf-spec-19.txt:6115 "SWF 6 or later only").
    versions={1}
    if kind==b'C': versions.add(6)
    if kind==b'Z': versions.add(13)  # ZWS/LZMA is SWF 13+ (swf-spec-19.txt:6115-6140)
    if len(body)<13: return max(versions)  # truncated header: nothing to walk
    n=body[0]>>3  # RECT nBits is the first 5 bits, MSB-first (Bits.put order)
    i=(5+4*n+7)//8+4  # rect bits + FPS u16 + frame count u16
    def walkTags(buf,j,end):
        while j+2<=end:
            header=int.from_bytes(buf[j:j+2],'little'); j+=2
            code=header>>6; length=header&63
            if length==63:
                if j+4>end: return
                length=int.from_bytes(buf[j:j+4],'little'); j+=4
            if j+length>end: return
            payload=buf[j:j+length]; j+=length
            versions.add(TAG_MIN_VERSION.get(code,1))
            if code==39:  # DefineSprite: U16LE character id + tag count, then tags
                walkTags(payload,4,len(payload))
            elif code==26 and payload and payload[0]&0x80:  # clip actions: SWF 5+
                # This corpus encodes CLIPEVENTFLAGS in their SWF 6+ UI32 form.
                # Keep each generated header consistent with that declared layout.
                versions.add(6)
            elif code==43:  # FrameLabel anchor flag byte: SWF 6+
                nul=payload.find(b'\0')
                if nul>=0 and len(payload)>nul+1: versions.add(6)
            elif code in (12,59):  # DoAction / DoInitAction
                versions.update(avm1MinVersion(payload))
    walkTags(body,i,len(body))
    return max(versions)
COMPRESSION={b'F':'FWS',b'C':'CWS',b'Z':'ZWS'}
def swf(body,kind=b'F',version=None):
    # Spec-clean container: buildSWF writes the signature/version/FileLength triple and
    # refuses a compression the version cannot carry (swf-spec-19.txt:6115 CWS is SWF 6+,
    # ZWS/LZMA is SWF 13+), so no positive fixture can ship a container the parser
    # would only accept by tolerance. validate_tags stays off: the corpus gate runs
    # validateSWF once per file at the file's own version.
    if version is None: version=minVersionFor(body,kind)
    return swf_builder.buildSWF(body,version=version,compression=COMPRESSION[kind],validate_tags=False)
def invalidSWF(body,kind=b'F',version=None):
    # Malformed-container path, for the negative corpus only: hand-assembles a header the
    # builder refuses (a ZWS stream under a pre-13 version, a wrong FileLength) so the
    # parser's bounded diagnostics keep their fixture. Never use this for a positive demo.
    if version is None: version=minVersionFor(body,kind)
    h=kind+b'WS'+bytes([version])+u32(8+len(body))
    if kind==b'F':return h+body
    if kind==b'C':return h+zlib.compress(body)
    packed=lzma.compress(body,format=lzma.FORMAT_ALONE)
    # ZWS stores LZMA properties and payload, omitting the 8-byte size field.
    return h+u32(len(packed)-8)+packed[:5]+packed[13:]
def cform(mul=(256, 256, 256, 256), add=(0, 0, 0, 0)):
    # PlaceObject2 HasColorTransform reads RGBA even in SWF 4
    # (swf/src/read.rs:1947 read_color_transform(true)): hasAdd bit, hasMult bit,
    # a 4-bit shared width, then the signed Fixed8 multipliers and the addends.
    b = Bits(); b.put(1, 1); b.put(1, 1); b.put(10, 4)
    for value in mul: b.put(value, 10)
    for value in add: b.put(value, 10)
    return b.data()

def square(red=55,green=201,blue=235,shape_id=1,gradient=False):
    b=Bits();b.put(1,4);b.put(0,4);b.put(0,1);b.put(5,5);b.put(1,5);b.put(0,1);b.put(0,1);b.put(1,1)
    for dx,dy in [(800,0),(0,800),(-800,0),(0,-800)]:
        n=11;b.put(1,1);b.put(1,1);b.put(n-2,4);b.put(1,1);b.put(dx,n);b.put(dy,n)
    b.put(0,6)
    if gradient:
        fill = bytes([1, 0, 0x10]) + matrix(0, 0) + bytes([0x02, 0, red, green, blue,
                                                            255, 255, 255, 255, 255, 255])
    else:
        fill = bytes([1, 0, red, green, blue, 255, 0])
    return u16(shape_id)+rect(0,800,0,800)+fill+b.data()

def legacyButton(button_id, char_id, depth=1, flags=0x09, actions=bytes([7])):
    """Encode DefineButton (tag 7) in the order real Flash authored it.

    ButtonId UI16, then BUTTONRECORD[] as ControlFlags UI8 / CharacterID UI16 / PlaceDepth
    UI16 / Matrix with NO color transform, the zero CharacterEndFlag, then ACTIONRECORD[]
    closed by the zero ActionEndFlag. urinal.swf and communicate.swf are FWS SWFv1 files
    with 87 and 118 tag-7 payloads, and every one lands exactly on its zero terminator
    under this field list (debug-tmp/PythonTools/btnlayout.py); their button color comes
    from the separate DefineButtonCxform tag 22 (25 and 23 of those files), and leo56.swf
    pairs 67 DefineButton2 with 4 DefineButtonCxform. ../RuffleTrace/swf/src/read.rs:858-871
    reads a color transform only for BUTTONRECORD2, so demanding one here eats the record
    terminator and leaves the next record's bytes as garbage.
    """
    return (u16(button_id) + bytes([flags]) + u16(char_id) + u16(depth) + matrix(0, 0) +
            bytes([0]) + swf_builder.actionBlock(actions))
def square_bitmap(bitmap_id=10,shape_id=20):
    b=Bits();b.put(1,4);b.put(0,4);b.put(0,1);b.put(5,5);b.put(1,5);b.put(0,1);b.put(0,1);b.put(1,1)
    for dx,dy in [(800,0),(0,800),(-800,0),(0,-800)]:
        n=11;b.put(1,1);b.put(1,1);b.put(n-2,4);b.put(1,1);b.put(dx,n);b.put(dy,n)
    b.put(0,6)
    fill=bytes([1,0x41])+u16(bitmap_id)+matrix(0,0)+bytes([0])
    return u16(shape_id)+rect(0,800,0,800)+fill+b.data()
def touching_fill_contours(shape_id=121):
    b=Bits();b.put(1,4);b.put(0,4)  # one fill bit, no line bits
    def move(x,y):
        n=max(abs(x).bit_length()+1,abs(y).bit_length()+1)
        b.put(0,1);b.put(1,5);b.put(n,5);b.put(x,n);b.put(y,n)
    def edge(dx,dy):
        n=max(abs(dx).bit_length()+1,abs(dy).bit_length()+1)
        b.put(1,1);b.put(1,1);b.put(n-2,4);b.put(1,1);b.put(dx,n);b.put(dy,n)
    b.put(0,1);b.put(4,5);b.put(1,1)  # SetFillStyle1 = 1
    move(0,0)
    for dx,dy in ((800,0),(0,800),(-800,0),(0,-800)):
        edge(dx,dy)
    move(800,800)
    for dx,dy in ((800,0),(0,800),(-800,0),(0,-800)):
        edge(dx,dy)
    b.put(0,6)
    styles=bytes([1,0,240,40,40,255,0])  # one opaque red fill, no lines
    return u16(shape_id)+rect(0,1600,0,1600)+styles+b.data()
def open_fill_edges_out_of_order(shape_id=123):
    b=Bits();b.put(1,4);b.put(0,4)  # one fill bit, no line bits
    def move(x,y):
        n=max(abs(x).bit_length()+1,abs(y).bit_length()+1)
        b.put(0,1);b.put(1,5);b.put(n,5);b.put(x,n);b.put(y,n)
    def edge(dx,dy):
        n=max(abs(dx).bit_length()+1,abs(dy).bit_length()+1)
        b.put(1,1);b.put(1,1);b.put(n-2,4);b.put(1,1);b.put(dx,n);b.put(dy,n)
    b.put(0,1);b.put(4,5);b.put(1,1)  # SetFillStyle1 = 1
    move(800,0);edge(0,800)  # B -> C, record starts midway through contour
    move(0,0);edge(800,0)    # A -> B must be prepended to the first edge
    b.put(0,6)
    styles=bytes([1,0,240,40,40,255,0])
    return u16(shape_id)+rect(0,800,0,800)+styles+b.data()
def shape4_fill0_rect(shape_id=122,color=(240,40,40)):
    b=Bits();b.put(1,4);b.put(0,4)  # one fill bit, no line bits
    b.put(0,1);b.put(2,5);b.put(1,1)  # SetFillStyle0 = 1
    b.put(0,1);b.put(1,5);b.put(1,5);b.put(0,1);b.put(0,1)
    for dx,dy in ((800,0),(0,800),(-800,0),(0,-800)):
        n=max(abs(dx).bit_length()+1,abs(dy).bit_length()+1)
        b.put(1,1);b.put(1,1);b.put(n-2,4);b.put(1,1);b.put(dx,n);b.put(dy,n)
    b.put(0,6)
    styles=bytes([1,0,*color,255,0])  # one opaque fill, no lines
    return (u16(shape_id)+rect(0,800,0,800)+rect(0,800,0,800)+bytes([4])+styles+b.data())
def abc():
    a=u16(16)+u16(46)+bytes([0,0,0]) # int,uint,double pools
    a+=bytes([3])+var(4)+b'void'+var(6)+b'Number'
    a+=bytes([2,0x16,0,0,3,7,1,1,7,1,2]) # namespace, ns set, multinames
    a+=bytes([2,0,1,0,0,1,2,2,0,0]) # two methods
    a+=bytes([0,0,1,0,0,2]) # metadata, classes, script (init 0, no traits), bodies
    for method,stack,locals_,code in [(0,1,1,bytes([0x24,7,0x29,0x47])),(1,2,2,bytes([0xd1,0x24,2,0xa2,0x24,5,0xa0,0x48]))]:
        a+=bytes([method,stack,locals_,0,0])+var(len(code))+code+bytes([0,0])
    return a

def activation_trait_abc():
    # Method 1 is flagged NEED_ACTIVATION and returns a newactivation object
    # with one untyped variable trait named activationValue.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    text = b'activationValue'
    a += bytes([2]) + var(len(text)) + text
    a += bytes([2, 0x16, 0, 0, 2, 7, 1, 1])
    a += bytes([2, 0, 1, 0, 0, 0, 1, 0, 0x02])
    a += bytes([0, 0, 0, 2])
    bodies = [(0, bytes([0x47]), 0),
              (1, bytes([0x57, 0x48]), 1)]
    for method, code, trait_count in bodies:
        a += bytes([method, 1, 1, 0, 0]) + var(len(code)) + code + bytes([0, trait_count])
        if trait_count:
            a += bytes([1, 0, 1, 0, 0])
    return a

def coerce_u30_operand_abc():
    # A valid numeric method whose coerce type index starts with opcode 0xA2.
    # If the U30 is skipped, both native decoders mistake that index byte for
    # the binary multiply instruction and underflow its stack.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    a += bytes([3]) + var(4) + b'void' + var(6) + b'Number'
    a += bytes([2, 0x16, 0, 0])  # package namespace and empty namespace sets
    a += var(163)  # sentinel plus 162 QName entries
    a += bytes([7, 1, 1, 7, 1, 2]) + bytes([7, 1, 2]) * 160
    a += bytes([2, 0, 1, 0, 0, 1, 2, 2, 0, 0])
    a += bytes([0, 0, 1, 0, 0, 2])
    bodies = [(0, 1, 1, bytes([0x24, 7, 0x29, 0x47])),
              (1, 1, 2, bytes([0xd1, 0x80, 0xa2, 0x01, 0x48]))]
    for method, stack, locals_, code in bodies:
        a += bytes([method, stack, locals_, 0, 0]) + var(len(code)) + code + bytes([0, 0])
    return a

def document_root_stage_abc():
    # The document class records stage from its instance initializer. Flash
    # makes the root's Stage context available during document construction.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    strings = [b'Root', b'MovieClip', b'stage', b'stageDuringInit',
               b'width', b'widthDuringInit']
    a += bytes([len(strings) + 1]) + b''.join(var(len(value)) + value for value in strings)
    a += bytes([2, 0x16, 0]) + bytes([1])
    a += bytes([len(strings) + 1])
    for name in range(1, len(strings) + 1):
        a += bytes([7, 1, name])
    a += bytes([2]) + bytes([0, 0, 0, 0]) * 2  # two methods, no args or optional flags
    a += bytes([0])  # metadata
    a += bytes([1])  # one class
    a += var(1) + var(2) + bytes([0, 0]) + var(0) + bytes([0])  # instance info
    a += var(1) + bytes([0])  # class initializer and no static traits
    a += bytes([1]) + var(1) + bytes([0])  # script initializer and no traits
    root_init = bytes([0xd0, 0xd0, 0x66, 3, 0x61, 4,
                       0xd0, 0xd0, 0x66, 5, 0x61, 6, 0x47])
    bodies = [(0, root_init), (1, bytes([0x47]))]
    a += bytes([len(bodies)])
    for method, code in bodies:
        a += var(method) + bytes([2, 1, 0, 0]) + var(len(code)) + code + bytes([0, 0])
    return a

def branch_comparison_abc():
    # Two dynamic arguments make abstract string equality visible at a branch.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    strings = [b'unused', b'BranchCompare']
    a += bytes([len(strings) + 1]) + b''.join(var(len(value)) + value for value in strings)
    a += bytes([2, 0x16, 1]) + bytes([1])  # package namespace and namespace sets
    a += bytes([2, 7, 1, 1])  # one QName
    a += bytes([1, 2, 0, 0, 0, 0, 0])  # method with two dynamic parameters
    a += bytes([0, 0, 0, 1])  # metadata, classes, scripts, method bodies
    code = bytes([0xd1, 0xd2, 0x14, 3, 0, 0,
                  0x24, 0, 0x48, 0x24, 42, 0x48])
    a += var(0) + var(2) + var(3) + var(0) + var(0) + var(len(code)) + code
    a += bytes([0, 0])  # exceptions and activation traits
    return a

def constructsuper_chain_abc():
    # Exercise constructsuper across a three-class inheritance chain.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    strings = [b'Grandparent', b'Parent', b'Derived', b'fromGrandparent', b'fromParent']
    a += bytes([len(strings) + 1]) + b''.join(var(len(value)) + value for value in strings)
    a += bytes([2, 0x16, 0]) + bytes([1])
    a += bytes([6])
    for name in range(1, 6):
        a += bytes([7, 1, name])
    a += bytes([5])
    for _ in range(5):
        a += bytes([0, 0, 0, 0])
    a += bytes([0])  # metadata
    a += bytes([3])  # classes
    for name, base, initializer in ((1, 0, 0), (2, 1, 1), (3, 2, 2)):
        a += var(name) + var(base) + bytes([0, 0]) + var(initializer) + bytes([0])
    for _ in range(3):
        a += bytes([3, 0])  # class initializer 3, no static traits
    a += bytes([1, 4, 0])  # script initializer 4, no traits
    bodies = [
        bytes([0xd0, 0x24, 42, 0x61, 4, 0x47]),
        bytes([0xd0, 0x49, 0, 0xd0, 0x24, 43, 0x61, 5, 0x47]),
        bytes([0xd0, 0x49, 0, 0x47]),
        bytes([0x47]),
        bytes([0x47]),
    ]
    a += bytes([len(bodies)])
    for method, code in enumerate(bodies):
        a += var(method) + bytes([2, 1, 0, 1]) + var(len(code)) + code + bytes([0, 0])
    return a
def trait_override_abc():
    # The derived Start trait must shadow the identically named base trait.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    strings = [b'BaseScreen', b'DerivedScreen', b'Start']
    a += bytes([len(strings) + 1]) + b''.join(var(len(value)) + value for value in strings)
    a += bytes([2, 0x16, 0]) + bytes([1])
    a += bytes([4])
    for name in range(1, 4):
        a += bytes([7, 1, name])
    a += bytes([7])
    for _ in range(7):
        a += bytes([0, 0, 0, 0])  # no params, return type, name, or flags
    a += bytes([0])  # metadata
    a += bytes([2])  # classes
    for name, base_name, initializer, start_method in ((1, 0, 0, 2), (2, 1, 1, 3)):
        a += var(name) + var(base_name) + bytes([0, 0]) + var(initializer) + bytes([1])
        a += var(3) + bytes([1]) + var(0) + var(start_method)  # method trait Start
    a += var(4) + bytes([0])  # base class initializer, no static traits
    a += var(5) + bytes([0])  # derived class initializer, no static traits
    a += bytes([1]) + var(6) + bytes([0])  # script initializer, no traits
    bodies = [
        bytes([0xd0, 0x30, 0x47]),  # BaseScreen instance initializer
        bytes([0xd0, 0x30, 0x47]),  # DerivedScreen instance initializer
        bytes([0x24, 42, 0x48]),    # BaseScreen.Start returns 42
        bytes([0x24, 84, 0x48]),    # DerivedScreen.Start returns 84
        bytes([0x47]),              # BaseScreen class initializer
        bytes([0x47]),              # DerivedScreen class initializer
        bytes([0x47]),              # script initializer
    ]
    a += bytes([len(bodies)])
    for method, code in enumerate(bodies):
        a += var(method) + bytes([1, 1, 0, 0]) + var(len(code)) + code + bytes([0, 0])
    return a

def static_trait_abc():
    # The class initializer assigns a static slot, and a static method reads
    # it through the class object in local0.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    strings = [b'StaticFixture', b'counter', b'readCounter']
    a += bytes([len(strings) + 1]) + b''.join(var(len(value)) + value for value in strings)
    a += bytes([2, 0x16, 0]) + bytes([1])
    a += bytes([4])
    for name in range(1, 4):
        a += bytes([7, 1, name])
    a += bytes([4])
    for _ in range(4):
        a += bytes([0, 0, 0, 0])
    a += bytes([0])  # metadata
    a += bytes([1])  # class
    a += var(1) + var(0) + bytes([0, 0]) + var(0) + bytes([0])
    a += var(1) + bytes([2])
    a += var(2) + bytes([0]) + var(1) + var(0) + var(0)  # slot counter
    a += var(3) + bytes([1]) + var(0) + var(2)  # method readCounter
    a += bytes([1]) + var(3) + bytes([0])  # script initializer, no traits
    bodies = [
        bytes([0xd0, 0x30, 0x47]),               # instance initializer
        bytes([0xd0, 0x24, 42, 0x61, 2, 0x47]), # class initializer
        bytes([0xd0, 0x66, 2, 0x48]),            # static getter
        bytes([0x47]),                          # script initializer
    ]
    a += bytes([len(bodies)])
    for method, code in enumerate(bodies):
        a += var(method) + bytes([2, 1, 0, 0]) + var(len(code)) + code + bytes([0, 0])
    return a

def startup_listener_abc():
    # Script initializer registers a closure on the global event target. The
    # callback stores a marker so the SWF-backed session test can verify input.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    strings = [b'', b'mouseDown', b'addEventListener', b'hit']
    a += bytes([len(strings) + 1]) + b''.join(var(len(value)) + value for value in strings)
    a += bytes([2, 0x16, 0, 0, 5, 7, 1, 1, 7, 1, 2, 7, 1, 3, 7, 1, 4])
    a += bytes([2, 0, 0, 0, 0, 1, 0, 0, 0, 0])
    a += bytes([0, 0, 1, 0, 0, 2])
    initializer = bytes([0xd0, 0x2c, 2, 0x40, 1, 0x46, 3, 2, 0x47])
    callback = bytes([0xd0, 0x24, 42, 0x61, 4, 0x47])
    for method, stack, locals_, code in [(0, 2, 1, initializer), (1, 1, 2, callback)]:
        a += bytes([method, stack, locals_, 0, 0]) + var(len(code)) + code + bytes([0, 0])
    return a
def property_exception_abc():
    # One script initializer: set/get a dynamic global property, then throw a
    # number and catch it through the ABC exception table before returning.
    a = u16(16) + u16(46)
    a += bytes([0, 0, 0])                 # int/uint/double pools
    a += bytes([2]) + var(5) + b'value'   # string pool
    a += bytes([2, 0x16, 0])              # public namespace
    a += bytes([1])                       # namespace sets
    a += bytes([2, 7, 1, 1])              # QName public::value
    a += bytes([1, 0, 0, 0, 0])           # method: void(), unnamed
    a += bytes([0])                       # metadata count
    a += bytes([0])                       # class count
    a += bytes([1, 0, 0])                 # one script, method 0, no traits
    code = bytes([0xd0, 0x24, 42, 0x61, 1, 0xd0, 0x66, 1, 0x29,
                  0x24, 7, 0x03, 0x47, 0x29, 0x47])
    a += bytes([1, 0, 2, 1, 1, 1, len(code)]) + code
    a += bytes([1])                       # one exception
    a += bytes([9, 12, 13, 0, 0])         # from/to/target/type/name
    a += bytes([0])                       # body traits
    return a
def compatibility_alias_abc():
    # Resolve a qualified portable class alias and store the result on the
    # global object so the normal SWF startup path can assert the lookup.
    a = u16(16) + u16(46)
    a += bytes([0, 0, 0])
    strings = [b'flash.net', b'URLStream', b'flash.geom', b'Point', b'flash.events', b'StatusEvent',
               b'aliasNet', b'aliasGeom', b'aliasStatus']
    a += bytes([len(strings) + 1]) + b''.join(var(len(value)) + value for value in strings)
    a += bytes([4, 0x16, 1, 0x16, 3, 0x16, 5])
    a += bytes([1])
    a += bytes([7, 7, 1, 2, 7, 2, 4, 7, 3, 6, 7, 0, 7, 7, 0, 8, 7, 0, 9])
    a += bytes([1, 0, 0, 0, 0])
    a += bytes([0, 0, 1, 0, 0])
    code = bytes([0xd0, 0x60, 1, 0x61, 4,
                  0xd0, 0x60, 2, 0x61, 5,
                  0xd0, 0x60, 3, 0x61, 6, 0x47])
    a += bytes([1, 0, 2, 1, 1, 1, len(code)]) + code + bytes([0, 0])
    return a
def rethrow_abc():
    # The inner handler rethrows its caught value; the outer handler catches
    # that rethrow before the script initializer returns normally.
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    a += bytes([2]) + var(7) + b'rethrow'
    a += bytes([2, 0x16, 0]) + bytes([1])
    a += bytes([2, 7, 1, 1])
    a += bytes([1, 0, 0, 0, 0]) + bytes([0, 0, 1, 0, 0])
    code = bytes([0xd0, 0x24, 1, 0x61, 1, 0x24, 7, 0x03, 0x47,
                  0x03, 0x47, 0x29, 0x47])
    a += bytes([1, 0, 2, 1, 1, 1, len(code)]) + code
    a += bytes([2, 5, 8, 9, 0, 0, 5, 10, 11, 0, 0]) + bytes([0])
    return a
def finally_cleanup_abc():
    a = u16(16) + u16(46) + bytes([0, 0, 0])
    a += bytes([2]) + var(7) + b'cleanup'
    a += bytes([2, 0x16, 0]) + bytes([1])
    a += bytes([2, 7, 1, 1])
    a += bytes([1, 0, 0, 0, 0]) + bytes([0, 0, 1, 0, 0])
    code = bytes([0xd0, 0x24, 1, 0x61, 1, 0x24, 7, 0x03, 0x47,
                  0x29, 0xd0, 0x24, 2, 0x61, 1, 0x47])
    a += bytes([1, 0, 2, 1, 1, 1, len(code)]) + code
    a += bytes([1, 5, 8, 9, 0, 0]) + bytes([0])
    return a
(out/'numeric.abc').write_bytes(abc())
(out/'avm2-coerce-u30-demo.abc').write_bytes(coerce_u30_operand_abc())
(out/'document-root-stage-demo.abc').write_bytes(document_root_stage_abc())
(out/'activation-trait-demo.abc').write_bytes(activation_trait_abc())
# Register a supplied callback at a supplied frame on the supplied receiver.
# Tests drive frame entry separately to distinguish registration from execution.
registration = u16(16) + u16(46) + bytes([0, 0, 0])
registration += bytes([2]) + var(14) + b'addFrameScript'
registration += bytes([2, 0x16, 0, 0, 2, 7, 1, 1])
registration += bytes([1, 2, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1])
registration_code = bytes([0xd0, 0xd1, 0xd2, 0x4f, 1, 2, 0x47])
registration += bytes([0, 3, 3, 0, 0]) + var(len(registration_code)) + registration_code + bytes([0, 0])
(out/'frame-script-registration.abc').write_bytes(registration)
base=tag(9,bytes([24,34,52]))+tag(32,square())
touching_contours_tags=(tag(9,bytes([0,0,0]))+tag(32,touching_fill_contours())+
                        tag(26,bytes([6])+u16(1)+u16(121)+matrix(2000,2000))+tag(1))
(out/'shape-touching-fill-contours-demo.swf').write_bytes(swf(movie(touching_contours_tags)))
(out/'shape-open-fill-edge-link-demo.swf').write_bytes(swf(movie(
    tag(9,bytes([0,0,0]))+tag(32,open_fill_edges_out_of_order())+
    tag(26,bytes([6])+u16(1)+u16(123)+matrix(2000,2000))+tag(1))))
(out/'shape4-fill0-direction-demo.swf').write_bytes(swf(movie(
    tag(83,shape4_fill0_rect())+
    tag(26,bytes([6])+u16(1)+u16(122)+matrix(2000,2000))+tag(1))))
shape1_max_styles = (u16(120) + rect(0, 800, 0, 800) + bytes([255]) +
                     bytes([0, 12, 34, 56]) * 255 + bytes([255]) +
                     (u16(20) + bytes([80, 90, 100])) * 255 + bytes([0, 0]))
(out/'shape1-max-styles-demo.swf').write_bytes(
    swf(movie(tag(2, shape1_max_styles) + tag(1))))
static=movie(base+tag(26,bytes([6])+u16(1)+u16(1)+matrix(2000,2000))+tag(1))
for kind in (b'F',b'C'):(out/f'square-{kind.decode()}.swf').write_bytes(swf(static,kind))
# A ZWS container under a pre-13 version is a spec violation, so it stays in the
# negative corpus: NSR and the reference must diagnose it, not inflate it silently.
(out/'square-Z.swf').write_bytes(invalidSWF(static,b'Z',3))
(out/'trailing-fws-demo.swf').write_bytes(
    swf(static, b'F') + bytes.fromhex('563412fac68c0400'))
tags=tag(69,u32(8))+tag(82,u32(0)+b'\0'+abc())+base
for i in range(120):
    x=round((80+i*3)*20);y=round((230+100*math.sin(i/120*2*math.pi))*20)
    tags+=tag(26,bytes([6 if i==0 else 5])+u16(1)+(u16(1) if i==0 else b'')+matrix(x,y))+tag(1)
(out/'native-demo.swf').write_bytes(swf(movie(tags,120),b'C'))
# A compact AVM2 demo movie used by runtime tests. It deliberately keeps the
# timeline small so tests exercise script startup and frame advancement without
# depending on a proprietary game asset.
avm2_tags=tag(69,u32(8))+tag(82,u32(0)+b'\0'+abc())+base
avm2_tags+=tag(26,bytes([6])+u16(1)+u16(1)+matrix(2000,2000))+tag(1)
avm2_tags+=tag(26,bytes([5])+u16(1)+matrix(4000,2000))+tag(1)
(out/'avm2-demo.swf').write_bytes(swf(movie(avm2_tags,2),b'C'))
(out/'avm2-demo-fws.swf').write_bytes(swf(movie(avm2_tags,2),b'F'))
(out/'avm2-demo-zws.swf').write_bytes(swf(movie(avm2_tags,2),b'Z'))
constructsuper_tags = (tag(82, u32(0) + b'constructsuper-chain\0' + constructsuper_chain_abc()) +
                       base + tag(1))
(out/'constructsuper-chain-demo.swf').write_bytes(swf(movie(constructsuper_tags)))
trait_override_tags = (tag(82, u32(0) + b'trait-override\0' + trait_override_abc()) +
                       base + tag(1))
(out/'trait-override-demo.swf').write_bytes(swf(movie(trait_override_tags)))
static_trait_tags = (tag(82, u32(0) + b'static-trait\0' + static_trait_abc()) +
                     base + tag(1))
(out/'static-trait-demo.swf').write_bytes(swf(movie(static_trait_tags)))
branch_comparison_tags = (tag(82, u32(0) + b'branch-comparison\0' + branch_comparison_abc()) +
                          base + tag(1))
(out/'branch-comparison-demo.swf').write_bytes(swf(movie(branch_comparison_tags)))
startup_listener_tags = (tag(82, u32(0) + b'startup-listener\0' + startup_listener_abc()) +
                         base + tag(1))
(out/'avm2-startup-listener-demo.swf').write_bytes(swf(movie(startup_listener_tags)))
# A longer AVM2 timeline stresses repeated frame placement, startup action
# execution, and save-state restoration beyond the compact two-frame smoke test.
avm2_long_tags = tag(69, u32(8)) + tag(82, u32(0) + b'long-avm2\0' + abc()) + base
for i in range(24):
    flags = bytes([6 if i == 0 else 5]) + u16(1) + (u16(1) if i == 0 else b'')
    avm2_long_tags += tag(26, flags + matrix(1000 + i * 350, 1800 + (i % 4) * 500)) + tag(1)
(out/'avm2-long-demo.swf').write_bytes(swf(movie(avm2_long_tags, 24), b'C'))
property_exception_tags = (tag(82, u32(0) + b'property-exception\0' + property_exception_abc()) +
                           base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'avm2-property-exception-demo.swf').write_bytes(swf(movie(property_exception_tags)))
compatibility_tags = (tag(82, u32(0) + b'compatibility-alias\0' + compatibility_alias_abc()) +
                      base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'avm2-compatibility-alias-demo.swf').write_bytes(swf(movie(compatibility_tags)))
(out/'avm2-builtins-demo.swf').write_bytes(swf(movie(compatibility_tags)))
rethrow_tags = (tag(82, u32(0) + b'rethrow\0' + rethrow_abc()) + base +
                tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'avm2-rethrow-demo.swf').write_bytes(swf(movie(rethrow_tags)))
cleanup_tags = (tag(82, u32(0) + b'cleanup\0' + finally_cleanup_abc()) + base +
                tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'avm2-finally-cleanup-demo.swf').write_bytes(swf(movie(cleanup_tags)))
# Metadata and asset fixtures exercise loader behavior without ActionScript.
symbol_class = tag(76, u16(2) + u16(0) + b'DemoRoot\0' + u16(1) + b'ChildRoot\0') + base
(out/'symbolclass-demo.swf').write_bytes(swf(movie(symbol_class + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))))
# A late root placement owns a two-frame child animation. Named controls must
# use time since placement, just like rendering, rather than the global tick.
late_control = (tag(26, bytes([38]) + u16(1) + u16(1) + matrix(16000, 0) + b'control\0') + tag(1) +
                tag(26, bytes([5]) + u16(1) + matrix(2000, 0)) + tag(1) + tag(0))
late_binding = (tag(69, u32(8)) + tag(82, u32(0) + b'late-binding\0' + startup_listener_abc()) + base +
                tag(39, u16(10) + u16(2) + late_control) +
                tag(76, u16(2) + u16(0) + b'Sprite\0' + u16(10) + b'MovieClip\0') +
                tag(1) + tag(26, bytes([38]) + u16(1) + u16(10) + matrix(1000, 1000) + b'wrapper\0') +
                tag(1) + tag(1) + tag(1))
(out/'late-timeline-binding-demo.swf').write_bytes(swf(movie(late_binding, 4)))
# ExportAssets is linkage metadata used by loaders and libraries. Keep this
# fixture deliberately small so the parser test also covers the empty-name
# rejection path without proprietary assets.
export_assets = tag(56, u16(2) + u16(1) + b'rootShape\0' + u16(999) + b'\0') + base
(out/'exportassets-demo.swf').write_bytes(swf(movie(export_assets + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))))
sound = tag(14, u16(7) + bytes([0x30]) + u32(4) + bytes([0, 64, 128, 255]))
(out/'sound-demo.swf').write_bytes(swf(movie(sound + base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))))
button_sound = (tag(14, u16(70) + bytes([0x30]) + u32(1) + bytes([128])) +
                tag(17, u16(71) + u16(70) + bytes([0x08, 1]) + u32(2400) +
                    u16(0x1234) + u16(0x5678) + u16(0) * 3))
(out/'button-sound-envelope-demo.swf').write_bytes(swf(movie(button_sound + tag(1))))
# DefineSound MP3 data begins with a signed LatencySeek value, not audio bytes.
sound_mp3_latency = tag(14, u16(12) + bytes([0x20]) + u32(1152) + u16(0xfff9) +
                        b'\xff\xfb\x90\x64single-mp3')
(out/'sound-mp3-latency-demo.swf').write_bytes(
    swf(movie(sound_mp3_latency + base + tag(1))))
# SWF ADPCM format 1: 2-bit codes, zero predictor/index, and one zero delta.
sound_adpcm = tag(14, u16(11) + bytes([0x10]) + u32(2) + bytes.fromhex('00000000'))
(out/'sound-adpcm-demo.swf').write_bytes(
    swf(movie(sound_adpcm + base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))))
# Timeline sound metadata must remain parseable even when no platform audio
# backend is present. StartSound's SoundInfo is intentionally minimal here.
# SoundStream format 0 is uncompressed PCM in older SWF producers.
sound_timeline = sound + tag(15, u16(7) + bytes([0])) + tag(45, bytes([0, 0x00, 1, 0])) + tag(19, b'pcm-stream-block')
(out/'sound-timeline-demo.swf').write_bytes(
    swf(movie(sound_timeline + base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))))
# StartSound is scoped to the timeline that contains it. The child emits
# separate cues on its first and second local frames; neither belongs to root.
sound_sprite_frames = (
    tag(15, u16(7) + bytes([0])) + tag(1) +
    tag(15, u16(7) + bytes([0])) + tag(1) + tag(0))
sound_sprite_movie = (
    sound + tag(39, u16(90) + u16(2) + sound_sprite_frames) +
    tag(26, bytes([6]) + u16(1) + u16(90) + matrix(0, 0)) + tag(1))
(out/'sound-sprite-timeline-demo.swf').write_bytes(
    swf(movie(sound_sprite_movie), version=3))
# A clip's own frame action runs after its display list is bound but before its
# children run theirs (the reference's pre-order entry). The parent's script sets
# x=5; the placed child's script copies x into y. Pre-order gives y=5; a
# post-order subtree would read x before the parent set it and store 0.
order_child = tag(39, u16(61) + u16(1) +
                  doAction(bytes([0x96]) + u16(9) + b'\0_root.y\0' +
                        bytes([0x96]) + u16(9) + b'\0_root.x\0' +
                        bytes([0x1c, 0x1d])) +
                  tag(1) + tag(0))
order_parent = tag(39, u16(62) + u16(1) +
                   tag(26, bytes([6]) + u16(1) + u16(61) + matrix(0, 0)) +
                   doAction(bytes([0x96]) + u16(9) + b'\0_root.x\0' +
                         bytes([0x96]) + u16(5) + bytes([7]) + struct.pack('<i', 5) +
                         bytes([0x1d])) +
                   tag(1) + tag(0))
(out/'clip-entry-order-demo.swf').write_bytes(
    swf(movie(order_child + order_parent +
            tag(26, bytes([6]) + u16(1) + u16(62) + matrix(0, 0)) + tag(1))))
# PlaceFlagMove + PlaceFlagHasCharacter is PlaceObjectAction::Replace
# (swf/src/read.rs:1929-1938), and the reference applies it to the child that
# already stands at the depth: movie_clip.rs:4530-4536 takes
# `child_by_depth(depth)`, calls `replace_with(id)` on that same DisplayObject
# and then `apply_place_object`, which assigns matrix/color transform/ratio only
# when the tag carried them and never re-sets name, clip depth or clip actions
# ("Purposely omitted properties", display_object.rs:2598-2601). Verified on the
# reference worker: the depth-1 Replace of id 2 that carries a matrix but no Name
# answers `avm1.clip._root.a#1.characterId = 2` at x=5 on the reference's frame-2
# dump, so the standing child keeps its authored name across the character swap.
(out/'placeobject2-replace-keeps-name-demo.swf').write_bytes(
    swf(movie(tag(32,square(shape_id=1)) + tag(32,square(shape_id=2,red=24,green=34,blue=52)) +
            tag(26, bytes([0x26]) + u16(1) + u16(1) + matrix(0,0) + b'a\0') + tag(1) +
            tag(26, bytes([7]) + u16(1) + u16(2) + matrix(100,0)) + tag(1),
            frames=2), version=3))
# StartSound's SOUNDINFO uses a flag byte followed by conditional UI32/UI16
# fields and bounded eight-byte envelope points. The malformed form truncates
# the final envelope point inside its tag; the next tag must remain aligned.
sound_info = (bytes([0x3F]) + u32(120) + u32(2400) + u16(3) + bytes([1]) +
              u32(600) + u16(0x7FFF) + u16(0x4000))
sound_info_movie = sound + tag(15, u16(7) + sound_info) + tag(9, bytes([17, 34, 51])) + tag(1)
(out/'sound-info-boundary-demo.swf').write_bytes(swf(movie(sound_info_movie)))
truncated_sound_info = sound + tag(15, u16(7) + bytes([0x08, 1]) + u32(600) + u16(0x7FFF))
truncated_sound_info += tag(9, bytes([17, 34, 51])) + tag(1)
(out/'sound-info-truncated-boundary-demo.swf').write_bytes(
    swf(movie(truncated_sound_info)))
# Streamed ADPCM uses the same per-block bitstream decoder as DefineSound.
sound_adpcm_stream = tag(45, bytes([0, 0x10, 2, 0])) + tag(19, bytes.fromhex('00000000'))
(out/'sound-stream-adpcm-demo.swf').write_bytes(
    swf(movie(sound_adpcm_stream + base + tag(1))))
# Non-MP3 StreamTagReader playback ends at the first empty frame, so the later
# block must start a second stream segment.
sound_stream_adpcm_gap = (
    tag(45, bytes([0, 0x10]) + u16(2)) +
    tag(19, bytes.fromhex('00000000')) + tag(1) +
    tag(1) +
    tag(19, bytes.fromhex('11223344')) + tag(1))
(out/'sound-stream-adpcm-gap-demo.swf').write_bytes(
    swf(movie(sound_stream_adpcm_gap, frames=3)))
# Video stream metadata and one encoded frame are retained for a future
# backend, while parsing remains useful on systems without a video codec.
video_stream = tag(60, u16(80) + u16(1) + u16(16) + u16(16) + bytes([0x08, 2]))
video_frame = tag(61, u16(80) + u16(0) + b'video-frame-payload')
(out/'video-stream-demo.swf').write_bytes(
    swf(movie(video_stream + video_frame + base + tag(1))))
import_assets = tag(57, b'local-library.swf\0' + u16(1) +
                     u16(81) + b'ImportedShape\0')
# Adobe caps tag 57 at SWF 7 and states Flash Player 8 or later ignores it
# (swf-spec-19.txt:1489-1491, :1491 minimum/maximum SWF 5-7), so the demo that still
# reaches the dictionary has to live in a SWF 5-7 file.
(out/'import-assets-demo.swf').write_bytes(
    swf(movie(import_assets + base + tag(1))))
# The identical payload outside that range is skipped by its declared tag length:
# the import dictionary stays empty and the later DefineShape3 stays aligned.
(out/'import-assets-swf8-ignored-demo.swf').write_bytes(
    swf(movie(import_assets + base + tag(1)), version=8))
import_assets2 = tag(71, b'local-library.swf\0' + bytes([1, 0]) + u16(1) +
                     u16(81) + b'ImportedShape\0')
# Tag 71 replaces tag 57 for SWF 8 and later (swf-spec-19.txt:1598, :1606 minimum SWF 8),
# so the default SWF 13 header keeps it in force and its symbols still land in the
# dictionary.
(out/'import-assets2-demo.swf').write_bytes(
    swf(movie(import_assets2 + base + tag(1))))
bad_import_assets2 = tag(71, b'local-library.swf\0' + bytes([1, 0, 1]))
(out/'bad-import-assets2-demo.swf').write_bytes(
    swf(movie(bad_import_assets2 + base + tag(1))))
# DefineButtonSound has four transition slots. Use distinct loop counts in all
# slots to verify hover-out, hover-in, press, and release dispatch. Include a
# real Button2 hit target so the test exercises pointer hit testing.
# SnakeMania's menu buttons live inside the `playfield` clip the game moves with
# _x/_y, and their chips are ONE black rectangle recolored by the per-record
# DefineButton2 color transform (UP gray mul 0.6015 add 82, OVER blue, DOWN|HIT
# red) while the label ("1 Player") is a DefineText character placed in the
# button's own state records. A fixture must exercise all three at once: the
# per-record transform, button-state text, and parent-relative placement
# through the playfield origin (the same placement-origin behavior that fixed
# the mis-placed snake head and eggs). Ruffle paints the gray chip and label
# inside the playfield; a renderer that drops the record transform paints
# black-on-black and a renderer that treats the playfield child placement as
# stage-absolute paints the chip at the wrong spot.
def button_ct_record(flags, char_id, depth, mul, add):
    # Proven Ruffle-accepted layout (swf/src/read.rs:858): flags u8, charId u16,
    # depth u16, MATRIX (matrix() helper), then the CXFORMWITHALPHA bit field:
    # hasAdd, hasMult, 4-bit channel width, then the four signed fixed-8.8
    # MULTIPLIER channels, then the four signed ADD channels.
    b = Bits()
    b.put(1, 1); b.put(1, 1); b.put(10, 4)
    for v in mul: b.put(v, 10)
    for v in add: b.put(v, 10)
    return bytes([flags]) + u16(char_id) + u16(depth) + matrix(0, 0) + b.data()
gray_ct = ((154, 154, 154, 256), (82, 82, 82, 0))
blue_ct = ((0, 0, 0, 256), (0, 0, 255, 0))
red_ct = ((0, 0, 0, 256), (255, 0, 0, 0))
plain_ct = ((256, 256, 256, 256), (0, 0, 0, 0))
button_chip = square(red=0, green=0, blue=0, shape_id=9)
button_glyph_bits = Bits()
button_glyph_bits.put(1, 4); button_glyph_bits.put(0, 4)
button_glyph_bits.put(0, 1); button_glyph_bits.put(5, 5)
button_glyph_bits.put(1, 5); button_glyph_bits.put(0, 1); button_glyph_bits.put(0, 1)
button_glyph_bits.put(1, 1)
for dx, dy in ((400, 0), (0, 400), (-400, 0), (0, -400)):
    button_glyph_bits.put(1, 1); button_glyph_bits.put(1, 1); button_glyph_bits.put(8, 4)
    button_glyph_bits.put(1, 1); button_glyph_bits.put(dx, 10); button_glyph_bits.put(dy, 10)
button_glyph_bits.put(0, 1); button_glyph_bits.put(0, 5)
button_glyph = button_glyph_bits.data()
button_font_name = b'ButtonFont'
button_font = (u16(20) + bytes([0x00, 0x00, len(button_font_name)]) + button_font_name +
               u16(1) + u16(4) + u16(4 + len(button_glyph)) + button_glyph + bytes([65]))
button_text_bits = Bits(); button_text_bits.put(0, 8); button_text_bits.put(8, 8)
button_text = (u16(21) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
               bytes([0x8c]) + u16(20) + bytes([20, 40, 60]) + u16(800) +
               bytes([1]) + button_text_bits.data() + bytes([0]))
button_sound_actions = u16(0) + u16(0) + bytes([0])
button_ct_records = (button_ct_record(1, 9, 1, *gray_ct) +
                     button_ct_record(2, 9, 1, *blue_ct) +
                     button_ct_record(0x0c, 9, 1, *red_ct) +
                     button_ct_record(1, 21, 2, *plain_ct) +
                     button_ct_record(2, 21, 2, *plain_ct) +
                     button_ct_record(0x0c, 21, 2, *plain_ct))
button_sound_button = tag(34, u16(2) + bytes([0]) +
                          u16(3 + len(button_ct_records)) + button_ct_records +
                          bytes([0]) + u16(0) + u16(0x0004) + bytes([0]))
button_playfield = tag(26, bytes([6]) + u16(1) + u16(2) + matrix(2000, 1000))
button_sound = (sound + tag(32, button_chip) + tag(48, button_font) +
                tag(11, button_text) + button_sound_button +
                tag(17, u16(2) +
                    u16(7) + bytes([0x04]) + u16(1) +
                    u16(7) + bytes([0x04]) + u16(2) +
                    u16(7) + bytes([0x04]) + u16(3) +
                    u16(7) + bytes([0x04]) + u16(4))
                + button_playfield + tag(1))
(out/'button-sound-demo.swf').write_bytes(
    swf(movie(button_sound, frames=2), version=4))
bad_button_sound = sound + tag(17, u16(2) + u16(7) + bytes([0x08, 33]))
(out/'bad-button-sound-demo.swf').write_bytes(swf(movie(bad_button_sound)))

# Recognized but unsupported tag forms remain a bounded negative fixture.
unsupported_tag_matrix = tag(91, b'') + tag(999, b'future')
(out/'unsupported-tag-matrix.swf').write_bytes(swf(movie(unsupported_tag_matrix + tag(1))))
(out/'bad-font4-demo.swf').write_bytes(swf(movie(tag(91, b''))))
# Non-PCM stream data remains encoded until the platform decoder takes it.
# The payload is intentionally short/invalid so tests exercise safe decoder
# fallback without bundling copyrighted audio.
mp3_stream = tag(45, bytes([0, 0x20, 1, 0]) + u16(0xfffd)) + tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64stream')
(out/'sound-stream-mp3-demo.swf').write_bytes(swf(movie(mp3_stream + base + tag(1))))
delayed_mp3_stream = (tag(45, bytes([0, 0x20, 1, 0]) + u16(0xfffd)) +
                      tag(1) + tag(1) + tag(1) +
                      tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64stream') + tag(1))
(out/'sound-stream-mp3-delayed-demo.swf').write_bytes(
    swf(movie(delayed_mp3_stream, frames=4)))
delayed_sprite_stream = (tag(45, bytes([0, 0x20, 1, 0]) + u16(0xfffd)) +
                         tag(1) + tag(1) + tag(1) +
                         tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64stream') +
                         tag(1) + tag(0))
delayed_sprite_stream_movie = (
    tag(39, u16(91) + u16(4) + delayed_sprite_stream) +
    swf_builder.addPlaceObject2(1, 91) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'sound-stream-mp3-delayed-sprite-demo.swf').write_bytes(
    swf(movie(delayed_sprite_stream_movie, frames=4)))
removed_sprite_stream = (
    tag(45, bytes([0, 0x20, 1, 0]) + u16(0xfffd)) +
    tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64stream') +
    tag(1) + tag(0))
removed_sprite_stream_movie = (
    tag(39, u16(92) + u16(1) + removed_sprite_stream) +
    swf_builder.addPlaceObject2(1, 92) + tag(1) +
    tag(28, u16(1)) + tag(1) + tag(1))
(out/'sound-stream-removed-sprite-demo.swf').write_bytes(
    swf(movie(removed_sprite_stream_movie, frames=3)))
# The first block buffers enough samples to bridge frame 1 and reach the frame-2
# block. The frame-3 hole then exhausts that buffer, so frame 4 starts a new stream.
buffered_mp3_stream = (
    tag(45, bytes([0, 0x20]) + u16(576) + u16(0xfffd)) +
    tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64first') + tag(1) +
    tag(1) +
    tag(19, u16(576) + u16(0xfffd) + b'\xff\xfb\x90\x64bridge') + tag(1) +
    tag(1) +
    tag(19, u16(576) + u16(0xfffd) + b'\xff\xfb\x90\x64restart') + tag(1))
(out/'sound-stream-mp3-buffered-gap-demo.swf').write_bytes(
    swf(movie(buffered_mp3_stream, frames=5)))
# StopSounds drops the active stream voice in frame 2. Ruffle clears the stale
# stream handle at the next frame boundary and starts again on frame 3's block.
stop_sounds_resume_stream = (
    tag(45, bytes([0, 0x20]) + u16(1152) + u16(0xfffd)) +
    tag(43, b'stream-start\0') +
    tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64first') + tag(1) +
    doAction(bytes([0x09])) +
    tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64stopped') + tag(1) +
    tag(43, b'stream-resume\0') +
    tag(19, u16(1152) + u16(0xfffd) + b'\xff\xfb\x90\x64resume') + tag(1))
(out/'sound-stream-stop-sounds-resume-demo.swf').write_bytes(
    swf(movie(stop_sounds_resume_stream, frames=3), version=3))
(out/'sound-stream-mp3-truncated-head-demo.swf').write_bytes(
    swf(movie(tag(45, bytes([0, 0x20, 1, 0])) + tag(1))))
# DefineBinaryData is a common loader resource; retain its opaque bytes.
binary_data = tag(87, u16(42) + u32(0) + b'embedded-loader-data')
(out/'binary-data-demo.swf').write_bytes(swf(movie(binary_data + base + tag(1))))
# The fixed six-byte DefineBinaryData prefix must be complete; the enclosing
# tag length keeps the following tag from being inferred after a bad prefix.
short_binary_data = tag(87, u16(43) + u32(0)[:3]) + tag(9, bytes([220, 20, 20]))
(out/'bad-binary-data-prefix-demo.swf').write_bytes(swf(movie(short_binary_data + tag(1))))
# Scene/frame labels and metadata are loader-facing timeline resources.
scene_labels = tag(86, var(1) + var(0) + b'root\0' +
                   var(1) + var(0) + b'gameplay\0')
metadata = tag(77, b'<demo version="1"/>\0')
font_name = tag(88, u16(5) + b'DemoFont\0copyright\0')
scaling_grid = tag(78, u16(1) + rect(100, 700, 100, 700))
# DefineFontAlignZones (tag 73): FontID UI16, one CSMTableHint byte (CSMTableHint UB[2]
# = 0 thin / 1 medium / 2 thick, then Reserved UB[6], docs/swf-spec-19.txt:4610-4614), then
# a ZoneTable of ZONERECORDs = NumZoneData UI8 (always 2), two ZONEDATA pairs
# (AlignmentCoordinate + Range, docs/swf-spec-19.txt:4620-4626) and a trailing
# Reserved UB[6] | ZoneMaskY | ZoneMaskX byte (0b11 when both axes have zones).
# The reference reads exactly this layout and rejects a thickness hint of 3
# (../RuffleTrace/swf/src/read.rs:1164-1189: thickness = flags >> 6 must be Thin/Medium/Thick,
# then per zone: u8 2, four i16, u8 3).
font_align = tag(73, u16(1) + bytes([1 << 6]) + bytes([2]) +
                 struct.pack('<hhhh', 0, 1000, 0, 800) + bytes([0x03]))
# CSMTextSettings (tag 74): TextID UI16, flag byte (UseFlashType UB[2], GridFit UB[3],
# Reserved UB[3]) with GridFit only None/Pixel/SubPixel, Thickness/Sharpness F32 and a
# trailing Reserved UI8 (docs/swf-spec-19.txt:4829-4845); 12 bytes total. The reference
# decodes use_advanced_rendering = flags & 0x40 and grid_fit = (flags >> 3) & 3 and rejects
# grid_fit 3 (../RuffleTrace/swf/src/read.rs:920-934), so 0x48 = advanced + Pixel grid fit.
csm_settings = tag(74, u16(1) + bytes([0x48]) + struct.pack('<ff', 0.0, 0.0) + bytes([0]))
font4 = tag(91, u16(9) + bytes([0x04]) + b'DemoFont4\0cff-data')
(out/'timeline-metadata-demo.swf').write_bytes(
    swf(movie(tag(69, u32(0x10)) + scene_labels + metadata + font_name +
             tag(65, u16(256) + u16(15)) + tag(66, u16(3) + u16(1)) +
             base + scaling_grid + font_align + csm_settings + font4 + tag(1))))
(out/'bad-metadata-unterminated-demo.swf').write_bytes(
    swf(movie(tag(77, b'<demo version="1"/>') + tag(1))))
(out/'bad-metadata-trailing-demo.swf').write_bytes(
    swf(movie(tag(77, b'<demo version="1"/>\0x') + tag(1))))
(out/'bad-file-attributes-short-demo.swf').write_bytes(
    swf(movie(tag(69, u32(0x10)[:-1]) + tag(1))))
(out/'bad-file-attributes-trailing-demo.swf').write_bytes(
    swf(movie(tag(69, u32(0x10) + b'\0') + tag(1))))
(out/'bad-scaling-grid-truncated-demo.swf').write_bytes(
    swf(movie(tag(78, u16(1)) + tag(1))))
(out/'bad-scaling-grid-trailing-demo.swf').write_bytes(
    swf(movie(tag(78, u16(1) + rect(100, 700, 100, 700) + b'\0') + tag(1))))
wide_scene_labels = tag(86, var(1) + var(0x40000000) + b'root\0' +
                        var(1) + var(0x40000000) + b'gameplay\0')
(out/'scene-label-u32-demo.swf').write_bytes(swf(movie(wide_scene_labels + tag(1))))
bad_scene_label = tag(86, var(0) + var(1) + var(0) + b'unterminated')
(out/'bad-scene-label-string-boundary-demo.swf').write_bytes(
    swf(movie(bad_scene_label + tag(9, bytes([12, 34, 56])) + tag(1))))
bad_scene_label_tail = tag(86, var(0) + var(0) + b'\x01')
(out/'bad-scene-label-trailing-boundary-demo.swf').write_bytes(
    swf(movie(bad_scene_label_tail + tag(9, bytes([12, 34, 56])) + tag(1))))
legacy_frame_label = tag(43, b'legacy\0\1')
(out/'frame-label-pre-v6-demo.swf').write_bytes(
    swf(movie(legacy_frame_label + tag(1)), version=5))
# These two fixtures exercise the FrameLabel anchor-flag byte, which only exists
# in SWF 6 or later (swf-spec-19.txt:938 "is_anchor = version >= 6"), so the
# feature gate — not the tag floor — sets their minimum.
bad_frame_label = tag(43, b'unterminated')
(out/'bad-frame-label-string-boundary-demo.swf').write_bytes(
    swf(movie(bad_frame_label + tag(9, bytes([56, 34, 12])) + tag(1)), version=6))
bad_frame_label_tail = tag(43, b'extra\0\1\0')
(out/'bad-frame-label-trailing-boundary-demo.swf').write_bytes(
    swf(movie(bad_frame_label_tail + tag(9, bytes([56, 34, 12])) + tag(1)), version=6))
sound_multi = (tag(14, u16(8) + bytes([0x30]) + u32(2) + bytes([0, 255])) +
               tag(14, u16(9) + bytes([0x20]) + u32(2) + bytes([0x11, 0x22])))
(out/'sound-multi-demo.swf').write_bytes(
    swf(movie(sound_multi + base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))))
# Unsupported SWF sound format remains loadable and is surfaced by name for
# the launcher/backend instead of being treated as PCM.
unsupported_sound = tag(14, u16(13) + bytes([0x40]) + u32(2) + bytes([0x12, 0x34]))
(out/'sound-unsupported-demo.swf').write_bytes(
    swf(movie(unsupported_sound + base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1))))
bad_sound = tag(14, u16(10) + bytes([0x20]) + u32(1) + bytes([0xff]))
(out/'bad-sound-demo.swf').write_bytes(swf(movie(bad_sound)))
# Display-list lifecycle: place a shape on frame 1 and remove it on frame 2.
display_base = tag(9, bytes([24, 34, 52])) + tag(32, square())
display_tags = (display_base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1) +
                tag(28, u16(1)) + tag(1))
(out/'display-list-demo.swf').write_bytes(swf(movie(display_tags, 2)))
# Malformed metadata must be rejected by the loader rather than treated as a
# partially linked document class.
(out/'bad-symbolclass-demo.swf').write_bytes(
    swf(movie(tag(76, u16(1) + u16(0) + b'Broken') + base + tag(1))))
# Nested timeline, transparency, unknown tags, and malformed inputs.
sprite=tag(39,u16(2)+u16(1)+tag(26,bytes([6])+u16(1)+u16(1)+matrix(0,0))+tag(1)+tag(0))
(out/'nested.swf').write_bytes(swf(movie(base+sprite+tag(26,bytes([6])+u16(1)+u16(2)+matrix(2000,2000))+tag(1))))
nested_frame_action = tag(39, u16(3) + u16(1) + doAction(bytes([7, 0])) +
                           tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) +
                           tag(1) + tag(0))
(out/'nested-frame-action-demo.swf').write_bytes(
    swf(movie(base + nested_frame_action +
              tag(26, bytes([6]) + u16(1) + u16(3) + matrix(2000, 2000)) + tag(1))))
nested_branch_end_actions = (
    bytes([0x99]) + struct.pack('<Hh', 2, 1000) + bytes([0x02, 0]))
nested_if_zero_actions = (
    bytes([0x96]) + struct.pack('<H', 3) + b'\0' + b'0\0' +
    bytes([0x9d]) + struct.pack('<Hh', 2, 1000) + bytes([0x02, 0]))
nested_shared_stack_actions = (
    bytes([0x96]) + struct.pack('<H', 5) + bytes([7]) + struct.pack('<i', 42) +
    bytes([0x4c, 0x4d, 0x17, 0]))
(out/'nested-frame-branch-end-demo.swf').write_bytes(
    swf(movie(doAction(nested_branch_end_actions) + tag(1) +
              doAction(nested_if_zero_actions) + tag(1) +
              doAction(nested_shared_stack_actions) + tag(1), 3)))
nested_push_swf3_payload = b'\0' + b'unavailable\0'
nested_push_swf3_actions = (
    bytes([0x96]) + struct.pack('<H', len(nested_push_swf3_payload)) +
    nested_push_swf3_payload + bytes([0]))
(out/'nested-frame-push-unavailable-swf3-demo.swf').write_bytes(
    swf(movie(doAction(nested_push_swf3_actions) + tag(1)), version=3))
(out/'unsupported.swf').write_bytes(swf(movie(tag(999,b'future')+tag(1))))
(out/'opaque-tag-demo.swf').write_bytes(swf(movie(tag(253, b'producer-metadata') +
                                                  tag(25, b'legacy-postscript') +
                                                  tag(93, b'telemetry-config') + tag(1))))
(out/'opaque-high-tag-demo.swf').write_bytes(swf(movie(tag(1002, b'producer-metadata') + tag(1))))
(out/'truncated.swf').write_bytes(swf(static,b'C')[:-4])
(out/'truncated-fws.swf').write_bytes(swf(static,b'F')[:-4])
(out/'truncated-zws.swf').write_bytes(invalidSWF(static,b'Z',3)[:-4])
(out/'oversize.swf').write_bytes(b'FWS'+bytes([10])+u32(0xffffffff))
(out/'resource-limit-demo.swf').write_bytes(
    b'FWS' + bytes([13]) + u32(0x10000020) + rect(0, 13000, 0, 11000) + u16(7680) + u16(1) +
    u16((999 << 6) | 63) + u32(0x10000000))
# Lossless formats: padded palette rows, 15-bit pixels, and premultiplied alpha.
lossless=[('palette',False,bytes([3])+u16(1)+u16(1)+bytes([0])+zlib.compress(bytes([55,201,235,0,0,0,0]))),
          ('rgb15',False,bytes([4])+u16(1)+u16(1)+zlib.compress(bytes([0x7c,0,0,0]))),
          ('argb',True,bytes([5])+u16(1)+u16(1)+zlib.compress(bytes([128,128,0,0])))]
for name,alpha,data in lossless:
    payload=u16(3)+data
    (out/f'{name}.bin').write_bytes(payload)
    (out/f'{name}.swf').write_bytes(swf(movie(tag(36 if alpha else 20,payload)+tag(26,bytes([6])+u16(1)+u16(3)+matrix(0,0))+tag(1))))
bitmap_suite = (tag(20, u16(10) + lossless[0][2]) +
                tag(20, u16(11) + lossless[1][2]) +
                tag(36, u16(12) + lossless[2][2]))
bitmap_places = (tag(9, bytes([24, 34, 52]) ) + bitmap_suite +
                 tag(26, bytes([6]) + u16(1) + u16(10) + matrix(0, 0)) +
                 tag(26, bytes([6]) + u16(1) + u16(11) + matrix(1000, 0)) +
                 tag(26, bytes([6]) + u16(1) + u16(12) + matrix(2000, 0)) + tag(1))
(out/'bitmap-suite-demo.swf').write_bytes(swf(movie(bitmap_places)))
# Some SWF producers insert an obsolete EOI/SOI pair before the JPEG frame
# header. Exercise both the leading form and a pair later in the marker stream.
tiny_jpeg = bytes.fromhex(
    'ffd8ffe000104a46494600010100000100010000ffdb0043000302020302020303030304030304050805050404050a070706080c0a0c0c0b0a0b0b0d0e12100d0e110e0b0b1016101113141515150c0f171816141812141514ffdb00430103040405040509050509140d0b0d1414141414141414141414141414141414141414141414141414141414141414141414141414141414141414141414141414ffc00011080002000203011100021101031101ffc40014000100000000000000000000000000000008ffc40014100100000000000000000000000000000000ffc4001501010100000000000000000000000000000709ffc40014110100000000000000000000000000000000ffda000c03010002110311003f003a03154dffd9')
jpeg_with_leading_pair = b'\xff\xd9\xff\xd8' + tiny_jpeg
jpeg_with_frame_pair = tiny_jpeg.replace(b'\xff\xc0', b'\xff\xd9\xff\xd8\xff\xc0', 1)
jpeg_recovery_tags = (tag(21, u16(13) + jpeg_with_leading_pair) +
                      tag(35, u16(14) + u32(len(jpeg_with_frame_pair)) +
                          jpeg_with_frame_pair + zlib.compress(bytes([255] * 4))) + tag(1))
(out/'bitmap-jpeg-eoi-soi-demo.swf').write_bytes(swf(movie(jpeg_recovery_tags)))
# Bitmap placed beneath a display-list clip depth to exercise clipped bitmap paths.
clipped_bitmap_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                       tag(20, u16(10) + lossless[0][2]) +
                       tag(26, bytes([70]) + u16(1) + u16(1) + matrix(0, 0) + u16(2)) +
                       tag(26, bytes([6]) + u16(2) + u16(10) + matrix(2000, 2000)) + tag(1))
(out/'clipped-bitmap-demo.swf').write_bytes(swf(movie(clipped_bitmap_tags)))
transform_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                  tag(26, bytes([6]) + u16(1) + u16(1) + matrix_scale(2 * 65536, 2 * 65536, 1000, 1000)) + tag(1))
(out/'transform-demo.swf').write_bytes(swf(movie(transform_tags)))
# Unequal skew coefficients in both fields make a slot swap observable: the
# coefficient that leans x must be the one written second (RotateSkew1).
field_order_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                    tag(26, bytes([6]) + u16(1) + u16(1) +
                        matrix_skew(2 * 65536, 65536, 32768, -16384, 1000, 1000)) + tag(1))
(out/'matrix-field-order-demo.swf').write_bytes(swf(movie(field_order_tags)))
# One empty skew field must shear a single axis: RotateSkew0 = 0 keeps m21 zero,
# so the authored lean is a sideways shear and never a vertical one.
skew_x_only_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                    tag(26, bytes([6]) + u16(1) + u16(1) +
                        matrix_skew(65536, 65536, 0, 49152, 1000, 1000)) + tag(1))
(out/'skew-x-only-demo.swf').write_bytes(swf(movie(skew_x_only_tags)))
place3_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
               tag(70, bytes([6, 0]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'placeobject3-demo.swf').write_bytes(swf(movie(place3_tags)))
place3_metadata = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                   tag(70, bytes([6, 0x1f]) + u16(1) + b'DemoSprite\0' + u16(1) +
                       matrix(2000, 2000) + bytes([0, 2, 1])) + tag(1))
(out/'placeobject3-metadata-demo.swf').write_bytes(swf(movie(place3_metadata)))
place3_image_character = (tag(32, square()) +
                          tag(70, bytes([6, 0x10]) + u16(1) + u16(1) +
                              matrix(2000, 2000)) + tag(1))
(out/'placeobject3-image-character-demo.swf').write_bytes(swf(movie(place3_image_character)))
place3_image_class = (tag(70, bytes([0, 0x10]) + u16(1) + b'DemoBitmap\0') + tag(1))
(out/'placeobject3-image-class-demo.swf').write_bytes(swf(movie(place3_image_class)))
place3_visibility = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                     tag(70, bytes([6, 0x60]) + u16(1) + u16(1) + matrix(2000, 2000) +
                         bytes([1, 1, 2, 3, 4])) + tag(1))
(out/'placeobject3-visibility-demo.swf').write_bytes(swf(movie(place3_visibility)))
place3_filter = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                 tag(70, bytes([6, 0x01]) + u16(1) + u16(1) + matrix(2000, 2000) +
                     bytes([1, 1]) + bytes(9)) + tag(1))
(out/'placeobject3-filter-demo.swf').write_bytes(swf(movie(place3_filter)))
gradient_filter = bytes([4, 1]) + bytes(4) + bytes([128]) + bytes(16) + bytes(2) + bytes([0])
convolution_filter = bytes([5, 1, 1]) + bytes(8) + bytes(4) + bytes(4) + bytes([0])
place3_variable_filters = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                           tag(70, bytes([6, 0x01]) + u16(1) + u16(1) + matrix(2000, 2000) +
                               bytes([2]) + gradient_filter + convolution_filter) + tag(1))
(out/'placeobject3-variable-filters-demo.swf').write_bytes(swf(movie(place3_variable_filters)))
blend_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(32, square(235, 90, 55, 2)) +
              tag(70, bytes([6, 0]) + u16(1) + u16(1) + matrix(2000, 2000)) +
              tag(70, bytes([6, 2]) + u16(2) + u16(2) + matrix(2000, 2000) + bytes([3])) + tag(1))
(out/'blend-mode-demo.swf').write_bytes(swf(movie(blend_tags)))
multi_depth = (tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(32, square(235, 90, 55, 2)) +
               tag(26, bytes([6]) + u16(1) + u16(1) + matrix(1000, 1000)) +
               tag(26, bytes([6]) + u16(2) + u16(2) + matrix(5000, 1000)) + tag(1) +
               tag(28, u16(1)) + tag(1))
(out/'multi-depth-demo.swf').write_bytes(swf(movie(multi_depth, 2)))
alpha_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
              tag(26, bytes([14]) + u16(1) + u16(1) + matrix(2000, 2000) + alpha_transform()) + tag(1))
(out/'alpha-transform-demo.swf').write_bytes(swf(movie(alpha_tags)))
# CXFORMWITHALPHA's aAdd=-226 turns the opaque white fill into RGB #ff89ff at
# alpha 29/255, which composites to #fff2ff on the white stage. Dropping aAdd
# leaves the same transformed RGB fully opaque and paints a saturated magenta.
alpha_add_tags = (tag(9, bytes([255, 255, 255])) + tag(32, square(255, 255, 255)) +
                  tag(26, bytes([14]) + u16(1) + u16(1) + matrix(2000, 2000) +
                      swf_builder.color_transform(
                          multipliers=(256, 256, 256, 256),
                          addends=(148, -118, 30, -226), alpha=True)) + tag(1))
(out/'alpha-add-transform-demo.swf').write_bytes(swf(movie(alpha_add_tags)))
color_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
              tag(26, bytes([14]) + u16(1) + u16(1) + matrix(2000, 2000) + rgb_transform()) + tag(1))
(out/'color-transform-demo.swf').write_bytes(swf(movie(color_tags)))
gradient_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square(55, 201, 235, 1, True)) +
                 tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'gradient-demo.swf').write_bytes(swf(movie(gradient_tags)))
clipped_fill=(tag(20,u16(10)+lossless[0][2])+tag(32,square_bitmap())+
              tag(26,bytes([14])+u16(1)+u16(20)+matrix(2000,2000)+rgb_transform())+
              tag(26,bytes([14])+u16(2)+u16(20)+matrix(3000,2000)+rgb_transform())+tag(1))
(out/'clipped-bitmap-fill-demo.swf').write_bytes(swf(movie(clipped_fill)))
gradient_flags=(tag(32,square(55,201,235,21,True).replace(bytes([0x02,0]),bytes([0x32,0]),1))+
                tag(26,bytes([6])+u16(1)+u16(21)+matrix(2000,2000))+tag(1))
(out/'gradient-flags-demo.swf').write_bytes(swf(movie(gradient_flags)))
mask_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(32, square(235, 90, 55, 2)) +
             tag(26, bytes([70]) + u16(1) + u16(1) + matrix(2000, 2000) + u16(2)) +
             tag(26, bytes([6]) + u16(2) + u16(2) + matrix(2200, 2000)) + tag(1))
(out/'mask-demo.swf').write_bytes(swf(movie(mask_tags)))
nested_mask_sprite = tag(39, u16(70) + u16(1) +
                         tag(26, bytes([70]) + u16(1) + u16(1) + matrix(0, 0) + u16(2)) +
                         tag(26, bytes([6]) + u16(2) + u16(2) + matrix(400, 0)) + tag(1) + tag(0))
nested_mask_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                    tag(32, square(235, 90, 55, 2)) + nested_mask_sprite +
                    tag(26, bytes([6]) + u16(1) + u16(70) + matrix(2000, 2000)) + tag(1))
(out/'nested-mask-demo.swf').write_bytes(swf(movie(nested_mask_tags)))
animated_mask_child = (tag(26, bytes([70]) + u16(1) + u16(1) + matrix(1800, 2000) + u16(2)) +
                       tag(26, bytes([6]) + u16(2) + u16(2) + matrix(2200, 2000)) + tag(1) +
                       tag(26, bytes([5]) + u16(1) + matrix(2400, 2000)) +
                       tag(26, bytes([5]) + u16(2) + matrix(2800, 2000)) + tag(1) + tag(0))
animated_mask_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                      tag(32, square(235, 90, 55, 2)) +
                      tag(39, u16(80) + u16(2) + animated_mask_child) +
                      tag(26, bytes([6]) + u16(1) + u16(80) + matrix(0, 0)) + tag(1) + tag(1))
(out/'animated-mask-demo.swf').write_bytes(swf(movie(animated_mask_tags, 2)))
# Combined transformed, nested, and masked display-list fixture used by input/render tests.
interaction_sprite = tag(39, u16(90) + u16(1) +
                          tag(26, bytes([70]) + u16(1) + u16(1) + matrix_scale(2 * 65536, 2 * 65536, 0, 0) + u16(2)) +
                          tag(26, bytes([6]) + u16(2) + u16(2) + matrix(1800, 0)) + tag(1) + tag(0))
interaction_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                    tag(32, square(235, 90, 55, 2)) + interaction_sprite +
                    tag(26, bytes([6]) + u16(1) + u16(90) + matrix(2000, 2000)) + tag(1))
(out/'interaction-display-demo.swf').write_bytes(swf(movie(interaction_tags)))
bad_abc = tag(82, u32(0) + b'\0' + bytes([0xff, 0xff, 0xff]))
(out/'bad-abc-demo.swf').write_bytes(swf(movie(bad_abc + base + tag(1))))
avm1 = doAction(bytes([0x96, 0x01, 0x00, 0x00, 0x00]))
(out/'avm1-demo.swf').write_bytes(swf(movie(avm1 + base + tag(1))))
# AVM1 uses ConstantPool references and CallMethod in the legacy loader.
# With no SceneAndFrameLabelData tag, this exercises the implicit Main entry
# convention and a valid conditional branch to the action terminator.
def avm1_long_action(opcode, payload=b''):
    if not 0x80 <= opcode <= 0xff:
        raise ValueError(f'AVM1 action 0x{opcode:02x} is short and has no length field')
    if len(payload) > 0xffff:
        raise ValueError('AVM1 long-action payload exceeds its U16 length field')
    return bytes([opcode]) + u16(len(payload)) + payload
unknown_tag_payload_boundary = tag(999, tag(9, bytes([0xaa, 0xbb, 0xcc]))) + \
    tag(9, bytes([0x12, 0x34, 0x56])) + tag(1)
(out/'unknown-tag-payload-boundary-demo.swf').write_bytes(
    swf(movie(unknown_tag_payload_boundary)))
truncated_unknown_tag = movie(b'')[:-2] + u16((999 << 6) | 5) + bytes([0x12, 0x34])
(out/'truncated-unknown-tag-demo.swf').write_bytes(swf(truncated_unknown_tag))
opaque_tag_followed_by_action = (
    tag(253, bytes([0x06, 0x07])) +
    doAction(avm1_long_action(0x96, b'\0afterOpaque253\0') +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 253)) +
        bytes([0x1d, 0])) + tag(1))
(out/'opaque-tag-before-doaction-demo.swf').write_bytes(
    swf(movie(opaque_tag_followed_by_action)))
# AVM1 ActionPush type 6 uses SWF's DOUBLE byte order: the high 32-bit word
# is stored first, and each 32-bit word is little-endian.
avm1_double_actions = (avm1_long_action(0x96, b'\0swfDouble\0') +
                       avm1_long_action(0x96, bytes([6]) +
                                        bytes.fromhex('0000f83f00000000')) +
                       bytes([0x1d, 0]))
(out/'avm1-push-double-demo.swf').write_bytes(
    swf(movie(doAction(avm1_double_actions) + tag(1))))
avm1_get_url2_actions = (avm1_long_action(0x96, b'\0https://offline.invalid/score\0') +
                         avm1_long_action(0x96, b'\0_root\0') +
                         avm1_long_action(0x9a, bytes([0])) +
                         avm1_long_action(0x96, b'\0afterGetURL2\0') +
                         avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 7)) +
                         bytes([0x1d, 0]))
(out/'avm1-get-url2-demo.swf').write_bytes(
    swf(movie(doAction(avm1_get_url2_actions) + tag(1))))
avm1_fscommand_fullscreen_actions = avm1_long_action(
    0x83, b'FSCommand:fullscreen\0true\0') + bytes([0x00])
(out/'avm1-fscommand-fullscreen-demo.swf').write_bytes(
    swf(movie(doAction(avm1_fscommand_fullscreen_actions) + tag(1))))
avm1_loadmovie_target_child_name = 'avm1-loadmovie-target-clip-child-swf6-demo.swf'
avm1_loadmovie_target_child_actions = (
    avm1_long_action(0x96, b'\0loadCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0target clip loaded\0') + bytes([0x26]) +
    swf_builder.addStop())
(out / avm1_loadmovie_target_child_name).write_bytes(
    swf(movie(
        swf_builder.addDefineSprite(
            201, 1, swf_builder.addShowFrame() + swf_builder.addEnd()) +
        swf_builder.addPlaceObject2(1, 201, name='loadedContent') +
        doAction(avm1_loadmovie_target_child_actions) + tag(1),
    ), version=6))
avm1_loadmovie_target_clip_actions = (
    avm1_long_action(0x96, b'\0' + avm1_loadmovie_target_child_name.encode('ascii') + b'\0') +
    avm1_long_action(0x96, b'\0clip\0') + bytes([0x1c]) +
    avm1_long_action(0x9a, bytes([0x40])) + swf_builder.addStop())
avm1_loadmovie_target_clip_tags = (
    swf_builder.addDefineSprite(
        102, 1, swf_builder.addShowFrame() + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 102, name='clip') +
    doAction(avm1_loadmovie_target_clip_actions) + tag(1))
(out / 'avm1-loadmovie-target-clip-swf5-demo.swf').write_bytes(
    swf(movie(avm1_loadmovie_target_clip_tags), version=5))
# SWF 5's loadMovieNum bytecode uses a numeric _levelN target with the send-vars
# GET flag (0x01), not GetURL2's target-sprite flag (0x40). The loaded child
# performs a local XML.load and calls an onLoad function after its frame action,
# pinning both level selection and the callback's loaded-clip execution context.
avm1_xml_load_child_name = 'avm1-xml-load-callback-child-swf5-demo.swf'
avm1_xml_load_data_name = 'avm1-xml-load-callback-data-demo.xml'
avm1_xml_load_handler_body = (
    avm1_long_action(0x96, b'\0xmlDoc.onLoad(success: \0') +
    avm1_long_action(0x96, b'\0success\0') + bytes([0x1c, 0x47]) +
    avm1_long_action(0x96, b'\0)\0') + bytes([0x47, 0x26]) +
    avm1_long_action(0x96, b'\0callback called from \0') +
    avm1_long_action(0x96, b'\0ctxName\0') + bytes([0x1c, 0x47, 0x26]))
avm1_xml_load_handler_metadata = (
    b'\0' + u16(1) + b'success\0' + u16(len(avm1_xml_load_handler_body)))
avm1_xml_load_handler = (
    avm1_long_action(0x9b, avm1_xml_load_handler_metadata) +
    avm1_xml_load_handler_body)
avm1_xml_load_child_actions = (
    avm1_long_action(0x96, b'\0ctxName\0') +
    avm1_long_action(0x96, b'\0child\0') + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0xmlDoc\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
    avm1_long_action(0x96, b'\0XML\0') + bytes([0x40, 0x1d]) +
    avm1_long_action(0x96, b'\0xmlDoc\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0onLoad\0') + avm1_xml_load_handler +
    bytes([0x4f]) +
    avm1_long_action(0x96, b'\0' + avm1_xml_load_data_name.encode('ascii') + b'\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0xmlDoc\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0load\0') + bytes([0x52]) +
    swf_builder.addStop())
(out / avm1_xml_load_data_name).write_text('<test>success</test>', encoding='utf-8')
(out / avm1_xml_load_child_name).write_bytes(
    swf(movie(doAction(avm1_xml_load_child_actions) + tag(1) + tag(1),
              frames=2), version=5))
avm1_loadmovienum_xml_actions = (
    avm1_long_action(0x96, b'\0' + avm1_xml_load_child_name.encode('ascii') + b'\0') +
    avm1_long_action(0x96, b'\0_level2\0') +
    avm1_long_action(0x9a, bytes([0x01])) + swf_builder.addStop())
(out / 'avm1-loadmovienum-xml-callback-swf5-demo.swf').write_bytes(
    swf(movie(doAction(avm1_loadmovienum_xml_actions) + tag(1)), version=5))
for label, opcode, payload in (
        ('get-url2-empty', 0x9a, b''),
        ('get-url2-extra', 0x9a, bytes([0, 1])),
        ('jump-short', 0x99, bytes([0])),
        ('jump-extra', 0x99, bytes([0, 0, 0])),
        ('if-short', 0x9d, bytes([0])),
        ('if-extra', 0x9d, bytes([0, 0, 0]))):
    prefix = avm1_long_action(0x96, b'\0branchCondition\0') if opcode == 0x9d else b''
    actions = prefix + avm1_long_action(opcode, payload) + bytes([0x06])
    (out/f'avm1-bad-{label}-operands-demo.swf').write_bytes(
        swf(movie(doAction(actions) + tag(1)), version=4))
avm1_wait_frame_actions = (
    avm1_long_action(0x96, b'\0waitFrame2Result\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 5)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x8a, u16(1) + bytes([1])) +
    avm1_long_action(0x89, bytes([1])) +
    avm1_long_action(0x8d, bytes([0])) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    bytes([0x0a, 0x1d, 0]))
(out/'avm1-wait-frame-demo.swf').write_bytes(
    swf(movie(doAction(avm1_wait_frame_actions) + tag(1))))
bad_wait_frame2_actions = avm1_long_action(0x8d) + bytes([0x06])
(out/'avm1-bad-wait-frame2-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_wait_frame2_actions) + tag(1))))
bad_wait_frame_actions = avm1_long_action(0x8a, u16(1)) + bytes([0x06])
(out/'avm1-bad-wait-frame-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_wait_frame_actions) + tag(1))))
bad_goto_frame_actions = avm1_long_action(0x81, u16(1)[:1]) + bytes([0x06])
(out/'avm1-bad-goto-frame-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_goto_frame_actions) + tag(1))))
bad_get_url_actions = avm1_long_action(0x83, b'https://offline.invalid/score\0') + bytes([0x06])
(out/'avm1-bad-get-url-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_get_url_actions) + tag(1))))
bad_get_url_extra_actions = avm1_long_action(
    0x83, b'https://offline.invalid/score\0_root\0\xff') + bytes([0x06])
(out/'avm1-bad-get-url-extra-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_get_url_extra_actions) + tag(1))))
bad_strict_mode_actions = avm1_long_action(0x89, bytes([0, 1])) + bytes([0x06])
(out/'avm1-bad-strict-mode-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_strict_mode_actions) + tag(1))))
bad_strict_mode_empty_actions = avm1_long_action(0x89) + bytes([0x06])
(out/'avm1-bad-strict-mode-empty-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_strict_mode_empty_actions) + tag(1))))
bad_set_target_actions = avm1_long_action(0x8b, b'_root') + bytes([0x06])
(out/'avm1-bad-set-target-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_set_target_actions) + tag(1))))
bad_set_target_extra_actions = avm1_long_action(0x8b, b'_root\0\xff') + bytes([0x06])
(out/'avm1-bad-set-target-extra-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_set_target_extra_actions) + tag(1))))
bad_goto_label_actions = avm1_long_action(0x8c, b'gameplay') + bytes([0x06])
(out/'avm1-bad-goto-label-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_goto_label_actions) + tag(1))))
bad_goto_label_extra_actions = avm1_long_action(0x8c, b'gameplay\0\xff') + bytes([0x06])
(out/'avm1-bad-goto-label-extra-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_goto_label_extra_actions) + tag(1))))
for label, opcode, payload in (
        ('goto-frame-extra', 0x81, u16(1) + bytes([0])),
        ('store-register-extra', 0x87, bytes([3, 4])),
        ('wait-frame-extra', 0x8a, u16(1) + bytes([1, 2])),
        ('wait-frame2-extra', 0x8d, bytes([0, 1]))):
    actions = avm1_long_action(opcode, payload) + bytes([0x06])
    (out/f'avm1-bad-{label}-operands-demo.swf').write_bytes(
        swf(movie(doAction(actions) + tag(1))))
avm1_store_register_actions = (
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
    avm1_long_action(0x87, bytes([3])) +
    avm1_long_action(0x96, b'\0registerValue\0') +
    avm1_long_action(0x96, bytes([4, 3])) + bytes([0x1d, 0x06, 0]))
(out/'avm1-store-register-boundary-demo.swf').write_bytes(
    swf(movie(doAction(avm1_store_register_actions) + tag(1))))
bad_store_register_actions = avm1_long_action(0x87) + bytes([0x06, 0])
(out/'avm1-bad-store-register-operands-demo.swf').write_bytes(
    swf(movie(doAction(bad_store_register_actions) + tag(1))))
unknown_short_action = bytes([0x02, 0x06, 0])
(out/'avm1-unknown-short-action-demo.swf').write_bytes(
    swf(movie(doAction(unknown_short_action) + tag(1))))
avm1_toggle_quality_actions = bytes([0x08, 0x04, 0x07, 0])
(out/'avm1-toggle-quality-boundary-demo.swf').write_bytes(
    swf(movie(doAction(avm1_toggle_quality_actions) + tag(1)), version=3))
unknown_long_action = avm1_long_action(0x80, bytes([0x06, 0x07])) + bytes([0x04, 0])
(out/'avm1-unknown-long-action-demo.swf').write_bytes(
    swf(movie(doAction(unknown_long_action) + tag(1))))
truncated_unknown_action = bytes([0xF2]) + u16(3) + bytes([0x06, 0x07, 0])
(out/'avm1-truncated-unknown-action-demo.swf').write_bytes(
    swf(movie(doAction(truncated_unknown_action) + tag(1))))
avm1_add2_actions = (
    avm1_long_action(0x96, b'\0numericSum\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 5)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 8)) +
    bytes([0x47, 0x1d]) +
    avm1_long_action(0x96, b'\0stringSum\0') +
    avm1_long_action(0x96, b'\0left\0') +
    avm1_long_action(0x96, b'\0right\0') +
    bytes([0x47, 0x1d]) +
    avm1_long_action(0x96, b'\0mixedSum\0') +
    avm1_long_action(0x96, b'\0score=\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 12)) +
    bytes([0x47, 0x1d, 0]))
(out/'avm1-add2-demo.swf').write_bytes(
    swf(movie(doAction(avm1_add2_actions) + tag(1))))
avm1_string_add_actions = (
    avm1_long_action(0x96, b'\0stringAddResult\0') +
    avm1_long_action(0x96, b'\0left\0') +
    avm1_long_action(0x96, b'\0right\0') +
    bytes([0x21, 0x1d, 0]))
(out/'avm1-string-add-demo.swf').write_bytes(
    swf(movie(doAction(avm1_string_add_actions) + tag(1)), version=4))
def avm1_push_s32(value):
    return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))

def avm1_push_string(value):
    return avm1_long_action(0x96, b'\0' + value.encode('ascii') + b'\0')

# Seeking a continuous stream segment to a later block must restart from that
# block, not replay the segment's first block. Frame numbers here are zero-based
# in the runtime event (the authored label is on the third frame).
sound_stream_goto_resume = (
    tag(45, bytes([0, 0x00]) + u16(1)) +
    tag(43, b'stream-start\0') + tag(19, bytes([0x80])) + tag(1) +
    doAction(avm1_push_string('stream-resume') + avm1_long_action(0x9f, bytes([1]))) +
    tag(19, bytes([0x90])) + tag(1) +
    tag(43, b'stream-resume\0') + tag(19, bytes([0xA0])) + tag(1))
(out/'sound-stream-goto-resume-demo.swf').write_bytes(
    swf(movie(sound_stream_goto_resume, frames=3), version=4))

# A sound clip can be visited and left inside one DoAction. Its two event
# tags fire on each real entry, even if the player never renders that frame.
# Frame 3 stops the sound on ordinary advance. A clamped goto to the last
# frame must not dispatch its guarded start.
sound_seek_sprite = swf_builder.addDefineSprite(
    90, 4,
    doAction(swf_builder.addStop()) + tag(1) +
    swf_builder.addFrameLabel('hit') + tag(15, u16(7) + b'\x00') * 2 + tag(1) +
    tag(15, u16(7) + b'\x20') + doAction(swf_builder.addStop()) + tag(1) +
    tag(15, u16(8) + b'\x10') + tag(1) + tag(0))
sound_seek_target = avm1_long_action(0x8b, b'fx\0')
sound_seek_hit = avm1_push_string('hit') + avm1_long_action(0x9f, b'\x01')
sound_seek_reset = avm1_long_action(0x81, u16(0))
sound_seek_movie = (
    sound + tag(14, u16(8) + b'\x30' + u32(2) + bytes([0, 255])) +
    sound_seek_sprite + swf_builder.addPlaceObject2(1, 90, name='fx') +
    doAction(sound_seek_target + sound_seek_hit + sound_seek_reset) + tag(1) +
    doAction(sound_seek_target + sound_seek_hit * 2) + tag(1) +
    tag(1) +
    doAction(sound_seek_target + avm1_long_action(0x81, u16(3)) + swf_builder.addPlay() +
             sound_seek_reset + sound_seek_hit + sound_seek_reset) + tag(1) +
    doAction(sound_seek_target + avm1_long_action(0x81, u16(98))) + tag(1) +
    doAction(swf_builder.addStop()) + tag(1))
(out/'avm1-sprite-sound-goto-demo.swf').write_bytes(
    swf(movie(sound_seek_movie, frames=6), version=4))

# AVM1 string opcodes coerce Undefined to "" before SWF 7 and Boolean to "1"/"0"
# before SWF 5 (reference: coerce_to_string in Ruffle's AVM1 value module).
# I-Pong's SWF 4 frame-1 guard `if (recordcount ne "")` depends on the first rule.
# Results are written to display properties so both debug workers expose them.
def avm1_string_coercion_actions(version):
    # GetVariable of a missing name yields Undefined in every SWF version, unlike the
    # Push(undefined) variant which was only introduced in SWF 5.
    undefined = avm1_push_string('missingRecordcount') + bytes([0x1c])

    # SWF 4 target paths use '/' for root; '/_root' starts resolving in SWF 5.
    rootPath = '/' if version < 5 else '/_root'

    def setRootProperty(index, valueActions):
        return (avm1_push_string(rootPath) +
                avm1_long_action(0x96, bytes([7]) + struct.pack('<i', index)) +
                valueActions + bytes([0x23]))

    stringEquals = undefined + avm1_push_string('') + bytes([0x13])
    actions = setRootProperty(0, stringEquals)
    actions += setRootProperty(1, undefined + bytes([0x14]))
    # _xscale is 100ths of a percent; expose StringAdd's coerced length.
    actions += setRootProperty(2, undefined + avm1_push_string('x') + bytes([0x21]) +
                               bytes([0x14]) +
                               avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 100)) +
                               bytes([0x0c]))
    # Boolean literals arrived in SWF 5; SWF 4 can use StringEquals' true result
    # (boolean in Ruffle, numeric 1 in NSR) to exercise the same coercion path.
    booleanTrue = (stringEquals if version < 5 else
                   avm1_long_action(0x96, bytes([5, 1])))
    actions += setRootProperty(10, booleanTrue + bytes([0x14]))
    return actions + bytes([0])

for version in (4, 5, 7):
    (out/f'avm1-string-coercion-swf{version}-demo.swf').write_bytes(
        swf(movie(doAction(avm1_string_coercion_actions(version)) + tag(1)), version=version))
# rabbitkiller (SWF4) pushes the variable name and the TEXT value as type-0 CSTRINGs and stores
# them with the 0x1d Set action (lowerpush ver=4 payload=00-31-00 ops=str="1" at
# debug-tmp/duel-audit/rabbitkiller/nsr-op73.worker.log line 30, stored as write=_level0/:level2
# value=1 in nsr-op71.worker.log line 60). Repeat the same spelling for a bare root name so the
# reference's published type decides whether the coercion belongs at publish time.
root_string_store_actions = (
    avm1_long_action(0x96, b'\x00answer\x00') +
    avm1_long_action(0x96, b'\x0042\x00') + bytes([0x1d]) +
    avm1_long_action(0x96, b'\x00movieInfo\x00') +
    avm1_long_action(0x96, b'\x00studio adhoc\x00') + bytes([0x1d]))
(out/'avm1-root-string-store-sw4-demo.swf').write_bytes(
    swf(movie(doAction(root_string_store_actions) + tag(1)), version=4))

# Pin the distinction between a targeted parent write/read and an unqualified
# variable read in the child. Adobe Player 32 and Ruffle leave that unqualified
# read undefined even after `..:score` updated the parent clip.
root_path_write_child_actions = (
    avm1_long_action(0x96, b'\0..:score\0') + avm1_push_s32(2) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0..:pathObserved\0') +
    avm1_long_action(0x96, b'\0..:score\0') + bytes([0x1c, 0x1d]) +
    avm1_long_action(0x96, b'\0..:score\0') + bytes([0x1c, 0x26]) +
    avm1_long_action(0x96, b'\0..:bareObserved\0') +
    avm1_long_action(0x96, b'\0score\0') + bytes([0x1c, 0x4c, 0x26, 0x1d, 0x07, 0]))
root_path_write_child = tag(
    39, u16(201) + u16(2) + tag(1) + doAction(root_path_write_child_actions) +
    tag(1) + tag(0))
root_path_write_initial_actions = (
    avm1_long_action(0x96, b'\0score\0') + avm1_push_s32(1) + bytes([0x1d, 0x07, 0]))
root_path_write_tags = (
    root_path_write_child +
    tag(26, bytes([0x26]) + u16(1) + u16(201) + matrix(0, 0) + b'writer\0') +
    doAction(root_path_write_initial_actions) + tag(1) + tag(1))
(out/'avm1-root-path-write-global-read-swf4-demo.swf').write_bytes(
    swf(movie(root_path_write_tags, frames=2), version=4))
# SWF 5 adds dot-qualified paths, but `..:score` still uses the parent target
# token. Keep a v5 copy so version-group runs pin the same reference behavior.
(out/'avm1-root-path-write-global-read-swf5-demo.swf').write_bytes(
    swf(movie(root_path_write_tags, frames=2), version=5))

avm1_delete2_actions = (
    avm1_push_string('deleteTarget') + avm1_push_s32(9) + bytes([0x1d]) +
    avm1_push_string('deleteResult') + avm1_push_string('deleteTarget') +
    bytes([0x3b, 0x1d, 0x3b, 0x17]) +
    avm1_push_string('afterDeleteUnderflow') + avm1_push_s32(1) + bytes([0x1d, 0])
)
(out/'avm1-delete2-swf3-compat-demo.swf').write_bytes(
    swf(movie(doAction(avm1_delete2_actions) + tag(1)), version=3))

avm1_bitwise_actions = (
    avm1_push_string('andResult') + avm1_push_s32(-1) +
    avm1_push_s32(0x12345678) + bytes([0x60, 0x1d]) +
    avm1_push_string('xorResult') + avm1_push_s32(-1) +
    avm1_push_s32(0x0f0f0f0f) + bytes([0x62, 0x1d]) +
    avm1_push_string('coercedAnd') + avm1_push_string('12.9') +
    avm1_push_s32(7) + bytes([0x60, 0x1d]) +
    avm1_push_string('bitOrResult') + avm1_push_s32(4) + avm1_push_s32(3) + bytes([0x61, 0x1d]) +
    avm1_push_string('leftShift') + avm1_push_s32(1) + avm1_push_s32(33) + bytes([0x63, 0x1d]) +
    avm1_push_string('signedShift') + avm1_push_s32(-8) + avm1_push_s32(2) + bytes([0x64, 0x1d]) +
    avm1_push_string('unsignedShift') + avm1_push_s32(-8) + avm1_push_s32(2) + bytes([0x65, 0x1d, 0]))
(out/'avm1-bitwise-demo.swf').write_bytes(
    swf(movie(doAction(avm1_bitwise_actions) + tag(1)), version=5))
for version in (6, 7):
    undefined_add2_actions = (
        avm1_long_action(0x96, b'\0undefinedAdd\0') +
        avm1_long_action(0x96, bytes([2])) +
        avm1_long_action(0x96, b'\0missing\0') + bytes([0x4e]) +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 5)) +
        bytes([0x47, 0x1d, 0])
    )
    (out/f'avm1-undefined-add2-swf{version}-demo.swf').write_bytes(
        swf(movie(doAction(undefined_add2_actions) + tag(1)), version=version))
avm1_subtract_actions = (
    avm1_long_action(0x96, b'\0difference\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 20)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 3)) +
    bytes([0x0b, 0x1d, 0]))
(out/'avm1-subtract-demo.swf').write_bytes(
    swf(movie(doAction(avm1_subtract_actions) + tag(1))))
avm1_greater_actions = (
    avm1_long_action(0x96, b'\0numericGreater\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 9)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 4)) +
    bytes([0x67, 0x1d]) +
    avm1_long_action(0x96, b'\0stringGreater\0') +
    avm1_long_action(0x96, b'\0z\0') +
    avm1_long_action(0x96, b'\0a\0') +
    bytes([0x67, 0x1d, 0]))
(out/'avm1-greater-demo.swf').write_bytes(
    swf(movie(doAction(avm1_greater_actions) + tag(1))))
def avm1_comparison_push(value):
    kind, payload = value
    if kind == 'string':
        return avm1_long_action(0x96, b'\0' + payload.encode('utf-8') + b'\0')
    if kind == 'number':
        return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', payload))
    if kind == 'bool':
        return avm1_long_action(0x96, bytes([5, int(payload)]))
    return avm1_long_action(0x96, bytes([{'null': 2, 'undefined': 3}[kind]]))
avm1_comparison_actions = b''
for name, left, right, opcode in (
        (b'legacyEquals', ('number', 4), ('number', 4), 0x0e),
        (b'legacyLess', ('number', 2), ('number', 10), 0x0f),
        (b'stringLess', ('string', 'a'), ('string', 'z'), 0x29),
        (b'abstractLessString', ('string', '10'), ('string', '2'), 0x48),
        (b'abstractLessNumber', ('number', 2), ('number', 10), 0x48),
        (b'abstractLessNaN', ('string', 'not-a-number'), ('number', 1), 0x48),
        (b'abstractEqualsNumberString', ('number', 5), ('string', '5'), 0x49),
        (b'abstractEqualsBoolNumber', ('bool', True), ('number', 1), 0x49),
        (b'abstractEqualsNullUndefined', ('null', None), ('undefined', None), 0x49),
        (b'strictEqualsDifferentTypes', ('number', 5), ('string', '5'), 0x66),
        (b'strictEqualsSameType', ('number', 5), ('number', 5), 0x66),
        (b'greaterNumber', ('number', 9), ('number', 4), 0x67),
        (b'stringGreater', ('string', 'z'), ('string', 'a'), 0x68)):
    avm1_comparison_actions += (
        avm1_long_action(0x96, b'\0' + name + b'\0') +
        avm1_comparison_push(left) + avm1_comparison_push(right) +
        bytes([opcode, 0x1d]))
avm1_comparison_actions += bytes([0])
(out/'avm1-comparison-demo.swf').write_bytes(
    swf(movie(doAction(avm1_comparison_actions) + tag(1)), version=6))

global_values = b''
for name in ('NaN', 'Infinity'):
    global_values += (avm1_long_action(0x96, b'\0type' + name.encode() + b'\0') +
                      avm1_long_action(0x96, b'\0' + name.encode() + b'\0') +
                      bytes([0x1c, 0x44, 0x1d]))
global_values += (avm1_long_action(0x96, b'\0lessUndefined\0') +
                  avm1_comparison_push(('number', 0)) +
                  avm1_comparison_push(('undefined', None)) + bytes([0x48, 0x1d, 0]))
for version in (4, 5):
    (out/f'avm1-global-values-swf{version}-demo.swf').write_bytes(
        swf(movie(doAction(global_values) + tag(1)), version=version))

def avm1_boolean_version_actions():
    actions = b''

    def push_string(value):
        return avm1_long_action(0x96, b'\0' + value.encode('utf-8') + b'\0')

    def push_number(value):
        # SWF 4's ActionPush supports the single-precision float form.
        return avm1_long_action(0x96, bytes([1]) + struct.pack('<f', value))

    def assign(name, opcode, operands):
        nonlocal actions
        actions += avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')
        actions += operands + bytes([opcode, 0x1d])

    assign('equalsTrue', 0x0e, push_number(3) + push_number(3))
    assign('equalsFalse', 0x0e, push_number(3) + push_number(4))
    assign('lessTrue', 0x0f, push_number(2) + push_number(9))
    assign('andTrue', 0x10, push_number(1) + push_number(2))
    assign('orFalse', 0x11, push_number(0) + push_number(0))
    assign('notTrue', 0x12, push_number(0))
    assign('stringEqualsTrue', 0x13, push_string('same') + push_string('same'))
    assign('stringLessTrue', 0x29, push_string('a') + push_string('z'))
    actions += bytes([0])
    return actions

for version in (4, 5):
    (out/f'avm1-boolean-results-swf{version}-demo.swf').write_bytes(
        swf(movie(doAction(avm1_boolean_version_actions()) + tag(1)), version=version))

def avm1_divide_zero_actions():
    return (
        avm1_long_action(0x96, b'\0divideZero\0') +
        avm1_long_action(0x96, bytes([1]) + struct.pack('<f', 7.)) +
        avm1_long_action(0x96, bytes([1]) + struct.pack('<f', 0.)) +
        bytes([0x0d, 0x1d, 0]))

for version in (4, 5):
    (out/f'avm1-divide-zero-swf{version}-demo.swf').write_bytes(
        swf(movie(doAction(avm1_divide_zero_actions()) + tag(1)), version=version))

def avm1_numeric_coercion_actions():
    actions = b''

    def push_string(value):
        return avm1_long_action(0x96, b'\0' + value.encode('utf-8') + b'\0')

    def push_number(value):
        return avm1_long_action(0x96, bytes([1]) + struct.pack('<f', value))

    def assign(name, opcode, operands):
        nonlocal actions
        actions += avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')
        actions += operands + bytes([opcode, 0x1d])

    invalid = push_string('not-a-number')
    two = push_number(2.)
    assign('invalidAdd', 0x0a, invalid + two)
    assign('invalidSubtract', 0x0b, invalid + two)
    assign('invalidMultiply', 0x0c, invalid + two)
    assign('invalidDivide', 0x0d, two + invalid)
    assign('invalidEqualsZero', 0x0e, invalid + push_number(0.))
    assign('invalidLess', 0x0f, invalid + two)
    assign('numericPrefix', 0x0a, push_string('  -20.5e1ABC') + two)
    assign('nanEqualsZero', 0x0e, push_number(float('nan')) + push_number(0.))
    assign('nanDivisor', 0x0d, two + push_number(float('nan')))
    actions += bytes([0])
    return actions

for version in (4, 5):
    (out/f'avm1-numeric-coercion-swf{version}-demo.swf').write_bytes(
        swf(movie(doAction(avm1_numeric_coercion_actions()) + tag(1)), version=version))

avm1_local_actions = (
    avm1_long_action(0x96, b'\0newLocal\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
    bytes([0x3c]) +
    avm1_long_action(0x96, b'\0definedLocalResult\0') +
    avm1_long_action(0x96, b'\0newLocal\0') + bytes([0x1c, 0x1d]) +
    avm1_long_action(0x96, b'\0replaceLocal\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0replaceLocal\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) + bytes([0x3c]) +
    avm1_long_action(0x96, b'\0replacedLocalResult\0') +
    avm1_long_action(0x96, b'\0replaceLocal\0') + bytes([0x1c, 0x1d]) +
    avm1_long_action(0x96, b'\0preserveLocal\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 7)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0preserveLocal\0') + bytes([0x41]) +
    avm1_long_action(0x96, b'\0preservedLocalResult\0') +
    avm1_long_action(0x96, b'\0preserveLocal\0') + bytes([0x1c, 0x1d]) +
    avm1_long_action(0x96, b'\0undefinedLocal\0') + bytes([0x41]) +
    avm1_long_action(0x96, b'\0undefinedLocalResult\0') +
    avm1_long_action(0x96, b'\0undefinedLocal\0') + bytes([0x1c, 0x1d, 0]))
(out/'avm1-local-demo.swf').write_bytes(
    swf(movie(doAction(avm1_local_actions) + tag(1))))
avm1_enumeration_actions = (
    avm1_long_action(0x96, b'\0enumA\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0enumB\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0enumerateSentinelUndefined\0') +
    avm1_long_action(0x96, b'\0this\0') + bytes([0x46, 0x17, 0x17]) +
    avm1_long_action(0x96, bytes([3])) + bytes([0x49, 0x1d]) +
    avm1_long_action(0x96, b'\0enumerate2SentinelUndefined\0') +
    avm1_long_action(0x96, b'\0this\0') + bytes([0x1c, 0x55, 0x17, 0x17, 0x17]) +
    avm1_long_action(0x96, bytes([3])) + bytes([0x49, 0x1d, 0]))
(out/'avm1-enumeration-demo.swf').write_bytes(
    swf(movie(doAction(avm1_enumeration_actions) + tag(1)), version=6))
avm1_substring_actions = (
    avm1_long_action(0x96, b'\0substringNormal\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 4)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    avm1_long_action(0x96, b'\0abcdef\0') +
    avm1_long_action(0x96, b'\0substring\0') + bytes([0x52, 0x1d]) +
    avm1_long_action(0x96, b'\0substringReversed\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 4)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    avm1_long_action(0x96, b'\0abcdef\0') +
    avm1_long_action(0x96, b'\0substring\0') + bytes([0x52, 0x1d, 0]))
(out/'avm1-substring-demo.swf').write_bytes(
    swf(movie(doAction(avm1_substring_actions) + tag(1))))
avm1_arithmetic_actions = b''
for name, first, second, opcode in (
        (b'addValue', 11, 4, 0x0a),
        (b'subtractValue', 20, 3, 0x0b),
        (b'multiplyValue', 7, 6, 0x0c),
        (b'divideValue', 20, 4, 0x0d)):
    avm1_arithmetic_actions += (
        avm1_long_action(0x96, b'\0' + name + b'\0') +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', first)) +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', second)) +
        bytes([opcode, 0x1d]))
avm1_arithmetic_actions += bytes([0])
(out/'avm1-arithmetic-demo.swf').write_bytes(
    swf(movie(doAction(avm1_arithmetic_actions) + tag(1))))
avm1_with_body = (
    avm1_long_action(0x96, b'\0insideWith\0') +
    avm1_long_action(0x96, b'\0scopeValue\0') +
    bytes([0x1c, 0x1d]) +
    avm1_long_action(0x96, b'\0scopeValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 23)) +
    bytes([0x1d, 0]))
avm1_with_actions = (
    avm1_long_action(0x96, b'\0scopeObj\0') +
    avm1_long_action(0x96, b'\0scopeValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 17)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    bytes([0x43, 0x1d]) +
    avm1_long_action(0x96, b'\0scopeObj\0') + bytes([0x1c]) +
    avm1_long_action(0x94, struct.pack('<H', len(avm1_with_body))) +
    avm1_with_body +
    avm1_long_action(0x96, b'\0outsideWith\0') +
    avm1_long_action(0x96, b'\0scopeObj\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0scopeValue\0') + bytes([0x4e]) +
    bytes([0x1d, 0]))
avm1_array_actions = (
    avm1_long_action(0x96, b'\0arrayValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 7)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 6)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    bytes([0x42, 0x1d]) +
    avm1_long_action(0x96, b'\0arrayElement\0') +
    avm1_long_action(0x96, b'\0arrayValue\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0' + b'0\0') + bytes([0x4e]) +
    bytes([0x1d]))
(out/'avm1-with-literals-demo.swf').write_bytes(
    swf(movie(doAction(avm1_array_actions + avm1_with_actions) + tag(1))))
avm1_stack_math_actions = (
    avm1_long_action(0x96, b'\0moduloValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 20)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 6)) +
    bytes([0x3f, 0x1d]) +
    avm1_long_action(0x96, b'\0duplicateValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 12)) +
    bytes([0x4c, 0x47, 0x1d]) +
    avm1_long_action(0x96, b'\0swappedDifference\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 9)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    bytes([0x4d, 0x0b, 0x1d]) +
    avm1_long_action(0x96, b'\0convertedNumber\0') +
    avm1_long_action(0x96, b'\0' + b'12.5\0') + bytes([0x4a, 0x1d]) +
    avm1_long_action(0x96, b'\0convertedString\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
    bytes([0x4b, 0x1d]) +
    avm1_long_action(0x96, b'\0incrementValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 8)) +
    bytes([0x50, 0x1d]) +
    avm1_long_action(0x96, b'\0decrementValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 8)) +
    bytes([0x51, 0x1d]) +
    avm1_long_action(0x96, b'\0typeOfNumber\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 8)) +
    bytes([0x44, 0x1d]) +
    avm1_long_action(0x96, b'\0typeOfString\0') +
    avm1_long_action(0x96, b'\0word\0') + bytes([0x44, 0x1d]) +
    avm1_long_action(0x96, b'\0evalSource\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 17)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0evalValue\0') +
    avm1_long_action(0x96, b'\0evalSource\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0eval\0') + bytes([0x3d, 0x1d]) +
    avm1_long_action(0x96, b'\0absoluteValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', -14)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0Math\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0abs\0') + bytes([0x52, 0x1d, 0]))
(out/'avm1-stack-math-demo.swf').write_bytes(
    swf(movie(doAction(avm1_stack_math_actions) + tag(1))))
avm1_function_body = (avm1_long_action(0x96, bytes([8, 0])) + bytes([0x1c]) +
                      avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
                      bytes([0x47, 0x3e]))
avm1_function_metadata = (b'doubleValue\0' + u16(1) + b'value\0' +
                          u16(len(avm1_function_body)))
avm1_function_action = (bytes([0x9b]) + u16(len(avm1_function_metadata)) +
                         avm1_function_metadata + avm1_function_body)
avm1_function_define_actions = (
    avm1_long_action(0x88, u16(1) + b'value\0') + avm1_function_action + bytes([0]))
avm1_function_call_actions = (
    avm1_long_action(0x96, b'\0functionResult\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 40)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0doubleValue\0') + bytes([0x3d, 0x1d, 0]))
(out/'avm1-function-demo.swf').write_bytes(
    swf(movie(doAction(avm1_function_define_actions) +
              doAction(avm1_function_call_actions) + tag(1))))
avm1_captured_scope_body = avm1_push_string('value') + bytes([0x1c, 0x3e])
avm1_captured_scope_metadata = (
    b'readCaptured\0' + u16(0) + u16(len(avm1_captured_scope_body)))
avm1_captured_scope_action = (
    avm1_long_action(0x9b, avm1_captured_scope_metadata) + avm1_captured_scope_body)
avm1_constructor_body = (
    avm1_long_action(0x96, b'\0this\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0constructedValue\0') +
    avm1_long_action(0x96, b'\0value\0') + bytes([0x1c, 0x4f]) +
    avm1_captured_scope_action +
    avm1_long_action(0x96, b'\0this\0') + bytes([0x1c]) +
    avm1_push_string('readCaptured') + avm1_push_string('readCaptured') +
    bytes([0x1c, 0x4f]) +
    avm1_long_action(0x96, b'\0discardedReturn\0') + bytes([0x3e]))
avm1_constructor_metadata = (
    b'Ctor\0' + u16(1) + b'value\0' + u16(len(avm1_constructor_body)))
avm1_constructor_action = (
    avm1_long_action(0x9b, avm1_constructor_metadata) + avm1_constructor_body)
avm1_new_object_actions = (
    avm1_push_string('Ctor') + bytes([0x1c]) + avm1_push_string('prototype') +
    bytes([0x4e]) + avm1_push_string('marker') + avm1_push_s32(77) + bytes([0x4f]) +
    avm1_long_action(0x96, b'\0createdObject\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0Ctor\0') + bytes([0x40, 0x1d]) +
    avm1_push_string('createdArray') + avm1_push_string('createdObject') +
    bytes([0x1c]) + avm1_push_s32(5) + avm1_push_s32(2) +
    bytes([0x42, 0x1d]) +
    avm1_push_string('createdObject') + bytes([0x1c]) + avm1_push_string('items') +
    avm1_push_string('createdArray') + bytes([0x1c, 0x4f]) +
    avm1_push_string('v5Probe') + avm1_push_string('createdObject') + bytes([0x1c]) +
    avm1_push_string('readCaptured') + bytes([0x4e, 0x1d]))
avm1_array_probe_body = (
    avm1_push_string('createdObject') + bytes([0x1c]) + avm1_push_string('items') +
    bytes([0x4e]) + avm1_push_string('0') + bytes([0x4e]) +
    avm1_push_string('createdObject') + bytes([0x1c]) + avm1_push_string('items') +
    bytes([0x4e]) + avm1_push_string('1') + bytes([0x4e]) +
    avm1_push_string('constructedValue') + bytes([0x4e, 0x47, 0x3e]))
avm1_array_probe_metadata = (
    b'v5ArrayProbe\0' + u16(0) + u16(len(avm1_array_probe_body)))
avm1_array_probe_action = (
    avm1_long_action(0x9b, avm1_array_probe_metadata) + avm1_array_probe_body)
avm1_prototype_probe_body = (
    avm1_push_string('createdObject') + bytes([0x1c]) +
    avm1_push_string('marker') + bytes([0x4e, 0x3e]))
avm1_prototype_probe_metadata = (
    b'v5PrototypeProbe\0' + u16(0) + u16(len(avm1_prototype_probe_body)))
avm1_prototype_probe_action = (
    avm1_long_action(0x9b, avm1_prototype_probe_metadata) + avm1_prototype_probe_body)
(out/'avm1-new-object-demo.swf').write_bytes(
    swf(movie(doAction(avm1_constructor_action + avm1_new_object_actions +
                       avm1_array_probe_action + avm1_prototype_probe_action) + tag(1)),
        version=5))
avm1_parameterized_function_metadata = b'\0' + u16(1) + b'x\0' + u16(1)
avm1_parameterized_function_action = (
    bytes([0x9b]) + u16(len(avm1_parameterized_function_metadata)) +
    avm1_parameterized_function_metadata + bytes([0x04, 0x06, 0]))
(out/'avm1-function-boundary-demo.swf').write_bytes(
    swf(movie(doAction(avm1_parameterized_function_action) + tag(1))))
malformed_function_parameters = bytes([0x9b]) + u16(3) + b'\0' + u16(1) + bytes([0x06, 0])
(out/'bad-avm1-function-parameter-demo.swf').write_bytes(
    swf(movie(doAction(malformed_function_parameters) + tag(1))))
avm1_two_parameter_function_metadata = (
    b'\0' + u16(2) + b'a\0b\0' + u16(1))
avm1_two_parameter_function = (
    avm1_long_action(0x9b, avm1_two_parameter_function_metadata) + bytes([0x04]))
avm1_two_parameter_function2_metadata = (
    b'\0' + u16(2) + bytes([3]) + u16(0) +
    bytes([1]) + b'a\0' + bytes([2]) + b'b\0' + u16(1))
avm1_two_parameter_function2 = (
    avm1_long_action(0x8e, avm1_two_parameter_function2_metadata) + bytes([0x05]))
avm1_function_parameter_counts = (
    avm1_two_parameter_function + avm1_two_parameter_function2 + bytes([0x06, 0]))
(out/'avm1-function-parameter-counts-demo.swf').write_bytes(
    swf(movie(doAction(avm1_function_parameter_counts) + tag(1)), version=7))
avm1_function2_register_body = avm1_long_action(0x96, bytes([4, 2])) + bytes([0x3e])
avm1_function2_register_metadata = (
    b'copyArgument\0' + u16(1) + bytes([3]) + u16(0) +
    bytes([2]) + b'input\0' + u16(len(avm1_function2_register_body)))
avm1_function2_register_actions = (
    avm1_long_action(0x8e, avm1_function2_register_metadata) +
    avm1_function2_register_body +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0copyArgument\0') + bytes([0x3d]) +
    avm1_long_action(0x96, b'\0function2Result\0') + bytes([0x4d, 0x1d, 0]))
(out/'avm1-function2-register-demo.swf').write_bytes(
    swf(movie(doAction(avm1_function2_register_actions) + tag(1)), version=7))
avm1_function2_preload_root_body = avm1_long_action(0x96, bytes([4, 1])) + bytes([0x3e])
avm1_function2_preload_root_metadata = (
    b'copyRoot\0' + u16(0) + bytes([2]) + u16(0x0040) +
    u16(len(avm1_function2_preload_root_body)))
avm1_function2_preload_root_actions = (
    avm1_long_action(0x8e, avm1_function2_preload_root_metadata) +
    avm1_function2_preload_root_body +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
    avm1_long_action(0x96, b'\0copyRoot\0') + bytes([0x3d]) +
    avm1_long_action(0x96, b'\0preloadedRoot\0') + bytes([0x4d, 0x1d, 0]))
(out/'avm1-function2-preload-root-demo.swf').write_bytes(
    swf(movie(doAction(avm1_function2_preload_root_actions) + tag(1)), version=7))
for fixture_name, flags in (
        ('avm1-function2-suppress-arguments-demo.swf', 0x0008),
        ('avm1-function2-root-parent-global-demo.swf', 0x0180)):
    rejected_body = bytes([0x07, 0])
    rejected_metadata = (b'flagProbe\0' + u16(0) + bytes([4]) + u16(flags) +
                         u16(len(rejected_body)))
    rejected_actions = (
        avm1_long_action(0x8e, rejected_metadata) + rejected_body +
        avm1_long_action(0x96, b'\0afterFlagProbe\0') +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
        bytes([0x1d, 0]))
    (out/fixture_name).write_bytes(
        swf(movie(doAction(rejected_actions) + tag(1)), version=7))
avm1_stop_sounds_actions = bytes([0x09, 0x07])
(out/'avm1-stop-sounds-demo.swf').write_bytes(
    swf(movie(doAction(avm1_stop_sounds_actions) + tag(1)), version=3))
avm1_set_target2_actions = (
    avm1_long_action(0x96, b'\0clip\0') + bytes([0x20]) +
    avm1_long_action(0x96, b'\0childValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0other\0') + bytes([0x20]) +
    avm1_long_action(0x96, b'\0siblingValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 23)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0\0') + bytes([0x20]) +
    avm1_long_action(0x96, b'\0rootValue\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 17)) +
    bytes([0x1d, 0x07, 0]))
avm1_set_target2_movie = (
    tag(39, u16(91) + u16(1) + tag(1) + tag(0)) +
    tag(26, bytes([38]) + u16(1) + u16(91) + matrix(0, 0) + b'clip\0') +
    tag(26, bytes([38]) + u16(2) + u16(91) + matrix(0, 0) + b'other\0') +
    doAction(avm1_set_target2_actions) + tag(1))
(out/'avm1-set-target2-demo.swf').write_bytes(
    swf(movie(avm1_set_target2_movie)))
for version in (6, 7):
    undefined_target_actions = avm1_long_action(0x96, bytes([3])) + bytes([0x20, 0x07, 0])
    # The nested movie clip spans two frames so the SWF-version Stop split is the
    # only thing that can stop it: a one-frame clip also freezes at its placement
    # tick (the reference's determine_next_frame stops frames_loaded <= 1), which
    # would mask the SWF 7 case where the cleared target makes Stop inert.
    undefined_target_sprite = (
        tag(39, u16(92) + u16(2) + doAction(undefined_target_actions) + tag(1) + tag(1) + tag(0)) +
        tag(26, bytes([38]) + u16(1) + u16(92) + matrix(0, 0) + b'clip\0') + tag(1))
    (out/f'avm1-set-target2-undefined-swf{version}-demo.swf').write_bytes(
        swf(movie(undefined_target_sprite), version=version))
bad_avm1_function2_parameter_name = (
    b'\0' + u16(1) + bytes([0]) + u16(0) + bytes([1]))
bad_avm1_function2_parameter_actions = (
    avm1_long_action(0x8e, bad_avm1_function2_parameter_name) + bytes([0x06]))
(out/'bad-avm1-function2-parameter-name-boundary-demo.swf').write_bytes(
    swf(movie(doAction(bad_avm1_function2_parameter_actions) + tag(1)), version=7))
avm1_constant_pool_boundary_actions = (
    avm1_long_action(0x88, u16(2) + b'first\0second\0') + bytes([0x06, 0]))
(out/'avm1-constant-pool-boundary-demo.swf').write_bytes(
    swf(movie(doAction(avm1_constant_pool_boundary_actions) + tag(1))))
bad_avm1_constant_pool_actions = (
    avm1_long_action(0x88, u16(2) + b'onlyOne\0') + bytes([0x06, 0]))
(out/'bad-avm1-constant-pool-demo.swf').write_bytes(
    swf(movie(doAction(bad_avm1_constant_pool_actions) + tag(1))))
avm1_try_blocks_metadata = bytes([0x03]) + u16(1) + u16(2) + u16(3) + b'\0'
avm1_try_blocks_actions = (
    avm1_long_action(0x8f, avm1_try_blocks_metadata) +
    bytes([0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x06, 0]))
(out/'avm1-try-blocks-boundary-demo.swf').write_bytes(
    swf(movie(doAction(avm1_try_blocks_actions) + tag(1)), version=7))
bad_avm1_try_blocks_actions = (
    avm1_long_action(0x8f, avm1_try_blocks_metadata) +
    bytes([0x04, 0x05, 0x06, 0x07, 0x08]))
(out/'bad-avm1-try-blocks-truncated-demo.swf').write_bytes(
    # The truncated ActionTry body is the point of this fixture, so the block stays
    # unclosed: closing it with ActionEnd would heal the very defect under test.
    swf(movie(doAction(bad_avm1_try_blocks_actions, terminate=False) + tag(1)), version=7))
bad_avm1_try_catch_name_actions = (
    avm1_long_action(0x8f, bytes([0]) + u16(0) + u16(0) + u16(0)) +
    bytes([0x06]))
(out/'bad-avm1-try-catch-name-boundary-demo.swf').write_bytes(
    swf(movie(doAction(bad_avm1_try_catch_name_actions) + tag(1)), version=7))
avm1_try_reserved_flags_actions = (
    avm1_long_action(0x8f, bytes([0x80]) + u16(0) + u16(0) + u16(0) + b'\0') +
    bytes([0x06]))
(out/'avm1-try-reserved-flags-boundary-demo.swf').write_bytes(
    swf(movie(doAction(avm1_try_reserved_flags_actions) + tag(1)), version=7))
avm1_property_actions = (
    avm1_long_action(0x96, b'\0_root\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 12)) +
    bytes([0x23]) +
    avm1_long_action(0x96, b'\0xProperty\0') +
    avm1_long_action(0x96, b'\0_root\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
    bytes([0x22, 0x1d]) +
    avm1_long_action(0x96, b'\0currentFrameProperty\0') +
    avm1_long_action(0x96, b'\0_root\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 4)) +
    bytes([0x22, 0x1d, 0]))
(out/'avm1-property-demo.swf').write_bytes(
    swf(movie(doAction(avm1_property_actions) + tag(1))))
avm1_signed_scale_property_actions = (
    avm1_long_action(0x96, b'\0/\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', -50)) +
    bytes([0x23]) +
    avm1_long_action(0x96, b'\0observedXScale\0') +
    avm1_long_action(0x96, b'\0/\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    bytes([0x22, 0x1d]) +
    avm1_long_action(0x96, b'\0/\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 3)) +
    avm1_long_action(0x96, b'\0observedXScale\0') + bytes([0x1c, 0x23]) +
    avm1_long_action(0x96, b'\0observedYScale\0') +
    avm1_long_action(0x96, b'\0/\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 3)) +
    bytes([0x22, 0x1d, 0]))
(out/'avm1-signed-scale-property-swf4-demo.swf').write_bytes(
    swf(movie(doAction(avm1_signed_scale_property_actions) + tag(1)), version=4))
# A horizontally mirrored placement decomposes to rotation 180 with a 180-degree
# skew between its axes. Re-applying positive `_xscale`/`_yscale` must keep the Y
# axis upright: the probe child sits at local (50, 50), so its world Y stays +50
# while its world X mirrors to -50. Dropping the skew reconstructs a 180-degree
# rotation instead and flips the child to Y=-50 (RabbitHunter's upside-down
# right-to-left rabbits).
mirrored_parent = (u16(92) + u16(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(1) + matrix(1000, 1000) + b'probe\0') +
    tag(1) + tag(0))
mirrored_scale_actions = (
    avm1_long_action(0x96, b'\0mir\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 50)) +
    bytes([0x23]) +
    avm1_long_action(0x96, b'\0mir\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 3)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 50)) +
    bytes([0x23, 0]))
mirrored_scale_tags = (tag(9, bytes([0, 0, 0])) +
    tag(32, square(shape_id=1)) +
    tag(39, mirrored_parent) +
    tag(26, bytes([0x26]) + u16(1) + u16(92) +
        matrix_scale(-65536, 65536, 0, 0) + b'mir\0') +
    doAction(mirrored_scale_actions) + tag(1))
(out/'avm1-mirrored-parent-script-scale-demo.swf').write_bytes(
    swf(movie(mirrored_scale_tags), version=3))
def avm1_get_display_width(variable_name):
    return (avm1_long_action(0x96, b'\0' + variable_name + b'\0') +
            avm1_long_action(0x96, b'\0Pad\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 8)) +
            bytes([0x22, 0x1d, 0]))
dynamic_width_sprite = (tag(39, u16(2) + u16(2) +
    tag(26, bytes([0x26]) + u16(1) + u16(1) +
        matrix_scale(1638, 65536, 0, 0) + b'Artwork\0') + tag(1) +
    tag(26, bytes([0x07]) + u16(1) + u16(1) + matrix(0, 0)) +
    tag(1) + tag(0)))
dynamic_width_actions = (doAction(avm1_get_display_width(b'initialPadWidth')) +
                         tag(1) +
                         doAction(avm1_get_display_width(b'widePadWidth')) +
                         tag(1))
dynamic_width_tags = (tag(32, square(shape_id=1)) + dynamic_width_sprite +
    tag(26, bytes([0x26]) + u16(1) + u16(2) + matrix(0, 0) + b'Pad\0') +
    dynamic_width_actions)
(out/'avm1-dynamic-display-width-demo.swf').write_bytes(
    swf(movie(dynamic_width_tags, 2)))
avm1_key_and_hit_test_actions = bytearray()
for property_index in (8, 9):
    avm1_key_and_hit_test_actions += (
        avm1_long_action(0x96, b'\0_root\0') +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', property_index)) +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 100)) +
        bytes([0x23]))
for result_name, y, x in ((b'hitPoint', 30, 20), (b'missPoint', 30, 150)):
    avm1_key_and_hit_test_actions += (
        avm1_long_action(0x96, b'\0' + result_name + b'\0') +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', y)) +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', x)) +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
        avm1_long_action(0x96, b'\0_root\0') + bytes([0x1c]) +
        avm1_long_action(0x96, b'\0hitTest\0') + bytes([0x52, 0x1d]))
avm1_key_and_hit_test_actions += (
    avm1_long_action(0x96, b'\0unresolvedHit\0') +
    avm1_long_action(0x96, bytes([3])) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0_root\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0hitTest\0') + bytes([0x52, 0x1d]))
avm1_key_and_hit_test_actions += (
    avm1_long_action(0x96, b'\0rightDown\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 39)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0Key\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0isDown\0') + bytes([0x52, 0x1d, 0]))
(out/'avm1-key-hit-test-demo.swf').write_bytes(
    swf(movie(doAction(bytes(avm1_key_and_hit_test_actions)) + tag(1))))
avm1_pool = avm1_long_action(0x88, u16(5) +
                             b'Main\0_root\0gotoAndStop\0int\0answer\0')
avm1_call_int = (avm1_long_action(0x96, bytes([8, 4])) +
                 avm1_long_action(0x96, bytes([1]) + struct.pack('<f', 3.75)) +
                 avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
                 avm1_long_action(0x96, bytes([8, 3])) + bytes([0x3d, 0x1d]))
avm1_main_navigation = (avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
                        avm1_long_action(0x96, bytes([8, 0])) +
                        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
                        avm1_long_action(0x96, bytes([8, 1])) + bytes([0x1c]) +
                        avm1_long_action(0x96, bytes([8, 2])) + bytes([0x52, 0x17, 0]))
avm1_scene_navigation = (avm1_pool + avm1_call_int + avm1_main_navigation)
avm1_scene_tags = (doAction(avm1_scene_navigation) + tag(1) + tag(1) + tag(1) +
                   tag(43, b'remember\0') + tag(1))
(out/'avm1-main-scene-demo.swf').write_bytes(swf(movie(avm1_scene_tags, 4)))
avm1_delayed_scene_tags = (tag(1) + doAction(avm1_scene_navigation) + tag(1) + tag(1) +
                           tag(43, b'remember\0') + tag(1))
(out/'avm1-stop-boundary-demo.swf').write_bytes(swf(movie(avm1_delayed_scene_tags, 4)))
avm1_goto_frame_stop_tags = (
    doAction(avm1_long_action(0x81, u16(2))) + tag(1) + tag(1) +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-goto-frame-stop-demo.swf').write_bytes(
    swf(movie(avm1_goto_frame_stop_tags, 3)))
# ActionGotoFrame seeks to its zero-based destination and stops the target
# timeline, even when the destination has no Stop frame script.
avm1_goto_frame_action_stops_tags = (
    doAction(avm1_long_action(0x81, u16(2))) + tag(1) + tag(1) + tag(1))
(out/'avm1-goto-frame-action-stops-demo.swf').write_bytes(
    swf(movie(avm1_goto_frame_action_stops_tags, 3)))
avm1_enter_second_frame = (
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0_root\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0gotoAndStop\0') + bytes([0x52, 0]))
avm1_destination_frame = (
    avm1_long_action(0x96, b'\0destinationEntered\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 9)) +
    bytes([0x1d, 0x07, 0]))
avm1_navigation_entry_tags = (
    doAction(avm1_enter_second_frame) + tag(1) +
    doAction(avm1_destination_frame) + tag(1))
(out/'avm1-navigation-entry-demo.swf').write_bytes(
    swf(movie(avm1_navigation_entry_tags, 2)))
avm1_startup_seek_actions = avm1_long_action(0x81, u16(4)) + bytes([0x06, 0])
avm1_startup_seek_sprite = u16(92) + u16(8) + (tag(1) * 8) + tag(0)
avm1_startup_seek_tags = (
    tag(39, avm1_startup_seek_sprite) + doAction(avm1_startup_seek_actions) +
    tag(1) + (tag(1) * 3) +
    tag(26, bytes([6]) + u16(1) + u16(92) + matrix(0, 0)) +
    tag(1) + tag(1))
(out/'avm1-startup-seek-clock-demo.swf').write_bytes(
    swf(movie(avm1_startup_seek_tags, 6)))
avm1_branch_end = (avm1_long_action(0x96, bytes([5, 1])) +
                   avm1_long_action(0x9d, bytes([0, 0])) + bytes([0]))
(out/'avm1-branch-end-demo.swf').write_bytes(
    swf(movie(doAction(avm1_branch_end) + tag(1))))
def avm1_if_zero_string_actions():
    push_name = avm1_long_action(0x96, b'\0ifResult\0')
    push_zero = avm1_long_action(0x96, bytes([1]) + struct.pack('<f', 0.0))
    initialize = push_name + push_zero + bytes([0x1d])
    push_condition = avm1_long_action(0x96, b'\0' + b'0\0')
    set_true = (push_name + avm1_long_action(0x96, bytes([1]) + struct.pack('<f', 1.0)) +
                bytes([0x1d]))
    branch = avm1_long_action(0x9d, struct.pack('<h', len(set_true)))
    return initialize + push_condition + branch + set_true + bytes([0])
for version in (4, 6, 7):
    (out/f'avm1-if-string-zero-swf{version}-demo.swf').write_bytes(
        swf(movie(doAction(avm1_if_zero_string_actions()) + tag(1)), version=version))
avm1_branch_negative_recovery = (
    avm1_long_action(0x99, struct.pack('<h', -6)) +
    avm1_long_action(0x96, b'\0negativeJumpExecuted\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    bytes([0x1d, 0]))
avm1_branch_positive_recovery = (
    avm1_long_action(0x99, struct.pack('<h', 1000)) +
    avm1_long_action(0x96, b'\0positiveJumpExecuted\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    bytes([0x1d, 0]))
(out/'avm1-branch-recovery-demo.swf').write_bytes(
    swf(movie(doAction(avm1_branch_negative_recovery) +
              doAction(avm1_branch_positive_recovery) + tag(1))))
avm1_branch_mid_record = (
    avm1_long_action(0x99, struct.pack('<h', 1)) +
    avm1_long_action(0x96, b'\0inside\0') + bytes([0x06]))
(out/'avm1-branch-mid-record-demo.swf').write_bytes(
    swf(movie(doAction(avm1_branch_mid_record) + tag(1)), version=4))
avm1_child_stop = (tag(39, u16(91) + u16(1) + doAction(bytes([0x07, 0])) +
                      tag(1) + tag(0)) +
                   tag(26, bytes([6]) + u16(1) + u16(91) + matrix(0, 0)) + tag(1))
(out/'avm1-child-stop-demo.swf').write_bytes(swf(movie(avm1_child_stop)))
# A child MovieClip can be navigated through ActionCallMethod, using either a
# local frame label or a one-based numeric frame. Keep both requests in one
# frame script so the bound object remains available for state assertions.
avm1_child_frames = (tag(1) + tag(43, b'run\0') + tag(1) + tag(1) + tag(0))
avm1_child_navigation_actions = (
    avm1_long_action(0x96, b'\0run\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0clip\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0gotoAndStop\0') + bytes([0x52, 0]))
avm1_child_navigation_play_actions = (
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 3)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0clip\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0gotoAndPlay\0') + bytes([0x52, 0]))
def avm1_child_navigation_movie(actions):
    return (tag(39, u16(91) + u16(3) + avm1_child_frames) +
            tag(26, bytes([38]) + u16(1) + u16(91) + matrix(0, 0) + b'clip\0') +
            doAction(actions) + tag(1))
avm1_child_navigation = avm1_child_navigation_movie(avm1_child_navigation_actions)
(out/'avm1-child-navigation-demo.swf').write_bytes(
    swf(movie(avm1_child_navigation)))
avm1_child_navigation_play = avm1_child_navigation_movie(
    avm1_child_navigation_play_actions)
(out/'avm1-child-navigation-play-demo.swf').write_bytes(
    swf(movie(avm1_child_navigation_play)))
# MovieClip.gotoAndStop(0) is an unsuccessful seek; it must not clamp a
# previously stopped clip back to frame 1.
avm1_goto_zero_noop_actions = (
    avm1_push_s32(3) +
    avm1_push_s32(1) +
    avm1_long_action(0x96, b'\0clip\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0gotoAndStop\0') + bytes([0x52, 0]) +
    avm1_push_s32(0) +
    avm1_push_s32(1) +
    avm1_long_action(0x96, b'\0clip\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0gotoAndStop\0') + bytes([0x52, 0]))
avm1_goto_zero_noop_movie = (
    tag(39, u16(91) + u16(3) + avm1_child_frames) +
    tag(26, bytes([38]) + u16(1) + u16(91) + matrix(0, 0) + b'clip\0') +
    doAction(avm1_goto_zero_noop_actions) + tag(1))
(out/'avm1-goto-zero-noop-demo.swf').write_bytes(
    swf(movie(avm1_goto_zero_noop_movie)))
# Numeric strings used as AVM1 dynamic frame operands are a compatibility case:
# Adobe's SWF 19 text describes strings as frame labels, while Ruffle first parses
# a numeric string as a frame number. Connect434er relies on this distinction for
# its `brain:col` value when it navigates `active`. Keep a true number, numeric
# string, and named label side by side so the engines' behavior is visible without
# relying on the game asset. A second clip starts at frame 2 and has a real "3"
# label on frame 1; it exposes the numeric-label collision to dual probes, where
# Adobe's text and Ruffle's current numeric-first implementation disagree.
numeric_string_frame_sprite = (
    u16(150) + u16(3) +
    tag(43, b'red\0') + swf_builder.addPlaceObject2(1, 151) + tag(1) +
    tag(43, b'green\0') + tag(28, u16(1)) +
    swf_builder.addPlaceObject2(1, 152) + tag(1) +
    tag(43, b'blue\0') + tag(28, u16(1)) +
    swf_builder.addPlaceObject2(1, 153) + tag(1) + tag(0))
numeric_label_frame_sprite = (
    u16(154) + u16(3) +
    tag(43, b'3\0') + swf_builder.addPlaceObject2(1, 151) + tag(1) +
    tag(43, b'green\0') + tag(28, u16(1)) +
    swf_builder.addPlaceObject2(1, 152) + tag(1) +
    tag(43, b'blue\0') + tag(28, u16(1)) +
    swf_builder.addPlaceObject2(1, 153) + tag(1) + tag(0))
numeric_string_frame_actions = (
    avm1_long_action(0x8b, b'numericString\0') +
    avm1_push_string('3') + avm1_long_action(0x9f, bytes([0])) +
    avm1_long_action(0x8b, b'numericNumber\0') +
    avm1_push_s32(3) + avm1_long_action(0x9f, bytes([0])) +
    avm1_long_action(0x8b, b'frameLabel\0') +
    avm1_push_string('green') + avm1_long_action(0x9f, bytes([0])) +
    avm1_long_action(0x8b, b'numericLabel\0') +
    avm1_push_s32(2) + avm1_long_action(0x9f, bytes([0])) +
    avm1_push_string('3') + avm1_long_action(0x9f, bytes([0])) +
    avm1_long_action(0x8b, b'\0'))
numeric_string_frame_movie = (
    tag(32, square(210, 50, 50, 151)) +
    tag(32, square(50, 210, 50, 152)) +
    tag(32, square(50, 50, 210, 153)) +
    tag(39, numeric_string_frame_sprite) +
    tag(39, numeric_label_frame_sprite) +
    swf_builder.addPlaceObject2(1, 150, x=1500, y=1500, name='numericString') +
    swf_builder.addPlaceObject2(2, 150, x=4500, y=1500, name='numericNumber') +
    swf_builder.addPlaceObject2(3, 150, x=7500, y=1500, name='frameLabel') +
    swf_builder.addPlaceObject2(4, 154, x=10500, y=1500, name='numericLabel') +
    doAction(numeric_string_frame_actions) + tag(1))
(out/'goto-frame2-numeric-string-demo.swf').write_bytes(
    swf(movie(numeric_string_frame_movie), version=4))

# Root ActionGotoFrame2 accepts a string frame label just like the child-target
# cases above. The labeled destination records an observable value and stops.
root_goto_frame2_actions = (
    avm1_push_string('arrive') + avm1_long_action(0x9f, bytes([1])))
root_goto_frame2_destination = (
    avm1_push_string('gotoFrame2LabelEntered') + avm1_push_s32(42) + bytes([0x1d, 0x07]))
root_goto_frame2_tags = (
    doAction(root_goto_frame2_actions) + tag(1) + tag(1) +
    tag(43, b'arrive\0') + doAction(root_goto_frame2_destination) + tag(1))
(out/'goto-frame2-root-label-demo.swf').write_bytes(
    swf(movie(root_goto_frame2_tags, frames=3), version=4))

# Duplicate instance names are resolved to the first (lowest-depth) live child
# in the AVM1 target path. The root writes a property through a nested clip path
# before either tile's frame-1 action runs; only the lower-depth face may seek.
nested_piece_face_actions = (
    avm1_push_string('piece') + bytes([0x1c]) +
    avm1_long_action(0x9f, bytes([0])) + bytes([0x07]))
nested_piece_face = (
    u16(202) + u16(8) +
    doAction(nested_piece_face_actions) + tag(1) +
    tag(1) * 7 + tag(0))
nested_piece_brick = (
    u16(201) + u16(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(202) + matrix(0, 0) + b'face\0') +
    tag(1) + tag(0))
nested_piece_root_actions = (
    avm1_push_string('/brick/face:piece') + avm1_push_s32(5) + bytes([0x1d]))
nested_piece_root_tags = (
    tag(39, nested_piece_face) + tag(39, nested_piece_brick) +
    doAction(nested_piece_root_actions) +
    tag(26, bytes([0x26]) + u16(1) + u16(201) + matrix(0, 0) + b'brick\0') +
    tag(26, bytes([0x26]) + u16(5) + u16(201) + matrix(0, 0) + b'brick\0') +
    tag(1))
(out/'avm1-nested-duplicate-target-variable-write-demo.swf').write_bytes(
    swf(movie(nested_piece_root_tags), version=4))


# ActionSetTarget accepts slash-delimited paths. A child clip may select its
# immediate parent with "../" before navigating that parent's frame labels.
avm1_relative_parent_target_actions = (
    avm1_long_action(0x8b, b'../\0') +
    avm1_long_action(0x8c, b'parentDone\0') + bytes([0x06]))
avm1_relative_parent_target_movie = (
    tag(39, u16(92) + u16(1) + doAction(avm1_relative_parent_target_actions) +
        tag(1) + tag(0)) +
    tag(39, u16(91) + u16(2) +
        tag(26, bytes([38]) + u16(1) + u16(92) + matrix(0, 0) + b'child\0') +
        tag(1) + tag(43, b'parentDone\0') + tag(1) + tag(0)) +
    tag(26, bytes([38]) + u16(1) + u16(91) + matrix(0, 0) + b'parent\0') +
    tag(1) + tag(0))
(out/'avm1-relative-parent-target-demo.swf').write_bytes(
    swf(movie(avm1_relative_parent_target_movie)))
# MRS's intro paper is a stopped child clip whose nested button first resumes
# the child, and whose frame 16 then selects its parent with `SetTarget "../"`
# before calling `Play`. The probe seeks to the `Wait` label before clicking, so
# the root carries an explicit-frame clock like MRS's `goto Intro`. While the
# root is stopped its clip clock advances; a long root timeline keeps the
# resumed root playing long enough to expose a stale-clock delay instead of a
# harmless one-frame slip.
avm1_nested_button_parent_play_button_record = (
    bytes([0x0f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0]))
def avm1_nested_button_parent_play_button(entries):
    """Encode a SWF 3 DefineButton2 with the given condition/action pairs."""
    encoded = bytearray()
    for index, (condition, actions) in enumerate(entries):
        encoded += u16(0 if index == len(entries) - 1 else 4 + len(actions))
        encoded += u16(condition) + actions
    record_bytes = avm1_nested_button_parent_play_button_record
    return tag(34, u16(94) + bytes([0]) + u16(3 + len(record_bytes)) +
               record_bytes + bytes([0]) + bytes(encoded))
avm1_nested_button_parent_play_sprite = (
    u16(93) + u16(16) +
    tag(26, bytes([6]) + u16(1) + u16(94) + matrix(0, 0)) + tag(1) +
    doAction(bytes([0x07, 0])) + tag(1) +
    tag(1) * 13 +
    doAction(avm1_long_action(0x8b, b'../\0') + bytes([0x06, 0])) + tag(1) +
    tag(0))
avm1_nested_button_parent_play_tags = (
    tag(9, bytes([0, 0, 0])) +
    tag(32, square(blue=235, shape_id=1)) +
    avm1_nested_button_parent_play_button([(0x0008, bytes([0x06, 0]))]) +
    tag(39, avm1_nested_button_parent_play_sprite) +
    tag(43, b'Wait\0') +
    doAction(bytes([0x07, 0])) +
    tag(26, bytes([6]) + u16(1) + u16(93) + matrix(2000, 1000)) +
    tag(1) * 64)
(out/'avm1-nested-button-parent-play-demo.swf').write_bytes(
    swf(movie(avm1_nested_button_parent_play_tags, frames=64), version=3))
# A child frame script can target a later sibling even though that sibling has
# not yet been recursively refreshed in the current display-list pass.
avm1_sibling_target_actions = (
    avm1_long_action(0x8b, b'../sibling\0') + bytes([0x06, 0]))
avm1_sibling_target_movie = (
    tag(39, u16(91) + u16(2) + tag(1) +
        doAction(avm1_sibling_target_actions) + tag(1) + tag(0)) +
    tag(39, u16(93) + u16(2) + doAction(bytes([0x07, 0])) +
        tag(1) + tag(1) + tag(0)) +
    tag(26, bytes([38]) + u16(1) + u16(91) + matrix(0, 0) + b'parent\0') +
    tag(26, bytes([38]) + u16(2) + u16(93) + matrix(0, 0) + b'sibling\0') +
    tag(1))
(out/'avm1-sibling-target-before-refresh-demo.swf').write_bytes(
    swf(movie(avm1_sibling_target_movie, frames=1), version=6))
# AVM1 NextFrame and PrevFrame stop at timeline boundaries. The named
# two-frame clips stay on frame 2/1 as the root continues advancing.
avm1_navigation_clips = (
    tag(39, u16(93) + u16(2) + tag(1) + tag(1) + tag(0)) +
    tag(39, u16(94) + u16(2) + tag(1) + tag(1) + tag(0)) +
    tag(26, bytes([38]) + u16(1) + u16(93) + matrix(0, 0) + b'skip\0') +
    tag(26, bytes([38]) + u16(2) + u16(94) + matrix(0, 0) + b'prev\0'))
avm1_navigation_actions = (
    avm1_long_action(0x8b, b'/skip\0') + bytes([0x04, 0x04]) +
    avm1_long_action(0x8b, b'/prev\0') + bytes([0x05]) +
    avm1_long_action(0x8b, b'\0') + bytes([0]))
(out/'avm1-frame-step-boundaries-demo.swf').write_bytes(
    swf(movie(avm1_navigation_clips + doAction(avm1_navigation_actions) +
              tag(1) + tag(1) + tag(1), frames=3)))
# ActionGotoFrame is local to the executing clip. It redirects to frame 2,
# stops that child timeline, and does not wrap through frame 1.
avm1_child_goto_frame_actions = avm1_long_action(0x81, u16(1)) + bytes([0])
avm1_child_goto_frame_sprite = (
    u16(92) + u16(3) + tag(1) + tag(1) +
    doAction(avm1_child_goto_frame_actions) + tag(1) + tag(0))
(out/'avm1-child-goto-frame-demo.swf').write_bytes(
    swf(movie(tag(39, avm1_child_goto_frame_sprite) + doAction(bytes([0x07, 0])) +
              tag(26, bytes([6]) + u16(1) + u16(92) + matrix(0, 0)) + tag(1))))
# ActionSetTarget sends subsequent timeline actions to a named object, so a root
# action list that sets a placed child as target and then runs ActionGotoFrame moves
# that child's own playhead — the root playhead stays where its frame authored it.
# The seek also has to land on the placement made in the same frame, which is the
# load-time ordering leo56's container uses before its first tick.
set_target_seek_sprite = (u16(96) + u16(4) +
    tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) +
    tag(28, u16(1)) + tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) +
    tag(28, u16(2)) + tag(26, bytes([6]) + u16(1) + u16(3) + matrix(0, 0)) + tag(1) +
    tag(28, u16(3)) + tag(1) + tag(0))
set_target_seek_actions = (avm1_long_action(0x8b, b'seek\0') +
                           avm1_long_action(0x81, u16(2)) + bytes([0x06]) +
                           avm1_long_action(0x8b, b'/\0') + bytes([0]))
set_target_seek_tags = (tag(9, bytes([0, 0, 0])) +
                        tag(32, square(blue=235, shape_id=1)) +
                        tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                        tag(32, square(red=40, green=200, blue=40, shape_id=3)) +
                        tag(39, set_target_seek_sprite) +
                        tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) +
                            b'seek\0') +
                        doAction(set_target_seek_actions) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-set-target-child-goto-frame-demo.swf').write_bytes(
    swf(movie(set_target_seek_tags, frames=4)))
# Frame content is not execution order: an action list authored BEFORE the placement in
# the same frame still runs on that frame's ShowFrame tag (`docs/swf-spec-19.txt:1757-1759`
# "The list is executed on a ShowFrame tag", DoAction at `:1770-1772` "performed when the
# ShowFrame tag is encountered, regardless of where in the frame the DoAction tag appears"),
# so the seek still finds the named child the frame places. leo56's container authors its
# frame-1 actions before the placement, which is why the order matters for that title.
set_target_early_actions_seek_tags = (tag(9, bytes([0, 0, 0])) +
                        tag(32, square(blue=235, shape_id=1)) +
                        tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                        tag(32, square(red=40, green=200, blue=40, shape_id=3)) +
                        tag(39, set_target_seek_sprite) +
                        doAction(set_target_seek_actions) +
                        tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) +
                            b'seek\0') + tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-set-target-place-order-demo.swf').write_bytes(
    swf(movie(set_target_early_actions_seek_tags, frames=4)))
# SetTarget resolves a name against the executing timeline's own placements, so a name that
# exists at two levels selects the sibling and not the same-named clip further up: the stage
# root's `a` and an unnamed container's `a` are different targets. leo56's root places such
# an unnamed container (the reference calls it `_level0.instance3`) whose actions seek its own
# `a`, while the native side flattens the unnamed level out of the path and loses that seek.
seek_frames = (tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) +
               tag(28, u16(1)) + tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) +
               tag(28, u16(2)) + tag(26, bytes([6]) + u16(1) + u16(3) + matrix(0, 0)) + tag(1))
seek_stage_a = tag(39, u16(91) + u16(3) + seek_frames + tag(0))
seek_child_a = tag(39, u16(94) + u16(3) + seek_frames + tag(0))
seek_container_actions = (avm1_long_action(0x8b, b'a\0') + avm1_long_action(0x81, u16(2)) +
                          bytes([0x06]))
seek_container = tag(39, u16(92) + u16(1) +
                     tag(26, bytes([0x26]) + u16(1) + u16(94) + matrix(0, 0) + b'a\0') +
                     doAction(seek_container_actions) + tag(1) + tag(0))
seek_duplicate_tags = (tag(9, bytes([0, 0, 0])) +
                       tag(32, square(blue=235, shape_id=1)) +
                       tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                       tag(32, square(red=40, green=200, blue=40, shape_id=3)) +
                       seek_stage_a + seek_child_a + seek_container +
                       tag(26, bytes([0x26]) + u16(1) + u16(91) + matrix(4000, 2000) +
                            b'a\0') +
                       tag(26, bytes([6]) + u16(2) + u16(92) + matrix(0, 0)) +
                       tag(1) + tag(1))
(out/'avm1-duplicate-name-unnamed-container-demo.swf').write_bytes(
    swf(movie(seek_duplicate_tags, frames=2)))
# An ancestor's SetTarget + GotoFrame seek moves a STOPPED child's playhead mid-frame: the
# bind pass already computed that child's local tick at the PRE-seek frame, so a descent that
# reuses it re-enters the pre-seek frame and replays its entry actions — a frame-1 Stop
# re-stops the seeked clip and freezes every remove behind it (leo56's container seeks its
# `a`/`bl`/`bl.t` clips, and the frozen playheads kept the holo subtree's nameless children
# placed at tick 470 against the reference's removes). The descent must read the child's own
# post-seek playhead; the seek's frame-script marker defers the destination frame's entry to
# the child's next advance, which is what the reference queues.
seek_stop_actions = (avm1_long_action(0x8b, b'seek\0') + avm1_long_action(0x81, u16(2)) +
                     bytes([0x06, 0]))
seek_stop_sprite = (u16(96) + u16(8) +
                    doAction(bytes([0x07, 0])) + tag(1) + tag(1) + tag(1) + tag(1) +
                    tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
seek_stop_tags = (tag(39, seek_stop_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'seek\0') +
                  tag(1) + doAction(seek_stop_actions) + tag(1) + tag(1) + tag(1))
(out/'avm1-ancestor-seek-stop-reentry-demo.swf').write_bytes(
    swf(movie(seek_stop_tags, frames=4)))
# A placement's first-frame ENTRY waits for the child's next advance: the reference runs a
# clip's frame actions, then advances the children that ALREADY existed, so a clip the frame
# just placed keeps its entry actions (a frame-1 Stop included) out of the placing tick —
# leo56's container places `a` at its frame 50 and seeks it at frame 51, and the reference's
# tick-470 stream never runs `a`'s frame-1 Stop while ours does (the extra Stop at opcode 34
# behind the still-reported `@1` removes). The placing tick answers the fresh child as
# PLAYING at frame 1; the entry (and its Stop) would run on the next advance.
entry_deferred_actions = (avm1_long_action(0x8b, b'seek\0') + avm1_long_action(0x81, u16(5)) +
                         bytes([0x06, 0]))
entry_deferred_sprite = (u16(96) + u16(7) +
                         doAction(bytes([0x07, 0])) + tag(1) + tag(1) + tag(1) + tag(1) +
                         tag(1) + tag(1) + tag(1) + tag(0))
entry_deferred_tags = (tag(39, entry_deferred_sprite) + tag(1) +
                       tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'seek\0') +
                       tag(1) + doAction(entry_deferred_actions) + tag(1) + tag(1) + tag(1))
(out/'avm1-placed-child-entry-defer-demo.swf').write_bytes(
    swf(movie(entry_deferred_tags, frames=5)))
# The seeked-placement variant: leo56's container 234 places `a` (sprite 189) at its frame 50
# and seeks it at frame 51; the reference's step-1 stream never runs `a`'s frame-1 Stop (the
# seek wins the fresh child's first advance) while ours ran the entry at the placing tick.
# Mirror the structure: a NESTED container places the fresh clip and seeks it on the next
# frame, so the entry-vs-seek order is decided by the container's own frame, not the root's.
cf_a_actions = (avm1_long_action(0x8b, b'a\0') + avm1_long_action(0x81, u16(5)) +
                bytes([0x06, 0]))
cf_leaf_sprite = (u16(98) + u16(1) + tag(1) + tag(0))
cf_sib_sprite = (u16(99) + u16(1) + tag(1) + tag(0))
cf_a_sprite = (u16(96) + u16(7) +
               tag(26, bytes([0x06]) + u16(1) + u16(98) + matrix(0, 0)) +
               doAction(bytes([0x07, 0])) + tag(1) + tag(1) + tag(1) + tag(1) +
               tag(1) + tag(1) + tag(1) + tag(0))
cf_box_sprite = (u16(97) + u16(6) +
                 tag(1) + tag(1) +
                 tag(26, bytes([0x06]) + u16(1) + u16(99) + matrix(0, 0)) +
                 tag(26, bytes([0x36]) + u16(2) + u16(96) +
                     matrix_scale(70388, 70388, 4369, 5711) + u16(49) + b'a\0') +
                 tag(1) + doAction(cf_a_actions) + tag(1) + tag(1) + tag(1) + tag(0))
cf_root_tags = (tag(39, cf_leaf_sprite) + tag(39, cf_sib_sprite) + tag(39, cf_a_sprite) +
                tag(39, cf_box_sprite) +
                tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'box\0') +
                tag(1) + doAction(bytes([0x07, 0])) +
                tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
(out/'avm1-container-seek-fresh-child-demo.swf').write_bytes(
    swf(movie(cf_root_tags, frames=5)))
# The re-entry-order variant (cf8): leo56's container 234 seeks `a` back to frame 1 at its frame
# 66 (GotoFrame 0 while `a` sits at frame 13) INSIDE a DoAction that then seeks `bl` and Plays it;
# the reference runs `a`'s re-entered frame-1 entry AFTER the rest of that DoAction (ruffle-d42
# lines 597-604: SetTarget a, GotoFrame 0, SetTarget bl/t, GotoFrame 1, SetTarget bl, GotoFrame 1,
# Play, then Stop a) while ours ran the entry inline at the GotoFrame (nsr-d42 line 103823).
# Make the entry observable: `a`'s frame-1 entry seeks the shared clip `c` to frame 3, and the
# DoAction's own tail seeks `c` to frame 5 -- whichever seek runs LAST wins, so `c`'s currentFrame
# at the re-entry tick reads 3 (deferred, reference) against 5 (inline, ours).
cf8_a_entry = (avm1_long_action(0x8b, b'c\0') + avm1_long_action(0x81, u16(2)) +
               bytes([0x06, 0]))
cf8_seek_a = (avm1_long_action(0x8b, b'a\0') + avm1_long_action(0x81, u16(3)) +
              bytes([0x06, 0]))
cf8_reentry = (avm1_long_action(0x8b, b'a\0') + avm1_long_action(0x81, u16(0)) +
               avm1_long_action(0x8b, b'a/c\0') + avm1_long_action(0x81, u16(4)) +
               bytes([0x06, 0]))
cf8_c_sprite = u16(98) + u16(6) + tag(1) * 6 + tag(0)
cf8_sib_sprite = u16(99) + u16(3) + tag(1) * 3 + tag(0)
# `c` lives INSIDE `a` (its frame-1 placement): the reference resolves SetTarget "c" only to
# children of the executing clip (ruffle-cf8 line 12 left a sibling-targeted "c" unresolved,
# target=None), and the container's DoAction reaches the same instance through the path "a/c".
cf8_a_sprite = (u16(96) + u16(7) +
                tag(26, bytes([0x26]) + u16(1) + u16(98) + matrix(0, 0) + b'c\0') +
                doAction(cf8_a_entry) + tag(1) * 7 + tag(0))
cf8_box_sprite = (u16(97) + u16(6) +
                  tag(1) + tag(1) +
                  tag(26, bytes([0x26]) + u16(1) + u16(99) + matrix(0, 0) + b's\0') +
                  tag(26, bytes([0x26]) + u16(2) + u16(96) + matrix(0, 0) + b'a\0') +
                  tag(1) + doAction(cf8_seek_a) + tag(1) +
                  doAction(cf8_reentry) + tag(1) + tag(1) + tag(0))
cf8_root_tags = (tag(39, cf8_c_sprite) + tag(39, cf8_sib_sprite) + tag(39, cf8_a_sprite) +
                 tag(39, cf8_box_sprite) +
                 tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'box\0') +
                 tag(1) + doAction(bytes([0x07, 0])) +
                 tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
(out/'avm1-reentry-order-after-seek-demo.swf').write_bytes(
    swf(movie(cf8_root_tags, frames=5)))
# The seek-back re-entry variant (cf9): leo56's container seeks `bl` (sprite 57) back to frame 2
# AFTER `bl` already stopped at its frame 44 (its frame-44 entry: Stop plus the depth-1/2 teardown
# removes), and the playhead later walks back to 44 — the reference runs bl's frame-44 entry a
# SECOND time (ruffle-d52: the step-1 tail carries a third `Stop base=_level0.instance3.bl
# target_frame=Some(44)` record against our two). A dedup marker that stores only the frame
# number suppressed that second arrival; the marker must carry the refresh tick. Observable:
# `m`'s frame-4 entry STOPS `m` and seeks the shared `c` to 5; the container seeks `m` back to
# frame 1 at its frame 5, so `m` walks 1->4 again and must stop AT 4 a second time (frame 4,
# playing false at tick 9) — a suppressed re-entry leaves `m` playing at frame 5.
cf9_c_entry = avm1_long_action(0x8b, b'c\0') + avm1_long_action(0x81, u16(1)) + bytes([0x06, 0])
cf9_m_entry4 = (bytes([0x07, 0]) + avm1_long_action(0x8b, b'c\0') +
                avm1_long_action(0x81, u16(4)) + bytes([0x06, 0]))
cf9_seek_back = (avm1_long_action(0x8b, b'm\0') + avm1_long_action(0x81, u16(0)) +
                 bytes([0x06, 0]))
cf9_c_sprite = u16(98) + u16(6) + tag(1) * 6 + tag(0)
cf9_m_sprite = (u16(96) + u16(6) +
                doAction(cf9_c_entry) + tag(1) + tag(1) + tag(1) +
                doAction(cf9_m_entry4) + tag(1) + tag(1) + tag(1) + tag(0))
cf9_k_sprite = (u16(97) + u16(11) +
                tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'm\0') + tag(1) +
                tag(1) + tag(1) + tag(1) +
                doAction(cf9_seek_back) + tag(1) * 7 + tag(0))
cf9_root_tags = (tag(39, cf9_c_sprite) + tag(39, cf9_m_sprite) + tag(39, cf9_k_sprite) +
                 tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'k\0') +
                 tag(26, bytes([0x26]) + u16(2) + u16(98) + matrix(0, 0) + b'c\0') +
                 tag(1) * 11 + tag(0))
(out/'avm1-seek-back-reentry-demo.swf').write_bytes(
    swf(movie(cf9_root_tags, frames=11), version=3))
# leo56 step-1 opcode 34 family, d53 tail: the container's DoAction seeks a FRESHLY placed
# grandchild two levels down (`SetTarget bl`, `GotoFrame`, `Play`, `SetTarget bl/t`,
# `GotoFrame`, `Play`), and the reference runs the destination frame's ENTRY in the same
# pass -- `bl.t`'s frame-3 `Stop` is the reference's 52nd step-1 opcode while nsr never
# stops `bl.t` (51 opcodes). Pin the seeked grandchild's entry-Stop on the placement's own tick.
cf10_c_entry3 = bytes([0x07, 0])
cf10_c_sprite = (u16(98) + u16(6) +
                 tag(1) + tag(1) +
                 doAction(cf10_c_entry3) + tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
cf10_m_sprite = (u16(96) + u16(6) +
                 tag(1) +
                 tag(26, bytes([0x26]) + u16(1) + u16(98) + matrix(0, 0) + b'c\0') +
                 tag(1) + tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
cf10_seek_fresh = (avm1_long_action(0x8b, b'm\0') + avm1_long_action(0x81, u16(1)) +
                   bytes([0x06, 0]) +
                   avm1_long_action(0x8b, b'm/c\0') + avm1_long_action(0x81, u16(2)) +
                   bytes([0x06, 0]))
cf10_k_sprite = (u16(97) + u16(6) +
                 tag(1) +
                 tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'm\0') +
                 doAction(cf10_seek_fresh) + tag(1) + tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
cf10_root_tags = (tag(39, cf10_c_sprite) + tag(39, cf10_m_sprite) + tag(39, cf10_k_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'k\0') +
                  tag(1) * 6 + tag(0))
(out/'avm1-seek-fresh-grandchild-entry-demo.swf').write_bytes(
    swf(movie(cf10_root_tags, frames=6), version=3))
# The seeked-placement entry variant (cf13, leo56 step-1 opcode 34 as landed by d67): the
# container's DoAction (its frame 2, replayed at tick 4 where `m` sits at frame 2) seeks `m`
# BACK to frame 1, so `m`'s frame-1 placement
# pass RE-PLACES the grandchild `c` INSIDE the running action sequence. The reference treats
# that re-placement as a fresh instantiation whose frame-1 entry is pending and runs it at
# the END of the seeking sequence -- `c`'s frame-1 Stop lands AFTER the DoAction's own
# `m/c` seek moved `c` to frame 2 with Play, so `c` sits stopped at 2 at tick 2 (ruffle-d55
# lines 621-624: `bl.t`'s frame-1 Stop is the 52nd step-1 opcode with the post-seek
# playhead, target_frame=3). Only strict descendants of the seeked subtree queue (d64: the
# ancestor re-placements `bl`/`a` on the walk path over-fired), the target root itself does
# not (the seek's own destination-entry queue covers it; d66: `t` as the `bl/t` seek target
# over-fired), and an entry already entered in the running sequence does not re-queue (d66:
# the first container sequence seeks `bl/t` BEFORE the `bl` seek re-places `t` and the
# reference runs no `t` Stop there). Without the pending-entry rule `c` plays on to 3.
cf13_c_entry1 = bytes([0x07, 0])
cf13_c_sprite = (u16(96) + u16(3) +
                 doAction(cf13_c_entry1) + tag(1) + tag(1) + tag(1) + tag(0))
cf13_m_sprite = (u16(97) + u16(4) +
                 tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'c\0') +
                 tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
cf13_seek_fresh = (avm1_long_action(0x8b, b'm\0') + avm1_long_action(0x81, u16(0)) +
                   bytes([0x06]) +
                   avm1_long_action(0x8b, b'm/c\0') + avm1_long_action(0x81, u16(1)) +
                   bytes([0x06]))
cf13_k_sprite = (u16(98) + u16(3) +
                 tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'm\0') +
                 tag(1) + doAction(cf13_seek_fresh) + tag(1) + tag(1) + tag(0))
cf13_root_tags = (tag(39, cf13_c_sprite) + tag(39, cf13_m_sprite) + tag(39, cf13_k_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(98) + matrix(0, 0) + b'k\0') +
                  tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-seek-fresh-placement-entry-lose-demo.swf').write_bytes(
    swf(movie(cf13_root_tags, frames=4), version=3))
# The seeked-placement entry variant, drain leg (cf16, the leo56 `bl/t` shape at step-1 opcode
# 34 as landed by d73): the container seek re-enters the PLACING frame and the placement pass
# re-places a child that was REMOVED before the seek -- leo56's `bl` frame 44 RemoveObject2
# took `t` off the display list, and the container frame 110 seek `bl`->2 re-places it as a
# fresh instantiation. The reference runs such a fresh frame-1 entry at the END of the seeking
# sequence (ruffle-d73: `bl.t`'s Stop lands after the `bl/t` seek to frame 3 with the
# post-seek playhead `target_frame=3`), so `c` sits STOPPED at its seek frame. cf16: root
# places k; k frame 1 places c (c's frame-1 entry is a Stop); k frame 2 RemoveObject2 takes
# c off; root frame 3 DoAction seeks k->1 (the re-placement) then k/c->2 (no Play).
cf16_c_entry1 = bytes([0x07, 0])
cf16_c_sprite = (u16(96) + u16(3) +
                 doAction(cf16_c_entry1) + tag(1) + tag(1) + tag(1) + tag(0))
cf16_k_sprite = (u16(97) + u16(3) +
                 tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'c\0') +
                 tag(1) + tag(28, u16(1)) + tag(1) + tag(1) + tag(0))
cf16_seek = (avm1_long_action(0x8b, b'k\0') + avm1_long_action(0x81, u16(0)) +
             bytes([0x06]) +
             avm1_long_action(0x8b, b'k/c\0') + avm1_long_action(0x81, u16(1)) +
             bytes([0x00]))
cf16_root_tags = (tag(39, cf16_c_sprite) + tag(39, cf16_k_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'k\0') +
                  tag(1) + tag(1) +
                  doAction(cf16_seek) + tag(1))
(out/'avm1-seek-replacement-after-remove-entry-demo.swf').write_bytes(
    swf(movie(cf16_root_tags, frames=3), version=3))
# A root GotoFrame can skip over an authored RemoveObject2 and land on a
# same-depth replacement. The replacement is a new instance even though the
# timeline binder reuses its AvmObject; its frame-1 Trace must run again.
cf22_child_entry = avm1_long_action(0x96, b'\0child frame 1\0') + bytes([0x26, 0])
cf22_child_sprite = (u16(96) + u16(1) + doAction(cf22_child_entry) + tag(1) + tag(0))
cf22_root_tags = (
    tag(39, cf22_child_sprite) +
    tag(26, bytes([0x06]) + u16(1) + u16(96) + matrix(0, 0)) + tag(1) +
    doAction(avm1_long_action(0x81, u16(3)) + bytes([0])) + tag(1) +
    tag(28, u16(1)) + tag(1) +
    tag(26, bytes([0x06]) + u16(1) + u16(96) + matrix(0, 0)) + tag(1))
(out/'avm1-root-goto-skips-remove-replacement-entry-demo.swf').write_bytes(
    swf(movie(cf22_root_tags, frames=4), version=3))
# The fresh-replacement entry restart (cf17): a fresh placement runs its frame-1 entry AT the
# placement refresh, and a loop's re-placement after an unplace is a FRESH instantiation again
# -- the reference builds a new object at frame 1 and re-runs the entry Stop, so the goto's
# explicit-frame mark from the instance that left the display list must not survive onto the
# replacement (NSR resumed the re-placed `c` at the old seek frame 3, playing, with no Stop;
# the reference stops it at 1). The container's next-frame seek then moves the stopped fresh
# instance to the seek frame with Play. Contrast an ALREADY-PLACED re-bind, which runs no
# entry: leo56's container re-bound `a` (sprite 189) at frame 50 and frame 51 sought it, and
# `a` sat at frame 1 through the seek. cf17: root places k; k frame 2 places c (c's frame-1
# entry is a Stop); k frame 3 DoAction seeks c->3 with Play; root loops.
cf17_c_entry1 = bytes([0x07, 0])
cf17_c_sprite = (u16(96) + u16(4) +
                 doAction(cf17_c_entry1) + tag(1) + tag(1) + tag(1) + tag(1) + tag(0))
cf17_k_sprite = (u16(97) + u16(3) +
                 tag(1) +
                 tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'c\0') + tag(1) +
                 doAction(avm1_long_action(0x8b, b'c\0') + avm1_long_action(0x81, u16(2)) +
                      bytes([0x06])) +
                 tag(1) + tag(0))
cf17_root_tags = (tag(39, cf17_c_sprite) + tag(39, cf17_k_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'k\0') +
                  tag(1) + tag(1) + tag(1))
(out/'avm1-fresh-replacement-entry-restart-demo.swf').write_bytes(
    swf(movie(cf17_root_tags, frames=3), version=3))
# The Stop-ends-the-frame-action rule on a REGULAR advance (cf18, the leo56 container-234
# phase rung): leo56's container 234 froze at its frame 111 -- the reference's step-1 stream
# shows `Stop base=_level0.instance3 target_frame=Some(111)` and 234 never advanced past it,
# while NSR ran 234 on to 143. A clip's own frame action stream that opens with Stop (0x07)
# freezes the clip at that frame and ENDS the record sequence, so a trailing Play (0x06) in
# the same frame action never resumes it (the cf9 DoAction rule applied to a frame entry).
# The `Stop, Play` pair was TESTED and agrees on both engines (the trailing Play resumes the
# clip), so the leo56 shape is the BARE Stop: k frame 3's DoAction is just `Stop`.
cf18_k_sprite = (u16(97) + u16(6) +
                 tag(1) + tag(1) +
                 doAction(bytes([0x07])) + tag(1) +
                 tag(1) + tag(1) + tag(1) + tag(0))
cf18_root_tags = (tag(39, cf18_k_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'k\0') +
                  tag(1) + tag(1) + tag(1))
(out/'avm1-stop-ends-frame-action-demo.swf').write_bytes(
    swf(movie(cf18_root_tags, frames=3), version=3))
# The fresh-instantiation subtree numbering walks the INSTANTIATED frame, not the parent's
# tick (cf19, the leo56 depth-71 numbering rung): leo56's container 234 re-instantiated at
# root frame 197 and NSR's `numberPlacedSubtree` walked 234's frame 196 -- numbering the
# frame-142 button 195 `instance4` before the frame-1 button 61 took `instance16` -- while
# the reference adds a clip's frame-1 children DURING its instantiation (`post_instantiation`
# numbers at add time), so 61 is `instance4` and 195 never joins the list because 234 froze
# at 111. The fixture enters the container at root frame 3, so a parent-tick walk lands on
# the container's frame 3 and numbers the late sprite before the frame-1 sprite; the
# reference numbers the frame-1 sprite first.
cf19_s1_sprite = (u16(93) + u16(1) +
                  tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0))
cf19_s2_sprite = (u16(94) + u16(1) +
                  tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) + tag(0))
cf19_c_sprite = (u16(92) + u16(6) +
                 tag(26, bytes([6]) + u16(1) + u16(93) + matrix(0, 0)) + tag(1) +
                 tag(28, u16(1)) + tag(1) +
                 tag(26, bytes([6]) + u16(2) + u16(94) + matrix(0, 0)) + tag(1) +
                 tag(1) + tag(1) + tag(1) + tag(0))
cf19_root_tags = (tag(9, bytes([0, 0, 0])) +
                  tag(32, square(blue=235, shape_id=1)) +
                  tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                  tag(39, cf19_s1_sprite) + tag(39, cf19_s2_sprite) + tag(39, cf19_c_sprite) +
                  doAction(bytes([0x06])) + tag(1) + tag(1) +
                  tag(26, bytes([6]) + u16(1) + u16(92) + matrix(2000, 2000)) +
                  tag(1) + tag(1) + tag(1))
(out/'avm1-fresh-instantiation-subtree-numbering-demo.swf').write_bytes(
    swf(movie(cf19_root_tags, frames=5), version=3))
# The bounds-union quantization rung (cf20, the leo56 float-noise pairs): the reference's
# node bounds union for a CLIP maps each child corner through its placement matrix in
# integer Twips, so a 40 px box scaled by 57044/65536 answers 34.8 px (696 twips), not the
# float accumulation's 34.799999...; leo56's `a.width` 57.92687606811524 against the
# reference's 57.95 and `_root.height` 789.05 against 789.1 read off this grid.
cf20_c_sprite = (u16(92) + u16(2) +
                 tag(26, bytes([6]) + u16(1) + u16(1) + matrix_scale(57044, 57044, 0, 0)) + tag(1) +
                 tag(1) + tag(0))
cf20_root_tags = (tag(9, bytes([0, 0, 0])) +
                  tag(32, square(blue=235, shape_id=1)) +
                  tag(39, cf20_c_sprite) +
                  tag(26, bytes([6]) + u16(1) + u16(92) + matrix(0, 0)) +
                  doAction(bytes([0x06])) + tag(1) + tag(1))
(out/'avm1-bounds-union-twip-quantization-demo.swf').write_bytes(
    swf(movie(cf20_root_tags, frames=3), version=3))
# The debug-surface position grid (cf21): the reference's display-object transform lives in
# integer Twips, so a scaled-under-translated chain answers the per-level Twips grid, not the
# float accumulation: three nested placements each scaled by 57044/65536 at tx 260 twips give
# 260 -> 486 -> 683 twips (34.15 px) while NSR's float px chain lands off-grid (leo56's
# `bl.x` 316.84999999999997 against 316.85, `@13.x` 146.95000000000002 against 146.95).
cf21_inner_sprite = (u16(90) + u16(1) + tag(1) + tag(0))
cf21_mid_sprite = (u16(91) + u16(1) +
                   tag(26, bytes([0x06]) + u16(1) + u16(90) + matrix_scale(57044, 57044, 260, 260)) +
                   tag(1) + tag(0))
cf21_c_sprite = (u16(92) + u16(1) +
                 tag(26, bytes([0x06]) + u16(1) + u16(91) + matrix_scale(57044, 57044, 260, 260)) +
                 tag(1) + tag(0))
cf21_root_tags = (tag(9, bytes([0, 0, 0])) +
                  tag(32, square(blue=235, shape_id=1)) +
                  tag(39, cf21_inner_sprite) + tag(39, cf21_mid_sprite) + tag(39, cf21_c_sprite) +
                  tag(26, bytes([0x06]) + u16(1) + u16(92) + matrix_scale(57044, 57044, 260, 260)) +
                  doAction(bytes([0x06])) + tag(1) + tag(1))
(out/'avm1-debug-position-twip-grid-demo.swf').write_bytes(
    swf(movie(cf21_root_tags, frames=2), version=3))
# The debug scale pair is the instance's OWN placement scale, not the accumulated chain (cf22):
# the reference's debug worker decomposes the node's LOCAL matrix for scale/rotation while x/y
# come from the global matrix, so a chain of distinct per-level scales answers each level's own
# placement scale (0.87042236328125 / 0.5 / 0.7), not the float accumulation's 0.8704 / 0.4352 /
# 0.3046 (leo56's `a#45.@1` scale 1.0 against NSR's accumulated 1.16595458984375 = 76417/65536).
cf22_inner_sprite = (u16(90) + u16(1) + tag(1) + tag(0))
cf22_mid_sprite = (u16(91) + u16(1) +
                   tag(26, bytes([0x06]) + u16(1) + u16(90) + matrix_scale(45876, 45876, 0, 0)) +
                   tag(1) + tag(0))
cf22_c_sprite = (u16(92) + u16(1) +
                 tag(26, bytes([0x06]) + u16(1) + u16(91) + matrix_scale(32768, 32768, 0, 0)) +
                 tag(1) + tag(0))
cf22_root_tags = (tag(9, bytes([0, 0, 0])) +
                  tag(32, square(blue=235, shape_id=1)) +
                  tag(39, cf22_inner_sprite) + tag(39, cf22_mid_sprite) + tag(39, cf22_c_sprite) +
                  tag(26, bytes([0x06]) + u16(1) + u16(92) + matrix_scale(57044, 57044, 0, 0)) +
                  doAction(bytes([0x06])) + tag(1) + tag(1))
(out/'avm1-debug-placement-local-scale-demo.swf').write_bytes(
    swf(movie(cf22_root_tags, frames=2), version=3))
# The seeked-placement entry variant, next-frame seek (cf23, leo56 step-1 opcode 34 family):
# the container's seek re-enters the PLACING frame and the placement pass re-places a REMOVED
# child fresh INSIDE the sequence, but the seek of that freshly placed clip is authored on the
# container's NEXT frame, not in the seeking sequence. The placement's frame-1 entry must lose
# to the seek: it is not run at the seeking sequence's drain -- the fresh instance keeps its
# frame-1 playhead playing, and the next-frame seek moves it to the seek frame still playing.
# cf23: root places m; m frame 1 places c (c's frame-1 entry is a Stop); m frame 3 RemoveObject2
# takes c off; root frame 3 DoAction seeks m->1 (the fresh re-placement inside the sequence);
# root frame 4 DoAction seeks m/c->2 with no Play. Expect c at 2 PLAYING (the entry lost); an
# entry drained at the seeking sequence would leave c stopped at 2 (cf16's same-sequence shape).
cf23_c_entry1 = bytes([0x07, 0])
cf23_c_sprite = (u16(96) + u16(3) +
                 doAction(cf23_c_entry1) + tag(1) + tag(1) + tag(1) + tag(0))
cf23_m_sprite = (u16(97) + u16(3) +
                 tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'c\0') +
                 tag(1) + tag(1) + tag(28, u16(1)) + tag(1) + tag(0))
cf23_seek_m = (avm1_long_action(0x8b, b'm\0') + avm1_long_action(0x81, u16(0)) + bytes([0x06]))
cf23_seek_c = (avm1_long_action(0x8b, b'm/c\0') + avm1_long_action(0x81, u16(1)) + bytes([0x00]))
cf23_root_tags = (tag(39, cf23_c_sprite) + tag(39, cf23_m_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'm\0') +
                  tag(1) + tag(1) +
                  doAction(cf23_seek_m) + tag(1) +
                  doAction(cf23_seek_c) + tag(1))
(out/'avm1-seek-fresh-placement-next-frame-entry-lose-demo.swf').write_bytes(
    swf(movie(cf23_root_tags, frames=4), version=3))
# End-of-movie semantics for PLACED clips stay open: the sweep ledger's 522 `_root.playing`
# false hits are the ROOT freezing past the end, but a placed clip that froze at its last
# frame regressed the entry-defer fixture (its loop re-entry is reference behavior), so the
# removed-instance lifetime keys behind leo56's step-1 sit on the playhead PHASE (the x/y
# drift rung), not on a clip freeze.
# The placement-matrix composition order (cf14, the x/y drift rung): a scaled placement under a
# translated parent must compose local-then-parent (p * placement * parentWorld), so the parent's
# translation is NOT scaled by the child's matrix. leo56's depth-13 child answered 2937.3157
# twips against the reference's exact 2939 = 13 + 2926: the engine multiplied parentWorld *
# placement, which scales the parent's tx by the child's a (13 * 0.8704376220703125 + 2926).
# cf14 pins the reference order: root places the container at tx 13px (260 twips); the container's
# frame 2 Move+matrix re-matrices the named child q with a=d=57044/65536 and tx 2926 twips, so q.x
# must read (260 + 2926) / 20 = 159.3 px, not 13 * 0.8704376220703125 + 146.3 = 157.6157890869140625.
cf14_c_sprite = (u16(96) + u16(1) + tag(1) + tag(0))
cf14_q_matrix = matrix_scale(57044, 57044, 2926, 5151)
cf14_m_sprite = (u16(97) + u16(2) +
                 tag(26, bytes([0x26]) + u16(13) + u16(96) + matrix(0, 0) + b'q\0') +
                 tag(1) +
                 tag(26, bytes([0x05]) + u16(13) + cf14_q_matrix) +
                 tag(1) + tag(0))
cf14_root_tags = (tag(39, cf14_c_sprite) + tag(39, cf14_m_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(260, 130) + b'm\0') +
                  # The root seek is a gotoAndPlay: GotoFrame(1) re-binds frame 2 without
                  # advancing the placed container, and the trailing Play (short action 0x06)
                  # resumes the stage so the container keeps stepping one frame per tick and
                  # its frame-2 Move lands on the audit stage (a stopped stage froze the
                  # Move behind a two-frame parity flip).
                  doAction(avm1_long_action(0x81, u16(1)) + bytes([0x06])) +
                  tag(1) + tag(1))
(out/'avm1-placement-matrix-order-demo.swf').write_bytes(
    swf(movie(cf14_root_tags, frames=2), version=3))
# The removed-instance lifetime rung (cf15): RemoveObject2 (tag 28) takes the depth AND its whole
# subtree off the reference's display list -- leo56's `b` removed at instance1 frame 40 left NSR
# still answering `b#1.@1` for hundreds of ticks (60 nsr-only keys at d70). cf15: root places b,
# b places c at depth 5 (c places d inside); a root DoAction SetTarget b + GotoFrame(1) seeks b to
# its own frame-2 RemoveObject2 (depth 5), so the refresh must unplace c AND d while b stays placed
# -- d only loses its placed flag through the subtree walk, since the refresh never descends into
# an unplaced child; unplacing only the node would leave d stale-placed and reporting on the surface.
cf15_d_sprite = (u16(96) + u16(1) + tag(1) + tag(0))
cf15_c_sprite = (u16(97) + u16(1) +
                 tag(26, bytes([0x26]) + u16(13) + u16(96) + matrix(0, 0) + b'd\0') +
                 tag(1) + tag(0))
cf15_b_sprite = (u16(98) + u16(2) +
                 tag(26, bytes([0x26]) + u16(5) + u16(97) + matrix(0, 0) + b'c\0') +
                 tag(1) + tag(28, u16(5)) + tag(1) + tag(0))
cf15_root_tags = (tag(39, cf15_d_sprite) + tag(39, cf15_c_sprite) + tag(39, cf15_b_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(98) + matrix(0, 0) + b'b\0') +
                  doAction(avm1_long_action(0x8b, b'b\0') + avm1_long_action(0x81, u16(1)) + bytes([0x06])) +
                  tag(1) + tag(1))
(out/'avm1-removeobject2-subtree-lifetime-demo.swf').write_bytes(
    swf(movie(cf15_root_tags, frames=2), version=3))
# Several placements can carry the SAME authored Name, so a debug surface that keys instances by
# their target path alone lets the last writer win one shared key and hides which placement a
# duel is actually reading (leo56's container 234 authors `a` at three depths; the shared `_root
# .instance3.a` key answered 185@5 natively against 131@15 in the reference). The widened surface
# answers every placed instance under a `path#depth` key -- placement depths are unique among
# siblings -- and writes the collapsed path key only for the placement the AVM1 name lookup
# resolves to: the reference's `child_by_name` takes the LOWEST-depth same-named child
# (`../RuffleTrace/core/src/display_object/container.rs:841-869`, "If multiple children with the
# same name exist, the one that occurs first in the render list wins", the render list being
# depth-ordered). Here the root places two clips both named `twin`, at depth 1 (character 91,
# three frames) and depth 5 (character 92, two frames), so `_root.twin` answers the depth-1 clip
# while `_root.twin#1` and `_root.twin#5` answer each placement on its own.
twin_frame_one = tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1)
twin_early_tags = (tag(39, u16(91) + u16(3) + twin_frame_one + tag(1) + tag(1) + tag(0)) +
                   tag(39, u16(92) + u16(4) + twin_frame_one + tag(1) + tag(1) + tag(1) + tag(0)))
twin_duplicate_tags = (tag(9, bytes([0, 0, 0])) +
                       tag(32, square(blue=235, shape_id=1)) +
                       twin_early_tags +
                       tag(26, bytes([0x26]) + u16(1) + u16(91) + matrix(0, 0) + b'twin\0') +
                       tag(26, bytes([0x26]) + u16(5) + u16(92) + matrix(0, 0) + b'twin\0') +
                       tag(1) + tag(1) + tag(1))
(out/'avm1-duplicate-name-depth-keys-demo.swf').write_bytes(
    swf(movie(twin_duplicate_tags, frames=3)))
# A placement that carries no Name string is still the context its own actions run in, so the
# parent hop out of it reaches the timeline that placed it: Adobe's sprite-name table
# (`docs/swf-spec-19.txt:5598`) reads `../` as "targets the main file from SpriteA", while the
# Name string is only what lets a placement be TARGETED from outside it
# (`docs/swf-spec-19.txt:927`, `:5574-5576`). leo56's root places such an unnamed container --
# the reference names it `_level0.instance3` -- and that container's frame-1 actions hop back
# out with SetTarget "../" before seeking another placement, where our runtime had answered
# `resolved=undefined character=0`. The hop therefore has to land on the timeline that placed
# the executing one by instance rather than by name, and the answer is asserted two levels down:
# the innermost unnamed container hops out of the unnamed container that placed it, so the MIDDLE
# timeline takes the GotoFrame seek to frame 2 while the root keeps its authored frame 1 and the
# inner container stays put -- a flattened context model gets that first level right by accident.
unnamed_hop_actions = (avm1_long_action(0x8b, b'../\0') + avm1_long_action(0x81, u16(1)) +
                       bytes([0x06, 0]))
# The innermost unnamed container hops out of the unnamed container that placed it, so the
# seek has to land on the MIDDLE timeline: one hop from the root would be the same answer a
# flattened context model gives by accident, two levels of unnamed placement are what tell
# the instance model and the flattened one apart.
unnamed_hop_inner = tag(39, u16(93) + u16(1) + doAction(unnamed_hop_actions) + tag(1) + tag(0))
unnamed_hop_outer = (tag(39, u16(92) + u16(3) +
                     tag(26, bytes([6]) + u16(1) + u16(93) + matrix(0, 0)) +
                     tag(1) + tag(1) + tag(1) + tag(0)))
unnamed_hop_tags = (tag(9, bytes([0, 0, 0])) +
                    tag(32, square(blue=235, shape_id=1)) +
                    tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                    tag(32, square(red=40, green=200, blue=40, shape_id=3)) +
                    unnamed_hop_inner + unnamed_hop_outer +
                    tag(26, bytes([6]) + u16(1) + u16(92) + matrix(0, 0)) +
                    tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-unnamed-parent-hop-demo.swf').write_bytes(
    swf(movie(unnamed_hop_tags, frames=4)))
# An unnamed movie-clip placement still needs a handle its timeline can be reached by, which is
# what lets a `_root.instanceN` path and a SetTarget into an unnamed level resolve at all: the
# reference names one from a player-wide counter (`../RuffleTrace/core/src/display_object.rs:2818-2824`,
# `set_default_instance_name`), while Adobe states only that a placement is targetable through its
# PlaceObject2 Name string (`docs/swf-spec-19.txt:927`, `:5574-5576`) and says nothing about the
# unnamed case -- leo56's game container is exactly that case, the reference calling it
# `_level0.instance3`. The handle is therefore the compatibility target rather than Adobe canon,
# and NSR numbers the movie-clip instances it binds in authored placement order: the root's own
# actions reach the FIRST unnamed clip by name and take its GotoFrame seek to frame 2, while the
# second unnamed clip and the root keep their authored frames.
handle_frames = (tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) +
                 tag(28, u16(1)) + tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) +
                 tag(26, bytes([6]) + u16(1) + u16(3) + matrix(0, 0)) + tag(1))
unnamed_handle_first_sprite = tag(39, u16(92) + u16(3) + handle_frames + tag(0))
unnamed_handle_second_sprite = tag(39, u16(93) + u16(3) + handle_frames + tag(0))
unnamed_handle_actions = (avm1_long_action(0x8b, b'instance1\0') + avm1_long_action(0x81, u16(1)) +
                          bytes([0x06, 0]) + avm1_long_action(0x8b, b'/\0') + bytes([0]))
unnamed_handle_tags = (tag(9, bytes([0, 0, 0])) +
                       tag(32, square(blue=235, shape_id=1)) +
                       tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                       tag(32, square(red=40, green=200, blue=40, shape_id=3)) +
                       unnamed_handle_first_sprite + unnamed_handle_second_sprite +
                       tag(26, bytes([6]) + u16(1) + u16(92) + matrix(0, 0)) +
                       tag(26, bytes([6]) + u16(2) + u16(93) + matrix(4000, 2000)) +
                       doAction(unnamed_handle_actions) +
                       tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-unnamed-instance-handle-demo.swf').write_bytes(
    swf(movie(unnamed_handle_tags, frames=4)))
# In AVM1, movie clips, buttons, and EditText receive default `instanceN` names. EditText
# does so unconditionally (`edit_text.rs:2577`); static graphics/text/morph/bitmap/video
# only do so for AVM2 (`graphic.rs:302` and the sibling post_instantiation implementations).
# Measured directly on leo56 with an instrumented `set_default_instance_name`: the named ids
# are 0 (root), 10, 21, 234, 61, 64, ... — the root's frame-1 shape (id 2) and its clip
# definition (id 1) consume NOTHING, and the game's container (id 234) is `instance3`. So an
# unnamed shape placed before an unnamed sprite stays NAMELESS (its debug path collapses onto
# the parent's, the reference worker's `emit_clips` rule `name.is_empty() ? path : path.name`)
# and the sprite behind it answers `instance1`. Adobe still states only the authored-name half
# (`docs/swf-spec-19.txt:927`, `:5574-5576`), so the counter rule stays the compatibility
# target: the root's own actions seek `instance1`, and ONLY the sprite moves to frame 2 — the
# shape keeps its own frame and still draws its blue square at 100,100 px, while the sprite's
# frame-2 red square draws at 200,100 px.
numbering_frames = (tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) +
                    tag(28, u16(1)) + tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) +
                    tag(26, bytes([6]) + u16(1) + u16(3) + matrix(0, 0)) + tag(1))
numbering_sprite = tag(39, u16(92) + u16(3) + numbering_frames + tag(0))
numbering_actions = (avm1_long_action(0x8b, b'instance1\0') + avm1_long_action(0x81, u16(1)) +
                     bytes([0x06, 0]) + avm1_long_action(0x8b, b'/\0') + bytes([0]))
numbering_tags = (tag(9, bytes([0, 0, 0])) +
                  tag(32, square(blue=235, shape_id=1)) +
                  tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                  tag(32, square(red=40, green=200, blue=40, shape_id=3)) +
                  numbering_sprite +
                  tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) +
                  tag(26, bytes([6]) + u16(2) + u16(92) + matrix(4000, 2000)) +
                  doAction(numbering_actions) +
                  tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-unnamed-instance-numbering-demo.swf').write_bytes(
    swf(movie(numbering_tags, frames=4)))
# The counter runs at ADD time, not at bind time, and only for MOVIE CLIPS in AVM1: the
# reference names an unnamed clip in `post_instantiation` (`movie_clip.rs:2765`), so an object
# its timeline only places LATER has no name at all until that frame — leo56's container is
# `instance3`, the third clip actually instantiated, and a bind-time walk over the whole
# timeline numbered the same container `instance258`, which kept the two engines' debug-state
# key sets disjoint (`shared-keys=0`). The pin: the second unnamed sprite is placed only from
# frame 3 on, so right after open it carries NO handle (a bind-time counter would have written
# `instance2` into it at load), while the frame-1 sprite already answers `instance1` and takes
# the root's `SetTarget "instance1"` seek to frame 2; two frames later the late sprite takes
# `instance2` when it joins the list — the shapes inside the frame-1 sprite's timeline consume
# NOTHING (AVM1 shapes stay nameless), so the late sprite is `instance2`, not `instance4`.
addorder_early = tag(39, u16(92) + u16(3) + numbering_frames + tag(0))
addorder_late = tag(39, u16(93) + u16(1) + tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) + tag(0))
addorder_actions = (avm1_long_action(0x8b, b'instance1\0') + avm1_long_action(0x81, u16(1)) +
                    bytes([0x06, 0]) + avm1_long_action(0x8b, b'/\0') + bytes([0]))
addorder_tags = (tag(9, bytes([0, 0, 0])) +
                 tag(32, square(blue=235, shape_id=1)) +
                 tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                 tag(32, square(red=40, green=200, blue=40, shape_id=3)) +
                 addorder_early + addorder_late +
                 tag(26, bytes([6]) + u16(1) + u16(92) + matrix(2000, 2000)) +
                 doAction(addorder_actions) +
                 tag(1) +
                 tag(26, bytes([6]) + u16(1) + u16(93) + matrix(4000, 2000)) +
                 tag(1) + tag(1) + tag(1))
(out/'avm1-add-order-instance-naming-demo.swf').write_bytes(
    swf(movie(addorder_tags, frames=4)))
# A PlaceObject2 whose PlaceFlagHasClipDepth bit (0x40, `docs/swf-spec-19.txt:1032`) is set
# defines a clip region rather than joining the display list: the reference keeps it in the
# clip chain, so it carries no `instanceN` handle, no debug scalars and no render slot, and
# it consumes no number from the add-order counter. The pin: the clip definition at depth 1
# is followed by an unnamed sprite at depth 2, which answers `instance1` — a runtime that
# treated the clip as a child would name the sprite `instance2` and report scalars for both.
clipdepth_tags = (tag(9, bytes([0, 0, 0])) +
                  tag(32, square(shape_id=1)) +
                  tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                  tag(39, u16(92) + u16(1) +
                      tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) + tag(0)) +
                  tag(26, bytes([70]) + u16(1) + u16(1) + matrix(0, 0) + u16(2)) +
                  tag(26, bytes([6]) + u16(2) + u16(92) + matrix(2000, 2000)) +
                  tag(1) + tag(1))
(out/'avm1-clipdepth-not-a-child-demo.swf').write_bytes(
    swf(movie(clipdepth_tags, frames=3)))
# The AVM1 auto-naming sites include movie clips, buttons, and EditText: `set_default_instance_name` runs
# unconditionally in `post_instantiation` for both `movie_clip.rs:2765` and `avm1_button.rs:275`,
# while the shape/text/morph/bitmap/video variants call it only for AVM2 movies (`graphic.rs:302
# if self.movie().is_action_script_3()`). Measured on leo56: the unnamed buttons at container
# depths 71 (id 190) and 79 (id 72) answer `instance16`/`instance11` in the reference while our
# clip-only rule left them nameless, and the add order is DEPTH-FIRST — the reference
# instantiates a clip's frame children while ADDING the clip, so sprite 64 at depth 73 answers
# `instance5` and the button 63 inside its own timeline answers `instance6` right behind it,
# before the next container sibling takes 7. The pin: the unnamed sprite at root depth 1 answers
# `instance1`, the unnamed DefineButton2 inside ITS timeline answers `instance2` (not a number
# after the root's sibling sweep), the button answers NO playhead pair — the reference answers
# `currentFrame`/`playing` only for movie clips — and the empty sprite at root depth 2 answers
# `instance3` with the bounds pair at 0 rather than omitting it: the reference worker answers
# `node.bounds(Script)` for every placed node, and leo56's `ausg`, `bl`, `buch`, `display`, `es`
# and `grr` answer 0 at their current frames while our static walk came back empty.
button_record = bytes([0x0F]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0])
button2_tags = tag(34, u16(94) + bytes([0]) + u16(0) + button_record + bytes([0]))
button_sprite = tag(39, u16(95) + u16(1) +
                    tag(26, bytes([6]) + u16(1) + u16(94) + matrix(0, 0)) + tag(1) + tag(0))
button_empty_sprite = tag(39, u16(96) + u16(1) + tag(1) + tag(0))
button_naming_tags = (tag(9, bytes([0, 0, 0])) +
                      tag(32, square(blue=235, shape_id=1)) +
                      button2_tags + button_sprite + button_empty_sprite +
                      tag(26, bytes([6]) + u16(1) + u16(95) + matrix(0, 0)) +
                      tag(26, bytes([6]) + u16(2) + u16(96) + matrix(2000, 0)) +
                      tag(1) + tag(1))
(out/'avm1-unnamed-button-instance-naming-demo.swf').write_bytes(
    swf(movie(button_naming_tags, frames=2)))
# Ruffle instantiates a Button2's Up-state children (and separate hit-area
# children) during button post-instantiation. Their unnamed MovieClips spend
# the same player-wide counter as ordinary timeline placements, including the
# first-frame children of an Up-state MovieClip.
button_state_record = bytes([0x09]) + u16(207) + u16(1) + matrix(0, 0) + bytes([0])
button_state_button = tag(34, u16(206) + bytes([0]) + u16(0) +
                          button_state_record + bytes([0]))
button_state_inner = tag(39, u16(208) + u16(1) + tag(1) + tag(0))
button_state_sprite = (tag(39, u16(207) + u16(1) +
                           tag(26, bytes([6]) + u16(1) + u16(208) + matrix(0, 0)) +
                           tag(1) + tag(0)))
button_state_outer = tag(39, u16(209) + u16(1) + tag(1) + tag(0))
button_state_naming_tags = (tag(9, bytes([0, 0, 0])) +
                            tag(32, square(blue=235, shape_id=1)) +
                            button_state_button + button_state_inner +
                            button_state_sprite + button_state_outer +
                            tag(26, bytes([6]) + u16(1) + u16(206) + matrix(0, 0)) +
                            tag(26, bytes([6]) + u16(2) + u16(209) + matrix(2000, 0)) +
                            tag(1))
(out/'avm1-button-state-instance-naming-demo.swf').write_bytes(
    swf(movie(button_state_naming_tags)))
# EditText's post_instantiation also assigns an AVM1 `instanceN` handle even
# though static text and graphics do not. Pin authored order before a Button and MovieClip.
edit_text_naming_tags = (tag(9, bytes([0, 0, 0])) +
                         tag(32, square(blue=220, shape_id=1)) +
                         tag(37, u16(220) + rect(0, 1000, 0, 400) +
                             u16(0x0000) + b'field\0') +
                         tag(34, u16(222) + bytes([0]) + u16(0) +
                             bytes([0x01]) + u16(1) + u16(1) + matrix(0, 0) +
                             bytes([0]) + bytes([0])) +
                         tag(39, u16(221) + u16(1) + tag(1) + tag(0)) +
                         tag(26, bytes([6]) + u16(1) + u16(220) + matrix(0, 0)) +
                         tag(26, bytes([6]) + u16(2) + u16(222) + matrix(1000, 0)) +
                         tag(26, bytes([6]) + u16(3) + u16(221) + matrix(2000, 0)) +
                         tag(1))
(out/'avm1-edittext-instance-naming-demo.swf').write_bytes(
    swf(movie(edit_text_naming_tags)))
# Pressing a Button2 after hovering/focusing an EditText can move its Over/Down
# child through Up and back to Down in one player pass (Ruffle's RollOut then
# DragOver). Keep a later root placement as a counter probe for that re-entry.
edit_text_button_state_records = (
    bytes([0x01]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0]) +
    bytes([0x06]) + u16(223) + u16(1) + matrix(0, 0) + bytes([0]) +
    bytes([0x08]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0]))
edit_text_button_state_button = tag(
    34, u16(222) + bytes([0]) + u16(0) + edit_text_button_state_records + bytes([0]))
edit_text_button_state_sprite = (tag(39, u16(223) + u16(1) +
                                      tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) +
                                      tag(1) + tag(0)))
edit_text_button_state_later_sprite = tag(39, u16(225) + u16(1) + tag(1) + tag(0))
edit_text_button_state_tags = (
    tag(9, bytes([0, 0, 0])) + tag(32, square(blue=220, shape_id=1)) +
    tag(37, u16(220) + rect(0, 1000, 0, 400) + u16(0x0000) + b'field\0') +
    edit_text_button_state_button + edit_text_button_state_sprite +
    edit_text_button_state_later_sprite +
    tag(26, bytes([6]) + u16(1) + u16(220) + matrix(0, 0)) +
    tag(26, bytes([6]) + u16(2) + u16(222) + matrix(1200, 0)) +
    tag(1) + tag(1) + tag(26, bytes([6]) + u16(3) + u16(225) + matrix(2400, 0)) +
    tag(12, bytes([0x07, 0x00])) + tag(1))
(out/'avm1-edittext-button-state-cycle-demo.swf').write_bytes(
    swf(movie(edit_text_button_state_tags, frames=3)))
# The add-order counter follows the AUTHORS' PlaceObject sequence, not the display-list depth
# order NSR builds from its QMap. `alcohol&ammo.swf` opens with depth 44 (button id 9) BEFORE
# depth 42 (button id 14): the reference answers `instance1`/`instance2` in that tag order,
# while a depth-sorted bind swapped them. This fixture pins the same rule with two unnamed
# DefineButton2s placed high-depth first, so the name a script would resolve and every
# `instanceN#depth` debug key disagree if NSR numbers by depth instead of by tag order.
authored_order_button_a = (bytes([0x0F]) + u16(1) + u16(1) + matrix(0, 0) + bytes(1))
authored_order_button_b = (bytes([0x0F]) + u16(2) + u16(2) + matrix(0, 0) + bytes(1))
authored_order_button2_a = tag(34, u16(94) + bytes([0]) + u16(0) +
                               authored_order_button_a + bytes([0]))
authored_order_button2_b = tag(34, u16(95) + bytes([0]) + u16(0) +
                               authored_order_button_b + bytes([0]))
authored_order_tags = (tag(9, bytes([0, 0, 0])) +
                       tag(32, square(blue=235, shape_id=1)) +
                       tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                       authored_order_button2_a + authored_order_button2_b +
                       tag(26, bytes([6]) + u16(4) + u16(95) + matrix(3000, 0)) +
                       tag(26, bytes([6]) + u16(1) + u16(94) + matrix(1000, 0)) +
                       tag(1) + tag(1))
(out/'avm1-authored-order-instance-naming-demo.swf').write_bytes(
    swf(movie(authored_order_tags, frames=2)))
# The reference spends the add-order counter depth-first WHILE EACH PLACEMENT IS
# INSTANTIATED, and a NAMED placement is a naming stop but not a recursion stop:
# place_object -> instantiate_child runs the child's own first frame — its placements
# included — inside the enclosing tag scan (../RuffleTrace core/src/display_object/movie_clip.rs
# :1566 runs the first frame at the placement), so rabbitkiller's named `schild` spends
# `instance2`/`instance3` for its subtree BEFORE the root tag at depth 113 takes
# `instance8`. NSR's refresh pre-pass only recursed under the UNNAMED children it just
# numbered, so named `schild`/`Hilfe` left their subtrees for the later refresh recursion
# and the root-level tags behind them took the lower numbers (NSR answered schild's
# child `instance4` and root depth 113 `instance2`). The pin: the named box at depth 1
# places the unnamed sprite 96 inside its timeline, which answers `instance1` BEFORE the
# root's own unnamed sprite at depth 2 answers `instance2`; a root-sibling-first walk
# answers `instance1#2` at the root and leaves the box's child `instance2#1`.
named_box_sprite = tag(39, u16(95) + u16(1) +
                       swf_builder.addPlaceObject2(1, 96) + tag(1) + tag(0))
named_box_empty_sprite = tag(39, u16(96) + u16(1) + tag(1) + tag(0))
named_parent_tags = (tag(9, bytes([0, 0, 0])) +
                     tag(32, square(blue=235, shape_id=1)) +
                     tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                     named_box_sprite + named_box_empty_sprite +
                     swf_builder.addPlaceObject2(1, 95, x=2000, y=0, name="box") +
                     swf_builder.addPlaceObject2(2, 96, x=4000, y=0) +
                     tag(1) + tag(1))
(out/'avm1-named-parent-subtree-instance-order-swf4-demo.swf').write_bytes(
    swf(movie(named_parent_tags, frames=2), version=4))
# rabbitkiller's clips carry the encoding the file declares, not UTF-8: its `Sch\xE4del`
# placement names a subtree through one 0xE4 byte, and the reference decodes that name with
# the encoding its header version declares (../RuffleTrace core/src/display_object/movie_clip.rs
# :1539 takes `SwfStr::encoding_for_version(self.swf_version())`, which swf/src/string.rs:145
# answers WINDOWS_1252 below SWF 6), the same rule it applies to AVM1 script literals
# (../RuffleTrace swf/src/avm1/read.rs:2433 decodes a SetVariable's name at decode time,
# core/src/avm1/activation.rs:3039 the Push literal). NSR read both as UTF-8, so the placement
# answered `Sch\uFFFDdel` and every key under that subtree missed. The pin: the named placement
# and the Latin-1 variable name answer decoded keys on BOTH engines, and the replacement
# character names nothing.
latin1_named_sprite = tag(39, u16(98) + u16(1) + tag(1) + tag(0))
latin1_named_actions = (avm1_long_action(0x96, b'\0v\xe4lue\0') +
                        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
                        bytes([0x1d, 0]))
latin1_named_tags = (tag(9, bytes([0, 0, 0])) +
                     tag(32, square(blue=235, shape_id=1)) +
                     latin1_named_sprite +
                     swf_builder.addPlaceObject2(1, 98, x=2000, y=0, name=b'Sch\xe4del') +
                     doAction(latin1_named_actions) +
                     tag(1) + tag(1))
(out/'avm1-latin1-name-decode-swf4-demo.swf').write_bytes(
    swf(movie(latin1_named_tags, frames=2), version=4))

# Mid-shape style tables: a StateNewStyles record in the edge stream extends the
# style table renderers paint with, while the reference keeps only the header-declared
# fills in `ShapeStyles.fill_styles` (`../RuffleTrace/swf/src/read.rs:1666 read_shape_record`
# does `fill_count += new_fills` on the parsing-local table and `:1519 read_define_shape`
# returns the header vector), so rabbitkiller's `Schädel` clip shape answers fillCount 4
# there against NSR's painted-table 11. `dumpshape` on this file prints fill[0] red only,
# with `rec=0 ... new_styles=true`, and the green square paints through the appended style.
def shape_new_styles_mid_stream(shape_id=131):
    head = Bits()
    head.put(1, 4); head.put(0, 4)    # NumFillBits=1, NumLineBits=0
    head.put(0, 1); head.put(16, 5)   # StateFlags=NewStyles
    head.put(0, 2)                    # the reader aligns to the next byte for the styles
    body = Bits()
    body.put(1, 4); body.put(0, 4)    # the new style stream's NumFillBits/NumLineBits
    n = 11
    body.put(0, 1); body.put(5, 5)    # MoveTo + FillStyle1
    body.put(n, 5); body.put(0, n); body.put(0, n)
    body.put(1, 1)                    # FillStyle1 = the appended style, index 1
    for dx, dy in ((800, 0), (0, 800), (-800, 0), (0, -800)):
        w = max(abs(dx).bit_length() + 1, abs(dy).bit_length() + 1)
        body.put(1, 1); body.put(1, 1); body.put(w - 2, 4); body.put(1, 1)  # straight edge
        body.put(dx, w); body.put(dy, w)
    body.put(0, 1); body.put(0, 5)    # EndShapeRecord
    return (u16(shape_id) + rect(0, 800, 0, 800) +
            bytes([1, 0, 240, 40, 40, 255, 0]) + head.data() +
            bytes([1, 0, 40, 240, 40, 255, 0]) + body.data())
(out/'shape-new-styles-table-demo.swf').write_bytes(
    swf(movie(tag(32, shape_new_styles_mid_stream()) + tag(1), frames=1), version=4))
# GetTime has no encoded payload and exposes elapsed player time.
avm1_get_time_actions = avm1_long_action(0x96, b'\0elapsed\0') + bytes([0x34, 0x1d, 0])
(out/'avm1-get-time-demo.swf').write_bytes(
    swf(movie(doAction(avm1_get_time_actions) + tag(1)), version=4))
# Trace consumes one runtime stack value, emits it, and continues at the next action.
avm1_trace_actions = (
    avm1_long_action(0x96, b'\0trace-payload\0') + bytes([0x26]) +
    avm1_long_action(0x96, b'\0traceAfter\0') +
    avm1_long_action(0x96, bytes([1]) + struct.pack('<f', 42.0)) + bytes([0x1d, 0]))
(out/'avm1-trace-demo.swf').write_bytes(
    swf(movie(doAction(avm1_trace_actions) + tag(1)), version=4))
# RandomNumber consumes a stack maximum and pushes an integer in [0, maximum).
avm1_random_number_actions = (
    avm1_long_action(0x96, b'\0roll\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 10)) +
    bytes([0x30, 0x1d, 0]))
(out/'avm1-random-number-demo.swf').write_bytes(
    swf(movie(doAction(avm1_random_number_actions) + tag(1)), version=5))
# A SWF4 ActionCloneSprite instance gets its own advancing movie-clip
# playhead. The source is a two-frame color block; the cloned instance must
# advance independently while the root timeline remains short.
avm1_clone_playhead_sprite = (
    u16(91) + u16(2) +
    tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) +
    tag(28, u16(1)) +
    tag(26, bytes([0x06]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) + tag(0))
avm1_clone_playhead_actions = (
    avm1_push_string('/source') + avm1_push_string('clone') +
    avm1_push_s32(2) + bytes([0x24, 0]))
avm1_clone_playhead_remove_actions = (
    avm1_push_string('/clone') + bytes([0x25, 0]))
avm1_clone_playhead_movie = (
    tag(9, bytes([0, 0, 0])) +
    tag(32, square(red=220, green=40, blue=40, shape_id=1)) +
    tag(32, square(red=40, green=80, blue=220, shape_id=2)) +
    tag(39, avm1_clone_playhead_sprite) +
    tag(26, bytes([0x2e]) + u16(1) + u16(91) + matrix(500, 500) +
        swf_builder.color_transform(
            multipliers=(256, 256, 256, 256), addends=(0, 0, 0, -64), alpha=True) +
        b'source\0') +
    doAction(avm1_clone_playhead_actions) + tag(1) + tag(1) +
    doAction(avm1_clone_playhead_remove_actions) + tag(1) + tag(1))
(out/'avm1-clone-playhead-swf4-demo.swf').write_bytes(
    swf(movie(avm1_clone_playhead_movie, frames=4), version=4))
# A runtime clone remains on the AVM1 clip execution list after creation.
# Its two-frame timeline writes a different x value on each frame entry; this
# distinguishes real frame-action execution from render-only playhead aging.
avm1_clone_frame_one_action = (
    avm1_push_string('') + avm1_push_s32(0) + avm1_push_s32(17) + bytes([0x23, 0]))
avm1_clone_frame_two_action = (
    avm1_push_string('') + avm1_push_s32(0) + avm1_push_s32(29) + bytes([0x23, 0]))
avm1_clone_frame_entry_sprite = (
    u16(92) + u16(2) +
    doAction(avm1_clone_frame_one_action) + tag(1) +
    doAction(avm1_clone_frame_two_action) + tag(1) + tag(0))
avm1_clone_frame_entry_root = (
    tag(39, avm1_clone_frame_entry_sprite) +
    tag(26, bytes([0x26]) + u16(1) + u16(92) + matrix(0, 0) + b'source\0') +
    doAction(avm1_push_string('/source') + avm1_push_string('clone') +
             avm1_push_s32(2) + bytes([0x24, 0])) +
    tag(1) + tag(1) + tag(1))
(out/'avm1-clone-frame-entry-swf4-demo.swf').write_bytes(
    swf(movie(avm1_clone_frame_entry_root, frames=3), version=4))
avm1_clone_depth_actions = (
    avm1_push_string('/source') + avm1_push_string('firstClone') +
    avm1_push_s32(2) + bytes([0x24]) +
    avm1_push_string('/source') + avm1_push_string('replacementClone') +
    avm1_push_s32(2) + bytes([0x24, 0]))
avm1_clone_depth_movie = (
    tag(32, square(red=220, green=40, blue=40, shape_id=1)) +
    tag(32, square(red=40, green=80, blue=220, shape_id=2)) +
    tag(39, avm1_clone_playhead_sprite) +
    tag(26, bytes([0x26]) + u16(1) + u16(91) + matrix(500, 500) + b'source\0') +
    doAction(avm1_clone_depth_actions) + tag(1))
(out/'avm1-clone-depth-replacement-swf4-demo.swf').write_bytes(
    swf(movie(avm1_clone_depth_movie, frames=1), version=4))
# ActionCloneSprite must replace the display object occupying the requested depth,
# not merely the previous runtime clone: the reference's cloneSprite attaches at the
# depth and replace_with removes whatever is there (../RuffleTrace/core/src/display_object/
# movie_clip.rs), so a spawner duplicating onto an occupied depth never leaves the
# authored instance behind - RabbitKiller's rabbit overpopulation. A named sprite
# 'blocker' occupies depth 2; frame 2's DoAction clones '/source' there, so frame 2
# answers with 'cloneAt2' and without 'blocker'.
avm1_clone_occupant_actions = (
    avm1_push_string('/source') + avm1_push_string('cloneAt2') +
    avm1_push_s32(2) + bytes([0x24, 0]))
avm1_clone_occupant_movie = (
    tag(32, square(red=220, green=40, blue=40, shape_id=1)) +
    tag(32, square(red=40, green=80, blue=220, shape_id=2)) +
    tag(39, avm1_clone_playhead_sprite) +
    tag(26, bytes([0x26]) + u16(1) + u16(91) + matrix(500, 500) + b'source\0') +
    tag(26, bytes([0x26]) + u16(2) + u16(91) + matrix(2000, 2000) + b'blocker\0') +
    tag(1) +
    doAction(avm1_clone_occupant_actions) + tag(1))
(out/'avm1-clone-depth-occupant-swf4-demo.swf').write_bytes(
    swf(movie(avm1_clone_occupant_movie, frames=2), version=4))
# (the offscreen-body clone fixture lives below, where the SetProperty helper is defined)

# A stopped root keeps its display-list frame while a placed child's
# playhead and ClipActions continue on the session clock. The event handlers
# also expose their `this` target to the test through global variables.
stopped_root_init = bytes([0x07, 0])
stopped_root_enter = (avm1_long_action(0x96, b'\0clipLocal\0') +
                      avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
                      bytes([0x1d]) +
                      avm1_long_action(0x96, b'\0_root.clipTarget\0') +
                      avm1_long_action(0x96, b'\0this\0') + bytes([0x1c, 0x1d, 0]))
stopped_root_key = (avm1_long_action(0x96, b'\0_root.keyTarget\0') +
                    avm1_long_action(0x96, b'\0this\0') + bytes([0x1c, 0x1d, 0]))
stopped_root_clip_actions = (u16(0) + u32(0x42) +
                             u32(0x02) + u32(len(stopped_root_enter)) + stopped_root_enter +
                             u32(0x40) + u32(len(stopped_root_key)) + stopped_root_key +
                             u32(0))
stopped_root_sprite = (u16(91) + u16(2) +
                       tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) +
                       tag(1) + tag(28, u16(1)) +
                       tag(26, bytes([6]) + u16(1) + u16(2) + matrix(2000, 2000)) +
                       tag(1) + tag(0))
stopped_root_tags = (tag(9, bytes([0, 0, 0])) +
                     tag(32, square(blue=235, shape_id=1)) +
                     tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                     tag(39, stopped_root_sprite) +
                     doAction(stopped_root_init) +
                     tag(26, bytes([0xa6]) + u16(1) + u16(91) + matrix(0, 0) +
                         b'runner\0' + stopped_root_clip_actions) +
                     tag(1))
(out/'avm1-stopped-root-child-clock-demo.swf').write_bytes(
    swf(movie(stopped_root_tags)))
# A playing root places a modest static display list once, then advances across
# empty frames while one child MovieClip animates. The frame snapshots retain
# every placement, but only the child's timeline changes after frame 1.
refresh_work_sprite = swf_builder.addDefineSprite(
    92, 2,
    swf_builder.addPlaceObject2(1, 1, x=2000, y=2000) +
    swf_builder.addShowFrame() +
    swf_builder.addPlaceObject2(1, 2, move=True, x=2000, y=2000) +
    swf_builder.addShowFrame() + swf_builder.addEnd())
refresh_work_tags = (
    tag(9, bytes([0, 0, 0])) +
    tag(32, square(blue=235, shape_id=1)) +
    tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
    refresh_work_sprite +
    swf_builder.addPlaceObject2(1, 92, name='runner') +
    b''.join(swf_builder.addPlaceObject2(depth, 1, x=20000, y=20000)
             for depth in range(2, 66)) +
    swf_builder.addShowFrame() + swf_builder.addShowFrame() * 3)
(out/'avm1-static-display-list-refresh-work-demo.swf').write_bytes(
    swf(movie(refresh_work_tags, frames=4)))
# Many stopped instances of one 21-frame sprite model Tetris' grid clones.
# Each sprite is parked on frame 1, but its timeline has pre-created child
# instances for every frame. This pins the expensive nested-refresh shape while
# checking that stopped clips remain on their authored first frame.
nested_refresh_child_frames = bytearray()
for nested_frame in range(21):
    if nested_frame == 0:
        nested_refresh_child_frames += doAction(bytes([0x07, 0]))
    nested_refresh_child_frames += swf_builder.addPlaceObject2(
        1, 201 + nested_frame, move=nested_frame > 0)
    nested_refresh_child_frames += swf_builder.addShowFrame()
nested_refresh_sprite = swf_builder.addDefineSprite(
    222, 21, nested_refresh_child_frames + swf_builder.addEnd())
nested_refresh_tags = tag(9, bytes([0, 0, 0]))
nested_refresh_tags += b''.join(
    tag(32, square(red=(40 + i * 7) % 256, green=90, blue=160,
                   shape_id=201 + i))
    for i in range(21))
nested_refresh_tags += nested_refresh_sprite
nested_refresh_tags += b''.join(
    swf_builder.addPlaceObject2(
        depth, 222, x=(depth % 20) * 800, y=(depth // 20) * 800,
        name=f'tile{depth:03d}')
    for depth in range(1, 201))
nested_refresh_tags += swf_builder.addShowFrame() + swf_builder.addShowFrame() * 3
(out/'avm1-stopped-nested-display-list-refresh-work-demo.swf').write_bytes(
    swf(movie(nested_refresh_tags, frames=4)))
# The desktop timer should dispatch each worker stage as soon as the prior
# response arrives. This two-frame movie is kept intentionally small so the
# runtime test can distinguish an event-driven render from waiting for another
# GUI timer callback without measuring machine-specific elapsed time.
worker_cadence_tags = tag(1) + tag(1)
(out/'avm1-worker-playback-cadence-demo.swf').write_bytes(
    swf(movie(worker_cadence_tags, frames=2), version=4))
# GotoLabel stops the root playhead too, but placed child clips still clock.
goto_label_root_actions = (avm1_long_action(0x8b, b'\0') +
                           avm1_long_action(0x8c, b'dead\0') + bytes([0]))
goto_label_root_tags = (tag(9, bytes([0, 0, 0])) +
                        tag(32, square(blue=235, shape_id=1)) +
                        tag(32, square(red=240, green=40, blue=40, shape_id=2)) +
                        tag(39, stopped_root_sprite) +
                        tag(26, bytes([6]) + u16(1) + u16(91) + matrix(0, 0)) +
                        tag(43, b'dead\0') + doAction(goto_label_root_actions) + tag(1))
(out/'avm1-goto-label-child-clock-demo.swf').write_bytes(
    swf(movie(goto_label_root_tags)))
# A longer AVM1 action stream keeps legacy bytecode coverage independent from
# the AVM2 corpus while remaining deterministic and safe for the interpreter.
# NextFrame is part of the portable AVM1 subset and gives the stream a real
# executable body without depending on unsupported stack/string operations.
avm1_long_actions = bytes([0x04]) * 96 + bytes([0])
(out/'avm1-long-demo.swf').write_bytes(swf(movie(doAction(avm1_long_actions) + base + tag(1))))
frame_script = doAction(bytes([0x81, 2, 0, 1, 0, 0]))
(out/'frame-script-demo.swf').write_bytes(swf(movie(frame_script + base + tag(1) + tag(1), 2)))
# DoInitAction executes a bounded AVM1 startup action for a target sprite.
init_action = tag(59, u16(3) + bytes([0x07, 0]))
(out/'init-action-demo.swf').write_bytes(swf(movie(init_action + base + tag(1))))
empty_movie = tag(9, bytes([12, 34, 56])) + tag(1)
(out/'empty-timeline-demo.swf').write_bytes(swf(movie(empty_movie)))
bad_placement = tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(26, bytes([6]) + u16(1) + u16(1)) + tag(1)
(out/'bad-placement-demo.swf').write_bytes(swf(movie(bad_placement)))
# A non-morph character may carry a nonzero HasRatio field in producer SWF3
# files. Keep the timeline playable while reporting that the ratio is ignored.
morph_ratio_on_shape = (tag(32, square()) +
                        tag(26, bytes([22]) + u16(1) + u16(1) + matrix(2000, 2000) +
                            u16(32768)) + tag(1) + doAction(bytes([0])) + tag(1))
(out/'morph-ratio-on-shape-swf3-demo.swf').write_bytes(
    swf(movie(morph_ratio_on_shape, frames=2), version=3))
morph_demo = tag(9, bytes([24, 34, 52])) + tag(46, u16(13)) + tag(1)
(out/'morph-demo.swf').write_bytes(swf(movie(morph_demo)))
def morph_edges(points):
    b=Bits(); b.put(0,4); b.put(0,4)
    x0,y0=points[0]; n=max(abs(x0).bit_length()+1,abs(y0).bit_length()+1); b.put(0,1); b.put(1,5); b.put(n,5); b.put(x0,n); b.put(y0,n)
    px,py=x0,y0
    for x,y in points[1:]:
        dx,dy=x-px,y-py; n=max(abs(dx).bit_length()+1,abs(dy).bit_length()+1)
        b.put(1,1); b.put(1,1); b.put(n-2,4); b.put(1,1); b.put(dx,n); b.put(dy,n); px,py=x,y
    b.put(0,6)
    return b.data()
def styled_morph_edges(points, fill_index=1, fill_bits=1):
    x0,y0=points[0]
    # style-change record: fill0=1, then one fill-bit index
    b=Bits(); b.put(fill_bits,4); b.put(0,4)
    n=max(abs(x0).bit_length()+1,abs(y0).bit_length()+1)
    b.put(0,1); b.put(3,5); b.put(n,5); b.put(x0,n); b.put(y0,n); b.put(fill_index,fill_bits)
    px,py=x0,y0
    for x,y in points[1:]:
        dx,dy=x-px,y-py; n=max(abs(dx).bit_length()+1,abs(dy).bit_length()+1)
        b.put(1,1); b.put(1,1); b.put(n-2,4); b.put(1,1); b.put(dx,n); b.put(dy,n); px,py=x,y
    b.put(0,6); return b.data()
def line_styled_morph_edges(points, line_index=1, line_bits=1):
    x0,y0=points[0]
    b=Bits(); b.put(0,4); b.put(line_bits,4)
    n=max(abs(x0).bit_length()+1,abs(y0).bit_length()+1)
    b.put(0,1); b.put(1,5); b.put(n,5); b.put(x0,n); b.put(y0,n)
    b.put(0,1); b.put(8,5); b.put(line_index,line_bits)
    px,py=x0,y0
    for x,y in points[1:]:
        dx,dy=x-px,y-py; n=max(abs(dx).bit_length()+1,abs(dy).bit_length()+1)
        b.put(1,1); b.put(1,1); b.put(n-2,4); b.put(1,1); b.put(dx,n); b.put(dy,n); px,py=x,y
    b.put(0,6); return b.data()
def curved_morph_edges(control, anchor, tail):
    b=Bits(); b.put(1,4); b.put(0,4)
    b.put(0,1); b.put(5,5)  # MoveTo and FillStyle1.
    n=max(abs(v).bit_length()+1 for v in (0,0)); b.put(n,5); b.put(0,n); b.put(0,n); b.put(1,1)
    curve_bits=max(abs(v).bit_length()+1 for v in (*control,*anchor))
    b.put(1,1); b.put(0,1); b.put(curve_bits-2,4)
    for value in (*control,*anchor): b.put(value,curve_bits)
    for dx,dy in ((0,tail),(-tail-control[0]-anchor[0],-tail-control[1]-anchor[1])):
        line_bits=max(abs(dx).bit_length()+1,abs(dy).bit_length()+1)
        b.put(1,1); b.put(1,1); b.put(line_bits-2,4); b.put(1,1); b.put(dx,line_bits); b.put(dy,line_bits)
    b.put(0,6)
    return b.data()
def morph_edge_records(move, edges, fill_index=1, line_index=0):
    """Encode a styled contour with explicit straight/curved edge records."""
    b = Bits(); b.put(1, 4); b.put(1 if line_index else 0, 4)
    x, y = move
    n = max(abs(x).bit_length() + 1, abs(y).bit_length() + 1)
    b.put(0, 1); b.put(11 if line_index else 3, 5); b.put(n, 5); b.put(x, n); b.put(y, n)
    b.put(fill_index, 1)
    if line_index:
        b.put(line_index, 1)
    for edge in edges:
        if edge[0] == 'line':
            nx, ny = edge[1]
            dx, dy = nx - x, ny - y
            n = max(abs(dx).bit_length() + 1, abs(dy).bit_length() + 1)
            b.put(1, 1); b.put(1, 1); b.put(n - 2, 4); b.put(1, 1)
            b.put(dx, n); b.put(dy, n)
        else:
            _, (cx, cy), (nx, ny) = edge
            deltas = (cx - x, cy - y, nx - cx, ny - cy)
            n = max(abs(value).bit_length() + 1 for value in deltas)
            b.put(1, 1); b.put(0, 1); b.put(n - 2, 4)
            for value in deltas:
                b.put(value, n)
        x, y = nx, ny
    b.put(0, 6)
    return b.data()
start_morph=morph_edges([(0,0),(800,0),(800,800),(0,800)])
end_morph=morph_edges([(0,0),(1200,0),(900,1000),(-200,700)])
morph_payload=u16(14)+rect(0,800,0,800)+rect(-200,1200,0,1000)+u32(2+len(start_morph))+bytes([0,0])+start_morph+end_morph
morph_interp=(tag(46,morph_payload)+tag(26,bytes([0x16])+u16(14)+u16(1)+matrix(2000,2000)+u16(32768))+tag(1))
(out/'morph-interpolate-demo.swf').write_bytes(swf(movie(morph_interp)))
# Morph control points are interpolated with the reference's own arithmetic:
# `morph_shape.rs:419 lerp_twips` lerps in f32 (`start.get() as f32 * a + end.get() as f32 * b`)
# and ROUNDS to whole twips before placement. At ratio u16 16384 (f32 b=0.25000381) an x edge
# 4->35 lands at 12 twips, not 11.7501: an unrounded interpolation leaves a ~5 px band at
# 20x placement, so device-pixel probes in that band pin the rounding. The contour is a 12
# point staircase alternating x=4/x=8 steps so several interpolated edges land in the band.
stair_start = [(0, 0), (4, 0), (4, 4), (8, 4), (8, 8), (4, 8),
               (4, 12), (8, 12), (8, 16), (4, 16), (4, 20), (0, 20)]
stair_end = [(0, 0), (35, 0), (35, 4), (39, 4), (39, 8), (35, 8),
             (35, 12), (39, 12), (39, 16), (35, 16), (35, 20), (0, 20)]
twips_round_tags = (tag(9, bytes([10, 20, 30])) +
                    swf_builder.addDefineMorphShape(40, stair_start, stair_end,
                                                    (220, 30, 30, 255), (220, 30, 30, 255)) +
                    tag(26, bytes([22]) + u16(1) + u16(40) +
                        matrix_scale(26214400, 26214400, 0, 0) + u16(16384)) + tag(1))
(out/'morph-twips-ratio-rounding-demo.swf').write_bytes(swf(movie(twips_round_tags)))
# SnakeMania is a SWFv4 movie whose morphs are tag 46 (DefineMorphShape, SHAPE version 1),
# so the reference reads it through `read.rs:467 read_define_morph_shape(1)`: TWO bounds
# RECTs then Offset, no edge-bound RECTs and no flags byte (`read.rs:1233` gates those on
# shape version >= 2). The v8 tag-84 fixture above would pass without exercising that v1
# header path, so the same staircase morph is re-authored here in the game's own grammar and
# version by the builder helper (`shape2=False`), and pinned at the same device pixels.
stair_round4_tags = (swf_builder.addSetBackgroundColor(10, 20, 30) +
                     swf_builder.addDefineMorphShape(40, stair_start, stair_end,
                                                     (220, 30, 30, 255), (220, 30, 30, 255),
                                                     shape2=False) +
                     swf_builder.addPlaceObject2(depth=1, character_id=40,
                                                 transform=swf_builder.matrix(
                                                     scale_x=26214400, scale_y=26214400),
                                                 ratio=16384) +
                     swf_builder.addShowFrame())
(out/'morph-twips-ratio-rounding-swf4-demo.swf').write_bytes(
    swf(movie(stair_round4_tags), version=4))
# SnakeMania's eyeballs are tag-46 (v1-grammar) morphs whose single morph fill style is a
# GRADIENT (`read.rs:1350 read_morph_fill_style` type 0x10/0x12, `read.rs:1452 read_morph_gradient`
# with a start and an end matrix), and the reference lerps the whole style at the placement
# ratio: `morph_shape.rs:615 lerp_gradient` lerps the two matrices with `lerp_matrix`
# (`morph_shape.rs:591`, Fixed16 elementwise plus `lerp_twips` translation) and every stop
# ratio with the same u8 truncating cast used by `lerp_color` (`morph_shape.rs:408`).
# This fixture puts the two stops at ratios 128/129, so the placement's pad spread makes
# each half of the shape an EXACT flat field of one lerped stop color: at ratio u16 8192
# (f32 b=0.12500191, a=0.87499809) stop 0 goes (255,0,0,255)+(0,0,255,255) ->
# (223,0,31) and stop 1 goes (0,255,0,255)+(255,0,255,255) -> (31,223,31). A renderer that
# approximates a morph gradient by its first stop paints one flat color everywhere, which
# is exactly how SnakeMania's eye whites came out white instead of salmon.
grad_start = [(-400, 0), (400, 0), (400, 400), (-400, 400)]
grad_end = [(-400, 0), (400, 0), (400, 400), (-400, 400)]
grad_matrix = swf_builder.matrix(scale_x=1600, scale_y=1600)
grad_stops = [(128, (255, 0, 0, 255), 128, (0, 0, 255, 255)),
              (129, (0, 255, 0, 255), 129, (255, 0, 255, 255))]
grad_descriptors = (("linear", grad_matrix, grad_matrix, grad_stops, 0, 0),)
grad_morph = swf_builder.addDefineMorphShape(45, grad_start, grad_end, (0, 0, 0, 255),
                                             (0, 0, 0, 255), gradients=grad_descriptors,
                                             shape2=False)
morph_gradient_tags = (tag(9, bytes([10, 20, 30])) + grad_morph +
                       tag(26, bytes([22]) + u16(1) + u16(45) +
                           matrix_scale(327680, 327680, 5000, 4000) + u16(8192)) + tag(1))
(out/'morph-gradient-fill-swf4-demo.swf').write_bytes(swf(movie(morph_gradient_tags, frames=1), version=4))
# SnakeMania tints its body's black DefineMorphShape segments with a red addend
# color transform and clones them with cloneSprite, so the morph fill styles
# must compose the placement CT: same unstyled-vs-styled pair as the game.
# SnakeMania colors its body's black DefineMorphShape segments with a red addend
# color transform on the placement (and cloneSprite copies that transform to the
# duplicates). Hand-styled synthetic morph edges are NOT rasterizable by the
# reference's shape_utils (it draws `tris=0` for them even when NSR's suite
# passes), so reuse the game's exact id=28 payload, which Ruffle does paint:
# mirror-pair bounds, one solid black fill style, one zero-width line style.
sb_payload = bytes.fromhex(
    '1c0044e325b99044e32672402a0000000100000000ff000000ff01000000000000000000000000112d1399dccc3a6ce5bb2c934cefcf90ecce0000051399d33090b3efecb24d325b3fa7b33800')
assert len(sb_payload) == 77  # tag #00061 length from the SWFWalker dump
# The EndEdges stream of the game's payload carries style-change records,
# which the builder's strict tag check rejects but the whole-file validateSWF
# accepts for authored-file compatibility, so encode this tag as-is.
sb_tinted = (tag(46, sb_payload) +
             swf_builder.addPlaceObject2(depth=1, character_id=28,
                                         transform=swf_builder.matrix(x=2000, y=5000),
                                         ratio=0) +
             swf_builder.addPlaceObject2(depth=2, character_id=28,
                                         transform=swf_builder.matrix(x=5000, y=5000),
                                         color_transform=swf_builder.color_transform(
                                             multipliers=(256, 256, 256, 256),
                                             addends=(153, 0, 0, 0), alpha=True),
                                         ratio=0) +
             # Mid-morph placement: SnakeMania paints these id=28/29 segments at
             # ratio ~0x2AAA, and the EndEdges stream of this payload has no
             # style bits, so the fill contour must keep the StartEdges fill0
             # orientation while the two edge sets interpolate point-by-point.
             swf_builder.addPlaceObject2(depth=3, character_id=28,
                                         transform=swf_builder.matrix(scale_x=8 << 16, scale_y=8 << 16,
                                                                      x=8000, y=5000),
                                         color_transform=swf_builder.color_transform(
                                             multipliers=(256, 256, 256, 256),
                                             addends=(153, 0, 0, 0), alpha=True),
                                         ratio=0x2AAA) +
             swf_builder.addShowFrame())
(out/'morph-color-transform-swf3-demo.swf').write_bytes(swf(movie(sb_tinted)))
line_to_fill_points = [(0, 0), (800, 0), (800, 800), (0, 800), (0, 0)]
line_to_fill_start = line_styled_morph_edges(line_to_fill_points)
line_to_fill_end = styled_morph_edges(line_to_fill_points)
line_to_fill_styles = (bytes([1, 0, 0, 180, 40, 255, 0, 180, 40, 255]) +
                       bytes([1]) + u16(60) + u16(60) +
                       bytes([20, 60, 255, 255, 20, 60, 255, 255]))
line_to_fill_payload = (u16(31) + rect(0, 800, 0, 800) * 2 +
                        u32(len(line_to_fill_styles) + len(line_to_fill_start)) +
                        line_to_fill_styles + line_to_fill_start + line_to_fill_end)
line_to_fill_places = b''.join(
    tag(26, bytes([22]) + u16(depth) + u16(31) + matrix(x, 2500) + u16(ratio))
    for depth, x, ratio in ((1, 2000, 0), (2, 5000, 32768), (3, 8000, 65535)))
line_to_fill_unratioed_place = tag(
    26, bytes([6]) + u16(4) + u16(31) + matrix(11000, 2500))
line_to_fill_tags = (tag(46, line_to_fill_payload) + line_to_fill_places +
                     line_to_fill_unratioed_place + tag(1))
(out/'morph-line-to-fill-demo.swf').write_bytes(swf(movie(line_to_fill_tags)))
# Hairline probe: the reference's tessellator floors a stroked path at one DEVICE
# pixel regardless of the placement's scale (render/src/tessellator.rs width.max(1.0/scale)),
# so a sub-pixel line style still paints a one-pixel band hugging the contour. Fill
# and line share one color so any later pin speaks only about coverage.
def stroked_square(shape_id, line_width_twips):
    b=Bits();b.put(1,4);b.put(1,4)
    b.put(0,1);b.put(0b00001|0b00100|0b01000,5)
    b.put(7,5);b.put(line_width_twips,7);b.put(0,7);b.put(1,1)
    b.put(1,1)
    for dx,dy in ((800,0),(0,800),(-800,0),(0,-800)):
        b.put(1,1);b.put(1,1);b.put(9,4);b.put(1,1);b.put(dx,11);b.put(dy,11)
    b.put(0,1);b.put(0,5)
    styles=bytes([1, 0, 20, 60, 255, 255])
    styles+=bytes([1])+u16(line_width_twips)+bytes([20, 60, 255, 255])
    return u16(shape_id)+rect(0,800,0,800)+styles+b.data()
stroke_places = (swf_builder.addPlaceObject2(depth=1, character_id=1, x=300, y=600) +
                 swf_builder.addPlaceObject2(depth=2, character_id=2, x=3000, y=600,
                                             transform=swf_builder.matrix(scale_x=2 << 16,
                                                                          scale_y=2 << 16, x=3000, y=600)) +
                 swf_builder.addPlaceObject2(depth=3, character_id=3, x=6000, y=600,
                                             transform=swf_builder.matrix(scale_x=8 << 16,
                                                                          scale_y=8 << 16, x=6000, y=600)) +
                 swf_builder.addPlaceObject2(depth=4, character_id=4, x=11000, y=600,
                                             transform=swf_builder.matrix(scale_x=2 << 16,
                                                                          scale_y=2 << 16, x=11000, y=600)))
stroke_tags = (tag(32, stroked_square(1, 1)) + tag(32, stroked_square(2, 1)) +
               tag(32, stroked_square(3, 1)) + tag(32, stroked_square(4, 20)) +
               stroke_places + swf_builder.addShowFrame())
(out/'stroke-hairline-demo.swf').write_bytes(swf(movie(stroke_tags), version=3))
morph2_points = [(0, 0), (13000, 0), (13000, 11000), (0, 11000)]
morph2_edges = styled_morph_edges(morph2_points, 1, 1)
morph2_styles = bytes([1, 0, 204, 204, 204, 0, 255, 255, 255, 56])
morph2_line_styles = bytes([0])
morph2_payload = (u16(27) + rect(0, 13000, 0, 11000) * 4 + bytes([0]) +
                   u32(len(morph2_styles) + len(morph2_line_styles) + len(morph2_edges)) +
                   morph2_styles + morph2_line_styles + morph2_edges + morph2_edges)
morph2_tags = (tag(9, bytes([10, 20, 30])) + tag(84, morph2_payload) +
               tag(26, bytes([22]) + u16(1) + u16(27) + matrix(0, 0) + u16(32768)) + tag(1))
(out/'morph2-alpha-demo.swf').write_bytes(swf(movie(morph2_tags)))
# The same alpha morph in SnakeMania's own grammar and version: tag 46 DefineMorphShape in
# a SWFv4 movie. `read.rs:1389 read_morph_fill_style` reads the solid morph fill as start
# RGBA + end RGBA for BOTH shape versions (never the RGB pair plain shapes use in SWFv3),
# so `morph_shape.rs:408 lerp_color` must lerp the alpha channel on the v1 path too, and
# the tag-84 fixture above cannot prove it.
morph2_alpha4_tags = (swf_builder.addSetBackgroundColor(10, 20, 30) +
                      swf_builder.addDefineMorphShape(27, morph2_points, morph2_points,
                                                      (204, 204, 204, 0), (255, 255, 255, 56),
                                                      shape2=False) +
                      swf_builder.addPlaceObject2(depth=1, character_id=27, ratio=32768) +
                      swf_builder.addShowFrame())
(out/'morph2-alpha-swf4-demo.swf').write_bytes(
    swf(movie(morph2_alpha4_tags), version=4))
morph2_line_styles = (bytes([1]) + u16(40) + u16(60) + bytes([0, 0]) +
                      bytes([255, 0, 0, 255, 0, 0, 255, 255]))
morph2_line_payload = (u16(28) + rect(0, 13000, 0, 11000) * 4 + bytes([0]) +
                       u32(len(morph2_styles) + len(morph2_line_styles) + len(morph2_edges)) +
                       morph2_styles + morph2_line_styles + morph2_edges + morph2_edges)
morph2_line_tags = (tag(9, bytes([10, 20, 30])) + tag(84, morph2_line_payload) +
                    tag(26, bytes([22]) + u16(1) + u16(28) + matrix(0, 0) + u16(32768)) + tag(1))
(out/'morph2-line-style-demo.swf').write_bytes(swf(movie(morph2_line_tags)))
# The same morph LINE style in SnakeMania's grammar and version: tag 46 DefineMorphShape in
# a SWFv4 movie, where `read.rs:1326 read_morph_line_style(shape_version < 2)` reads the
# width pair then two RGBA colors with no MorphLineStyle2 flags word, so the v1 line record
# is four bytes shorter than the tag-84 record above and lerps width and color at the
# placement ratio (`morph_shape.rs` lerps both sides).
morph2_line4_tags = (swf_builder.addSetBackgroundColor(10, 20, 30) +
                     swf_builder.addDefineMorphShape(28, morph2_points, morph2_points,
                                                     (204, 204, 204, 0), (255, 255, 255, 56),
                                                     line_styles=((40, 60, (255, 0, 0, 255),
                                                                    (0, 0, 255, 255)),),
                                                     shape2=False) +
                     swf_builder.addPlaceObject2(depth=1, character_id=28, ratio=32768) +
                     swf_builder.addShowFrame())
(out/'morph2-line-style-swf4-demo.swf').write_bytes(
    swf(movie(morph2_line4_tags), version=4))
# SnakeMania draws its snake's eye as morph id=5: tag 46 DefineMorphShape in a SWFv4 movie with
# an EMPTY fill table (`fills=0` on both sides) and one 1-twip white LINE style on each side
# (dumpshape on the game: `line 0 LineStyle { width: Twips(1), ... Color(0xffffffff) }`).
# StartEdges opens with MOVE_TO|LINE_STYLE selecting the line only (`fill0=None fill1=None
# line=Some(1)`) and EndEdges is a bare move, so the ONLY paint is the lerped contour stroked
# at a 1-twip width: at the game's small placement scale the reference floors that to one
# DEVICE pixel (`tessellator.rs width.max(1.0/scale)`), and the placement's multiply color
# transform tints the white line red exactly like the game's eye.
eye_morph4_tags = (swf_builder.addDefineMorphShape(
                       5, [(-50, -25), (50, -25), (50, 25), (-50, 25), (-50, -25)],
                       [(-4800, -2400), (4801, -2400), (4801, 2400), (-4800, 2400), (-4800, -2400)],
                       None, None,
                       line_styles=((1, 1, (255, 255, 255, 255), (255, 255, 255, 255)),),
                       line_select=True, shape2=False) +
                   swf_builder.addPlaceObject2(
                       depth=1, character_id=5, ratio=32768,
                       transform=swf_builder.matrix(scale_x=1 << 15, scale_y=1 << 15,
                                                    x=6000, y=4000),
                       color_transform=swf_builder.color_transform(
                           multipliers=(153, 0, 0, 256), addends=(0, 0, 0, 0), alpha=True)) +
                   swf_builder.addShowFrame())
(out/'morph-eye-hairline-swf4-demo.swf').write_bytes(
    swf(movie(eye_morph4_tags), version=4))
multi_fill_styles = bytes([2] +
                          [0, 255, 0, 0, 255, 255, 0, 0, 255] +
                          [0, 0, 0, 255, 255, 0, 0, 255, 255])
multi_fill_payload = (u16(18) + rect(0, 800, 0, 800) + rect(0, 800, 0, 800) +
                      u32(len(multi_fill_styles) + 1 + len(start_morph)) +
                      multi_fill_styles + bytes([0]) +
                      start_morph + start_morph)
(out/'morph-multiple-fills-demo.swf').write_bytes(
    swf(movie(tag(46, multi_fill_payload) + tag(26, bytes([22]) + u16(1) + u16(18) +
                   matrix(2000, 2000) + u16(32768)) + tag(1))))
unsupported_morph_payload = (u16(20) + rect(0, 800, 0, 800) + rect(0, 800, 0, 800) +
                             u32(3 + len(start_morph)) + bytes([1, 0x22, 0]) +
                             start_morph + start_morph)
(out/'morph-unsupported-fill-demo.swf').write_bytes(
    swf(movie(tag(46, unsupported_morph_payload) + tag(26, bytes([22]) + u16(1) + u16(20) +
                   matrix(2000, 2000) + u16(32768)) + tag(1))))
styled_start=styled_morph_edges([(0,0),(800,0),(800,800),(0,800)])
styled_end=styled_morph_edges([(0,0),(1200,0),(900,1000),(-200,700)])
styled_payload=u16(15)+rect(0,800,0,800)+rect(-200,1200,0,1000)+u32(11+len(styled_start))+bytes([1,0,255,0,0,255,0,0,255,255,0])+styled_start+styled_end
styled_interp=(tag(46,styled_payload)+tag(26,bytes([22])+u16(1)+u16(15)+matrix(2000,2000)+u16(32768))+tag(1))
(out/'morph-styled-demo.swf').write_bytes(swf(movie(styled_interp)))
mixed_fill_styles = (bytes([2, 0x40]) + u16(30) + matrix(0, 0) + matrix(200, 0) +
                     bytes([0x10]) + matrix(0, 0) + matrix(0, 0) +
                     bytes([1, 0, 255, 0, 0, 255, 0, 0, 255, 255, 0]) + bytes([0]))
mixed_edges = styled_morph_edges([(0, 0), (800, 0), (800, 800), (0, 800)], 2, 2)
mixed_payload = (u16(25) + rect(0, 800, 0, 800) + rect(0, 800, 0, 800) +
                 u32(len(mixed_fill_styles) + len(mixed_edges)) + mixed_fill_styles + mixed_edges + mixed_edges)
mixed_tags = (tag(9, bytes([24, 34, 52])) + tag(20, u16(30) + lossless[0][2]) +
              tag(46, mixed_payload) + tag(26, bytes([22]) + u16(1) + u16(25) +
                  matrix(2000, 2000) + u16(32768)) + tag(1))
(out/'morph-mixed-bitmap-gradient-demo.swf').write_bytes(swf(movie(mixed_tags)))
gradient_style=bytes([1,0x10])+matrix(0,0)+matrix(0,0)+bytes([1,0,255,0,0,255,0,0,255,255,0]) + bytes([0])
gradient_payload=u16(16)+rect(0,800,0,800)+rect(-200,1200,0,1000)+u32(len(gradient_style)+len(styled_start))+gradient_style+styled_start+styled_end
gradient_interp=(tag(46,gradient_payload)+tag(26,bytes([22])+u16(1)+u16(16)+matrix(2000,2000)+u16(32768))+tag(1))
(out/'morph-gradient-demo.swf').write_bytes(swf(movie(gradient_interp)))
curved_start = curved_morph_edges((400, 0), (400, 400), 400)
curved_end = curved_morph_edges((500, -100), (500, 500), 600)
curved_gradient_style = (bytes([1, 0x12]) + matrix(0, 0) + matrix(0, 0) +
                         bytes([2, 0, 255, 100, 150, 255, 5, 255, 100, 150, 255,
                                255, 255, 255, 0, 255, 255, 255, 255, 255, 0]) + bytes([0]))
curved_morph_payload = (u16(29) + rect(0, 1000, 0, 1000) + rect(0, 1400, 0, 1400) +
                        u32(len(curved_gradient_style) + len(curved_start)) +
                        curved_gradient_style + curved_start + curved_end)
curved_morph_tags = (tag(46, curved_morph_payload) +
                      tag(26, bytes([22]) + u16(1) + u16(29) + matrix(1500, 1500) +
                          u16(32768)) + tag(1))
(out/'morph-curved-gradient-demo.swf').write_bytes(swf(movie(curved_morph_tags)))
# Equal-count straight/curved edges must pair by record index. The first edge
# changes from curve to line and the second from line to curve; contour-wide
# flattening/resampling invents a different tween silhouette at ratio 1/2.
mixed_kind_start = morph_edge_records((0, 0), [
    ('curve', (500, -120), (1000, 0)),
    ('line', (1000, 800)),
    ('line', (0, 800)),
    ('line', (0, 0)),
], line_index=1)
mixed_kind_end = morph_edge_records((0, 0), [
    ('line', (1000, 0)),
    ('curve', (1120, 400), (1000, 800)),
    ('line', (0, 800)),
    ('line', (0, 0)),
], fill_index=0)
mixed_kind_styles = (bytes([1, 0, 240, 20, 10, 255, 10, 20, 240, 255]) +
                     bytes([1]) + u16(0) + u16(0) + bytes([0, 0, 0, 0, 0, 0, 0, 0]))
mixed_kind_payload = (u16(30) + rect(-100, 1120, -120, 800) * 2 +
                      u32(len(mixed_kind_styles) + len(mixed_kind_start)) +
                      mixed_kind_styles + mixed_kind_start + mixed_kind_end)
mixed_kind_tags = (tag(9, bytes([255, 255, 255])) + tag(46, mixed_kind_payload) +
                   tag(26, bytes([0x16]) + u16(1) + u16(30) + matrix(2000, 2000) +
                       u16(32768)) + tag(1))
(out/'morph-edge-kind-pair-demo.swf').write_bytes(swf(movie(mixed_kind_tags), version=3))
# Unequal and open edge streams verify deterministic resampling without
# requiring both contours to have the same number of points or a closing edge.
unequal_start = morph_edges([(0, 0), (800, 0), (800, 800), (0, 800)])
unequal_end = morph_edges([(0, 0), (500, 0), (900, 400), (700, 900), (200, 700), (-200, 300)])
unequal_payload = (u16(17) + rect(-200, 900, 0, 900) + rect(-200, 900, 0, 900) +
                   u32(2 + len(unequal_start)) + bytes([0, 0]) + unequal_start + unequal_end)
unequal_tags = (tag(46, unequal_payload) +
                tag(26, bytes([22]) + u16(1) + u16(17) + matrix(2000, 2000) + u16(32768)) + tag(1))
(out/'morph-unequal-open-demo.swf').write_bytes(swf(movie(unequal_tags)))
# A parser-recovery case for morphs whose endpoints have the same twenty edge
# records and five MoveTo records, but only two non-empty end contours. The
# trailing end MoveTos have no edges; this keeps record/style-change counts
# aligned while exercising the contour-count truncation seen in Pearl. Use a
# stroke so the independent Ruffle software renderer exposes each contour.
def morph_line_contours(contours, line_bits=1, select_line=True):
    b = Bits(); b.put(0, 4); b.put(line_bits, 4)
    for index, points in enumerate(contours):
        x0, y0 = points[0]
        flags = 9 if index == 0 and select_line else 1  # Initial MoveTo selects LineStyle.
        n = max(abs(x0).bit_length() + 1, abs(y0).bit_length() + 1)
        b.put(0, 1); b.put(flags, 5); b.put(n, 5); b.put(x0, n); b.put(y0, n)
        if index == 0 and select_line:
            b.put(1, line_bits)
        px, py = x0, y0
        for x, y in points[1:]:
            dx, dy = x - px, y - py
            n = max(abs(dx).bit_length() + 1, abs(dy).bit_length() + 1)
            b.put(1, 1); b.put(1, 1); b.put(n - 2, 4); b.put(1, 1)
            b.put(dx, n); b.put(dy, n)
            px, py = x, y
    b.put(0, 6)
    return b.data()

contour_start_points = [
    [(0, 0), (400, 0), (400, 400), (0, 400), (0, 0)],
    [(600, 0), (1000, 0), (1000, 400), (600, 400), (600, 0)],
    [(1200, 0), (1600, 0), (1600, 400), (1200, 400), (1200, 0)],
    [(1800, 0), (2200, 0), (2200, 400), (1800, 400), (1800, 0)],
    [(2400, 0), (2800, 0), (2800, 400), (2400, 400), (2400, 0)],
]
contour_start = morph_line_contours(contour_start_points)
contour_end = morph_line_contours([
    [(0, 0), (200, 0), (400, 0), (600, 0), (800, 0), (1000, 0),
     (1000, 200), (1000, 400), (500, 400), (0, 400), (0, 0)],
    [(1200, 0), (1400, 0), (1600, 0), (1800, 0), (2000, 0), (2200, 0),
     (2200, 200), (2200, 400), (1700, 400), (1200, 400), (1200, 0)],
    [(0, 0)], [(0, 0)], [(0, 0)],
], line_bits=0, select_line=False)
contour_styles = (bytes([0, 1]) + u16(100) + u16(100) +
                  bytes([240, 20, 10, 255, 10, 20, 240, 255]))
contour_payload = (u16(18) + rect(0, 2800, 0, 400) + rect(0, 2800, 0, 400) +
                   u32(len(contour_styles) + len(contour_start)) +
                   contour_styles + contour_start + contour_end)
contour_tags = (tag(9, bytes([255, 255, 255])) + tag(46, contour_payload) +
                tag(26, bytes([0x16]) + u16(1) + u16(18) + matrix(2000, 2000) + u16(0)) +
                tag(1))
(out/'morph-contour-count-mismatch-swf3-demo.swf').write_bytes(
    swf(movie(contour_tags), version=3))
# Opposite mismatch: a shorter EndEdges stream runs out after three contours.
# Ruffle stops record interpolation there, so the two remaining start contours
# must not be held at their original geometry.
contour_short_end = morph_line_contours(contour_start_points[:3],
                                        line_bits=0, select_line=False)
contour_long_start_payload = (
    u16(19) + rect(0, 2800, 0, 400) + rect(0, 2800, 0, 400) +
    u32(len(contour_styles) + len(contour_start)) +
    contour_styles + contour_start + contour_short_end)
contour_long_start_tags = (
    tag(9, bytes([255, 255, 255])) + tag(46, contour_long_start_payload) +
    tag(26, bytes([0x16]) + u16(1) + u16(19) + matrix(6000, 2000) + u16(0)) + tag(1))
(out/'morph-contour-long-start-swf3-demo.swf').write_bytes(
    swf(movie(contour_long_start_tags), version=3))
# StartEdges has two two-edge contours, while EndEdges adds an edge to its
# first contour. Ruffle pairs the ShapeRecord streams in order, so that extra
# edge crosses the following StartEdges MoveTo and changes the second stroke.
# Per-contour resampling incorrectly keeps the second contour stationary.
record_mismatch_start = morph_line_contours([
    [(100, 100), (300, 100), (300, 300)],
    [(600, 100), (800, 100), (800, 300)],
])
record_mismatch_end = morph_line_contours([
    [(100, 100), (250, 100), (300, 200), (350, 300)],
    [(600, 100), (800, 100), (800, 300)],
], line_bits=0, select_line=False)
record_mismatch_styles = (bytes([0, 1]) + u16(100) + u16(100) +
                          bytes([255, 0, 0, 255, 255, 0, 0, 255]))
record_mismatch_payload = (
    u16(20) + rect(100, 800, 100, 300) + rect(100, 800, 100, 300) +
    u32(len(record_mismatch_styles) + len(record_mismatch_start)) +
    record_mismatch_styles + record_mismatch_start + record_mismatch_end)
record_mismatch_tags = (
    tag(9, bytes([255, 255, 255])) + tag(46, record_mismatch_payload) +
    tag(26, bytes([0x16]) + u16(1) + u16(20) + matrix(2000, 2000) + u16(32768)) +
    tag(1))
(out/'morph-record-count-mismatch-swf3-demo.swf').write_bytes(
    swf(movie(record_mismatch_tags), version=3))
# FillStyle0 paths are reversed when the contour decoder builds its fill
# geometry. This fixture moves the second contour one edge later in EndEdges,
# while preserving the total edge count, so the reversed fill path must place
# EndEdges' MoveTo boundary on the correct side of the paired edge. Keep a
# visible line style as well: the reference uses the same record-order walk for
# the outline and fill.
def morph_fill0_outline_edges(contours, select_styles):
    b = Bits(); b.put(1, 4); b.put(1, 4)
    for index, points in enumerate(contours):
        x0, y0 = points[0]
        flags = 1 | (2 | 8 if index == 0 and select_styles else 0)
        n = max(abs(x0).bit_length() + 1, abs(y0).bit_length() + 1)
        b.put(0, 1); b.put(flags, 5); b.put(n, 5); b.put(x0, n); b.put(y0, n)
        if index == 0 and select_styles:
            b.put(1, 1)  # FillStyle0
            b.put(1, 1)  # LineStyle
        px, py = x0, y0
        for x, y in points[1:]:
            dx, dy = x - px, y - py
            n = max(abs(dx).bit_length() + 1, abs(dy).bit_length() + 1)
            b.put(1, 1); b.put(1, 1); b.put(n - 2, 4); b.put(1, 1)
            b.put(dx, n); b.put(dy, n)
            px, py = x, y
    b.put(0, 6)
    return b.data()

fill0_outline_start = morph_fill0_outline_edges([
    [(0, 0), (600, 0), (600, 500), (0, 500), (0, 0)],
    [(1000, 0), (1600, 0), (1600, 500), (1000, 500), (1000, 0)],
], True)
fill0_outline_end = morph_fill0_outline_edges([
    [(0, 0), (300, -200), (600, 0), (600, 500), (0, 500), (0, 0)],
    [(1000, 0), (1600, 0), (1300, 500), (1000, 0)],
], False)
fill0_outline_styles = (bytes([1, 0, 220, 180, 100, 255, 220, 180, 100, 255]) +
                        bytes([1]) + u16(20) + u16(20) +
                        bytes([0, 0, 0, 255, 0, 0, 0, 255]))
fill0_outline_payload = (
    u16(21) + rect(0, 1600, -200, 500) + rect(0, 1600, -200, 500) +
    u32(len(fill0_outline_styles) + len(fill0_outline_start)) +
    fill0_outline_styles + fill0_outline_start + fill0_outline_end)
fill0_outline_tags = (
    tag(9, bytes([255, 255, 255])) + tag(46, fill0_outline_payload) +
    tag(26, bytes([0x16]) + u16(1) + u16(21) +
        matrix_scale(2 * 65536, 2 * 65536, 2000, 2000) + u16(32768)) + tag(1))
(out/'morph-fill0-outline-move-demo.swf').write_bytes(
    swf(movie(fill0_outline_tags), version=3))
# Several closed contours share one MorphShape fill: three rings model the
# counters in O, A, and D. Inner contours must cut the fill rather than paint
# over it; the mid-morph placement exercises the interpolated contour renderer.
morph_counter_contours = [
    [(0, 0), (800, 0), (800, 800), (0, 800), (0, 0)],
    [(200, 200), (200, 600), (600, 600), (600, 200), (200, 200)],
    [(1000, 0), (1800, 0), (1800, 800), (1000, 800), (1000, 0)],
    [(1200, 200), (1200, 600), (1600, 600), (1600, 200), (1200, 200)],
    [(2000, 0), (2800, 0), (2800, 800), (2000, 800), (2000, 0)],
    [(2200, 200), (2200, 600), (2600, 600), (2600, 200), (2200, 200)],
]
morph_counter_start = morph_fill0_outline_edges(morph_counter_contours, True)
morph_counter_end = morph_fill0_outline_edges(morph_counter_contours, False)
morph_counter_styles = (bytes([1, 0, 240, 40, 40, 255, 240, 40, 40, 255]) +
                        bytes([1]) + u16(20) + u16(20) +
                        bytes([240, 40, 40, 255, 240, 40, 40, 255]))
morph_counter_payload = (
    u16(32) + rect(0, 2800, 0, 800) * 2 +
    u32(len(morph_counter_styles) + len(morph_counter_start)) +
    morph_counter_styles + morph_counter_start + morph_counter_end)
morph_counter_tags = (
    tag(9, bytes([10, 20, 30])) + tag(46, morph_counter_payload) +
    tag(26, bytes([0x16]) + u16(1) + u16(32) + matrix(2000, 2000) + u16(32768)) +
    tag(1))
(out/'morph-compound-fill-counters-demo.swf').write_bytes(
    swf(movie(morph_counter_tags), version=3))
# A gradient morph placed beneath a clip-depth mask exercises the combination
# of interpolated fill state and display-list clipping.
clipped_morph_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                      tag(46, gradient_payload) +
                      tag(26, bytes([70]) + u16(1) + u16(1) + matrix(2000, 2000) + u16(3)) +
                      tag(26, bytes([22]) + u16(2) + u16(16) + matrix(2000, 2000) + u16(32768)) + tag(1))
(out/'morph-gradient-clipped-demo.swf').write_bytes(swf(movie(clipped_morph_tags)))
# Bitmap-filled morph behind a clip-depth mask.
morph_bitmap_style = (bytes([1, 0x40]) + u16(30) + matrix(0, 0) + matrix(200, 0) + bytes([0]))
morph_bitmap_payload = (u16(19) + rect(0, 800, 0, 800) + rect(0, 1000, 0, 900) +
                        u32(len(morph_bitmap_style) + len(start_morph)) +
                        morph_bitmap_style + start_morph + end_morph)
morph_bitmap_tags = (tag(9, bytes([24, 34, 52])) + tag(20, u16(30) + lossless[0][2]) +
                     tag(32, square()) + tag(46, morph_bitmap_payload) +
                     tag(26, bytes([70]) + u16(1) + u16(1) + matrix(2000, 2000) + u16(3)) +
                     tag(26, bytes([22]) + u16(2) + u16(19) + matrix(2000, 2000) + u16(32768)) + tag(1))
(out/'morph-bitmap-clipped-demo.swf').write_bytes(swf(movie(morph_bitmap_tags)))
# A bounded recovery case: one producer emits a zero padding byte before the
# valid start edge stream. Recovery must find the contour without accepting
# bounds-only rendering.
recoverable_morph = (u16(26) + rect(0, 800, 0, 800) + rect(0, 800, 0, 800) +
                     u32(3 + len(start_morph)) + bytes([0, 0, 0]) +
                     start_morph + end_morph)
(out/'morph-recoverable-edge-demo.swf').write_bytes(
    swf(movie(tag(46, recoverable_morph) + tag(26, bytes([22]) + u16(1) + u16(26) +
                   matrix(2000, 2000) + u16(32768)) + tag(1))))
# Malformed morph edge offset must be diagnosed without reading outside the tag.
malformed_morph = (u16(20) + rect(0, 800, 0, 800) + rect(0, 800, 0, 800) +
                   u32(0xffffffff) + bytes([0, 0]))
(out/'morph-malformed-edge-demo.swf').write_bytes(swf(movie(tag(46, malformed_morph) + tag(1))))
# A SWF 4 movie can contain an isolated, malformed optional morph while its root
# timeline remains usable. barbjump.swf has this shape (morph 82 has an invalid
# EndEdges offset) and Ruffle keeps running the rest of the movie.
malformed_morph_playback = (
    tag(46, malformed_morph) +
    tag(26, bytes([22]) + u16(1) + u16(20) + matrix(2000, 2000) + u16(32768)) +
    tag(1) * 3)
(out/'morph-malformed-playback-demo.swf').write_bytes(
    swf(movie(malformed_morph_playback, frames=3), version=4))
interactive_demo = (tag(9, bytes([24, 34, 52])) + tag(7, u16(20) + bytes([6, 7, 0])) + tag(37, u16(21)) + tag(1))
(out/'interactive-placeholder-demo.swf').write_bytes(swf(movie(interactive_demo)))

def button2_actions(entries):
    """Encode ButtonCondActions, with a zero-sized final record per SWF."""
    encoded = bytearray()
    for index, (condition, action_bytes) in enumerate(entries):
        # A BUTTONCONDACTION carries a raw ACTIONBLOCK, not a DoAction tag: CondActionSize
        # and the condition bits already frame it, so only the ActionEnd (0x00) terminator
        # is added, and only when the scan reports it missing
        # (../RuffleTrace/swf/src/read.rs:896-908 read_button_action takes CondActionSize - 4
        # action bytes, or the rest of the tag when CondActionSize is 0). Wrapping the block
        # in a tag here would ship a DoAction header inside the action stream.
        action_bytes = swf_builder.actionBlock(action_bytes)
        encoded += u16(0 if index == len(entries) - 1 else 4 + len(action_bytes))
        encoded += u16(condition) + action_bytes
    return bytes(encoded)

def button2_tag(button_id, button_records, entries):
    # ActionOffset is measured from the start of its UI16 field to the first
    # CondActionSize, after the zero ButtonRecord terminator.
    actions = button2_actions(entries)
    if button_records:
        return swf_builder.addButton(button_id, [button_records], type=2, actions=actions)
    # Preserve the parser recovery fixtures that deliberately omit all records.
    return tag(34, u16(button_id) + bytes([0]) + u16(3) + bytes([0]) + actions)

button2_condition = button2_tag(22, b'', [(0x0004, bytes([0]))]) + tag(1)
(out/'button2-condition-demo.swf').write_bytes(swf(movie(button2_condition)))
# A keyPress reaches a PLACED button instance: the reference answers the trapped code by
# walking the display list (core/src/player.rs:1379 `handle_key` hands the key event to
# core/src/display_object/button.rs:348 `handle_key`, which only runs for instances that
# are on the list), so an un-placed DefineButton2 never sees the key event at all. The
# handler also bumps a root counter, the shape the reference's debug scalars read back.
button2_key_actions = (
    avm1_long_action(0x96, b'\0keyCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x1d, 0]))
# Place the button so a keyPress can reach it: PlaceFlag bits (../RuffleTrace/swf/src/types.rs:337-347)
# HAS_CHARACTER 2 + HAS_MATRIX 4 + HAS_NAME 32, read as flags, depth, character ID, matrix, name
# (../RuffleTrace/swf/src/read.rs:1909-1956). 0x82 would also ask for clip actions.
button2_key_condition = (button2_tag(24, b'', [(65 << 9, button2_key_actions)]) +
                           tag(26, bytes([0x26]) + u16(1) + u16(24) + matrix(1000, 1000) +
                                b'button\0') + tag(1))
(out/'button2-key-condition-demo.swf').write_bytes(swf(movie(button2_key_condition)))
# A nested Space handler must be able to target a placed MovieClip several levels
# below the clip that owns the button. `marche` has eight frames of move-only
# PlaceObject2 records at three depths, like alphabase56's walking animation;
# `tire` must remain stopped until the handler seeks it to frame 2. The fixture
# includes the extra long-lived `degrad` sibling and the 19-frame `move` parent,
# so the tested body remains in place after the control button's initial frame.
nested_target_tire_actions = (
    avm1_long_action(0x96, b'\0/:fired\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x1d, 0]))
nested_target_keypress_actions = (
    avm1_long_action(0x8b, b'perso/marche/corps/tire\0') +
    avm1_long_action(0x81, u16(1)) +
    bytes([0x06]) + avm1_long_action(0x8b, b'\0') + bytes([0]))
nested_target_tire = (
    u16(35) + u16(2) + doAction(bytes([0x07, 0])) + tag(1) +
    doAction(nested_target_tire_actions) + tag(1) + tag(0))
nested_target_degrad_actions = (
    avm1_long_action(0x96, b'\0/:colblob\0') +
    avm1_long_action(0x96, b'\0' + b'1\0') + bytes([0x1d, 0]))
nested_target_degrad = (
    u16(39) + u16(23) + doAction(nested_target_degrad_actions) + tag(1) +
    b''.join(tag(1) for _ in range(21)) +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06])) + tag(1) + tag(0))
nested_target_corps = (
    u16(34) + u16(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(35) + matrix(0, 0) + b'tire\0') +
    tag(26, bytes([0x06]) + u16(4) + u16(37) + matrix(0, 0)) +
    tag(26, bytes([0x06]) + u16(5) + u16(38) + matrix(0, 0)) +
    tag(1) + tag(0))
nested_target_marche = u16(33) + u16(8)
nested_target_marche += (
    tag(26, bytes([0x06]) + u16(1) + u16(37) + matrix(0, 0)) +
    tag(26, bytes([0x06]) + u16(2) + u16(38) + matrix(0, 0)) +
    tag(26, bytes([0x26]) + u16(3) + u16(34) + matrix(0, 0) + b'corps\0') +
    tag(26, bytes([0x26]) + u16(9) + u16(39) + matrix(0, 0) + b'degrad\0') +
    tag(1))
for nested_target_frame in range(2, 9):
    for nested_target_depth in (1, 2, 3):
        nested_target_marche += tag(
            26, bytes([0x05]) + u16(nested_target_depth) + matrix(0, 0))
    nested_target_marche += tag(1)
nested_target_marche += tag(0)
nested_target_perso = (
    u16(32) + u16(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(33) + matrix(0, 0) + b'marche\0') +
    tag(1) + tag(0))
nested_target_button = button2_tag(36, b'', [(32 << 9, nested_target_keypress_actions)])
nested_target_move_frame2_actions = (
    avm1_long_action(0x8b, b'perso/marche\0') + bytes([0x06]) +
    avm1_long_action(0x8b, b'\0') + bytes([0]))
nested_target_move = u16(30) + u16(19) + doAction(bytes([0x07, 0])) + tag(1)
nested_target_move += (
    doAction(nested_target_move_frame2_actions) +
    tag(26, bytes([0x26]) + u16(1) + u16(32) + matrix(0, 0) + b'perso\0') +
    tag(26, bytes([0x26]) + u16(2) + u16(36) + matrix(0, 0) + b'space\0') +
    tag(1))
for nested_target_frame in range(3, 20):
    nested_target_move += (
        tag(26, bytes([0x05]) + u16(1) + matrix(0, 0)) +
        tag(26, bytes([0x05]) + u16(2) + matrix(0, 0)) + tag(1))
nested_target_move += tag(0)
nested_target_rotat = (
    u16(31) + u16(20) +
    tag(26, bytes([0x26]) + u16(1) + u16(30) + matrix(0, 0) + b'move\0') +
    tag(1))
for nested_target_frame in range(2, 21):
    nested_target_rotat += (
        tag(26, bytes([0x05]) + u16(1) + matrix(0, 0)) + tag(1))
nested_target_rotat += tag(0)
nested_target_x0y1 = (
    u16(29) + u16(20) +
    tag(26, bytes([0x26]) + u16(1) + u16(31) + matrix(0, 0) + b'rotat\0') +
    tag(1))
for nested_target_frame in range(2, 21):
    nested_target_x0y1 += (
        tag(26, bytes([0x05]) + u16(1) + matrix(0, 0)) + tag(1))
nested_target_x0y1 += tag(0)
nested_target_gentil = (
    u16(28) + u16(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(29) + matrix(0, 0) + b'x0y1\0') +
    tag(1) + tag(0))
nested_target_empty_cell = u16(27) + u16(1) + tag(1) + tag(0)
nested_target_keypress_movie = (
    tag(39, nested_target_tire) + tag(39, nested_target_corps) +
    tag(39, nested_target_marche) + tag(39, nested_target_perso) +
    tag(39, nested_target_rotat) + tag(39, nested_target_x0y1) +
    tag(39, nested_target_gentil) +
    tag(39, u16(37) + u16(1) + tag(1) + tag(0)) +
    tag(39, u16(38) + u16(1) + tag(1) + tag(0)) +
    tag(39, nested_target_degrad) +
    nested_target_button + tag(39, nested_target_move) +
    tag(39, nested_target_empty_cell) +
    tag(26, bytes([0x26]) + u16(1) + u16(27) + matrix(0, 0) + b'x0y0\0') +
    tag(1) + tag(28, u16(1)) +
    tag(26, bytes([0x26]) + u16(1) + u16(28) + matrix(0, 0) + b'gentil\0') +
    doAction(avm1_long_action(0x8b, b'gentil/x0y1/rotat/move\0') +
             avm1_long_action(0x81, u16(1)) + bytes([0x06]) +
             avm1_long_action(0x8b, b'\0') + bytes([0])) +
    tag(1))
for nested_target_frame in range(3, 21):
    nested_target_keypress_movie += (
        tag(26, bytes([0x05]) + u16(1) + matrix(0, 0)) + tag(1))
nested_target_keypress_movie += tag(0)
(out/'avm1-button2-nested-target-keypress-swf4-demo.swf').write_bytes(
    swf(movie(nested_target_keypress_movie, frames=20), version=4))
# Re-place a container under a different root depth/name after frame 1. Its
# nine-link child chain exceeds the startup subtree-binding depth budget; the
# fresh parent must get a new recursive walk before the leaf entry, or the root
# marker reset in frame 2 remains zero on NSR.
nested_fresh_entry_actions = (
    avm1_long_action(0x96, b'\0/:mark\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x1d, 0]))
nested_fresh_reset_actions = (
    avm1_long_action(0x96, b'\0/:mark\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d, 0]))
nested_fresh_entry_chain = []
for nested_fresh_owner in range(55, 64):
    nested_fresh_child = nested_fresh_owner + 1
    nested_fresh_timeline = (
        tag(26, bytes([0x26]) + u16(1) + u16(nested_fresh_child) +
            matrix(0, 0) + f'node{nested_fresh_child}\0'.encode()) +
        tag(1) + tag(0))
    nested_fresh_entry_chain.append(
        tag(39, u16(nested_fresh_owner) + u16(1) + nested_fresh_timeline))
nested_fresh_entry_leaf = (
    tag(39, u16(64) + u16(1) +
        doAction(nested_fresh_entry_actions) + tag(1) + tag(0)))
nested_fresh_entry_movie = (
    b''.join(nested_fresh_entry_chain) + nested_fresh_entry_leaf +
    tag(26, bytes([0x26]) + u16(1) + u16(55) + matrix(0, 0) + b'old\0') +
    tag(1) +
    doAction(nested_fresh_reset_actions) +
    tag(28, u16(1)) +
    tag(26, bytes([0x26]) + u16(2) + u16(55) + matrix(0, 0) + b'new\0') +
    tag(1) + tag(0))
(out/'avm1-fresh-parent-rebinds-nested-subtree-demo.swf').write_bytes(
    swf(movie(nested_fresh_entry_movie, frames=2), version=3))
# A runtime CloneSprite must participate in the same display-list keyPress walk
# as authored instances. The only placed button is nested in `source`; frame 2
# clones that sprite and removes the source, then frame 3 removes the authored
# source placement. A Left keypress must therefore find the button through the
# runtime clone.
clone_nested_keypress_actions = (
    avm1_long_action(0x96, b'\0/:keyCount\0') +
    avm1_long_action(0x96, b'\0/:keyCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d, 0]))
clone_nested_keypress_button_record = (
    bytes([0x01]) + u16(1) + u16(92) + matrix(0, 0) + rgb_transform())
clone_nested_keypress_button = button2_tag(
    201, clone_nested_keypress_button_record, [(1 << 9, clone_nested_keypress_actions)])
clone_nested_keypress_sprite = (
    u16(93) + u16(1) +
    tag(26, bytes([0x06]) + u16(1) + u16(201) + matrix(0, 0)) +
    tag(1) + tag(0))
clone_nested_keypress_init = (
    avm1_long_action(0x96, b'\0keyCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d]))
clone_nested_keypress_actions_root = (
    clone_nested_keypress_init +
    avm1_push_string('/source') + avm1_push_string('clone') +
    avm1_push_s32(2) + bytes([0x24]) +
    avm1_push_string('/source') + bytes([0x25, 0]))
clone_nested_keypress_movie = (
    tag(32, square(shape_id=92)) +
    clone_nested_keypress_button +
    tag(39, clone_nested_keypress_sprite) +
    tag(26, bytes([0x26]) + u16(1) + u16(93) + matrix(0, 0) + b'source\0') +
    tag(1) + doAction(clone_nested_keypress_actions_root) + tag(1) +
    tag(28, u16(1)) + tag(1))
(out/'avm1-clone-nested-keypress-swf4-demo.swf').write_bytes(
    swf(movie(clone_nested_keypress_movie, frames=3), version=4))
# A keyboard keyPress runs the placed button's action but does not drive its
# pointer-controlled visual state. The red Up and blue Over records make an
# accidental keyboard hover directly observable in runtime_tests.cpp.
button_key_visual_records = [
    bytes([0x01]) + u16(130) + u16(1) + matrix(0, 0) + rgb_transform(),
    bytes([0x02]) + u16(131) + u16(1) + matrix(0, 0) + rgb_transform()]
button_key_visual = (
    tag(32, square(220, 35, 35, shape_id=130)) +
    tag(32, square(35, 55, 220, shape_id=131)) +
    swf_builder.addButton(132, button_key_visual_records, type=2,
                          actions=button2_actions([(1 << 9, button2_key_actions)])) +
    tag(26, bytes([0x26]) + u16(1) + u16(132) + matrix(1000, 1000) + b'button\0') +
    tag(1))
(out/'avm1-button-keypress-pointer-visual-demo.swf').write_bytes(
    swf(movie(button_key_visual), version=4))
# Numpad tokens: `key:num1`..`num9` answer as the navigation keys the numpad draws
# (num1=End, num7=Home, num9=PageUp, num3=PageDown, num4=Left, num8=Up, num6=Right,
# num2=Down; num5 has no code), because the reference's map_to_key_code_logical
# (../RuffleTrace core/src/input.rs:468) maps Named(End/Home/PageUp/PageDown/Arrow*)
# to those codes regardless of KeyLocation and most programs treat the numpad as the
# same keys. A single digit stays the TYPED character (`key:1` traps ASCII 49, not
# num1). The two code spaces are pinned inside one handler each: the DefineButton2
# keyPress condition carries the trapped buttonKeyCode ((condition & 0xFE00) >> 9,
# ../RuffleTrace swf/src/types.rs:1120) so the End button only answers num1, and the
# handler's Key.isDown read in the legacy space (End 35, typed 1 is 49) answers while
# the key is held. `endSeenNum` is the negative half: a held typed 1 must not
# report the End legacy code.
button2_numpad_end_actions = (
    avm1_long_action(0x96, b'\0endPressCount\0') +
    avm1_long_action(0x96, b'\0endPressCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d]) +
    # endDownNum = 0 + Key.isDown(35): the Add2 makes the boolean a number so both
    # engines' scalar walks report it (the reference's debug-state scalars are f64).
    avm1_long_action(0x96, b'\0endDownNum\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 35)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0Key\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0isDown\0') + bytes([0x52, 0x47, 0x1d, 0]))
button2_numpad_one_actions = (
    avm1_long_action(0x96, b'\0onePressCount\0') +
    avm1_long_action(0x96, b'\0onePressCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d]) +
    avm1_long_action(0x96, b'\0oneDownNum\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 49)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0Key\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0isDown\0') + bytes([0x52, 0x47, 0x1d]) +
    avm1_long_action(0x96, b'\0endSeenNum\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 35)) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    avm1_long_action(0x96, b'\0Key\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0isDown\0') + bytes([0x52, 0x47, 0x1d, 0]))
button2_key_numpad = (button2_tag(24, b'', [(4 << 9, button2_numpad_end_actions)]) +
                      button2_tag(25, b'', [(49 << 9, button2_numpad_one_actions)]) +
                      tag(26, bytes([0x26]) + u16(1) + u16(24) + matrix(1000, 1000) +
                          b'endButton\0') +
                      tag(26, bytes([0x26]) + u16(2) + u16(25) + matrix(1000, 1000) +
                          b'oneButton\0') + tag(1))
(out/'avm1-key-numpad-demo.swf').write_bytes(
    swf(movie(button2_key_numpad), version=5))  # Key.isDown/CallMethod is SWF 5;
    # minVersionFor only walks DoAction/DoInitAction payloads, so the button's
    # CallMethod would otherwise leave the movie at SWF 3.
button2_rollover_condition = button2_tag(25, b'', [(0x0001, bytes([0]))]) + tag(1)
(out/'button2-rollover-condition-demo.swf').write_bytes(swf(movie(button2_rollover_condition)))
button2_rollout_condition = button2_tag(26, b'', [(0x0002, bytes([0]))]) + tag(1)
(out/'button2-rollout-condition-demo.swf').write_bytes(swf(movie(button2_rollout_condition)))
button2_ordered_conditions = button2_tag(
    27, b'', [(0x0004, bytes([6, 0])), (0x0008, bytes([7, 0]))]) + tag(1)
(out/'button2-ordered-conditions-demo.swf').write_bytes(swf(movie(button2_ordered_conditions)))
# Button2 state-specific actions: the same hit target has distinct press and
# release handlers so AvmSession input can prove condition filtering and ordering.
button2_state_record = bytes([0x0f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0, 0])
button2_state_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                      button2_tag(99, button2_state_record[:-1],
                                  [(0x0004, bytes([4, 0])),
                                   (0x0040, bytes([5, 0]))]) +
                      tag(26, bytes([6]) + u16(1) + u16(99) + matrix(2000, 2000)) +
                      tag(1) + tag(1))
(out/'button2-state-actions-demo.swf').write_bytes(swf(movie(button2_state_demo, 2)))
# A Button2 with a hit record but no BUTTONCONDACTION has no script to run.
# Its 0x0f state flags resemble the legacy ActionLess opcode; do not recover
# those button-record bytes as an unconditional release action.
button2_empty_action_click = (
    tag(32, square()) +
    button2_tag(130, button2_state_record[:-1], []) +
    tag(26, bytes([6]) + u16(1) + u16(130) + matrix(2000, 2000)) +
    tag(1))
(out/'button2-empty-action-click-demo.swf').write_bytes(
    swf(movie(button2_empty_action_click)))
# A Button2-triggered root goto into a frame that assigns a nested child's
# `piece` variable must run the root frame action before newly placed face clips
# enter frame 1. This is the board-start sequence used by Shangai Dynasty.
nested_piece_button_record = (
    bytes([0x0f]) + u16(203) + u16(1) + matrix(0, 0) + bytes([0, 0]))
nested_piece_button_actions = (
    avm1_long_action(0x81, u16(1)) + bytes([0x07]))
nested_piece_navigation_root_actions = (
    nested_piece_root_actions + avm1_push_string('pathRead') +
    avm1_push_string('/brick/face:piece') + bytes([0x1c, 0x1d]))
nested_piece_button = button2_tag(
    204, nested_piece_button_record[:-1],
    [(0x0004, nested_piece_button_actions), (0x0040, bytes([0]))])
nested_piece_button_root_tags = (
    tag(39, nested_piece_face) + tag(39, nested_piece_brick) +
    tag(32, square(shape_id=203)) + nested_piece_button +
    tag(26, bytes([0x26]) + u16(10) + u16(204) + matrix(0, 0) + b'go\0') +
    tag(1) + doAction(nested_piece_navigation_root_actions) +
    tag(26, bytes([0x26]) + u16(1) + u16(201) + matrix(0, 0) + b'brick\0') +
    tag(26, bytes([0x26]) + u16(5) + u16(201) + matrix(0, 0) + b'brick\0') +
    tag(1))
(out/'avm1-nested-target-variable-navigation-order-demo.swf').write_bytes(
    swf(movie(nested_piece_button_root_tags, frames=2), version=4))
# A stopped root resumes from its parked frame after the player clock has advanced.
# Frame 1 leaves a Play button on stage and stops; frame 2 first places `late`, whose
# frame-1 Stop must run on its own first frame when the button resumes the root.
resume_child = tag(39, u16(93) + u16(2) + doAction(bytes([0x07])) +
                   tag(1) + tag(1) + tag(0))
resume_button = button2_tag(94, button2_state_record[:-1],
                            [(0x0004, bytes([0x06, 0])), (0x0040, bytes([0]))])
resume_tags = (tag(32, square()) + resume_child + resume_button +
               tag(26, bytes([0x26]) + u16(1) + u16(94) + matrix(0, 0) + b'go\0') +
               doAction(bytes([0x07])) + tag(1) +
               tag(26, bytes([0x26]) + u16(2) + u16(93) + matrix(0, 0) + b'late\0') +
               tag(1) + tag(1))
(out/'avm1-stopped-root-resume-child-entry-demo.swf').write_bytes(
    swf(movie(resume_tags, 3)))
# A stopped root resumes relative to its parked frame even after the player clock
# continues advancing. Frame 2 puts button 55 in the New Game slot; frame 3 replaces
# it with button 56. The delayed Play input must enter frame 2 rather than derive a
# destination from the absolute session clock.
root_resume_shapes = (tag(32, square(red=220, green=40, blue=40, shape_id=130)) +
                      tag(32, square(red=40, green=40, blue=220, shape_id=131)))
def root_resume_button_record(shape_id):
    return bytes([0x0f]) + u16(shape_id) + u16(1) + matrix(0, 0) + bytes([0])
root_resume_start = button2_tag(
    94, root_resume_button_record(130), [(0x0008, bytes([0x06, 0]))])
root_resume_new_55 = button2_tag(55, root_resume_button_record(130), [])
root_resume_new_56 = button2_tag(56, root_resume_button_record(131), [])
root_resume_set_marker = lambda value: (
    avm1_push_string('resumeButton') + avm1_push_s32(value) + bytes([0x1d, 0]))
root_resume_placement = (
    root_resume_shapes + root_resume_start + root_resume_new_55 + root_resume_new_56 +
    tag(26, bytes([0x26]) + u16(1) + u16(94) + matrix(0, 0) + b'play\0') +
    doAction(bytes([0x07])) + tag(1) +
    tag(26, bytes([0x26]) + u16(33) + u16(55) + matrix(1400, 1720) + b'newGame\0') +
    doAction(root_resume_set_marker(55)) + tag(1) +
    tag(28, u16(33)) +
    tag(26, bytes([0x26]) + u16(33) + u16(56) + matrix(1400, 1720) + b'newGame\0') +
    doAction(root_resume_set_marker(56) + bytes([0x07])) + tag(1) + tag(1))
(out/'avm1-stopped-root-play-resume-placement-demo.swf').write_bytes(
    swf(movie(root_resume_placement, 4)))
# A button action that navigates a placed MovieClip applies the destination
# frame's placement lifetime to the display pass that is still current: a render
# requested before the next simulation tick must already show the destination's
# artwork, never the previous frame's placements (leo56 kept the earlier room
# frame, and with it a speech bubble and a rope at half alpha, on mouse-up).
button_nav_frame_one = tag(26, bytes([6]) + u16(0) + u16(10) + matrix(0, 0)) + tag(1)
button_nav_frame_two = (tag(5, u16(10) + u16(0)) +
                        tag(26, bytes([6]) + u16(0) + u16(11) + matrix(0, 0)) + tag(1))
button_nav_room = tag(39, u16(91) + u16(3) + button_nav_frame_one +
                      button_nav_frame_two + tag(1) + tag(0))
button_nav_room_actions = (
    avm1_long_action(0x8b, b'/room\0') + avm1_long_action(0x81, u16(2)) + bytes([0]))
button_nav_button = button2_tag(
    120, button2_state_record[:-1],
    [(0x0004, button_nav_room_actions), (0x0040, bytes([0]))])
button_nav_shapes = (tag(32, square()) +
                     tag(32, square(red=220, green=40, blue=40, shape_id=10)) +
                     tag(32, square(red=40, green=200, blue=60, shape_id=11)))
button_nav_movie = (button_nav_shapes + button_nav_room + button_nav_button +
                    tag(26, bytes([38]) + u16(1) + u16(91) + matrix(0, 0) + b'room\0') +
                    tag(26, bytes([6]) + u16(2) + u16(120) + matrix(2000, 2000)) + tag(1))
(out/'avm1-button-navigation-same-frame-demo.swf').write_bytes(
    swf(movie(button_nav_movie, frames=1)))
# Navigation into a frame that carries a DoAction must run that entry script in the
# same pass that installs the destination placements, so a goto chain (button -> frame
# 2 -> DoAction -> frame 3) shows only the final artwork: the intermediate frame never
# reaches the renderer. The deferred entry script kept the raw destination placements --
# leo56's "HUNGER!!!" speech bubble and the generator room's green puzzle art -- visible
# for exactly one rendered frame after each rope-room nav click.
button_nav_script_frame_two = (
    tag(5, u16(10) + u16(0)) +
    tag(26, bytes([6]) + u16(0) + u16(11) + matrix(0, 0)) +
    doAction(avm1_long_action(0x81, u16(2)) + bytes([0])) + tag(1))
button_nav_script_frame_three = (
    tag(5, u16(11) + u16(0)) +
    tag(26, bytes([6]) + u16(0) + u16(12) + matrix(0, 0)) + tag(1))
button_nav_script_room = tag(
    39, u16(92) + u16(4) + button_nav_frame_one +
    button_nav_script_frame_two + button_nav_script_frame_three +
    tag(1) + tag(0))
button_nav_script_actions = (
    avm1_long_action(0x8b, b'/room2\0') + avm1_long_action(0x81, u16(1)) + bytes([0]))
button_nav_script_button = button2_tag(
    121, button2_state_record[:-1],
    [(0x0004, button_nav_script_actions), (0x0040, bytes([0]))])
button_nav_script_shapes = (tag(32, square()) +
                            tag(32, square(red=220, green=40, blue=40, shape_id=10)) +
                            tag(32, square(red=40, green=200, blue=60, shape_id=11)) +
                            tag(32, square(red=40, green=40, blue=220, shape_id=12)))
button_nav_script_movie = (button_nav_script_shapes + button_nav_script_room +
                           button_nav_script_button +
                           tag(26, bytes([38]) + u16(1) + u16(92) + matrix(0, 0) + b'room2\0') +
                           tag(26, bytes([6]) + u16(2) + u16(121) + matrix(2000, 2000)) + tag(1))
(out/'avm1-navigation-destination-frame-script-demo.swf').write_bytes(
    swf(movie(button_nav_script_movie, frames=1)))
# Navigation scope rule: the destination pass must run only the navigated clip's
# own destination-frame DoAction, never age-based frame scripts of other placed
# clips. leo56's generator room had a "room manager" DoAction on a pre-navigation
# frame of the room clip (char 408 frame 111) whose SetTarget goto froze the rope
# instance _root.a.seil to its "taken" frame at room entry, hiding the rope next
# to the generator and corrupting the puzzle's glyph-completion artwork. This
# fixture mirrors that structure: the inner clip (char 94, `rope`) carries a
# manager DoAction (SetVar leak) on a frame the room's playhead never reaches
# through a seek, and the navigation into room3 (char 93) frame 4 must leave
# `leak` unset while its own entry script still sets `entered` atomically.
nav_leak_rope = tag(
    39, u16(94) + u16(3) +
    doAction(avm1_push_string('leak') + avm1_push_s32(1) + bytes([0x1d]) + bytes([0])) +
    tag(1) + tag(1) + tag(1) + tag(0))
nav_leak_room_frame_one = tag(26, bytes([6]) + u16(0) + u16(10) + matrix(0, 0)) + tag(1)
nav_leak_room_frame_two = tag(26, bytes([38]) + u16(0) + u16(94) + matrix(0, 0) + b'rope\0') + tag(1)
nav_leak_room_frame_three = tag(1)
nav_leak_room_frame_four = (doAction(avm1_push_string('entered') +
                                avm1_push_s32(1) + bytes([0x1d]) + bytes([0])) +
                            tag(26, bytes([6]) + u16(1) + u16(12) + matrix(0, 0)) + tag(1))
nav_leak_room = tag(39, u16(93) + u16(4) + nav_leak_room_frame_one +
                    nav_leak_room_frame_two + nav_leak_room_frame_three +
                    nav_leak_room_frame_four + tag(0))
nav_leak_actions = (avm1_long_action(0x8b, b'/room3\0') +
                    avm1_long_action(0x81, u16(3)) + bytes([0]))
nav_leak_button = button2_tag(
    122, button2_state_record[:-1],
    [(0x0004, nav_leak_actions), (0x0040, bytes([0]))])
nav_leak_shapes = (tag(32, square()) +
                   tag(32, square(red=220, green=40, blue=40, shape_id=10)) +
                   tag(32, square(red=40, green=40, blue=220, shape_id=12)))
nav_leak_movie = (nav_leak_shapes + nav_leak_rope + nav_leak_room + nav_leak_button +
                  tag(26, bytes([38]) + u16(1) + u16(93) + matrix(0, 0) + b'room3\0') +
                  tag(26, bytes([6]) + u16(2) + u16(122) + matrix(2000, 2000)) + tag(1))
(out/'avm1-navigation-room-manager-demo.swf').write_bytes(
    swf(movie(nav_leak_movie, frames=1)))
# A button-driven seek that re-places an explicitly removed child must run that
# child's frame-1 entry at the end of the button action sequence. The container's
# frame 1 places `t` (whose own frame 1 Stops it), frame 2 removes the depth, and
# the button seeks the container back to frame 1. A child that merely appears in
# a seeked frame (nav_leak's `rope`) still runs no entry on a button seek, so the
# discriminator is the authored RemoveObject2, not the action source.
removed_reentry_child = (
    doAction(bytes([0x07, 0])) + tag(1) + tag(1) + tag(0))
removed_reentry_sprite = tag(
    39, u16(97) + u16(2) + removed_reentry_child + tag(0))
removed_reentry_container = tag(
    39, u16(96) + u16(2) +
    tag(26, bytes([38]) + u16(0) + u16(97) + matrix(0, 0) + b't\0') + tag(1) +
    tag(28, u16(0)) + doAction(bytes([0x07, 0])) + tag(1) + tag(0))
removed_reentry_actions = (
    avm1_long_action(0x8b, b'/box\0') + avm1_long_action(0x81, u16(0)) + bytes([0]))
removed_reentry_button = button2_tag(
    123, button2_state_record[:-1],
    [(0x0004, removed_reentry_actions), (0x0040, bytes([0]))])
removed_reentry_shapes = (tag(32, square()) +
                          tag(32, square(red=220, green=40, blue=40, shape_id=10)))
removed_reentry_movie = (removed_reentry_shapes + removed_reentry_sprite +
                         removed_reentry_container + removed_reentry_button +
                         tag(26, bytes([38]) + u16(0) + u16(96) + matrix(0, 0) + b'box\0') +
                         tag(26, bytes([6]) + u16(1) + u16(123) + matrix(2000, 2000)) +
                         tag(1))
(out/'avm1-button-seek-removed-child-entry-demo.swf').write_bytes(
    swf(movie(removed_reentry_movie, frames=1)))
# A button seek that passes over a frame placing a child previously removed by an
# authored RemoveObject2 must enter the fresh character's frame-1 script at the end of
# the button sequence. This is leo56's `b`/`fahrkarte` shape at the rocket panel: depth
# 105 is removed long before the seek, then frame 376 places a new character 435 while
# the button seeks `b` from frame 375 to `idcheck` (393), so the reference stops the new
# instance at frame 1 while NSR leaves it playing and advances it to frame 2. A plain
# placement in a seeked frame (avm1-navigation-room-manager-demo's `rope`) still runs no
# entry, so the authored prior removal, not merely the fresh depth, is the discriminator.
seek_replacement_child = (
    doAction(bytes([0x07, 0])) + tag(1) + tag(1) + tag(1) + tag(0))
seek_replacement_child_sprite = tag(
    39, u16(98) + u16(3) + seek_replacement_child + tag(0))
seek_replacement_old_sprite = tag(39, u16(100) + u16(1) + tag(1) + tag(0))
seek_replacement_container = tag(
    39, u16(99) + u16(5) +
    tag(26, bytes([0x26]) + u16(1) + u16(100) + matrix(0, 0) + b't\0') + tag(1) +
    tag(28, u16(1)) + tag(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(98) + matrix(0, 0) + b't\0') + tag(1) +
    tag(1) + tag(1) + tag(0))
seek_replacement_actions = (
    avm1_long_action(0x8b, b'/box\0') +
    avm1_long_action(0x81, u16(3)) + bytes([0]))
seek_replacement_button = button2_tag(
    128, button2_state_record[:-1],
    [(0x0004, seek_replacement_actions), (0x0040, bytes([0]))])
seek_replacement_shapes = (tag(32, square()) +
                           tag(32, square(red=220, green=40, blue=40, shape_id=2)))
seek_replacement_movie = (seek_replacement_shapes + seek_replacement_child_sprite +
                          seek_replacement_old_sprite + seek_replacement_container +
                          seek_replacement_button +
                          tag(26, bytes([0x26]) + u16(1) + u16(99) + matrix(0, 0) + b'box\0') +
                          tag(26, bytes([6]) + u16(2) + u16(128) + matrix(2000, 2000)) +
                          tag(1))
(out/'avm1-button-seek-move-replacement-entry-demo.swf').write_bytes(
    swf(movie(seek_replacement_movie, frames=1)))
# One button action can seek a child and then its parent root. The reference queues both
# destination frames' DoActions on the SAME action queue, in call order: the child's entry
# (copy _root.x to _root.y) must run before the root's entry (_root.x = 2), leaving y=0.
# Draining all deferred root scripts before all deferred child entries leaves y=2 and
# mirrors leo56's exit click, where the root's frame-112 Leo animation ran before the
# child `bl` frame-1 stops and moved Leo back to the front of the room.
def order_property_set(target, index, value_actions):
    return (avm1_long_action(0x96, b'\0' + target.encode('ascii') + b'\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', index)) +
            value_actions + bytes([0x23]))

def order_number(value):
    return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))

order_child_frame_two = (
    order_property_set('_root', 1,
                       avm1_long_action(0x96, b'\0_root\0') + order_number(1) + bytes([0x22])) +
    bytes([0x07, 0]))
order_child_sprite = tag(
    39, u16(98) + u16(2) + doAction(bytes([0x07, 0])) + tag(1) +
    doAction(order_child_frame_two) + tag(1) + tag(0))
order_root_actions = (
    order_property_set('_root', 0, order_number(0)) + bytes([0x07, 0]))
order_root_frame_two = (
    order_property_set('_root', 0, order_number(2)) + bytes([0x07, 0]))
order_button_actions = (
    avm1_long_action(0x8b, b'child\0') + avm1_long_action(0x81, u16(1)) +
    avm1_long_action(0x8b, b'\0') + avm1_long_action(0x81, u16(1)) +
    bytes([0x06, 0]))
order_button = button2_tag(
    124, button2_state_record[:-1], [(0x0004, order_button_actions), (0x0040, bytes([0]))])
order_shapes = tag(32, square())
order_movie = (order_shapes + order_child_sprite + order_button +
               tag(26, bytes([38]) + u16(0) + u16(98) + matrix(0, 0) + b'child\0') +
               tag(26, bytes([6]) + u16(1) + u16(124) + matrix(0, 0)) +
               doAction(order_root_actions) + tag(1) +
               doAction(order_root_frame_two) + tag(1))
(out/'avm1-button-child-root-entry-order-demo.swf').write_bytes(
    swf(movie(order_movie, frames=2)))
# A button placed INSIDE a sprite can seek its own containing timeline. The reference's
# MovieClip::goto_frame only moves the playhead and queues the destination DoAction on the
# player action queue, so the button action's later `_root.y = 1` runs BEFORE the frame-2
# script's `_root.y = 2` (final y=2). Running the self-goto inline answered y=1 and made
# leo56's exit click play the room's frame-112 Leo animation before `bl`'s frame-1 stops.
selfgoto_h_frame_two = (
    order_property_set('_root', 1, order_number(2)) + bytes([0x07, 0]))
selfgoto_button_actions = (
    avm1_long_action(0x81, u16(1)) +
    order_property_set('_root', 1, order_number(1)) + bytes([0x06, 0]))
selfgoto_h_sprite = tag(
    39, u16(125) + u16(2) +
    tag(26, bytes([0x06]) + u16(1) + u16(126) + matrix(0, 0)) +
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(selfgoto_h_frame_two) + tag(1) + tag(0))
selfgoto_button = button2_tag(
    126, button2_state_record[:-1], [(0x0004, selfgoto_button_actions), (0x0040, bytes([0]))])
selfgoto_movie = (order_shapes + selfgoto_h_sprite + selfgoto_button +
                  tag(26, bytes([0x26]) + u16(1) + u16(125) + matrix(0, 0) + b'h\0') +
                  doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-button-self-goto-entry-defer-demo.swf').write_bytes(
    swf(movie(selfgoto_movie, frames=1)))
# A root frame script can goto a frame that newly places a child with its own
# frame-1 DoAction. The reference builds the destination display list first, but
# leaves every frame script discovered there on the player's action queue, so the
# root script's Play (and its trailing x=3 write) runs before BOTH entries. The
# root destination entry then runs before the child's frame-1 entry. NSR used to
# run the child's Stop inline inside the goto, leaving x=312/y=2 instead of
# x=321/y=1 and showing leo56's generator-room puzzle at the hub.
def root_property(index):
    return (avm1_long_action(0x96, b'\0/\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', index)) + bytes([0x22]))

def append_root_x(digit):
    return order_property_set('/', 0,
                              order_number(10) + root_property(0) +
                              bytes([0x0c]) + order_number(digit) + bytes([0x0a]))

# A MovieClip used by a Button2 Up state is an AVM1 clip, not a one-shot visual
# child. Ruffle adds it to the global clip execution list when the button state is
# instantiated, so its later frame actions continue to run while the button stays Up.
# Appending 1, 2, 3 on the three child frames pins the initial entry and two later
# player passes (x=123). The property opcodes used here were introduced in SWF 4.
button_state_nested_frame_script = tag(
    39, u16(609) + u16(1) +
    doAction(order_property_set('/', 1, order_number(7))) + tag(1) + tag(0))
button_state_timeline_child = tag(
    39, u16(605) + u16(3) +
    tag(26, bytes([0x06]) + u16(1) + u16(609) + matrix(0, 0)) +
    doAction(append_root_x(1)) + tag(1) +
    doAction(append_root_x(2)) + tag(1) +
    doAction(append_root_x(3)) + tag(1) + tag(0))
button_state_timeline_record = (
    bytes([0x01]) + u16(605) + u16(1) + matrix(0, 0) + bytes([0, 0]))
button_state_timeline_movie = (
    order_shapes + button_state_nested_frame_script + button_state_timeline_child +
    button2_tag(606, button_state_timeline_record[:-1], []) +
    tag(26, bytes([0x06]) + u16(1) + u16(606) + matrix(0, 0)) +
    tag(1) * 3)
(out/'avm1-button-state-child-frame-script-demo.swf').write_bytes(
    swf(movie(button_state_timeline_movie, frames=3), version=4))

# A state-child MovieClip's Stop action must park its own playhead. The
# button remains Up, but later player passes must not run the child's frame 2/3
# actions or append more digits to the root value.
button_state_stopped_child = tag(
    39, u16(607) + u16(3) +
    doAction(append_root_x(1) + bytes([0x07])) + tag(1) +
    doAction(append_root_x(2)) + tag(1) +
    doAction(append_root_x(3)) + tag(1) + tag(0))
button_state_stopped_record = (
    bytes([0x01]) + u16(607) + u16(1) + matrix(0, 0) + bytes([0, 0]))
button_state_stopped_movie = (
    order_shapes + button_state_stopped_child +
    button2_tag(608, button_state_stopped_record[:-1], []) +
    tag(26, bytes([0x06]) + u16(1) + u16(608) + matrix(0, 0)) +
    tag(1) * 3)
(out/'avm1-button-state-child-stop-demo.swf').write_bytes(
    swf(movie(button_state_stopped_movie, frames=3), version=4))

def append_named_root_value(name, digit):
    variable = avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')
    return (variable + order_number(10) + variable +
            bytes([0x1c, 0x0c]) + order_number(digit) + bytes([0x0a, 0x1d]))

# Button condition actions from one input transition share the player action queue.
# The first handler seeks the root, the second handler resumes it, and the destination
# frame stops it. The reference finishes both button handlers before draining the
# destination frame action, leaving x=123 and the root stopped. Draining the queued
# frame action after each handler leaves x=132 and resumes the root (Bomberman's Exit
# button has this shape of competing navigation/playback actions).
button_action_queue_shape = tag(32, square(shape_id=400))
button_action_queue_record = (
    bytes([0x0f]) + u16(400) + u16(1) + matrix(0, 0) + bytes([0]))
button_action_queue_button = button2_tag(
    401, button_action_queue_record,
    [(0x0004, avm1_long_action(0x81, u16(1)) + append_named_root_value('x', 1)),
     (0x0004, append_named_root_value('x', 2) + bytes([0x06]))])
button_action_queue_movie = (
    button_action_queue_shape + button_action_queue_button +
    tag(26, bytes([0x26]) + u16(1) + u16(401) + matrix(0, 0) + b'exit\0') +
    doAction(avm1_long_action(0x96, b'\0x\0') + order_number(0) +
             bytes([0x1d, 0x07])) + tag(1) +
    doAction(append_named_root_value('x', 3) + bytes([0x07])) + tag(1))
(out/'avm1-button-action-queue-frame-order-demo.swf').write_bytes(
    swf(movie(button_action_queue_movie, frames=2), version=3))

frame_goto_child_frame_one = (
    append_root_x(1) + order_property_set('_root', 1, order_number(1)) + bytes([0x07, 0]))
frame_goto_child_sprite = tag(
    39, u16(170) + u16(2) + doAction(frame_goto_child_frame_one) + tag(1) + tag(1) + tag(0))
frame_goto_root_entry = (
    append_root_x(2) + order_property_set('_root', 1, order_number(2)) + bytes([0x07, 0]))
frame_goto_root_script = (
    order_property_set('_root', 1, order_number(0)) +
    order_property_set('_root', 0, order_number(0)) +
    avm1_long_action(0x81, u16(1)) + bytes([0x06]) +
    order_property_set('_root', 0, order_number(3)) + bytes([0]))
frame_goto_movie = (order_shapes + frame_goto_child_sprite +
                    doAction(frame_goto_root_script) + tag(1) +
                    tag(26, bytes([38]) + u16(0) + u16(170) + matrix(0, 0) + b'c\0') +
                    doAction(frame_goto_root_entry) + tag(1))
(out/'avm1-frame-goto-child-entry-order-demo.swf').write_bytes(
    swf(movie(frame_goto_movie, frames=2)))
# Nested subtree variant of root NextFrame: the nested child enters while the new
# parent sprite is being refreshed, and can drain the queued root destination action.
nextframe_nested_leaf = tag(
    39, u16(602) + u16(1) + doAction(bytes([0x07, 0])) + tag(1) + tag(0))
nextframe_nested_parent = tag(
    39, u16(601) + u16(1) +
    tag(26, bytes([0x26]) + u16(0) + u16(602) + matrix(0, 0) + b'inner\0') +
    tag(1) + tag(0))
nextframe_nested_button = button2_tag(
    603, button2_state_record[:-1], [(0x0004, bytes([0x04, 0])), (0x0040, bytes([0]))])
nextframe_nested_movie = (
    order_shapes + nextframe_nested_leaf + nextframe_nested_parent + nextframe_nested_button +
    tag(26, bytes([0x26]) + u16(1) + u16(603) + matrix(0, 0) + b'go\0') +
    doAction(bytes([0x07, 0])) + tag(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(601) + matrix(0, 0) + b'fresh\0') +
    doAction(bytes([0x06, 0])) + tag(1) +
    doAction(order_property_set('_root', 0, order_number(1)) +
             order_property_set('_root', 1, order_number(1)) + bytes([0x07, 0])) +
    tag(1))
(out/'avm1-nextframe-nested-destination-play-demo.swf').write_bytes(
    swf(movie(nextframe_nested_movie, frames=3)))
# A root navigation reaches several siblings long after their placement frame.
# Their frame-1 scripts append digits so execution order is directly observable.
multi_entry_children = b''.join(
    tag(39, u16(219 + digit) + u16(1) +
        doAction(append_root_x(digit) + bytes([0x07, 0])) +
        tag(1) + tag(0))
    for digit in range(1, 8))
multi_entry_root_start = (
    order_property_set('_root', 0, order_number(0)) +
    avm1_long_action(0x81, u16(31)) + bytes([0x06, 0]))
multi_entry_root_places = b''.join(
    tag(26, bytes([38]) + u16(3 + (digit - 1) * 2) + u16(219 + digit) + matrix(0, 0) +
        ('c%d' % digit).encode('ascii') + b'\0')
    for digit in range(1, 8))
multi_entry_movie = (
    order_shapes + multi_entry_children + doAction(multi_entry_root_start) +
    tag(1) + tag(1) + tag(1) + tag(1) + multi_entry_root_places + tag(1) +
    b''.join(tag(1) for _ in range(27)))
(out/'avm1-root-delayed-sibling-entry-order-demo.swf').write_bytes(
    swf(movie(multi_entry_movie, frames=32)))
# A clip's destination frame can place a fresh child whose OWN frame-1 placement
# places a nested grandchild. The reference queues the seeked clip's destination
# DoAction before both fresh entries, and a nested placement's birth is local to
# its placing sprite, not to the seeked clip: comparing that local birth with the
# destination frame ran the grandchild's Stop first. Each frame entry appends one
# decimal digit to _root.x, pinning the generic order as m=1, c=2, g=3 (x=123).
nested_entry_grandchild_sprite = tag(
    39, u16(216) + u16(1) +
    doAction(append_root_x(3) + bytes([0x07, 0])) + tag(1) + tag(0))
nested_entry_child_sprite = tag(
    39, u16(217) + u16(1) +
    doAction(append_root_x(2) + bytes([0x07, 0])) +
    tag(26, bytes([0x26]) + u16(1) + u16(216) + matrix(0, 0) + b'g\0') +
    tag(1) + tag(0))
nested_entry_m_sprite = tag(
    39, u16(218) + u16(2) + doAction(bytes([0x07, 0])) + tag(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(217) + matrix(0, 0) + b'c\0') +
    doAction(append_root_x(1) + bytes([0x07, 0])) + tag(1) + tag(0))
nested_entry_p_sprite = tag(
    39, u16(219) + u16(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(218) + matrix(0, 0) + b'm\0') +
    doAction(bytes([0x07, 0])) + tag(1) + tag(0))
nested_entry_root_script = (
    order_property_set('_root', 0, order_number(0)) +
    avm1_long_action(0x8b, b'p/m\0') + avm1_long_action(0x81, u16(1)) +
    bytes([0x06, 0x07, 0]))
nested_entry_movie = (
    order_shapes + nested_entry_grandchild_sprite + nested_entry_child_sprite +
    nested_entry_m_sprite + nested_entry_p_sprite +
    tag(26, bytes([0x26]) + u16(0) + u16(219) + matrix(0, 0) + b'p\0') +
    doAction(nested_entry_root_script) + tag(1))
(out/'avm1-nested-placement-entry-order-demo.swf').write_bytes(
    swf(movie(nested_entry_movie, frames=1)))
# Repeated gotos BETWEEN authored frames with identical placements still run each
# destination frame's DoAction, but must not re-instantiate the unchanged child:
# the child's frame-1 Stop increments `_root.y` exactly once. Encoding each visited
# parent frame as the next decimal digit keeps the destination entries observable.
def bind_equiv_add_root(index, amount):
    return order_property_set('_root', index,
                              root_property(index) + order_number(amount) + bytes([0x0a]))

bind_equiv_child_sprite = tag(
    39, u16(191) + u16(2) +
    doAction(bind_equiv_add_root(1, 1) + bytes([0x07, 0])) + tag(1) +
    doAction(bind_equiv_add_root(1, 1000) + bytes([0])) + tag(1) + tag(0))
bind_equiv_guard = avm1_long_action(0x96, b'\0_root.guard\0')
bind_equiv_guard_set = bind_equiv_guard + order_number(1) + bytes([0x1d])
bind_equiv_goto_three = avm1_long_action(0x81, u16(2))
bind_equiv_skip_to_stop = len(bind_equiv_guard_set) + len(bind_equiv_goto_three) + 1
bind_equiv_parent_sprite = tag(
    39, u16(190) + u16(3) +
    tag(26, bytes([38]) + u16(1) + u16(191) + matrix(0, 0) + b'd\0') +
    doAction(append_root_x(1) + avm1_long_action(0x81, u16(1)) + bytes([0])) + tag(1) +
    doAction(append_root_x(2) + bind_equiv_guard + bytes([0x1c]) +
        avm1_long_action(0x9d, struct.pack('<h', bind_equiv_skip_to_stop)) +
        bind_equiv_guard_set + bind_equiv_goto_three + bytes([0, 0x07, 0])) + tag(1) +
    doAction(append_root_x(3) + avm1_long_action(0x81, u16(1)) + bytes([0])) + tag(1) +
    tag(0))
bind_equiv_movie = (order_shapes + bind_equiv_child_sprite + bind_equiv_parent_sprite +
                    tag(26, bytes([38]) + u16(0) + u16(190) + matrix(0, 0) + b'p\0') +
                    tag(1))
(out/'avm1-equivalent-frame-goto-demo.swf').write_bytes(
    swf(movie(bind_equiv_movie, frames=1)))
# A non-root clip's regular frame can place a child and seek two existing clips in
# one DoAction. The reference binds the new child first, queues its frame-1 entry,
# then queues the NextFrame destination and the GotoFrame destination in authored
# order. All three run only after the seeking DoAction's Stop. NSR used to run the
# new child inline after the script and treated NextFrame as a bare currentFrame
# write, producing 231/312 instead of 123 (leo56's `a.zlinks` / z1 / a.a cycle).
queue_order_a_script = (
    avm1_long_action(0x8b, b'../p\0') + bytes([0x04]) +
    avm1_long_action(0x8b, b'c\0') + avm1_long_action(0x81, u16(1)) +
    avm1_long_action(0x8b, b'\0') + bytes([0x07, 0]))
queue_order_n_sprite = tag(
    39, u16(173) + u16(1) +
    doAction(append_root_x(1) + bytes([0x07, 0])) + tag(1) + tag(0))
queue_order_c_sprite = tag(
    39, u16(172) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(append_root_x(3) + bytes([0x07, 0])) + tag(1) + tag(0))
queue_order_p_sprite = tag(
    39, u16(171) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(append_root_x(2) + bytes([0x07, 0])) + tag(1) + tag(0))
queue_order_a_sprite = tag(
    39, u16(170) + u16(2) +
    tag(26, bytes([38]) + u16(0) + u16(172) + matrix(0, 0) + b'c\0') + tag(1) +
    tag(26, bytes([38]) + u16(1) + u16(173) + matrix(0, 0) + b'n\0') +
    doAction(queue_order_a_script) + tag(1) + tag(0))
queue_order_movie = (
    order_shapes + queue_order_n_sprite + queue_order_c_sprite +
    queue_order_p_sprite + queue_order_a_sprite +
    tag(26, bytes([38]) + u16(0) + u16(170) + matrix(0, 0) + b'a\0') +
    tag(26, bytes([38]) + u16(1) + u16(171) + matrix(0, 0) + b'p\0') +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-frame-script-queue-order-demo.swf').write_bytes(
    swf(movie(queue_order_movie, frames=1)))
# Two DoAction tags on ONE frame are two entries on the same player action queue. The
# first tag seeks its own clip to a frame whose entry appends 9; the second seeks a
# sibling whose entry appends 8, and appends 3 in the tag itself. The reference runs
# both tags before either queued entry, leaving x=398. Draining the queue after the
# first tag leaves x=938 -- leo56's sprite 408 frame 775 self-goto ran its frame-608
# entry ahead of the still-queued `a.a` frame-40 goto from the next DoAction tag.
sibling_child_frame_two = append_root_x(8) + bytes([0x07, 0])
sibling_child_sprite = tag(
    39, u16(174) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(sibling_child_frame_two) + tag(1) + tag(0))
sibling_parent_frames = (
    tag(1) +
    doAction(avm1_long_action(0x81, u16(2)) + bytes([0])) +
    doAction(avm1_long_action(0x8b, b'../c\0') + avm1_long_action(0x81, u16(1)) +
          append_root_x(3) + bytes([0x07, 0])) +
    tag(1) +
    doAction(append_root_x(9) + bytes([0x07, 0])) + tag(1) + tag(0))
sibling_parent_sprite = tag(39, u16(175) + u16(3) + sibling_parent_frames)
sibling_movie = (
    order_shapes + sibling_child_sprite + sibling_parent_sprite +
    tag(26, bytes([38]) + u16(0) + u16(175) + matrix(0, 0) + b'a\0') +
    tag(26, bytes([38]) + u16(1) + u16(174) + matrix(0, 0) + b'c\0') +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-sibling-doaction-goto-order-demo.swf').write_bytes(
    swf(movie(sibling_movie, frames=1)))
# The root-timeline variant pins the same rule for AvmSession::runFrameScript: its two
# sibling DoAction tags must finish before the queued root and child entries drain.
root_sibling_child_sprite = tag(
    39, u16(176) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(append_root_x(8) + bytes([0x07, 0])) + tag(1) + tag(0))
root_sibling_movie = (
    order_shapes + root_sibling_child_sprite +
    tag(26, bytes([38]) + u16(1) + u16(176) + matrix(0, 0) + b'c\0') +
    tag(1) +
    doAction(avm1_long_action(0x81, u16(2)) + bytes([0])) +
    doAction(avm1_long_action(0x8b, b'c\0') + avm1_long_action(0x81, u16(1)) +
          append_root_x(3) + bytes([0x07, 0])) +
    tag(1) +
    doAction(append_root_x(9) + bytes([0x07, 0])) + tag(1))
(out/'avm1-root-sibling-doaction-goto-order-demo.swf').write_bytes(
    swf(movie(root_sibling_movie, frames=3)))
# A child goto builds the destination display list before it queues that frame's DoAction.
# Children FIRST placed on an intermediate frame enter before the destination's DoAction;
# children first placed ON the destination frame enter after it. Seeking `a` from frame 1
# to 3 must therefore leave x=123 (1, 12, 123), not 213 (parent, then both children)
# (leo56's `a.beamme`, frame-61 script, `a.zlinks`).
goto_entry_order_p_sprite = tag(
    39, u16(177) + u16(1) +
    doAction(append_root_x(1) + bytes([0x07, 0])) + tag(1) + tag(0))
goto_entry_order_n_sprite = tag(
    39, u16(178) + u16(1) +
    doAction(append_root_x(3) + bytes([0x07, 0])) + tag(1) + tag(0))
goto_entry_order_frames = (
    doAction(bytes([0x07, 0])) + tag(1) +
    tag(26, bytes([38]) + u16(0) + u16(177) + matrix(0, 0) + b'p\0') + tag(1) +
    tag(26, bytes([38]) + u16(1) + u16(178) + matrix(0, 0) + b'n\0') +
    doAction(append_root_x(2) + bytes([0x07, 0])) + tag(1) + tag(0))
goto_entry_order_a_sprite = tag(39, u16(179) + u16(3) + goto_entry_order_frames)
goto_entry_order_movie = (
    order_shapes + goto_entry_order_p_sprite + goto_entry_order_n_sprite +
    goto_entry_order_a_sprite +
    tag(26, bytes([38]) + u16(0) + u16(179) + matrix(0, 0) + b'a\0') +
    doAction(avm1_long_action(0x8b, b'a\0') + avm1_long_action(0x81, u16(2)) +
          bytes([0x07, 0])) +
    tag(1))
(out/'avm1-child-goto-destination-entry-order-demo.swf').write_bytes(
    swf(movie(goto_entry_order_movie, frames=1)))
# A child goto past its last authored frame parks the playhead on the last frame but
# does NOT enter that frame's DoAction: the reference's `run_goto` only runs a target
# frame's actions when `hit_target_frame` is true. Seeking `a` from frame 1 to frame 99
# in a two-frame sprite must leave x=13 and `a.currentFrame=2`; queueing the clamped
# frame's entry appends 2 and leaves x=132 (leo56's `ausg` frame-4 GotoFrame(0)).
clamped_goto_clip_frames = (
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(append_root_x(2) + bytes([0x07, 0])) + tag(1) + tag(0))
clamped_goto_clip = tag(39, u16(500) + u16(2) + clamped_goto_clip_frames)
clamped_goto_movie = (
    order_shapes + clamped_goto_clip +
    tag(26, bytes([38]) + u16(0) + u16(500) + matrix(0, 0) + b'a\0') +
    doAction(append_root_x(1) +
          avm1_long_action(0x8b, b'a\0') +
          avm1_long_action(0x81, u16(99)) +
          avm1_long_action(0x8b, b'\0') +
          append_root_x(3) + bytes([0x07, 0])) +
    tag(1))
(out/'avm1-child-goto-past-last-frame-demo.swf').write_bytes(
    swf(movie(clamped_goto_movie, frames=1)))
# Already-placed sibling clips run in the reference's global execution list, which is
# prepended on instantiation: the NEWER clip's frame script runs first. A container places
# `a` then `b` on its first frame and stays there while both children advance to frame 3,
# where their DoActions append 1 and 2 to _root.x. The reference answers 21; running the
# clips in instantiation order answers 12 (leo56's `a` frame-40 entry ahead of `beam`
# frame-9). The two intervening child frames keep them on the existing-sibling path,
# unlike first-frame entries that run inside the placement refresh.
sibling_entry_older_actions = append_root_x(1) + bytes([0x07, 0])
sibling_entry_newer_actions = append_root_x(2) + bytes([0x07, 0])
sibling_entry_older_sprite = tag(
    39, u16(510) + u16(3) +
    tag(1) + tag(1) + doAction(sibling_entry_older_actions) + tag(1) + tag(0))
sibling_entry_newer_sprite = tag(
    39, u16(511) + u16(3) +
    tag(1) + tag(1) + doAction(sibling_entry_newer_actions) + tag(1) + tag(0))
sibling_entry_container_sprite = tag(
    39, u16(512) + u16(3) +
    tag(26, bytes([38]) + u16(0) + u16(510) + matrix(0, 0) + b'a\0') +
    tag(26, bytes([38]) + u16(1) + u16(511) + matrix(0, 0) + b'b\0') +
    tag(1) + tag(1) + tag(1) + tag(0))
sibling_entry_movie = (
    order_shapes + sibling_entry_older_sprite + sibling_entry_newer_sprite +
    sibling_entry_container_sprite +
    tag(26, bytes([38]) + u16(0) + u16(512) + matrix(0, 0) + b'p\0') +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-existing-sibling-frame-script-order-demo.swf').write_bytes(
    swf(movie(sibling_entry_movie, frames=1)))
# A child first placed on an OLD authored frame can start its playhead much later in
# the Player's clock (the container is stopped/seeked until then). Its first-frame entry
# belongs beside the placing clip in the global execution list: the container's own frame
# action (queued by the earlier DoAction tag) runs first, then the child's entry. Grouping
# by the child's old placement birth puts the child ahead and gives x=12 instead of 21
# (leo56's `a` frame-61 entry before `a.zlinks` frame 1).
fresh_playhead_z_actions = append_root_x(1) + bytes([0x07, 0])
fresh_playhead_z_sprite = tag(
    39, u16(521) + u16(1) + doAction(fresh_playhead_z_actions) + tag(1) + tag(0))
fresh_playhead_a_frames = (
    tag(1) + tag(1) +
    doAction(append_root_x(2) + bytes([0x07, 0])) +
    tag(26, bytes([38]) + u16(0) + u16(521) + matrix(0, 0) + b'z\0') + tag(1) + tag(0))
fresh_playhead_a_sprite = tag(39, u16(520) + u16(3) + fresh_playhead_a_frames)
fresh_playhead_movie = (
    order_shapes + fresh_playhead_z_sprite + fresh_playhead_a_sprite +
    tag(26, bytes([38]) + u16(0) + u16(520) + matrix(0, 0) + b'a\0') +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-fresh-playhead-entry-order-demo.swf').write_bytes(
    swf(movie(fresh_playhead_movie, frames=1)))
# A fresh clip's own DoAction runs BEFORE the first-frame entries of the children it
# places later in the same tag scan. The reference instantiates children inline while
# walking the parent's frame tags, so a parent append of 1 followed by a child append
# of 2 answers x=12; binding the whole display list first answers x=21 (leo56's load
# trace left the container's StopSounds after sixteen child Stop entries).
initial_entry_parent_actions = append_root_x(1) + bytes([0x07, 0])
initial_entry_child_sprite = tag(
    39, u16(531) + u16(1) +
    doAction(append_root_x(2) + bytes([0x07, 0])) + tag(1) + tag(0))
initial_entry_parent_sprite = tag(
    39, u16(530) + u16(1) +
    doAction(initial_entry_parent_actions) +
    tag(26, bytes([38]) + u16(0) + u16(531) + matrix(0, 0) + b'k\0') +
    tag(1) + tag(0))
initial_entry_movie = (
    order_shapes + initial_entry_child_sprite + initial_entry_parent_sprite +
    tag(26, bytes([38]) + u16(0) + u16(530) + matrix(0, 0) + b'p\0') +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-initial-frame-entry-order-demo.swf').write_bytes(
    swf(movie(initial_entry_movie, frames=1)))
# Root DoAction and a later PlaceObject share a frame. Ruffle queues the root
# action first, then the placed clip's frame-1 entry, preserving tag order.
ordered_place_child_sprite = tag(
    39, u16(532) + u16(1) +
    doAction(append_root_x(2) + bytes([0x07, 0])) + tag(1) + tag(0))
ordered_place_root_tags = (
    order_shapes + ordered_place_child_sprite + tag(1) +
    doAction(append_root_x(1)) +
    tag(26, bytes([38]) + u16(0) + u16(532) + matrix(0, 0) + b'late\0') +
    tag(1))
(out/'avm1-root-action-before-placement-demo.swf').write_bytes(
    swf(movie(ordered_place_root_tags, frames=2)))
ordered_action_root_tags = (
    order_shapes + ordered_place_child_sprite + tag(1) +
    tag(26, bytes([38]) + u16(0) + u16(532) + matrix(0, 0) + b'late\0') +
    doAction(append_root_x(1)) + tag(1))
(out/'avm1-placement-before-root-action-demo.swf').write_bytes(
    swf(movie(ordered_action_root_tags, frames=2)))
# A fresh root placement creates a nested child while an older sibling enters
# frame 2 on the next tick. The root variable records their entry order.
def append_root_order_digit(digit):
    return (avm1_long_action(0x8b, b'/\0') +
            avm1_push_string('order') + avm1_push_s32(10) +
            avm1_push_string('order') + bytes([0x1c, 0x0c]) +
            avm1_push_s32(digit) + bytes([0x0a, 0x1d]) +
            avm1_long_action(0x8b, b'\0'))
goto_nested_order_child = tag(
    39, u16(525) + u16(1) +
    doAction(append_root_order_digit(1) + bytes([0x07, 0])) + tag(1) + tag(0))
goto_nested_order_old = tag(
    39, u16(526) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) + tag(1) + tag(0))
goto_nested_order_parent = tag(
    39, u16(527) + u16(1) +
    tag(26, bytes([38]) + u16(0) + u16(525) + matrix(0, 0) + b'c\0') +
    tag(1) + tag(0))
goto_nested_order_movie = (
    order_shapes + goto_nested_order_child + goto_nested_order_old +
    goto_nested_order_parent +
    tag(26, bytes([38]) + u16(0) + u16(526) + matrix(0, 0) + b'old\0') +
    tag(1) +
    doAction(avm1_push_string('order') + avm1_push_s32(0) + bytes([0x1d]) +
             avm1_long_action(0x8b, b'/old\0') +
             avm1_long_action(0x81, u16(1)) + bytes([0x06]) +
             avm1_long_action(0x8b, b'\0')) +
    tag(26, bytes([38]) + u16(1) + u16(527) + matrix(0, 0) + b'p\0') + tag(1) +
    tag(1))
(out/'avm1-root-fresh-nested-entry-order-demo.swf').write_bytes(
    swf(movie(goto_nested_order_movie, frames=3)))
# The player places a leaf before its own DoAction, which Ruffle queues after
# the leaf's frame-1 entry; the direct sibling's later frame-1 entry runs last.
nested_player_order_leaf = tag(
    39, u16(560) + u16(1) +
    doAction(append_root_order_digit(1) + bytes([0x07, 0])) + tag(1) + tag(0))
nested_player_order_player = tag(
    39, u16(561) + u16(2) +
    tag(1) +
    tag(26, bytes([38]) + u16(1) + u16(560) + matrix(0, 0) + b'degrad\0') +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) + tag(1) + tag(0))
nested_player_order_sibling = tag(
    39, u16(562) + u16(1) +
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) + tag(1) + tag(0))
nested_player_order_parent = tag(
    39, u16(563) + u16(2) +
    tag(26, bytes([38]) + u16(1) + u16(561) + matrix(0, 0) + b'player\0') +
    tag(1) +
    tag(26, bytes([38]) + u16(2) + u16(562) + matrix(0, 0) + b'neso\0') +
    tag(1) + tag(0))
nested_player_order_root = (
    order_shapes + nested_player_order_leaf + nested_player_order_player +
    nested_player_order_sibling + nested_player_order_parent +
    doAction(avm1_long_action(0x8b, b'/\0') +
             avm1_push_string('order') + avm1_push_s32(0) + bytes([0x1d]) +
             avm1_long_action(0x8b, b'\0')) +
    tag(26, bytes([38]) + u16(1) + u16(563) + matrix(0, 0) + b'container\0') +
    tag(1) + tag(1))
(out/'avm1-nested-player-sibling-pass-order-demo.swf').write_bytes(
    swf(movie(nested_player_order_root, frames=2), version=4))
# The first_div queue shape: a root goto enters x0y0's frame 10, whose action
# seeks a fresh nested move child while rotat/move/neso frame-1 entries are
# pending. Ruffle drains those placements in depth-first order and leaves the
# goto destination after them and keeps the destination's child tag order;
# the marker is 412356 rather than FIFO's 421365.
first_div_entry_move = tag(
    39, u16(530) + u16(2) +
    doAction(append_root_order_digit(1) + bytes([0x07, 0])) + tag(1) +
    tag(43, b'two\0') +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) +
    tag(26, bytes([38]) + u16(9) + u16(534) + matrix(0, 0) + b'late\0') +
    tag(26, bytes([38]) + u16(3) + u16(535) + matrix(0, 0) + b'early\0') +
    tag(1) + tag(0))
first_div_entry_neso = tag(
    39, u16(531) + u16(1) +
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) + tag(1) + tag(0))
first_div_entry_late = tag(
    39, u16(534) + u16(1) +
    doAction(append_root_order_digit(5)) + tag(1) + tag(0))
first_div_entry_early = tag(
    39, u16(535) + u16(1) +
    doAction(append_root_order_digit(6)) + tag(1) + tag(0))
first_div_entry_rotat = tag(
    39, u16(533) + u16(1) +
    doAction(append_root_order_digit(4) + bytes([0x07, 0])) +
    tag(26, bytes([38]) + u16(1) + u16(530) + matrix(0, 0) + b'move\0') +
    tag(1) + tag(0))
first_div_entry_x0y0_action = (
    avm1_long_action(0x8b, b'rotat/move\0') +
    avm1_long_action(0x8c, b'two\0') +
    avm1_long_action(0x8b, b'\0'))
first_div_entry_x0y0 = tag(
    39, u16(532) + u16(10) +
    tag(1) * 9 + tag(43, b'go\0') +
    doAction(first_div_entry_x0y0_action) +
    tag(26, bytes([38]) + u16(1) + u16(533) + matrix(0, 0) + b'rotat\0') +
    tag(26, bytes([38]) + u16(18) + u16(531) + matrix(0, 0) + b'neso\0') +
    tag(1) + tag(0))
first_div_entry_root_action = (
    avm1_long_action(0x8b, b'/\0') +
    avm1_push_string('order') + avm1_push_s32(0) + bytes([0x1d]) +
    avm1_long_action(0x8b, b'\0') +
    avm1_long_action(0x8b, b'x0y0\0') +
    avm1_long_action(0x8c, b'go\0') +
    avm1_long_action(0x8b, b'/\0') + bytes([0x07]))
first_div_entry_root = (
    first_div_entry_move + first_div_entry_neso + first_div_entry_late +
    first_div_entry_early + first_div_entry_rotat +
    first_div_entry_x0y0 +
    tag(26, bytes([38]) + u16(1) + u16(532) + matrix(0, 0) + b'x0y0\0') +
    doAction(first_div_entry_root_action) + tag(1))
(out/'avm1-first-div-entry-order-demo.swf').write_bytes(
    swf(movie(first_div_entry_root, frames=1), version=4))
# The outer sprite places rotat early; its stopped move keeps the deep frame-2
# subtree cached while neso arrives. A timeline Goto then binds that preassigned
# subtree after neso, so the new child must take its bind-time live-list slot.
goto_preassigned_leaf = tag(
    39, u16(62000) + u16(2) +
    tag(1) +
    doAction(append_root_order_digit(1) + bytes([0x07, 0])) +
    tag(1) + tag(0))
goto_preassigned_marche = tag(
    39, u16(62001) + u16(1) +
    tag(26, bytes([38]) + u16(1) + u16(62000) + matrix(0, 0) + b'degrad\0') +
    tag(1) + tag(0))
goto_preassigned_perso = tag(
    39, u16(62002) + u16(1) +
    tag(26, bytes([38]) + u16(1) + u16(62001) + matrix(0, 0) + b'marche\0') +
    tag(1) + tag(0))
goto_preassigned_move = tag(
    39, u16(62003) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    tag(43, b'two\0') +
    tag(26, bytes([38]) + u16(1) + u16(62002) + matrix(0, 0) + b'perso\0') +
    doAction(bytes([0x07, 0])) +
    tag(1) + tag(0))
goto_preassigned_rotat = tag(
    39, u16(62004) + u16(1) +
    tag(26, bytes([38]) + u16(1) + u16(62003) + matrix(0, 0) + b'move\0') +
    tag(1) + tag(0))
goto_preassigned_neso = tag(
    39, u16(62005) + u16(2) +
    tag(1) +
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) +
    tag(1) + tag(0))
goto_preassigned_parent = tag(
    39, u16(62006) + u16(9) +
    tag(26, bytes([38]) + u16(1) + u16(62004) + matrix(0, 0) + b'rotat\0') +
    tag(1) + tag(1) * 7 +
    tag(26, bytes([38]) + u16(18) + u16(62005) + matrix(0, 0) + b'neso\0') +
    doAction(avm1_long_action(0x8b, b'rotat/move\0') +
             avm1_long_action(0x8c, b'two\0') +
             avm1_long_action(0x8b, b'\0') + bytes([0x07, 0])) +
    tag(1) + tag(0))
goto_preassigned_nested_root = (
    order_shapes + goto_preassigned_leaf + goto_preassigned_marche +
    goto_preassigned_perso + goto_preassigned_move + goto_preassigned_rotat +
    goto_preassigned_neso + goto_preassigned_parent +
    tag(26, bytes([38]) + u16(1) + u16(62006) + matrix(0, 0) + b'container\0') +
    doAction(avm1_long_action(0x8b, b'/\0') +
             avm1_push_string('order') + avm1_push_s32(0) + bytes([0x1d])) +
    tag(1))
(out/'avm1-goto-preassigned-nested-sibling-order-demo.swf').write_bytes(
    swf(movie(goto_preassigned_nested_root, frames=1), version=4))
# A script-authored GotoFrame can re-enter a clip while the global player pass
# still has sibling frame actions pending. The destination entry must retain
# the clip's execution-list sequence and run before an older sibling's Stop.
def goto_queue_set_root(name, value):
    return (avm1_long_action(0x8b, b'/\0') + avm1_push_string(name) +
            avm1_push_s32(value) + bytes([0x1d]) +
            avm1_long_action(0x8b, b'\0'))

goto_queue_degrad = tag(
    39, u16(540) + u16(2) +
    doAction(append_root_order_digit(1)) + tag(1) +
    doAction(goto_queue_set_root('order', 0) +
             avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) + tag(0))
goto_queue_sibling = tag(
    39, u16(541) + u16(2) + tag(1) +
    doAction(append_root_order_digit(2) + bytes([0x07])) + tag(1) + tag(0))
goto_queue_order_root = (
    order_shapes + goto_queue_degrad + goto_queue_sibling +
    doAction(goto_queue_set_root('order', 0)) +
    tag(26, bytes([38]) + u16(1) + u16(541) + matrix(0, 0) + b'sibling\0') +
    tag(26, bytes([38]) + u16(2) + u16(540) + matrix(0, 0) + b'degrad\0') +
    tag(1) + tag(1))
(out/'avm1-clip-goto-player-pass-order-demo.swf').write_bytes(
    swf(movie(goto_queue_order_root, frames=2), version=4))
# A timeline Goto can bind a fresh child while a player pass is draining. Ruffle
# keeps its first-frame action behind the already queued root action; this
# fixture pins that FIFO order and catches promoting the child by its fresh
# global clip sequence ahead of the root action.
bound_child_pass_sprite = tag(
    39, u16(542) + u16(1) +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) + tag(1) + tag(0))
bound_parent_pass_sprite = tag(
    39, u16(543) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    tag(26, bytes([38]) + u16(1) + u16(542) + matrix(0, 0) + b'boundChild\0') +
    tag(1) + tag(0))
bound_trigger_pass_actions = (
    avm1_long_action(0x8b, b'../boundParent\0') +
    avm1_long_action(0x81, u16(1)) + bytes([0x06]) +
    bytes([0x07, 0]))
bound_trigger_pass_sprite = tag(
    39, u16(544) + u16(2) + tag(1) +
    doAction(bound_trigger_pass_actions) + tag(1) + tag(0))
bound_regular_pass_sprite = tag(
    39, u16(545) + u16(2) + tag(1) +
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) + tag(1) + tag(0))
bound_child_player_pass_root = (
    order_shapes + bound_child_pass_sprite + bound_parent_pass_sprite +
    bound_trigger_pass_sprite + bound_regular_pass_sprite +
    doAction(goto_queue_set_root('order', 0)) +
    tag(26, bytes([38]) + u16(1) + u16(543) + matrix(0, 0) + b'boundParent\0') +
    tag(26, bytes([38]) + u16(2) + u16(544) + matrix(0, 0) + b'boundTrigger\0') +
    tag(26, bytes([38]) + u16(3) + u16(545) + matrix(0, 0) + b'regular\0') +
    tag(1) +
    doAction(append_root_order_digit(4) + bytes([0x07, 0])) + tag(1))
(out/'avm1-goto-bound-child-player-pass-order-demo.swf').write_bytes(
    swf(movie(bound_child_player_pass_root, frames=2), version=4))
# An older regular clip action remains pending when a newer sibling's timeline
# Goto queues a stopped destination frame. The reference drains that regular
# action before the Goto destination's Stop, preserving FIFO order.
goto_stop_destination_sprite = tag(
    39, u16(546) + u16(2) +
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) + tag(1) + tag(0))
goto_stop_regular_sprite = tag(
    39, u16(547) + u16(2) + tag(1) +
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) + tag(1) + tag(0))
goto_stop_source_actions = (
    avm1_long_action(0x8b, b'../destination\0') +
    avm1_long_action(0x81, u16(1)) + bytes([0x06, 0]))
goto_stop_source_sprite = tag(
    39, u16(548) + u16(2) + tag(1) +
    doAction(goto_stop_source_actions) + tag(1) + tag(0))
goto_stop_player_pass_root = (
    order_shapes + goto_stop_destination_sprite + goto_stop_regular_sprite +
    goto_stop_source_sprite +
    doAction(goto_queue_set_root('order', 0)) +
    tag(26, bytes([38]) + u16(1) + u16(547) + matrix(0, 0) + b'regular\0') +
    tag(26, bytes([38]) + u16(2) + u16(548) + matrix(0, 0) + b'source\0') +
    tag(26, bytes([38]) + u16(3) + u16(546) + matrix(0, 0) + b'destination\0') +
    tag(1) + tag(1))
(out/'avm1-goto-destination-stop-player-pass-order-demo.swf').write_bytes(
    swf(movie(goto_stop_player_pass_root, frames=2), version=3))
# A keyPress Goto queues a stopped destination action before the next regular
# clip pass. This control distinguishes input-time navigation from a Goto
# destination queued while the global clip list is already being traversed.
keypress_goto_regular = swf_builder.addDefineSprite(
    901, 2,
    tag(1) +
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) + tag(1) + tag(0))
keypress_goto_destination = swf_builder.addDefineSprite(
    902, 2,
    doAction(bytes([0x07, 0])) + tag(1) +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) + tag(1) + tag(0))
keypress_goto_actions = (
    avm1_long_action(0x8b, b'/destination\0') +
    avm1_long_action(0x81, u16(1)) + bytes([0x06]) +
    avm1_long_action(0x8b, b'/\0'))
keypress_goto_button = button2_tag(903, b'', [(32 << 9, keypress_goto_actions)])
keypress_goto_regular_player_pass_root = (
    keypress_goto_regular + keypress_goto_destination + keypress_goto_button +
    doAction(goto_queue_set_root('order', 0)) +
    swf_builder.addPlaceObject2(1, 901, name='regular') +
    swf_builder.addPlaceObject2(2, 902, name='destination') +
    swf_builder.addPlaceObject2(3, 903, name='space') + tag(1) + tag(1))
(out/'avm1-keypress-goto-regular-player-pass-demo.swf').write_bytes(
    swf(movie(keypress_goto_regular_player_pass_root, frames=2), version=3))
# The child Gotos its parent to a frame that removes it, then seeks its own
# queued destination Stop. Ruffle drops frame actions from the removed clip;
# keep a regular sibling action to expose any stale destination entry.
removed_goto_source = swf_builder.addDefineSprite(
    911, 5,
    doAction(avm1_long_action(0x8b, b'..\0') +
             avm1_long_action(0x8c, b'go\0') + bytes([0x06]) +
             avm1_long_action(0x8b, b'\0') +
             avm1_long_action(0x81, u16(4)) + bytes([0x06])) +
    tag(1) + tag(1) + tag(1) + tag(1) +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) + tag(1) + tag(0))
removed_goto_parent = swf_builder.addDefineSprite(
    912, 5,
    swf_builder.addPlaceObject2(1, 911, name='source') + tag(1) +
    tag(1) + tag(1) + tag(1) +
    tag(43, b'go\0') + tag(28, u16(1)) + tag(1) + tag(0))
removed_goto_regular = swf_builder.addDefineSprite(
    913, 1, doAction(append_root_order_digit(2)) + tag(1) + tag(0))
removed_goto_order_root = (
    removed_goto_source + removed_goto_parent + removed_goto_regular +
    doAction(goto_queue_set_root('order', 0)) +
    swf_builder.addPlaceObject2(1, 912, name='parent') +
    swf_builder.addPlaceObject2(2, 913, name='regular') + tag(1) + tag(1))
(out/'avm1-removed-clip-goto-stop-order-demo.swf').write_bytes(
    swf(movie(removed_goto_order_root, frames=2), version=3))
# The SWF 5 copy pins `SetTarget("..")` as a parent path even though dots are
# now path delimiters. Ruffle drops the queued entry after the parent removes it.
(out/'avm1-removed-clip-goto-stop-order-swf5-demo.swf').write_bytes(
    swf(movie(removed_goto_order_root, frames=2), version=5))
# The child is already in the global clip list when its frame-2 action and its
# parent's frame-2 Goto run together. Its existing sequence should keep the
# child entry before the parent's Goto destination Stop.
existing_pass_child = swf_builder.addDefineSprite(
    924, 2,
    tag(1) + doAction(append_root_order_digit(2) + bytes([0x07, 0])) +
    tag(1) + tag(0))
existing_pass_parent = swf_builder.addDefineSprite(
    925, 3,
    swf_builder.addPlaceObject2(1, 924, name='child') + tag(1) +
    doAction(avm1_long_action(0x81, u16(2)) + bytes([0x06])) + tag(1) +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) + tag(1) + tag(0))
existing_pass_order_root = (
    existing_pass_child + existing_pass_parent +
    doAction(goto_queue_set_root('order', 0)) +
    swf_builder.addPlaceObject2(1, 925, name='parent') + tag(1) + tag(1))
(out/'avm1-goto-existing-child-player-pass-order-demo.swf').write_bytes(
    swf(movie(existing_pass_order_root, frames=2), version=3))
# A parent's own Goto reaches frame 2, where a cached child is first placed.
# Ruffle runs the parent destination action before that child's first-frame
# action; pin this as a control against over-promoting preassigned children.
preassigned_pass_child = swf_builder.addDefineSprite(
    926, 1,
    doAction(append_root_order_digit(2) + bytes([0x07, 0])) + tag(1) + tag(0))
preassigned_pass_parent = swf_builder.addDefineSprite(
    927, 2,
    doAction(avm1_long_action(0x81, u16(1)) + bytes([0x07, 0])) + tag(1) +
    swf_builder.addPlaceObject2(1, 926, name='child') +
    doAction(append_root_order_digit(3) + bytes([0x07, 0])) + tag(1) + tag(0))
preassigned_pass_root = (
    preassigned_pass_child + preassigned_pass_parent +
    doAction(goto_queue_set_root('order', 0)) +
    swf_builder.addPlaceObject2(1, 927, name='parent') +
    tag(1) + tag(1))
(out/'avm1-goto-preassigned-child-player-pass-order-demo.swf').write_bytes(
    swf(movie(preassigned_pass_root, frames=2), version=3))
# High-level control for the title's two navigation forms: the child frame-2
# script ActionCalls its frame-1 label then Gotos frame 1; move frame 17
# GotoLabels the parent's `go`, whose script GotoLabels a sibling. This minimal
# timeline also rewinds move to its childless frame 1. Ruffle discards the
# queued child's frame-1 action after that rewind detaches the ancestor.
def firstdiv_call_child_actions(digit, seen_name, stop=False, tail_actions=b''):
    body = (append_root_order_digit(digit) +
            goto_queue_set_root(seen_name, 1) +
            tail_actions +
            (bytes([0x07]) if stop else b''))
    return (avm1_push_string('/:capture') + bytes([0x1c]) +
            avm1_push_s32(1) + bytes([0x0e]) +
            avm1_push_string('/:{}'.format(seen_name)) + bytes([0x1c]) +
            avm1_push_s32(0) + bytes([0x0e, 0x10, 0x12]) +
            avm1_long_action(0x9d, struct.pack('<h', len(body))) +
            body + bytes([0]))

firstdiv_call_child = swf_builder.addDefineSprite(
    935, 2,
    doAction(firstdiv_call_child_actions(2, 'childSeen')) + tag(1) +
    doAction(avm1_push_string('1') + avm1_long_action(0x9e, b'') +
             avm1_long_action(0x81, u16(0)) + bytes([0x06])) + tag(1) + tag(0))
firstdiv_call_marche = swf_builder.addDefineSprite(
    936, 2,
    swf_builder.addPlaceObject2(1, 935, name='degrad') + tag(1) + tag(1) + tag(0))
firstdiv_call_perso = swf_builder.addDefineSprite(
    937, 2,
    swf_builder.addPlaceObject2(1, 936, name='marche') + tag(1) + tag(1) + tag(0))
firstdiv_call_move = swf_builder.addDefineSprite(
    938, 17,
    tag(1) + swf_builder.addPlaceObject2(1, 937, name='perso') + (tag(1) * 15) +
    doAction(goto_queue_set_root('order', 0) +
             goto_queue_set_root('childSeen', 0) +
             goto_queue_set_root('parentSeen', 0) +
             goto_queue_set_root('branchSeen', 0) +
             avm1_push_string('/:capture') + avm1_push_s32(1) + bytes([0x1d]) +
             avm1_long_action(0x8b, b'/gentil\0') +
             avm1_long_action(0x8c, b'go\0') + bytes([0x06]) +
             avm1_long_action(0x8b, b'\0') +
             avm1_long_action(0x81, u16(0))) + tag(1) + tag(0))
firstdiv_call_rotat = swf_builder.addDefineSprite(
    939, 2,
    swf_builder.addPlaceObject2(1, 938, name='move') + tag(1) + tag(1) + tag(0))
firstdiv_call_x0y0 = swf_builder.addDefineSprite(
    940, 2,
    swf_builder.addPlaceObject2(1, 939, name='rotat') + tag(1) + tag(1) + tag(0))
firstdiv_call_x0y1 = swf_builder.addDefineSprite(
    942, 2,
    doAction(bytes([0x07, 0])) + tag(1) +
    tag(43, b'go\0') + doAction(firstdiv_call_child_actions(4, 'branchSeen')) +
    tag(1) + tag(0))
firstdiv_call_parent_tail = (
    avm1_long_action(0x8b, b'/gentil/x0y1\0') +
    avm1_long_action(0x8c, b'go\0') +
    avm1_long_action(0x8b, b'\0'))
firstdiv_call_parent = swf_builder.addDefineSprite(
    941, 21,
    swf_builder.addPlaceObject2(1, 940, name='x0y0') +
    swf_builder.addPlaceObject2(2, 942, name='x0y1') +
    doAction(avm1_long_action(0x81, u16(19)) + bytes([0x06])) + tag(1) +
    (tag(1) * 19) + tag(43, b'go\0') +
    doAction(firstdiv_call_child_actions(
        3, 'parentSeen', stop=True, tail_actions=firstdiv_call_parent_tail)) +
    tag(1) + tag(0))
firstdiv_call_root = (
    firstdiv_call_child + firstdiv_call_marche + firstdiv_call_perso +
    firstdiv_call_move + firstdiv_call_rotat + firstdiv_call_x0y0 + firstdiv_call_x0y1 +
    firstdiv_call_parent + swf_builder.addPlaceObject2(1, 941, name='gentil') +
    doAction(goto_queue_set_root('order', 0) + goto_queue_set_root('capture', 0) +
             goto_queue_set_root('childSeen', 0) + goto_queue_set_root('parentSeen', 0) +
             goto_queue_set_root('branchSeen', 0)) + tag(1))
(out/'avm1-goto-child-call-parent-gotolabel-order-demo.swf').write_bytes(
    swf(movie(firstdiv_call_root, frames=1), version=4))
# A parent GotoLabel binds a fresh child in its destination frame. Ruffle queues
# the destination script before the newly placed child's first-frame action.
# This is distinct from pre-existing child Goto destinations, which may precede
# their parent entry in the shared player queue.
goto_parent_fresh_child = swf_builder.addDefineSprite(
    943, 1,
    doAction(append_root_order_digit(4)) + tag(1) + tag(0))
goto_parent_fresh_parent = swf_builder.addDefineSprite(
    944, 2,
    doAction(bytes([0x07, 0])) + tag(1) +
    swf_builder.addPlaceObject2(1, 943, name='fresh') + tag(43, b'go\0') +
    doAction(append_root_order_digit(3)) + tag(1) + tag(0))
goto_parent_fresh_root = (
    goto_parent_fresh_child + goto_parent_fresh_parent +
    swf_builder.addPlaceObject2(1, 944, name='gentil') +
    doAction(goto_queue_set_root('order', 0) +
             avm1_long_action(0x8b, b'/gentil\0') +
             avm1_long_action(0x8c, b'go\0') +
             avm1_long_action(0x8b, b'/\0')) + tag(1))
(out/'avm1-goto-parent-before-fresh-child-entry-demo.swf').write_bytes(
    swf(movie(goto_parent_fresh_root, frames=1), version=4))
# A frame-17 sibling action GotoLabels a parent from a live player pass. The
# parent's destination frame appends 3 and places a fresh child whose frame-1
# entry appends 4; the destination action must stay ahead of that new entry.
goto_live_parent_child = swf_builder.addDefineSprite(
    945, 1,
    doAction(append_root_order_digit(4)) + tag(1) + tag(0))
goto_live_parent = swf_builder.addDefineSprite(
    946, 21,
    doAction(avm1_long_action(0x81, u16(19)) + bytes([0x07, 0])) + tag(1) +
    (tag(1) * 19) +
    swf_builder.addPlaceObject2(1, 945, name='fresh') + tag(43, b'go\0') +
    doAction(append_root_order_digit(3)) + tag(1) + tag(0))
goto_live_move = swf_builder.addDefineSprite(
    947, 17,
    (tag(1) * 16) +
    doAction(avm1_long_action(0x8b, b'/gentil\0') +
             avm1_long_action(0x8c, b'go\0') +
             avm1_long_action(0x8b, b'\0')) + tag(1) + tag(0))
goto_live_root = (
    goto_live_parent_child + goto_live_parent + goto_live_move +
    swf_builder.addPlaceObject2(1, 946, name='gentil') +
    swf_builder.addPlaceObject2(2, 947, name='move') +
    doAction(goto_queue_set_root('order', 0)) + tag(1))
(out/'avm1-live-gotolabel-parent-before-fresh-child-demo.swf').write_bytes(
    swf(movie(goto_live_root, frames=1), version=4))
# Mixed startup order must interleave child frame-1 entries with root DoAction
# tags, rather than running all clips before or after the root. Adobe Player 32
# traces `before`, `root`, `after`: the first child sets phase=1, the root sets
# phase=2, and the second child reads that value to seek to its own frame 2.
mixed_startup_before_actions = (
    swf_builder.addActionTrace('before') +
    avm1_push_string('/:phase') + avm1_push_s32(1) + bytes([0x1d, 0x07, 0]))
mixed_startup_after_actions = (
    swf_builder.addActionTrace('after') +
    avm1_push_string('/:phase') + bytes([0x1c]) +
    avm1_long_action(0x9f, bytes([1])) + bytes([0]))
mixed_startup_root_actions = (
    swf_builder.addActionTrace('root') +
    avm1_push_string('/:phase') + avm1_push_s32(2) + bytes([0x1d]))
mixed_startup_before_sprite = swf_builder.addDefineSprite(
    620, 1, doAction(mixed_startup_before_actions) + tag(1) + tag(0))
mixed_startup_after_sprite = swf_builder.addDefineSprite(
    621, 2, doAction(mixed_startup_after_actions) + tag(1) + tag(1) + tag(0))
mixed_startup_root = (
    mixed_startup_before_sprite + mixed_startup_after_sprite +
    swf_builder.addPlaceObject2(1, 620, name='before') +
    doAction(mixed_startup_root_actions) +
    swf_builder.addPlaceObject2(2, 621, name='after') + tag(1))
(out/'avm1-startup-mixed-tag-order-demo.swf').write_bytes(
    swf(movie(mixed_startup_root, frames=1), version=4))
# An EXISTING clip's regular frame places a fresh child whose own first frame places a
# grandchild. The reference queues the three scripts in execution-list order: the existing
# parent's DoAction first, then the newly instantiated child's frame-1 entry, then the
# grandchild's. Ranking a nested fresh clip by its own newer execution sequence runs the
# grandchild before the parent (x=312 instead of 123), the leo56 `b` frame-730 shape.
nested_entry_grandchild_actions = append_root_x(3) + bytes([0x07, 0])
nested_entry_grandchild_sprite = tag(
    39, u16(602) + u16(1) +
    doAction(nested_entry_grandchild_actions) + tag(1) + tag(0))
nested_entry_child_actions = append_root_x(2)
nested_entry_child_sprite = tag(
    39, u16(601) + u16(1) +
    doAction(nested_entry_child_actions) +
    tag(26, bytes([38]) + u16(0) + u16(602) + matrix(0, 0) + b'g\0') +
    tag(1) + tag(0))
nested_entry_parent_actions = append_root_x(1) + bytes([0x07, 0])
nested_entry_parent_sprite = tag(
    39, u16(600) + u16(2) +
    tag(1) +
    doAction(nested_entry_parent_actions) +
    tag(26, bytes([38]) + u16(0) + u16(601) + matrix(0, 0) + b'c\0') +
    tag(1) + tag(0))
nested_entry_movie = (
    order_shapes + nested_entry_grandchild_sprite + nested_entry_child_sprite +
    nested_entry_parent_sprite +
    tag(26, bytes([38]) + u16(0) + u16(600) + matrix(0, 0) + b'p\0') +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-existing-parent-fresh-nested-entry-order-demo.swf').write_bytes(
    swf(movie(nested_entry_movie, frames=1)))
# A mixed Button2 condition may include both a mouse transition and a key code.
# The key requirement applies only to key events; the release transition must
# still run on a normal mouse click.
button2_mixed_key_mouse_demo = (
    tag(32, square()) +
    button2_tag(129, button2_state_record[:-1], [(0x1a08, bytes([4, 0]))]) +
    tag(26, bytes([6]) + u16(1) + u16(129) + matrix(2000, 2000)) + tag(1) + tag(1))
(out/'button2-mixed-key-mouse-condition-demo.swf').write_bytes(
    swf(movie(button2_mixed_key_mouse_demo, 2)))
# Button2 hit geometry uses the hit-state record's own matrix before the
# display-list placement transform. Keep this distinct from the artwork's
# untransformed bounds so pointer regressions are directly observable.
button2_transformed_hit_record = (
    bytes([0x0f]) + u16(1) + u16(1) + matrix(600, 400) + bytes([0, 0]))
button2_transformed_hit_demo = (
    tag(32, square()) + button2_tag(110, button2_transformed_hit_record[:-1], []) +
    tag(26, bytes([6]) + u16(1) + u16(110) + matrix(2000, 2000)) + tag(1))
(out/'button2-hit-transform-demo.swf').write_bytes(swf(movie(button2_transformed_hit_demo, 2)))
# Every record carrying StateHitTest contributes to the clickable region. Keep
# an unresolved first hit shape ahead of a valid second hit shape to ensure
# hit testing does not stop at the first empty record.
button2_multiple_hit_records = (
    bytes([0x0f]) + u16(65) + u16(1) + matrix(0, 0) + bytes([0]) +
    bytes([0x08]) + u16(1) + u16(2) + matrix(0, 0) + bytes([0]))
button2_multiple_hit_demo = (
    tag(32, square()) + button2_tag(127, button2_multiple_hit_records, []) +
    tag(26, bytes([6]) + u16(1) + u16(127) + matrix(2000, 2000)) + tag(1))
(out/'button2-multiple-hit-records-demo.swf').write_bytes(swf(movie(button2_multiple_hit_demo, 2)))
# Button2 filter-list records retain their hit/state geometry while the
# renderer safely ignores the backend filter payload.
button2_filter_record = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) +
                         bytes([0]) + bytes([1, 0]) + bytes(23))
button2_filter_demo = (tag(32, square()) +
                       tag(34, u16(101) + bytes([0]) + u16(0) +
                           button2_filter_record + bytes([0])) +
                       tag(26, bytes([6]) + u16(1) + u16(101) + matrix(2000, 2000)) + tag(1))
(out/'button2-filter-record-demo.swf').write_bytes(swf(movie(button2_filter_demo)))
button2_filter_order_tags = tag(32, square())
# One FILTERRECORD per button, three different operand widths, each followed by the
# BlendMode byte: a record whose operands were mis-sized would slide that byte and the
# pin below would observe the wrong blend mode. The operand sizes are the ones tests/
# swf_builder.py::_validate_filter_payload requires: GlowFilter (id 2) is RGBA + BlurX +
# BlurY + strength + flags = 15, GradientGlowFilter (id 4) is a NumColors UI8 then
# NumColors*5 + 19 bytes, and ConvolutionFilter (id 5) is MatrixX/MatrixY UI8s then
# divisor + bias + 4*MatrixX*MatrixY matrix floats + default color + flags.
button2_filter_cases = [(107, bytes([2]) + bytes(15)),
                        (108, bytes([4, 1]) + bytes(24)),
                        (109, bytes([5, 2, 2]) + bytes(29))]
for button_id, filter_payload in button2_filter_cases:
    record = (bytes([0x3f]) + u16(1) + u16(1) + matrix(0, 0) +
              bytes([0]) + bytes([1]) + filter_payload + bytes([3]))
    button2_filter_order_tags += tag(34, u16(button_id) + bytes([0]) + u16(0) +
                                     record + bytes([0]))
button2_filter_order_tags += tag(1)
(out/'button2-filter-order-demo.swf').write_bytes(swf(movie(button2_filter_order_tags)))
button2_unknown_filter = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0]) +
                           bytes([1, 8]) + bytes(16))
(out/'button2-unknown-filter-demo.swf').write_bytes(
    swf(movie(tag(32, square()) +
              tag(34, u16(104) + bytes([0]) + u16(3 + len(button2_unknown_filter)) +
                  button2_unknown_filter + u16(0)) +
              tag(26, bytes([6]) + u16(1) + u16(104) + matrix(2000, 2000)) + tag(1))))
button2_filter_overflow = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0, 33]))
(out/'button2-filter-overflow-demo.swf').write_bytes(
    swf(movie(tag(32, square()) +
              tag(34, u16(105) + bytes([0]) + u16(3 + len(button2_filter_overflow)) +
                  button2_filter_overflow + u16(0)) +
              tag(26, bytes([6]) + u16(1) + u16(105) + matrix(2000, 2000)) + tag(1))))
button2_color_overflow = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0, 1, 4, 33]))
(out/'button2-color-overflow-demo.swf').write_bytes(
    swf(movie(tag(32, square()) +
              tag(34, u16(106) + bytes([0]) + u16(3 + len(button2_color_overflow)) +
                  button2_color_overflow + u16(0)) +
              tag(26, bytes([6]) + u16(1) + u16(106) + matrix(2000, 2000)) + tag(1))))
# A producer-specific truncated tail must not discard a valid preceding state.
button2_partial_tail = (tag(34, u16(102) + bytes([0]) +
                             u16(len(button2_state_record) + 2) +
                             button2_state_record + bytes([0xff])) + tag(1))
(out/'button2-partial-tail-demo.swf').write_bytes(swf(movie(button2_partial_tail)))
button2_empty = tag(34, u16(103) + bytes([0, 0, 0, 0])) + tag(1)
(out/'button2-empty-demo.swf').write_bytes(swf(movie(button2_empty)))
# Button2 rollover/rollout actions exercise hover transitions independently of
# press capture. Entering the hit area advances; leaving it goes back one frame.
button2_hover_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                      button2_tag(100, button2_state_record[:-1],
                                  [(0x0001, bytes([4, 0])),
                                   (0x0002, bytes([5, 0]))]) +
                      tag(26, bytes([6]) + u16(1) + u16(100) + matrix(2000, 2000)) +
                      tag(1) + tag(1))
(out/'button2-hover-actions-demo.swf').write_bytes(swf(movie(button2_hover_demo, 2)))
# A press navigates away from a placed button and removes it from the display list.
# A later pointer move must not send the removed instance's rollout action to its
# former parent. This matches RabbitKiller's Start button, whose rollout seeks its
# parent back to frame 1.
button2_removed_hover_nav = (
    tag(32, square()) +
    button2_tag(133, button2_state_record[:-1], [
        (0x0004, avm1_long_action(0x81, u16(1)) + bytes([0x06, 0])),
        (0x0002, avm1_long_action(0x81, u16(0)) + bytes([0x06, 0])),
    ]) +
    tag(26, bytes([0x26]) + u16(1) + u16(133) + matrix(2000, 2000) + b'nav\0') +
    doAction(bytes([0x07])) + tag(1) +
    tag(28, u16(1)) + doAction(bytes([0x07])) + tag(1)
)
(out/'button2-removed-hover-navigation-demo.swf').write_bytes(
    swf(movie(button2_removed_hover_nav, 2)))
# One action can list more than one ButtonCondAction transition. After a pointer
# hover the button is OverUp, so clicking must not replay an action that only
# lists IdleToOverUp and IdleToOverDown; the first condition has already fired.
button2_hover_or_idle_press_actions = (
    avm1_long_action(0x96, b'\0hitCount\0') +
    avm1_long_action(0x96, b'\0hitCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
    bytes([0x47, 0x1d, 0]))
button2_hover_or_idle_press = (
    tag(9, bytes([24, 34, 52])) + tag(32, square()) +
    tag(12, avm1_long_action(0x96, b'\0hitCount\0') +
        avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
        bytes([0x1d, 0])) +
    button2_tag(101, button2_state_record[:-1],
                [(0x0081, button2_hover_or_idle_press_actions)]) +
    tag(26, bytes([0x26]) + u16(1) + u16(101) + matrix(2000, 2000) +
        b'hitButton\0') + tag(1))
(out/'button2-exact-transition-match-demo.swf').write_bytes(
    swf(movie(button2_hover_or_idle_press, 1)))
# PlaceObject2 clip-action payload preservation. The payload is intentionally
# opaque here; execution is a later runtime feature.
clip_action = tag(9, bytes([24, 34, 52])) + tag(26, bytes([128]) + u16(1) + bytes([6, 0])) + tag(1)
(out/'clip-action-demo.swf').write_bytes(swf(movie(clip_action)))
clip_action_short_flags = (tag(9, bytes([24, 34, 52])) +
                           tag(26, bytes([128]) + u16(1) + u16(0) + u32(0x80) +
                               u32(0x80) + u32(1) + bytes([6]) + u32(0)) + tag(1))
(out/'clip-action-short-flags-demo.swf').write_bytes(swf(movie(clip_action_short_flags)))
clip_action_truncated_tail = (tag(9, bytes([24, 34, 52])) +
                              tag(26, bytes([128]) + u16(1) + u16(0) + u32(1) +
                                  u32(1) + u32(2) + bytes([4, 0]) +
                                  u32(2) + u32(100)) + tag(1))
(out/'clip-action-truncated-tail-demo.swf').write_bytes(swf(movie(clip_action_truncated_tail)))
text_demo = (tag(9, bytes([24, 34, 52])) + tag(11, u16(30) + b"Static Demo\0") +
             tag(26, bytes([6]) + u16(1) + u16(30) + matrix(2000, 2000)) + tag(1))
(out/'text-placeholder-demo.swf').write_bytes(swf(movie(text_demo)))
# Editable text payload with a printable NUL-terminated field value.
edit_text_demo = (tag(9, bytes([24, 34, 52])) +
                  tag(37, u16(31) + rect(0, 1000, 0, 400) + u16(0x0080) +
                      b'input\0This is a Test\0') +
                  tag(26, bytes([6]) + u16(1) + u16(31) + matrix(2000, 2000)) + tag(1))
(out/'edit-text-demo.swf').write_bytes(swf(movie(edit_text_demo)))
edit_text_variable_actions = (
    avm1_long_action(0x96, b'\0score\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 42)) +
    bytes([0x1d, 0]))
# A MovieClip instance name is exposed as `_name`, not a script variable named
# `name`. The nested EditText must stay blank until its owner defines that variable.
edit_text_instance_name_id, edit_text_instance_name_clip_id = 52, 53
edit_text_instance_name_clip = (
    tag(37, u16(edit_text_instance_name_id) + rect(0, 1000, 0, 400) + u16(0x0000) +
        b'name\0') +
    tag(39, u16(edit_text_instance_name_clip_id) + u16(1) +
        swf_builder.addPlaceObject2(1, edit_text_instance_name_id) +
        swf_builder.addShowFrame() + swf_builder.addEnd()))
edit_text_variable_demo = (tag(9, bytes([24, 34, 52])) +
                           tag(37, u16(38) + rect(0, 1000, 0, 400) + u16(0x0000) +
                               b'score\0') +
                           edit_text_instance_name_clip +
                           tag(26, bytes([6]) + u16(1) + u16(38) + matrix(2000, 2000)) +
                           swf_builder.addPlaceObject2(2, edit_text_instance_name_clip_id,
                                                       x=3000, y=2000, name='main') +
                           doAction(edit_text_variable_actions) +
                           swf_builder.addShowFrame() + tag(1))
(out/'edit-text-variable-demo.swf').write_bytes(
    swf(movie(edit_text_variable_demo), version=4))
edit_text_button_record = (bytes([0x01]) + u16(150) + u16(1) + matrix(0, 0) + bytes([0]))
edit_text_button_actions = (
    avm1_long_action(0x96, b'\0caption\0') +
    avm1_long_action(0x96, b'\0Red Wins\0') + bytes([0x1d, 0]))
checkpoint_function_body = (
    avm1_long_action(0x96, b'\0checkpointRoot\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0nativeAlias\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0checkpointNative\0') + bytes([0x4e, 0x0a, 0x3e]))
checkpoint_function_metadata = (b'stateProbe\0' + u16(0) +
                                u16(len(checkpoint_function_body)))
checkpoint_function_action = (bytes([0x9b]) + u16(len(checkpoint_function_metadata)) +
                              checkpoint_function_metadata + checkpoint_function_body)
checkpoint_function_initial_value = (
    avm1_long_action(0x96, b'\0checkpointRoot\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 5)) + bytes([0x1d]))
checkpoint_native_setup = (
    avm1_long_action(0x96, b'\0nativeAlias\0') +
    avm1_long_action(0x96, b'\0Math\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0sin\0') + bytes([0x4e, 0x1d]))
edit_text_in_button_demo = (
    tag(37, u16(150) + rect(0, 4000, 0, 800) + u16(0x0084) +
        bytes([0, 0, 0, 255]) + b'caption\0\0') +
    swf_builder.addButton(151, [edit_text_button_record], type=2) +
    swf_builder.addDefineSprite(152, 1, tag(1) + tag(0)) +
    swf_builder.addPlaceObject2(1, 151, x=2000, y=2000, name='winLabel') +
    swf_builder.addPlaceObject2(2, 151, x=4000, y=2000, name='otherLabel') +
    swf_builder.addPlaceObject2(3, 152, x=6000, y=2000, name='unloadClip') +
    doAction(edit_text_button_actions[:-1] + checkpoint_function_initial_value +
             checkpoint_native_setup +
             checkpoint_function_action + bytes([0])) + tag(1) +
    tag(28, u16(1)) +
    swf_builder.addPlaceObject2(1, 150, name='replacementLabel') + tag(1))
(out/'avm1-button-state-edittext-variable-demo.swf').write_bytes(
    swf(movie(edit_text_in_button_demo, frames=2), version=6))
# DefineEditText binding when the authored variable is absent, then when it is
# explicitly empty. The variable's StringLength is mirrored into root _x/_y so both
# the shared debug-state surface and NSR's runtime pins can observe the binding.
def edit_text_initial_length_to_property(variable_name, property_index):
    return (avm1_long_action(0x96, b'\0_root\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', property_index)) +
            avm1_long_action(0x96, b'\0' + variable_name + b'\0') +
            bytes([0x1c, 0x14, 0x23]))
edit_text_initial_actions = (
    edit_text_initial_length_to_property(b'naam', 0) + bytes([0]))
edit_text_empty_actions = (
    avm1_long_action(0x96, b'\0naam\0') +
    avm1_long_action(0x96, b'\0\0') + bytes([0x1d]) +
    edit_text_initial_length_to_property(b'naam', 1) + bytes([0]))
edit_text_initial_demo = (tag(9, bytes([24, 34, 52])) +
                          tag(37, u16(40) + rect(0, 1000, 0, 400) + u16(0x0080) +
                              b'naam\0mmmmmmmmmm\0') +
                          tag(26, bytes([6]) + u16(1) + u16(40) + matrix(2000, 2000)) +
                          doAction(edit_text_initial_actions) + tag(1) +
                          doAction(edit_text_empty_actions) + tag(1))
(out/'edit-text-initial-variable-demo.swf').write_bytes(
    swf(movie(edit_text_initial_demo, 2)))
edit_text_fit_actions = (
    avm1_long_action(0x96, b'\0time\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 119)) +
    bytes([0x1d, 0]))
edit_text_fit_demo = (tag(9, bytes([24, 34, 52])) +
                      tag(37, u16(39) + rect(0, 880, 0, 800) + u16(0x0001) +
                          u16(0) + u16(900) + b'time\0') +
                      tag(26, bytes([6]) + u16(1) + u16(39) + matrix(2000, 2000)) +
                      doAction(edit_text_fit_actions) + tag(1))
(out/'edit-text-fit-variable-demo.swf').write_bytes(swf(movie(edit_text_fit_demo)))
avm1_unicode_string = 'AéB'.encode('utf-8') + b'\0'
avm1_unicode_string_actions = (
    avm1_long_action(0x96, b'\0stringLength\0') +
    avm1_long_action(0x96, b'\0' + avm1_unicode_string) + bytes([0x14, 0x1d]) +
    avm1_long_action(0x96, b'\0mbStringLength\0') +
    avm1_long_action(0x96, b'\0' + avm1_unicode_string) + bytes([0x31, 0x1d]) +
    avm1_long_action(0x96, b'\0unicodeExtract\0') +
    avm1_long_action(0x96, b'\0' + avm1_unicode_string) +
    avm1_long_action(0x96, bytes([7]) + u32(2)) +
    avm1_long_action(0x96, bytes([7]) + u32(1)) + bytes([0x15, 0x1d]) +
    avm1_long_action(0x96, b'\0unicodeMbExtract\0') +
    avm1_long_action(0x96, b'\0' + avm1_unicode_string) +
    avm1_long_action(0x96, bytes([7]) + u32(2)) +
    avm1_long_action(0x96, bytes([7]) + u32(1)) + bytes([0x35, 0x1d]))
# UTF-8 string semantics are a SWF 6 feature (swf-spec-19.txt:498 "In SWF 6 or
# later, STRING values are always encoded ... UTF-8"), so this fixture's minimum
# is the feature gate, not the tag/opcode floor.
(out/'avm1-unicode-string-actions-demo.swf').write_bytes(
    swf(movie(doAction(avm1_unicode_string_actions) + tag(1)), version=6))
edit_text_multiline_demo = (tag(9, bytes([24, 34, 52])) +
                            tag(37, u16(32) + rect(0, 1000, 0, 600) + u16(0x00a0) +
                                b'multiline\0Line\0') +
                            tag(26, bytes([6]) + u16(1) + u16(32) + matrix(2000, 2000)) + tag(1))
(out/'edit-text-multiline-demo.swf').write_bytes(swf(movie(edit_text_multiline_demo)))
edit_text_focus_demo = (tag(9, bytes([24, 34, 52])) +
                        tag(37, u16(33) + rect(0, 1000, 0, 400) + u16(0x0080) +
                            b'firstField\0First\0') +
                        tag(37, u16(34) + rect(0, 1000, 0, 400) + u16(0x0080) +
                            b'secondField\0Second\0') +
                        tag(26, bytes([6]) + u16(1) + u16(33) + matrix(1000, 1000)) +
                        tag(26, bytes([6]) + u16(2) + u16(34) + matrix(3000, 1000)) + tag(1))
(out/'edit-text-focus-demo.swf').write_bytes(swf(movie(edit_text_focus_demo)))
edit_text_flags_demo = (tag(9, bytes([24, 34, 52])) +
                        tag(37, u16(35) + rect(0, 1000, 0, 400) + u16(0x0090) +
                            b'passwordField\0Secret\0') +
                        tag(37, u16(36) + rect(0, 1000, 0, 400) + u16(0x208f) +
                            u16(50) + u16(240) + bytes([1, 2, 3, 4]) + u16(3) + bytes([0]) +
                            u16(1) + u16(1) + u16(2) + u16(0) + b'lockedField\0Locked\0') +
                        tag(26, bytes([6]) + u16(1) + u16(35) + matrix(1000, 1000)) +
                        tag(26, bytes([6]) + u16(2) + u16(36) + matrix(3000, 1000)) + tag(1))
(out/'edit-text-flags-demo.swf').write_bytes(swf(movie(edit_text_flags_demo)))
edit_text_border_demo = (tag(9, bytes([24, 34, 52])) +
                         tag(37, u16(37) + rect(0, 1000, 0, 400) + u16(0x0800) +
                             b'bordered\0') +
                         tag(26, bytes([6]) + u16(1) + u16(37) + matrix(2000, 2000)) + tag(1))
(out/'edit-text-border-demo.swf').write_bytes(swf(movie(edit_text_border_demo)))
edit_text_layout_demo = (tag(9, bytes([24, 34, 52])) +
                         tag(37, u16(39) + rect(0, 1000, 0, 400) + u16(0x2884) +
                             bytes([255, 0, 0, 255]) + bytes([2]) +
                             u16(40) + u16(20) + struct.pack('<h', -20) +
                             struct.pack('<h', -40) + b'layoutField\0X\0') +
                         tag(26, bytes([6]) + u16(1) + u16(39) + matrix(2000, 2000)) + tag(1))
(out/'edit-text-layout-demo.swf').write_bytes(swf(movie(edit_text_layout_demo)))
# Embedded DefineFont2 outline plus a DefineText run that references glyph 0.
# The glyph is a small closed triangle, encoded in the SWF shape bit stream;
# this verifies that rendering does not require a host/system font.
glyph_bits = Bits(); glyph_bits.put(1, 4); glyph_bits.put(0, 4)
# Move to the origin and assign the glyph's edges to fill style 1.
glyph_bits.put(0, 1); glyph_bits.put(5, 5)
glyph_bits.put(1, 5); glyph_bits.put(0, 1); glyph_bits.put(0, 1)
glyph_bits.put(1, 1)
for dx, dy in ((800, 0), (-400, 700), (-400, -700)):
    glyph_bits.put(1, 1); glyph_bits.put(1, 1); glyph_bits.put(9, 4)
    glyph_bits.put(1, 1); glyph_bits.put(dx, 11); glyph_bits.put(dy, 11)
glyph_bits.put(0, 1); glyph_bits.put(0, 5)
glyph_shape = glyph_bits.data()
curved_glyph_bits = Bits(); curved_glyph_bits.put(1, 4); curved_glyph_bits.put(0, 4)
curved_glyph_bits.put(0, 1); curved_glyph_bits.put(5, 5)
curved_glyph_bits.put(1, 5); curved_glyph_bits.put(0, 1); curved_glyph_bits.put(0, 1)
curved_glyph_bits.put(1, 1)
curve_bits = max(abs(value).bit_length() + 1 for value in (400, 0, 400, 400))
curved_glyph_bits.put(1, 1); curved_glyph_bits.put(0, 1); curved_glyph_bits.put(curve_bits - 2, 4)
for value in (400, 0, 400, 400): curved_glyph_bits.put(value, curve_bits)
for dx, dy in ((0, -400), (-800, 0)):
    line_bits = max(abs(dx).bit_length() + 1, abs(dy).bit_length() + 1)
    curved_glyph_bits.put(1, 1); curved_glyph_bits.put(1, 1); curved_glyph_bits.put(line_bits - 2, 4)
    curved_glyph_bits.put(1, 1); curved_glyph_bits.put(dx, line_bits); curved_glyph_bits.put(dy, line_bits)
curved_glyph_bits.put(0, 1); curved_glyph_bits.put(0, 5)
curved_glyph_shape = curved_glyph_bits.data()
font_id = 50
font_name = b'Embedded'
# OffsetTable and CodeTableOffset are narrow because FontFlagsWideOffsets is
# clear; both offsets are relative to the OffsetTable start.
font_offset = u16(4) + u16(4 + len(glyph_shape))
define_font2 = (u16(font_id) + bytes([0x00, 0x00, len(font_name)]) + font_name + u16(1) +
                font_offset + glyph_shape + bytes([65]))
curved_font_id = 61
curved_font_offset = u16(4) + u16(4 + len(curved_glyph_shape))
define_curved_font2 = (u16(curved_font_id) + bytes([0x00, 0x00, len(font_name)]) + font_name + u16(1) +
                       curved_font_offset + curved_glyph_shape + bytes([65]))
text_bits = Bits(); text_bits.put(0, 8); text_bits.put(8, 8)
define_text = (u16(51) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
                bytes([0x8c]) + u16(font_id) + bytes([20, 40, 60]) + u16(800) +
               bytes([1]) + text_bits.data() + bytes([0]))
embedded_text = tag(48, define_font2) + tag(11, define_text) + tag(26, bytes([6]) + u16(1) + u16(51) + matrix(2000, 2000))
(out/'embedded-font-text-demo.swf').write_bytes(swf(movie(embedded_text + tag(1))))
# A Font2 glyph that assigns its only contour to FillStyle0. FillStyle0 edges
# must be reversed as a connected contour; this catches glyph paths that lose
# the fill while stitching the reversed edges.
fill0_glyph_bits = Bits(); fill0_glyph_bits.put(1, 4); fill0_glyph_bits.put(0, 4)
fill0_glyph_bits.put(0, 1); fill0_glyph_bits.put(3, 5)
fill0_glyph_bits.put(1, 5); fill0_glyph_bits.put(0, 1); fill0_glyph_bits.put(0, 1)
fill0_glyph_bits.put(1, 1)
for dx, dy in ((800, 0), (-400, 700), (-400, -700)):
    fill0_glyph_bits.put(1, 1); fill0_glyph_bits.put(1, 1); fill0_glyph_bits.put(9, 4)
    fill0_glyph_bits.put(1, 1); fill0_glyph_bits.put(dx, 11); fill0_glyph_bits.put(dy, 11)
fill0_glyph_bits.put(0, 1); fill0_glyph_bits.put(0, 5)
fill0_glyph_shape = fill0_glyph_bits.data()
fill0_font_id, fill0_text_id = 68, 69
fill0_font_offset = u16(4) + u16(4 + len(fill0_glyph_shape))
fill0_define_font2 = (
    u16(fill0_font_id) + bytes([0x00, 0x00, len(font_name)]) + font_name + u16(1) +
    fill0_font_offset + fill0_glyph_shape + bytes([65]))
fill0_define_text = (
    u16(fill0_text_id) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
    bytes([0x8c]) + u16(fill0_font_id) + bytes([20, 40, 60]) + u16(800) +
    bytes([1]) + text_bits.data() + bytes([0]))
fill0_glyph_tags = (
    tag(48, fill0_define_font2) + tag(11, fill0_define_text) +
    tag(26, bytes([6]) + u16(1) + u16(fill0_text_id) + matrix(2000, 2000)) + tag(1))
(out/'embedded-font-fill0-glyph-demo.swf').write_bytes(swf(movie(fill0_glyph_tags)))
# DefineEditText border semantics (swf-spec-19.txt:6996-7043): the border flag is
# bit 11 and there is no separate draw-background flag, so the reference forces
# HAS_BACKGROUND whenever BORDER is set (edit_text.rs:303-306) and paints the
# field bounds as a WHITE fill plus a device-space ONE-PIXEL black rectangle
# (draw_text_box:2955 draw_line_rect; render/src/lines.rs:16 offsets by
# Twips::ONE_PX regardless of the placement scale). A field placed at 2x scale
# therefore keeps a hairline border, not a scaled one.
et_layout = bytes([2]) + u16(0) + u16(0) + u16(0) + u16(0)
def edit_text_fields(id_value, flags, color, height, var_name, text):
    body = u16(id_value) + rect(0, 1300, 0, 1000) + bytes([flags & 0xFF, flags >> 8]) + u16(12) + u16(height)
    if color is not None:
        body += bytes(color)
    body += et_layout + var_name + b"\0"
    if text:
        body += text + b"\0"
    return body
edit_text_plain = tag(37, edit_text_fields(5, 0x2085, (0x00, 0x00, 0x00, 0xFF), 20, b'plain', b'plain'))
edit_text_hairline = tag(37, edit_text_fields(6, 0x2885, (0x00, 0xFF, 0x00, 0xFF), 24, b'out', b'out'))
edit_text_scaled = tag(37, edit_text_fields(7, 0x2885, (0xFF, 0x00, 0x00, 0xFF), 28, b'scale', b'scale'))
edit_text_bg = (edit_text_plain + edit_text_hairline + edit_text_scaled +
                tag(26, bytes([6]) + u16(1) + u16(5) + matrix(1000, 500)) +
                tag(26, bytes([6]) + u16(2) + u16(6) + matrix(3000, 500)) +
                tag(26, bytes([6]) + u16(3) + u16(7) + matrix_scale(2000, 2000, 3000, 3000)) +
                tag(1))
(out/'edittext-bg-demo.swf').write_bytes(swf(movie(edit_text_bg + tag(1)), version=4))
# Word-wrapped multiline EditText with authored CR paragraph breaks. This pins
# both DefineEditText's WordWrap flag and CR-as-newline normalization: without
# either, the instructions collapse into one horizontally fitted/overprinted
# line instead of occupying distinct wrapped rows.
edit_text_word_wrap_flags = 0x20E5  # HasFont, HasTextColor, Multiline, WordWrap, HasText, HasLayout
edit_text_word_wrap = (
    tag(9, bytes([24, 34, 52])) +
    tag(37, edit_text_fields(
        82, edit_text_word_wrap_flags, (0xFF, 0xCC, 0x00, 0xFF), 160,
        b'instructions',
        b'First line.\rThis second paragraph wraps into several readable rows.')) +
    tag(26, bytes([6]) + u16(1) + u16(82) + matrix(2000, 1000)) + tag(1))
(out/'edit-text-word-wrap-demo.swf').write_bytes(
    swf(movie(edit_text_word_wrap), version=4))
# A complete embedded glyph outline is the authored text, not a host-font hint. This fixture
# separates the default path from an opt-in: the triangle code point is 'A', but its outline
# shape is not any host "A", so a host-font substitution paints the wrong pixels entirely.
default_font_id = 70
default_font_offset = u16(4) + u16(4 + len(glyph_shape))
default_define_font2 = (u16(default_font_id) + bytes([0x00, 0x00, len(font_name)]) + font_name +
                        u16(1) + default_font_offset + glyph_shape + bytes([65]))
default_text_id = 71
default_define_text = (u16(default_text_id) + rect(0, 1000, 0, 1000) + matrix(0, 0) +
                       bytes([8, 8]) + bytes([0x8c]) + u16(default_font_id) +
                       bytes([20, 40, 60]) + u16(800) + bytes([1]) + text_bits.data() + bytes([0]))
(out/'embedded-font-default-outline-demo.swf').write_bytes(
    swf(movie(tag(48, default_define_font2) + tag(11, default_define_text) +
              tag(26, bytes([6]) + u16(1) + u16(default_text_id) + matrix(2000, 2000)) + tag(1))))
# DefineEditText with USE_OUTLINES must render the embedded glyph shape, rather
# than a host-font character that happens to have the same code point. Include
# Font2 layout metrics so the reference also supplies the authored advance and
# baseline for the dynamic text run.
outline_edit_font_id, outline_edit_text_id = 72, 73
outline_edit_font_offset = u16(4) + u16(4 + len(glyph_shape))
outline_edit_font = (
    u16(outline_edit_font_id) + bytes([0x80, 0x00, len(font_name)]) + font_name +
    u16(1) + outline_edit_font_offset + glyph_shape + bytes([65]) +
    u16(800) + u16(200) + u16(0) + u16(900) + rect(0, 600, -800, 0) + u16(0))
outline_edit_flags = 0x218D  # HasFont, HasTextColor, ReadOnly, HasText, UseOutlines, HasLayout
outline_edit_fields = (
    u16(outline_edit_text_id) + rect(0, 1300, 0, 1000) +
    bytes([outline_edit_flags & 0xFF, outline_edit_flags >> 8]) +
    u16(outline_edit_font_id) + u16(800) + bytes([20, 40, 60, 255]) +
    bytes([0]) + u16(0) + u16(0) + u16(0) + u16(0) +
    b'outline\0A\0')
outline_edit_tags = (
    tag(48, outline_edit_font) + tag(37, outline_edit_fields) +
    tag(26, bytes([6]) + u16(1) + u16(outline_edit_text_id) + matrix(2000, 2000)) +
    tag(1))
(out/'embedded-font-edittext-outline-demo.swf').write_bytes(
    swf(movie(outline_edit_tags), version=4))
(out/'embedded-font-curved-glyph-demo.swf').write_bytes(
    swf(movie(tag(48, define_curved_font2) + tag(1))))
define_text2 = (u16(56) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
                bytes([0x8c]) + u16(font_id) + bytes([30, 50, 70, 128]) + u16(800) +
                bytes([1]) + text_bits.data() + bytes([0]))
(out/'embedded-font-text2-demo.swf').write_bytes(
    swf(movie(tag(48, define_font2) + tag(33, define_text2) +
             tag(26, bytes([6]) + u16(1) + u16(56) + matrix(2000, 2000)) + tag(1))))
canonical_font2_id = 57
canonical_font2 = (u16(canonical_font2_id) + bytes([0, 0, len(font_name)]) + font_name +
                   u16(1) + u16(4) + u16(4 + len(glyph_shape)) + glyph_shape + bytes([65]))
canonical_text = (u16(58) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
                  bytes([0x88]) + u16(canonical_font2_id) + u16(800) + bytes([1]) +
                  text_bits.data() + bytes([0]))
(out/'embedded-font-canonical-offset-demo.swf').write_bytes(
    swf(movie(tag(48, canonical_font2) + tag(11, canonical_text) +
             tag(26, bytes([6]) + u16(1) + u16(58) + matrix(2000, 2000)) + tag(1))))
# Compatibility form used by older runner fixtures: glyph offsets are
# relative to the shape-table start, while the code offset remains canonical.
alt_font_offset = u16(4) + u16(4 + len(glyph_shape))
alt_define_font2 = (u16(54) + bytes([0x00, 0x00, len(font_name)]) + font_name + u16(1) +
                    alt_font_offset + glyph_shape + bytes([65]))
alt_define_text = (u16(55) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
                   bytes([0x88]) + u16(54) + u16(800) + bytes([1]) +
                   text_bits.data() + bytes([0]))
(out/'embedded-font-alternate-offset-demo.swf').write_bytes(
    swf(movie(tag(48, alt_define_font2) + tag(11, alt_define_text) +
              tag(26, bytes([6]) + u16(1) + u16(55) + matrix(2000, 2000)) + tag(1))))
# A static DefineText answers its authored TextBounds RECT as the engine bounds pair:
# the reference folds tag.bounds as the text's self-bounds (text.rs `self_bounds`), so
# leo56's text 34 placed at identity answers 41.2/31.9 px (824/638 twips). The SWF 3
# form keeps DefineFont/DefineFontInfo metadata (tags 22/24) and a plain placement.
bounds_text_bits = Bits(); bounds_text_bits.put(0, 8); bounds_text_bits.put(8, 8)
(out/'avm1-define-text-bounds-demo.swf').write_bytes(
    swf(movie(tag(22, u16(50) + rect(0, 800, 0, 800) +
                  bytes([1, 0, 55, 201, 235, 0]) + square()[16:]) +
              tag(13, u16(50) + bytes([6]) + b'Bounds' + bytes([0]) + u16(0)) +
              tag(11, u16(51) + rect(0, 824, 0, 638) + matrix(0, 0) + bytes([8, 8]) +
                   bytes([0x8c]) + u16(50) + bytes([20, 40, 60]) + u16(800) +
                   bytes([1]) + bounds_text_bits.data() + bytes([0])) +
              tag(26, bytes([6]) + u16(1) + u16(51) + matrix(1000, 500)) + tag(1)), version=3))
# The bounds chain truncates each Fixed x Twips product to the integer-Twips grid like the
# reference's `mul_int` (cf26): a sprite's 800-twip square placed at scale 57044/65536 under
# tx 260 maps its far corner to (57044*800)>>16 + 260 = 956 twips, so the stage union answers
# 696 twips = 34.8 px, not the 696.3125-twip (34.815625 px) full-precision remainder (leo56's
# `_root.height` 15782 twips against the fractional chain's 15781.26).
cf26_square_sprite = (u16(90) + u16(1) +
                      tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) +
                      tag(1) + tag(0))
cf26_root_tags = (tag(9, bytes([0, 0, 0])) +
                  tag(32, square(blue=235, shape_id=1)) +
                  tag(39, cf26_square_sprite) +
                  tag(26, bytes([6]) + u16(1) + u16(90) + matrix_scale(57044, 57044, 260, 0)) +
                  doAction(bytes([0x06])) + tag(1) + tag(1))
(out/'avm1-bounds-chain-twip-truncation-demo.swf').write_bytes(
    swf(movie(cf26_root_tags, frames=2), version=3))
# cf27: a container's debug bounds pair walks the LIVE display list, not the
# character's static timeline. The container stops on its frame 1, while the
# child sprite it placed keeps advancing to its frame 2, where a Move flag
# restores the art to full scale. The reference worker's
# `node.bounds(BoundsMode::Script)` follows the child's live frame and answers
# 40/40 for the stopped container, while a stale
# `characterBounds(containerId, currentFrame-1)` fold still answers 20/20.
cf27_child_sprite = (u16(91) + u16(2) +
    tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix_scale(32768, 32768, 0, 0)) +
    tag(1) +
    tag(26, bytes([0x05]) + u16(1) + matrix_scale(65536, 65536, 0, 0)) +
    tag(1) + tag(0))
cf27_container_sprite = (u16(90) + u16(1) +
    doAction(bytes([0x07, 0])) +
    tag(26, bytes([0x26]) + u16(1) + u16(91) + matrix(0, 0) + b'c\0') +
    tag(1) + tag(0))
cf27_seek_child = (avm1_long_action(0x8b, b'/s/c\0') + avm1_long_action(0x81, u16(1)) +
                   avm1_long_action(0x8b, b'\0'))
cf27_root_tags = (tag(9, bytes([0, 0, 0])) + tag(32, square(blue=235, shape_id=1)) +
                  tag(39, cf27_child_sprite) + tag(39, cf27_container_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(90) + matrix(0, 0) + b's\0') +
                  doAction(cf27_seek_child + bytes([0])) + tag(1) + tag(1))
(out/'avm1-live-child-bounds-demo.swf').write_bytes(
    swf(movie(cf27_root_tags, frames=2), version=3))
# cf37: a button's engine bounds fold the children of its CURRENT visual state,
# not the hit records and not a state-independent union. The button has no Up
# record; its Over|Down record scales a 40 px shape to 80 px and its Hit record
# carries a separate 40 px shape. Idle bounds are zero, a hover makes the
# reference report 80 px, and leaving the button returns to zero.
cf37_button_records = (
    bytes([0x06]) + u16(1) + u16(96) + matrix_scale(2 * 65536, 2 * 65536, 0, 0) + bytes([0]) +
    bytes([0x08]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0]))
cf37_container_sprite = (u16(95) + u16(1) +
    tag(26, bytes([0x06]) + u16(1) + u16(94) + matrix(0, 0)) +
    tag(1) + tag(0))
cf37_root_tags = (tag(9, bytes([0, 0, 0])) + tag(32, square(blue=235, shape_id=1)) +
                  tag(32, square(red=235, shape_id=96)) +
                  button2_tag(94, cf37_button_records, [(0x0004, b'')]) +
                  tag(39, cf37_container_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(95) + matrix(0, 0) + b'm\0') +
                  doAction(b'\x07') + tag(1))
(out/'avm1-button-live-child-bounds-demo.swf').write_bytes(
    swf(movie(cf37_root_tags, frames=1), version=3))
# Wide DefineFont2 tables exercise 32-bit glyph offsets, 16-bit character
# codes, and a DefineText run containing more than one glyph.
wide_glyph_shape = glyph_shape
wide_glyphs = wide_glyph_shape + wide_glyph_shape
wide_font_offset = u32(8 + 4 + len(wide_glyphs))
wide_define_font2 = (u16(52) + bytes([0x0c, 0x00, len(font_name)]) + font_name + u16(2) +
                     u32(12) + u32(12 + len(wide_glyph_shape)) +
                     u32(12 + len(wide_glyphs)) + wide_glyphs +
                     u16(65) + u16(66))
wide_text_bits = Bits(); wide_text_bits.put(0, 2); wide_text_bits.put(8, 8)
wide_text_bits.put(1, 2); wide_text_bits.put(8, 8)
wide_define_text = (u16(53) + rect(0, 1800, 0, 1000) + matrix(0, 0) + bytes([2, 8]) +
                    bytes([0x88]) + u16(52) + u16(800) + bytes([2]) +
                    wide_text_bits.data() + bytes([0]))
wide_embedded_text = (tag(48, wide_define_font2) + tag(11, wide_define_text) +
                      tag(26, bytes([6]) + u16(1) + u16(53) + matrix(2000, 2000)))
(out/'embedded-font-wide-demo.swf').write_bytes(swf(movie(wide_embedded_text + tag(1))))
# Legacy DefineFont (version 1) uses an offset table and receives character
# codes from the separate DefineFontInfo tag.
legacy_font = tag(10, u16(60) + u16(2) + glyph_shape)
legacy_info = tag(13, u16(60) + bytes([8]) + font_name + bytes([0, 65]))
legacy_text_bits = Bits(); legacy_text_bits.put(0, 8); legacy_text_bits.put(8, 8)
legacy_text = (u16(61) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
               bytes([0x88]) + u16(60) + u16(800) + bytes([1]) +
               legacy_text_bits.data() + bytes([0]))
legacy_tags = (legacy_font + legacy_info + tag(11, legacy_text) +
               tag(26, bytes([6]) + u16(1) + u16(61) + matrix(2000, 2000)))
(out/'embedded-font-legacy-demo.swf').write_bytes(swf(movie(legacy_tags + tag(1))))
# DefineText glyph coverage rung for NSR's existing software-output baseline.
# The local RuffleTrace SwBackend is custom diagnostic code, not a production
# Ruffle backend or ground truth; this fixture does not establish renderer parity.
# Two legacy DefineFont (tag 10) rectangle glyphs at font height 800 twips put their
# right/bottom edges INSIDE pixels: width 500 em * (800 / 1024) / 20 = 19.53125 px,
# height 790 em * (800 / 1024) / 20 = 30.859375 px, and a 1000 twips advance lands the
# second rectangle at x = 50 px. Pixel-center coverage then keeps columns 0..19 and
# rows 0..30 for the first glyph plus columns 50..69 for the second, with no partial
# edge pixels anywhere; an anti-aliased fill instead paints those edge columns in
# blended colors, which is what SnakeMania's title line showed in the sp14 duel.
ink_glyph_bits = Bits(); ink_glyph_bits.put(1, 4); ink_glyph_bits.put(0, 4)
ink_glyph_bits.put(0, 1); ink_glyph_bits.put(5, 5)
ink_glyph_bits.put(1, 5); ink_glyph_bits.put(0, 1); ink_glyph_bits.put(0, 1); ink_glyph_bits.put(1, 1)
for dx, dy in ((500, 0), (0, 790), (-500, 0)):
    ink_glyph_bits.put(1, 1); ink_glyph_bits.put(1, 1); ink_glyph_bits.put(9, 4)
    ink_glyph_bits.put(1, 1); ink_glyph_bits.put(dx, 11); ink_glyph_bits.put(dy, 11)
ink_glyph_bits.put(0, 1); ink_glyph_bits.put(0, 5)
ink_glyph = ink_glyph_bits.data()
# DefineFont v1 keeps the glyph streams inline: the first table entry doubles as the
# glyph count (read_define_font_1: numGlyphs = u16 / 2, ../RuffleTrace/swf/src/read.rs:969-985),
# and the one skipped table entry must still consume glyph zero's byte length so both
# readers agree where the second glyph starts.
ink_font = tag(10, u16(60) + u16(2) + ink_glyph)
ink_info = tag(13, u16(60) + bytes([3]) + b'Ink' + bytes([0, 65]))
ink_text_bits = Bits(); ink_text_bits.put(0, 4); ink_text_bits.put(1000, 12)
ink_text_bits.put(0, 4); ink_text_bits.put(0, 12)
ink_text = (u16(61) + rect(0, 1600, 0, 900) + matrix(0, 0) + bytes([4, 12]) +
            bytes([0x8C]) + u16(60) + bytes([255, 255, 255]) + u16(800) + bytes([2]) +
            ink_text_bits.data() + bytes([0]))
ink_tags = (tag(9, bytes([0, 0, 0])) + ink_font + ink_info + tag(11, ink_text) +
            tag(26, bytes([6]) + u16(1) + u16(61) + matrix(0, 0)) + tag(1) + tag(1))
(out/'avm1-define-text-glyph-ink-demo.swf').write_bytes(swf(movie(ink_tags, frames=2)))
# Preserve each MoveTo-delimited glyph segment while linking fill contours. In
# Ruffle, A->P and B->P->C remain separate: the second path fills triangle BPC.
# Treating each edge as its own segment can instead splice P->C onto A->P and
# fill triangle APC. This glyph makes that distinction visible at one pixel.
junction_glyph_bits = Bits()
junction_glyph_bits.put(1, 4); junction_glyph_bits.put(0, 4)
junction_glyph_bits.put(0, 1); junction_glyph_bits.put(4, 5)
junction_glyph_bits.put(1, 1)  # SetFillStyle1 = 1
def junction_move(x, y):
    n = max(abs(x).bit_length() + 1, abs(y).bit_length() + 1)
    junction_glyph_bits.put(0, 1); junction_glyph_bits.put(1, 5)
    junction_glyph_bits.put(n, 5); junction_glyph_bits.put(x, n); junction_glyph_bits.put(y, n)
def junction_edge(dx, dy):
    n = max(2, abs(dx).bit_length() + 1, abs(dy).bit_length() + 1)
    junction_glyph_bits.put(1, 1); junction_glyph_bits.put(1, 1)
    junction_glyph_bits.put(n - 2, 4); junction_glyph_bits.put(1, 1)
    junction_glyph_bits.put(dx, n); junction_glyph_bits.put(dy, n)
junction_move(0, 0); junction_edge(600, 0)       # contour 1: A -> P
junction_move(0, 600); junction_edge(600, -600)  # contour 2: B -> P -> C
junction_edge(0, 600)
junction_glyph_bits.put(0, 6)
junction_font_id, junction_text_id = 64, 65
junction_font = tag(10, u16(junction_font_id) + u16(2) + junction_glyph_bits.data())
junction_info = tag(13, u16(junction_font_id) + bytes([8]) + b'Junction' + bytes([0, 65]))
junction_text_bits = Bits(); junction_text_bits.put(0, 4); junction_text_bits.put(600, 12)
junction_text = (u16(junction_text_id) + rect(0, 2000, 0, 2000) + matrix(1000, 1000) +
                 bytes([4, 12]) + bytes([0x8c]) + u16(junction_font_id) +
                 bytes([255, 0, 0]) + u16(800) + bytes([1]) +
                 junction_text_bits.data() + bytes([0]))
junction_tags = (tag(9, bytes([0, 0, 0])) + junction_font + junction_info +
                 tag(11, junction_text) +
                 tag(26, bytes([6]) + u16(1) + u16(junction_text_id) + matrix(0, 0)) + tag(1))
(out/'embedded-font-moveto-junction-demo.swf').write_bytes(swf(movie(junction_tags)))
font_info2_tags = (legacy_font +
                   tag(62, u16(60) + bytes([8]) + font_name + bytes([1, 1]) + u16(65)) +
                   tag(1))
(out/'embedded-font-info2-demo.swf').write_bytes(swf(movie(font_info2_tags)))
# A zero offset table is malformed but should remain a diagnostic asset.
(out/'embedded-font-malformed-demo.swf').write_bytes(
    swf(movie(tag(10, u16(62) + u16(0)) + tag(1))))
# DefineText references a glyph index absent from the embedded font. The
# loader must preserve the run and use its replacement character safely.
missing_text_bits = Bits(); missing_text_bits.put(1, 8); missing_text_bits.put(8, 8)
missing_text = (u16(63) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([8, 8]) +
                bytes([0x88]) + u16(50) + u16(800) + bytes([1]) +
                missing_text_bits.data() + bytes([0]))
(out/'embedded-font-missing-glyph-demo.swf').write_bytes(
    swf(movie(tag(11, missing_text) + tag(26, bytes([6]) + u16(1) + u16(63) + matrix(2000, 2000)) + tag(1))))
# DefineText can appear before its DefineFont/DefineFontInfo metadata.  The
# loader must retain glyph indices and resolve their character codes after the
# complete tag stream has been parsed.
(out/'embedded-font-late-definition-demo.swf').write_bytes(
    swf(movie(tag(11, define_text) + tag(48, define_font2) +
           tag(26, bytes([6]) + u16(1) + u16(51) + matrix(2000, 2000)) + tag(1))))
# A truncated DefineText payload keeps its character identity and remains
# renderable through the bounded fallback path instead of aborting the movie.
(out/'text-truncated-fallback-demo.swf').write_bytes(
    swf(movie(tag(11, define_text[:-2]) + tag(1))))
# Display/event fixture combines a button tag with nested display content.
event_display_demo = (tag(9, bytes([24, 34, 52])) + tag(7, legacyButton(40, 1, flags=0x06)) +
                      tag(32, square()) + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'event-display-demo.swf').write_bytes(swf(movie(event_display_demo)))
# Repeated ClipAction key-down records update a root counter through SetVariable.
clip_key_down_action = (
    avm1_long_action(0x96, b'\0_root.clipCounter\0') +
    avm1_long_action(0x96, b'\0_root.clipCounter\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d, 0]))
clip_key_up_action = (
    avm1_long_action(0x96, b'\0_root.clipReleaseCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x1d, 0]))
clip_mouse_down_action = (
    avm1_long_action(0x96, b'\0_root.clipMouseDownCount\0') +
    avm1_long_action(0x96, b'\0_root.clipMouseDownCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d, 0]))
clip_event_init = (
    avm1_long_action(0x96, b'\0_root.clipCounter\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0_root.clipMouseDownCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d, 0]))
def clip_action_record(flags, actions):
    return u32(flags) + u32(len(actions)) + actions
clip_event_records = (u16(0) + u32(0x00d0) +
                      clip_action_record(0x0040, clip_key_down_action) +
                      clip_action_record(0x0040, clip_key_down_action) +
                      clip_action_record(0x0080, clip_key_up_action) +
                      clip_action_record(0x0010, clip_mouse_down_action) + u32(0))
input_event_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                    tag(26, bytes([0x82]) + u16(1) + u16(1) + clip_event_records) +
                    doAction(clip_event_init) + tag(1) + tag(1))
(out/'input-clip-event-demo.swf').write_bytes(swf(movie(input_event_demo, 2)))
# A button release navigates to a frame containing a MovieClip release target
# at the same pointer position. The one release must remain associated with
# the frame where the mouse gesture began.
transition_release_action = avm1_long_action(0x81, u16(1)) + bytes([0x06, 0])
transition_release_button = button2_tag(
    24, button2_state_record[:-1], [(0x0004, transition_release_action)])
transition_clip_action = (
    avm1_long_action(0x96, b'\0_root.clipReleaseCount\0') +
    avm1_long_action(0x96, b'\0_root.clipReleaseCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d, 0]))
transition_clip_records = (u16(0) + u32(0x0020) +
                           clip_action_record(0x0020, transition_clip_action) + u32(0))
transition_release_init = (
    avm1_long_action(0x96, b'\0_root.clipReleaseCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d, 0]))
transition_release_demo = (
    tag(9, bytes([24, 34, 52])) + tag(32, square()) + doAction(transition_release_init) +
    transition_release_button +
    tag(26, bytes([6]) + u16(1) + u16(24) + matrix(0, 0)) + tag(1) +
    tag(28, u16(1)) +
    tag(26, bytes([0x82]) + u16(2) + u16(1) + transition_clip_records) + tag(1))
(out/'input-transition-clip-event-demo.swf').write_bytes(
    swf(movie(transition_release_demo, 2)))
(out/'input-transition-clip-event-swf9-demo.swf').write_bytes(
    swf(movie(transition_release_demo, 2), version=9))
def late_button_counter_action(name, value):
    path = b'\0_root.' + name.encode() + b'\0'
    return (avm1_long_action(0x96, path) +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value)) +
            bytes([0x1d]))

def late_button_bump(name):
    path = b'\0_root.' + name.encode() + b'\0'
    return (avm1_long_action(0x96, path) + avm1_long_action(0x96, path) +
            bytes([0x1c]) + avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
            bytes([0x47, 0x1d, 0]))

# The pointer starts over empty space, then a Button2 and a MovieClip with
# RollOver/MouseUp ClipActions arrive under the stationary pointer. RollOver
# and a release from this not-previously-pressed Button2 must still propagate
# to the MovieClip (the converse navigation case is pinned above).
late_button_host = (
    tag(26, bytes([6]) + u16(1) + u16(24) + matrix(0, 0)) + tag(1) + tag(0))
late_button_host_records = (
    u16(0) + u32(0x2020) +
    clip_action_record(0x2000, late_button_bump('lateButtonRollOverCount')) +
    clip_action_record(0x0020, late_button_bump('lateButtonMouseUpCount')) + u32(0))
late_button_host_sprite = tag(39, u16(103) + u16(1) + late_button_host)
late_button_release_init = (
    late_button_counter_action('lateButtonRollOverCount', 0) +
    late_button_counter_action('lateButtonMouseUpCount', 0) + bytes([0]))
late_button_release_demo = (
    tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(32, square(shape_id=2)) +
    button2_tag(24, button2_state_record[:-1], []) +
    late_button_host_sprite + doAction(late_button_release_init) +
    tag(26, bytes([6]) + u16(1) + u16(2) + matrix(4000, 4000)) + tag(1) +
    tag(28, u16(1)) +
    tag(26, bytes([0x82]) + u16(2) + u16(103) + late_button_host_records) + tag(1))
(out/'input-late-button-arrival-swf6-demo.swf').write_bytes(
    swf(movie(late_button_release_demo, 2), version=6))

# A Button2 arrives on frame 2 under a stationary pointer. Ruffle runs its
# IdleToOverUp CondAction as the newly placed button enters the hover target.
late_button_hover_init = late_button_counter_action('lateButtonHoverCount', 0) + bytes([0])
late_button_hover_demo = (
    tag(9, bytes([24, 34, 52])) + tag(32, square()) +
    button2_tag(25, button2_state_record[:-1], [
        (0x0001, late_button_bump('lateButtonHoverCount')),
    ]) +
    doAction(late_button_hover_init) + tag(1) +
    tag(26, bytes([6]) + u16(1) + u16(25) + matrix(0, 0)) + tag(1))
(out/'avm1-button2-late-hover-swf6-demo.swf').write_bytes(
    swf(movie(late_button_hover_demo, 2), version=6))
# One mouse edge answers a placement chain inside-out and keeps bubbling to the
# ancestors: a MovieClip nested inside a MovieClip must feed the pointer-most
# clip first and its ancestor on the same chain exactly once each, so no object
# consumes the same input twice. Adobe's ClipEventFlags put MouseDown at bit 0x10
# in the 2-byte (SWF 5) and 4-byte (SWF 6) widths alike, so the same construct
# proves the rule at either width.
chain_inner_action = (
    avm1_long_action(0x96, b'\0_root.chainInnerCount\0') +
    avm1_long_action(0x96, b'\0_root.chainInnerCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d, 0]))
chain_outer_action = (
    avm1_long_action(0x96, b'\0_root.chainOuterCount\0') +
    avm1_long_action(0x96, b'\0_root.chainOuterCount\0') + bytes([0x1c]) +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d, 0]))
chain_inner_records = (u16(0) + u32(0x0010) +
                       clip_action_record(0x0010, chain_inner_action) + u32(0))
chain_outer_records = (u16(0) + u32(0x0010) +
                       clip_action_record(0x0010, chain_outer_action) + u32(0))
# The same handlers written in the SWF 5 width: CLIPEVENTFLAGS is two bytes and
# the terminating ClipActionEndFlag is a UI16 before SWF 6.
chain_inner_records_v5 = (u16(0) + u16(0x0010) +
                          u16(0x0010) + u32(len(chain_inner_action)) +
                          chain_inner_action + u16(0))
chain_outer_records_v5 = (u16(0) + u16(0x0010) +
                          u16(0x0010) + u32(len(chain_outer_action)) +
                          chain_outer_action + u16(0))
chain_init_action = (
    avm1_long_action(0x96, b'\0_root.chainInnerCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d]) +
    avm1_long_action(0x96, b'\0_root.chainOuterCount\0') +
    avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d, 0]))
def chain_nested_tags(inner_records, outer_records):
    inner_sprite = tag(39, u16(101) + u16(1) +
                       tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0))
    outer_sprite = tag(39, u16(102) + u16(1) +
                       tag(26, bytes([0x86]) + u16(1) + u16(101) + matrix(0, 0) +
                           inner_records) + tag(1) + tag(0))
    return (tag(9, bytes([24, 34, 52])) + tag(32, square()) + inner_sprite + outer_sprite +
            doAction(chain_init_action) +
            tag(26, bytes([0x86]) + u16(1) + u16(102) + matrix(0, 0) +
                 outer_records) + tag(1))
(out/'clip-event-nested-chain-demo.swf').write_bytes(
    swf(movie(chain_nested_tags(chain_inner_records, chain_outer_records))))
(out/'clip-event-nested-chain-swf5-demo.swf').write_bytes(
    swf(movie(chain_nested_tags(chain_inner_records_v5, chain_outer_records_v5)), version=5))
# Shared handler bodies: push the target path twice, push the number, add, store.
def clip_bump(name, prefix='_root.'):
    path = b'\0' + prefix.encode() + name.encode() + b'\0'
    return (avm1_long_action(0x96, path) + avm1_long_action(0x96, path) + bytes([0x1c]) +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d, 0]))
def clip_zero(name):
    path = b'\0_root.' + name.encode() + b'\0'
    return avm1_long_action(0x96, path) + avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) + bytes([0x1d])
# SWF 6 widened CLIPEVENTFLAGS to four bytes (docs/swf-spec-19.txt:1336-1337) and added
# the button-shaped events Adobe names high-to-low in :1342-1376: ClipEventPress 0x400,
# ClipEventRelease 0x800, ClipEventReleaseOutside 0x1000, ClipEventRollOver 0x2000 and
# ClipEventRollOut 0x4000. A press edge must run the ClipEventPress record and must not
# run the ClipEventRollOver record, and a release must run the ClipEventRelease record.
swf6_press_records = (u16(0) + u32(0x2c00) +
                      clip_action_record(0x0400, clip_bump('v6PressCount')) +
                      clip_action_record(0x0800, clip_bump('v6ReleaseCount')) +
                      clip_action_record(0x2000, clip_bump('v6RollOverCount')) + u32(0))
swf6_press_init = (clip_zero('v6PressCount') + clip_zero('v6ReleaseCount') +
                   clip_zero('v6RollOverCount') + bytes([0]))
swf6_press_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                   doAction(swf6_press_init) +
                   tag(26, bytes([0x82]) + u16(1) + u16(1) + swf6_press_records) +
                   tag(1) + tag(1))
(out/'clip-event-swf6-flag-bits-demo.swf').write_bytes(
    swf(movie(swf6_press_demo, 2), version=6))
# Adobe prints the load trio in the same CLIPEVENTFLAGS table (:1349 ClipEventLoad 0x01,
# :1362 ClipEventInitialize 0x200, :1367 ClipEventConstruct 0x40000) and the local RuffleTrace
# checkout (core/src/display_object/movie_clip.rs:2044-2062) queues a placement's INITIALIZE and
# CONSTRUCT handlers when the clip is constructed. A placement that carries an on(initialize)
# handler must run it once at movie load, and a placement whose only handler is ClipEventRollOut
# (:1352, 0x4000) must stay silent until the pointer actually leaves it.
swf6_init_records = (u16(0) + u32(0x4200) +
                     clip_action_record(0x0200, clip_bump('v6InitCount')) +
                     clip_action_record(0x4000, clip_bump('v6RollOutCount')) + u32(0))
# Only the rollout counter is pre-set. AVM1 coerces an unset variable to 0 in an add, so
# the initialize handler defines v6InitCount itself, and reading it as a number therefore
# proves the handler ran exactly once without the header DoAction masking the bump: this
# engine runs that DoAction after the load trio, so zeroing v6InitCount here would erase
# the evidence the moment the handler fired.
swf6_init_zero = (clip_zero('v6RollOutCount') + bytes([0]))
swf6_init_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                  doAction(swf6_init_zero) +
                  tag(26, bytes([0x82]) + u16(1) + u16(1) + swf6_init_records) +
                  tag(1) + tag(1))
(out/'clip-event-swf6-init-on-load-demo.swf').write_bytes(
    swf(movie(swf6_init_demo, 2), version=6))
# DefineButton2 mouse-down action: a placed hit-state record receives the press.
button_input_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                     button2_tag(23, button2_state_record[:-1], [(0x0004, bytes([4, 0]))]) +
                     tag(26, bytes([6]) + u16(1) + u16(23) + matrix(0, 0)) +
                     tag(1) + tag(1))
(out/'button-input-event-demo.swf').write_bytes(swf(movie(button_input_demo, 2)))
# A nested Button2 action must execute against its containing MovieClip. Its
# GotoFrame action advances the host sprite and leaves the root timeline alone.
nested_button_action = avm1_long_action(0x81, u16(1)) + bytes([0x06, 0])
nested_button_record = (bytes([0x0f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0, 0]))
nested_button = button2_tag(126, nested_button_record[:-1],
                            [(0x0004, nested_button_action)])
nested_host = (tag(26, bytes([6]) + u16(1) + u16(126) + matrix(0, 0)) +
               tag(1) + tag(1) + tag(0))
nested_button_scope_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                            nested_button +
                            tag(39, u16(125) + u16(2) + nested_host) +
                            tag(26, bytes([0x26]) + u16(1) + u16(125) + matrix(0, 0) +
                                b'host\0') + tag(1))
(out/'button-nested-parent-scope-demo.swf').write_bytes(
    swf(movie(nested_button_scope_demo), version=3))
# Squirrel1's menu buttons call MovieClip.gotoAndPlay through an AVM1
# ButtonCondAction. Exercise that input-to-CallMethod-to-frame-label path with
# a generated button so it can be tested without copying the game SWF.
button_label_shape = square(shape_id=122)
button_label_record = (bytes([0x0f]) + u16(122) + u16(1) + matrix(0, 0) + bytes([0, 0]))
button_label_actions = (avm1_long_action(0x96, b'\0highscore\0') +
                        avm1_long_action(0x96, bytes([7]) + u32(1)) +
                        avm1_long_action(0x96, b'\0_root\0') + bytes([0x1c]) +
                        avm1_long_action(0x96, b'\0gotoAndPlay\0') +
                        bytes([0x52, 0x17, 0]))
button_label_button = button2_tag(124, button_label_record[:-1],
                                  [(0x0008, button_label_actions)])
button_label_tags = (tag(9, bytes([24, 34, 52])) +
                     doAction(bytes([0x07, 0])) + tag(32, button_label_shape) +
                     button_label_button +
                     tag(26, bytes([6]) + u16(1) + u16(124) + matrix(0, 0)) +
                     tag(1) + tag(43, b'highscore\0') + tag(1))
# The source uses SWF 6. Its _root lookup is unavailable on the old
# SWF 3 header, so keep that case as a negative alongside the valid menu.
(out/'avm1-button-label-demo.swf').write_bytes(swf(movie(button_label_tags, 2), version=6))
(out/'avm1-button-label-swf3-demo.swf').write_bytes(swf(movie(button_label_tags, 2), version=3))
badpalette=u16(3)+bytes([3])+u16(1)+u16(1)+bytes([0])+zlib.compress(bytes([55,201,235,1,0,0,0]))
(out/'badpalette.bin').write_bytes(badpalette)
(out/'bad-bitmap-demo.swf').write_bytes(
    swf(movie(tag(20, badpalette) + tag(1))))
bad_jpeg = tag(21, u16(70) + bytes.fromhex('ffd8ffe0'))
(out/'bad-jpeg-demo.swf').write_bytes(swf(movie(bad_jpeg)))
asset_placeholders = tag(48, b'font') + tag(38, b'video') + tag(84, b'filter')
(out/'asset-placeholder-demo.swf').write_bytes(swf(movie(asset_placeholders + tag(1))))
# More nested sprites than the parser safety limit permits.
deep_child = tag(32, square()) + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0)
deep_id = 100
for next_id in range(101, 167):
    deep_child = (tag(39, u16(next_id) + u16(1) + deep_child +
                       tag(26, bytes([6]) + u16(1) + u16(deep_id) + matrix(0, 0)) + tag(1) + tag(0)))
    deep_id = next_id
deep_tags = tag(9, bytes([24, 34, 52])) + deep_child + tag(26, bytes([6]) + u16(1) + u16(deep_id) + matrix(0, 0)) + tag(1)
(out/'deep-nesting-demo.swf').write_bytes(swf(movie(deep_tags)))
valid_nested = tag(32, square()) + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0)
valid_id = 200
for next_id in range(201, 205):
    valid_nested = tag(39, u16(next_id) + u16(1) + valid_nested +
                       tag(26, bytes([6]) + u16(1) + u16(valid_id) + matrix(0, 0)) + tag(1) + tag(0))
    valid_id = next_id
valid_nested_tags = tag(9, bytes([24, 34, 52])) + valid_nested + tag(26, bytes([6]) + u16(1) + u16(valid_id) + matrix(2000, 2000)) + tag(1)
(out/'nested-depth-demo.swf').write_bytes(swf(movie(valid_nested_tags)))
replace_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(32, square(235, 90, 55, 2)) +
                tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1) +
                tag(26, bytes([7]) + u16(1) + u16(2) + matrix(2000, 2000)) + tag(1))
(out/'replace-depth-demo.swf').write_bytes(swf(movie(replace_tags, 2)))
nested_replace_child = (tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1) +
                        tag(26, bytes([5]) + u16(1) + matrix(2000, 0)) + tag(1) + tag(0))
nested_replace_sprite = tag(39, u16(60) + u16(2) + nested_replace_child)
nested_replace_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) + nested_replace_sprite +
                       tag(26, bytes([6]) + u16(1) + u16(60) + matrix(0, 0)) + tag(1) +
                       tag(28, u16(1)) + tag(1) +
                       tag(26, bytes([6]) + u16(1) + u16(60) + matrix(0, 0)) + tag(1))
(out/'nested-replace-demo.swf').write_bytes(swf(movie(nested_replace_tags, 3)))
invalid_remove = tag(9, bytes([24, 34, 52])) + tag(28, u16(77)) + tag(1)
(out/'invalid-remove-demo.swf').write_bytes(swf(movie(invalid_remove)))
frame_mismatch = tag(9, bytes([24, 34, 52])) + tag(1)
(out/'frame-count-mismatch-demo.swf').write_bytes(swf(movie(frame_mismatch, 2)))
background_change = (tag(9, bytes([24, 34, 52])) + tag(1) +
                     tag(9, bytes([90, 40, 120])) + tag(1))
(out/'background-change-demo.swf').write_bytes(swf(movie(background_change, 2)))
labels = (tag(9, bytes([24, 34, 52])) + tag(43, b'intro\0') + tag(1) +
          tag(43, b'play\0' + bytes([1])) + tag(1))
# The anchor flag byte only exists in SWF 6 or later, so the feature gate sets
# this fixture's minimum.
(out/'frame-label-demo.swf').write_bytes(swf(movie(labels, 2), version=6))
avm1_case_label = tag(43, b'Start\0') + tag(1)
(out/'avm1-case-insensitive-label-demo.swf').write_bytes(
    swf(movie(avm1_case_label)))
# Variable identifiers use the SWF's case-sensitivity rules: Flash Player 6
# format is case-insensitive, while Player 7 format is case-sensitive. Trace
# the mixed-case lookup and publish it through root._x for the scalar fixture.
case_variable_actions = (
    avm1_push_string('Lives') + avm1_push_s32(8) + bytes([0x1d]) +
    avm1_push_string('probe') + avm1_push_s32(0) +
    avm1_push_string('lives') + bytes([0x1c, 0x4c, 0x26, 0x23]) +
    avm1_push_string('probe') + avm1_push_s32(0) + bytes([0x22, 0x26, 0x07, 0]))
case_variable_tags = (
    swf_builder.addDefineSprite(700, 1, tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 700, name='probe') +
    doAction(case_variable_actions) + tag(1))
for case_version, case_fixture in (
    (4, 'avm1-case-insensitive-variable-swf4-demo.swf'),
    (6, 'avm1-case-insensitive-variable-swf6-demo.swf'),
    (7, 'avm1-case-sensitive-variable-swf7-demo.swf'),
):
    (out / case_fixture).write_bytes(
        swf(movie(case_variable_tags, frames=1), version=case_version))
bad_label = tag(9, bytes([24, 34, 52])) + tag(43, b'unterminated') + tag(1)
(out/'bad-frame-label-demo.swf').write_bytes(swf(movie(bad_label)))
# The label's non-ASCII name is authored the way the file's version declares it: SWF 3
# carries one byte per character in its locale encoding, which the reference decodes as
# Windows-1252 (../RuffleTrace swf/src/string.rs:145 `encoding_for_version`), so 0xFC is
# `ümlaut` rather than a two-byte UTF-8 pair the file's version cannot carry.
label_edges = (tag(43, b'same\0') + tag(1) +
               tag(43, b'\xfcmlaut\0') + tag(1) +
               tag(43, b'same\0') + tag(1))
(out/'label-edge-demo.swf').write_bytes(swf(movie(label_edges, 3)))
sprite_labels = (tag(39, u16(50) + u16(2) + tag(43, b'child-start\0') + tag(1) +
                     tag(43, b'child-end\0' + bytes([1])) + tag(1) + tag(0)))
(out/'sprite-label-demo.swf').write_bytes(
    swf(movie(tag(9, bytes([24, 34, 52])) + sprite_labels +
              tag(26, bytes([6]) + u16(1) + u16(50) + matrix(2000, 2000)) + tag(1))))
sprite_background = tag(39, u16(52) + u16(1) + tag(9, bytes([18, 36, 54])) + tag(1) + tag(0))
(out/'sprite-background-demo.swf').write_bytes(
    swf(movie(sprite_background + tag(26, bytes([6]) + u16(1) + u16(52) + matrix(2000, 2000)) + tag(1))))
bad_sprite_label = tag(39, u16(51) + u16(1) + tag(43, b'unterminated') + tag(1) + tag(0))
(out/'bad-sprite-label-demo.swf').write_bytes(
    swf(movie(tag(9, bytes([24, 34, 52])) + bad_sprite_label +
              tag(26, bytes([6]) + u16(1) + u16(51) + matrix(2000, 2000)) + tag(1))))
# Large producer files may contain an isolated malformed nested label after
# otherwise valid opaque metadata. The runtime should retain the movie in its
# bounded degraded path once the source is large enough.
large_bad_sprite_label = (tag(1002, b'producer-metadata' * 900) * 80 +
                          bad_sprite_label + tag(1))
(out/'large-bad-sprite-label-demo.swf').write_bytes(
    swf(movie(large_bad_sprite_label)))
medium_bad_sprite_label = (tag(1002, b'producer-metadata' * 900) * 20 +
                           bad_sprite_label + tag(1))
(out/'medium-bad-sprite-label-demo.swf').write_bytes(
    swf(movie(medium_bad_sprite_label)))
# A one-frame parent must not freeze an animated child.
child=tag(26,bytes([6])+u16(1)+u16(1)+matrix(0,0))+tag(1)+tag(26,bytes([5])+u16(1)+matrix(2000,0))+tag(1)+tag(0)
sprite=tag(39,u16(2)+u16(2)+child)
(out/'animated-child.swf').write_bytes(swf(movie(base+sprite+tag(26,bytes([6])+u16(1)+u16(2)+matrix(2000,2000))+tag(1))))
(out/'as3-timeline.swf').write_bytes(swf(movie(tag(69,u32(8))+base+tag(26,bytes([6])+u16(1)+u16(1)+matrix(2000,2000))+tag(1))))
(out/'missing-character.swf').write_bytes(swf(movie(tag(26,bytes([6])+u16(1)+u16(99)+matrix(0,0))+tag(1))))
cycle=tag(39,u16(2)+u16(1)+tag(26,bytes([6])+u16(1)+u16(2)+matrix(0,0))+tag(1)+tag(0))
(out/'cyclic-sprite.swf').write_bytes(swf(movie(cycle+tag(26,bytes([6])+u16(1)+u16(2)+matrix(0,0))+tag(1))))
(out/'duplicate-character.swf').write_bytes(swf(movie(tag(32,square())+tag(32,square())+tag(1))))
# Optional producer/debug tags are metadata, not unsupported runtime content.
product_info = (u32(1) + u32(2) + bytes([3, 4]) +
                struct.pack('<Q', 5) + struct.pack('<Q', 6))
product_debug = (tag(41, product_info) + tag(9, bytes([12, 34, 56])) +
                 tag(63, bytes(range(16))) + tag(1))
(out/'producer-debug-metadata-demo.swf').write_bytes(swf(movie(product_debug)))
(out/'bad-product-info-short-demo.swf').write_bytes(
    swf(movie(tag(41, product_info[:-1]) + tag(1))))
(out/'bad-product-info-trailing-demo.swf').write_bytes(
    swf(movie(tag(41, product_info + b'\0') + tag(1))))
(out/'bad-debug-id-short-demo.swf').write_bytes(
    swf(movie(tag(63, bytes(range(15))) + tag(1))))
(out/'bad-debug-id-trailing-demo.swf').write_bytes(
    swf(movie(tag(63, bytes(range(16)) + b'\0') + tag(1))))
(out/'bad-script-limits-short-demo.swf').write_bytes(
    swf(movie(tag(65, u16(256) + u16(15)[:-1]) + tag(1))))
(out/'bad-script-limits-trailing-demo.swf').write_bytes(
    swf(movie(tag(65, u16(256) + u16(15) + b'\0') + tag(1))))
(out/'bad-set-tab-index-short-demo.swf').write_bytes(
    swf(movie(tag(66, u16(3) + u16(1)[:-1]) + tag(1))))
(out/'bad-set-tab-index-trailing-demo.swf').write_bytes(
    swf(movie(tag(66, u16(3) + u16(1) + b'\0') + tag(1))))
# DefineButton state record with a valid up/hit character and a tiny stop action.
button_state = legacyButton(41, 1)
(out/'button-state-record-demo.swf').write_bytes(
    swf(movie(tag(32, square()) + tag(7, button_state) +
              tag(26, bytes([6]) + u16(1) + u16(41) + matrix(2000, 2000)) + tag(1))))
(out/'button-state-truncated-demo.swf').write_bytes(
    swf(movie(tag(7, u16(42) + bytes([0x09, 1])) + tag(1))))
# Legacy DefineButton records may end at the tag boundary without a zero
# terminator; retain the valid state decoded before the boundary.
unterminated_button_state = u16(43) + bytes([0x09]) + u16(1) + u16(1) + matrix(0, 0)
(out/'button-state-unterminated-demo.swf').write_bytes(
    swf(movie(tag(32, square()) + tag(7, unterminated_button_state) +
              tag(26, bytes([6]) + u16(1) + u16(43) + matrix(2000, 2000)) + tag(1))))
nested_button_sprite = tag(39, u16(70) + u16(1) +
                           tag(26, bytes([6]) + u16(1) + u16(41) + matrix(0, 0)) + tag(1) + tag(0))
(out/'button-state-nested-demo.swf').write_bytes(
    swf(movie(tag(32, square()) + tag(7, button_state) + nested_button_sprite +
              tag(26, bytes([6]) + u16(1) + u16(70) + matrix(2000, 2000)) + tag(1))))
# Button hit testing must follow the authored filled outline, not only its
# rectangular bounds. The far lower-right corner lies inside the bounds but
# outside this triangular hit-state shape.
triangle_bits = Bits(); triangle_bits.put(1, 4); triangle_bits.put(0, 4)
triangle_bits.put(0, 1); triangle_bits.put(5, 5)
triangle_bits.put(1, 5); triangle_bits.put(0, 1); triangle_bits.put(0, 1)
triangle_bits.put(1, 1)
for dx, dy in ((800, 0), (-400, 800), (-400, -800)):
    n = max(abs(dx).bit_length() + 1, abs(dy).bit_length() + 1)
    triangle_bits.put(1, 1); triangle_bits.put(1, 1); triangle_bits.put(n - 2, 4)
    triangle_bits.put(1, 1); triangle_bits.put(dx, n); triangle_bits.put(dy, n)
triangle_bits.put(0, 6)
triangle_shape = (u16(2) + rect(0, 800, 0, 800) + bytes([1, 0, 240, 40, 40, 255, 0]) +
                  triangle_bits.data())
triangle_hit_record = bytes([0x08]) + u16(2) + u16(1) + matrix(0, 0) + bytes([0])
triangle_hit_demo = (tag(32, triangle_shape) +
                     button2_tag(126, triangle_hit_record, []) +
                     tag(26, bytes([6]) + u16(1) + u16(126) + matrix(2000, 2000)) + tag(1))
(out/'button2-hit-outline-demo.swf').write_bytes(swf(movie(triangle_hit_demo, 2)))
# A button can contain several visual-state characters. Render every matching
# record at its authored local transform and depth, not just the first one.
button_render_records = (
    bytes([0x01]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0]) +
    bytes([0x01]) + u16(2) + u16(2) + matrix(1600, 0) + bytes([0]))
button_render_demo = (tag(32, square()) + tag(32, square(240, 40, 40, 2)) +
                      button2_tag(107, button_render_records, []) +
                      tag(26, bytes([6]) + u16(1) + u16(107) + matrix(2000, 2000)) +
                      tag(1))
(out/'button2-render-records-demo.swf').write_bytes(swf(movie(button_render_demo)))
# Button visual state belongs to each display-list placement. Reusing one
# DefineButton2 character at two depths must not make its unhovered sibling
# display the OverUp state when the pointer enters only one instance.
button_instance_up = bytes([0x01]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0])
button_instance_over = bytes([0x02]) + u16(2) + u16(2) + matrix(0, 0) + bytes([0])
button_instance_hit = bytes([0x08]) + u16(3) + u16(3) + matrix(0, 0) + bytes([0])
button_instance_tags = (
    tag(32, square(240, 40, 40, 1)) +
    tag(32, square(40, 220, 40, 2)) +
    tag(32, square(40, 40, 240, 3)) +
    button2_tag(120, button_instance_up + button_instance_over + button_instance_hit, []) +
    tag(26, bytes([6]) + u16(1) + u16(120) + matrix(2000, 2000)) +
    tag(26, bytes([6]) + u16(2) + u16(120) + matrix(6000, 2000)) +
    tag(1))
(out/'button2-per-instance-hover-state-demo.swf').write_bytes(
    swf(movie(button_instance_tags), version=4))
# Stage viewport clipping is distinct from clip-depth masks: the square crosses
# the SWF stage's lower edge and must not paint into the letterbox in a tall
# render target.
stage_edge_clip = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                   tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 10600)) + tag(1))
(out/'stage-edge-clip-demo.swf').write_bytes(swf(movie(stage_edge_clip)))

# AVM1 local levels load quietly: the host stage stays clear until the timeline
# navigates into a level (vanilla parks the loaded level clip at frame 0 with
# frame-1 tags unapplied, RuffleTrace loader.rs:1791/movie_clip.rs:399, and the
# stage never auto-advances it). Higher level numbers stack in front once
# navigated. Each opaque square occupies the same point so the final pixel
# identifies the visible level: red host-only, green once level3 is navigated.
def level_stack_movie(red, green, blue):
    return movie(tag(32, square(red, green, blue)) +
                 tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'stack-level2-demo.swf').write_bytes(swf(level_stack_movie(40, 80, 240)))
# The level's OWN authored `gotoAndPlay`: AVM1 `ActionGotoFrame` (0x81,
# `docs/avm1-action-catalog.json:1281` `ActionGotoFrame`) executed by a DoAction on this level's
# frame 3 moves that clip's playhead, so a level that just ticks would fold frame 5's placement
# at a different time than the jumped one. rabbitkiller's mask level is the same construct:
# `maske.swf`'s frame-3 DoAction payload `81 02 00 00 00 06 00` (debug-tmp/PythonTools/SWFWalker
# swf_tag_walker.py, swfOffset=0x0000004c) answers `avm1.clip._level3.currentFrame` 5 in the
# reference against NSR's 9/10, which drew the end-game panel rows over the playfield. This level
# is separate from `stack-level3-demo.swf`, whose one-frame shape `level-stack-root-demo.swf` pins
# in ascending level order in tests/runtime_tests.cpp.
(out/'stack-level3-demo.swf').write_bytes(swf(level_stack_movie(40, 220, 80)))
(out/'level-goto-lvl3-demo.swf').write_bytes(swf(movie(
    tag(32, square(40, 80, 240)) +
    tag(26, bytes([0x26]) + u16(1) + u16(1) + matrix(2000, 2000) + b'child\0') +
    # The host writes _level3._x=0 after loading this level. Its frame-1 block
    # writes _x=77, so the final value proves the level block ran later in the
    # same host action sequence rather than synchronously inside the load tag.
    doAction(avm1_long_action(0x96, b'\0\0') +
             avm1_long_action(0x96, b'\0' + b'0\0') +
             avm1_long_action(0x96, b'\0' + b'77\0') + bytes([0x23]) +
             avm1_long_action(0x8a, u16(1) + bytes([0]))) +
    tag(1) +
    tag(32, square(red=40, green=220, blue=80, shape_id=2)) + tag(1) +
    doAction(avm1_long_action(0x81, u16(6)) + bytes([0x06, 0])) + tag(1) +
    tag(1) +
    tag(26, bytes([6]) + u16(3) + u16(2) + matrix(7000, 2000)) + tag(1) +
    tag(1) + tag(1), frames=7), version=4))
level_stack_actions = (avm1_long_action(0x83, b'stack-level2-demo.swf\0_level2\0') +
                       avm1_long_action(0x83, b'stack-level3-demo.swf\0_level3\0'))
level_stack_root = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                    tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) +
                    doAction(level_stack_actions) + tag(1))
(out/'level-stack-root-demo.swf').write_bytes(swf(movie(level_stack_root)))
level_stack_request_actions = (
    avm1_long_action(0x8b, b'_level2\0') + avm1_long_action(0x81, u16(0)) +
    bytes([0x06]) +
    avm1_long_action(0x8b, b'_level3\0') + avm1_long_action(0x81, u16(0)) +
    bytes([0x06, 0]))
level_stack_request_root = (
    tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
    tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) +
    doAction(level_stack_actions) + tag(1) +
    doAction(level_stack_request_actions) + tag(1))
(out/'level-stack-request-demo.swf').write_bytes(
    swf(movie(level_stack_request_root, frames=2)))

# ClipEventMouseMove is a broadcast movie-clip event: an onClipEvent(mouseMove)
# handler runs for each placed clip when the pointer moves, regardless of which
# loaded level is visually above it (ActionScript 2.0 Language Reference,
# docs/swf-spec-19.txt:1346). Both markers cover the same point. The Level-3
# handler must not consume the event before the host's `_root.hostMarker` handler.
mousemove_marker_action = avm1_long_action(0x81, u16(1)) + bytes([0])
def mousemove_marker_sprite(sprite_id):
    return swf_builder.addDefineSprite(
        sprite_id, 2,
        tag(32, square(shape_id=1)) +
        swf_builder.addPlaceObject2(1, 1) +
        doAction(bytes([0x07, 0])) + tag(1) + tag(1) + swf_builder.addEnd())

mousemove_level_root = (
    mousemove_marker_sprite(2) +
    swf_builder.addPlaceObject2(
        1, 2, name='levelMarker',
        clip_actions=clip_actions([(0x0008, mousemove_marker_action)], version=6)) +
    tag(1))
(out/'loaded-level-mousemove-level.swf').write_bytes(
    swf(movie(mousemove_level_root), version=6))
mousemove_host_actions = (
    avm1_long_action(0x83, b'loaded-level-mousemove-level.swf\0_level3\0') +
    avm1_long_action(0x8b, b'_level3\0') +
    avm1_long_action(0x81, u16(0)) + bytes([0x06]) +
    avm1_long_action(0x8b, b'\0') + bytes([0]))
mousemove_host_root = (
    mousemove_marker_sprite(2) +
    swf_builder.addPlaceObject2(
        1, 2, name='hostMarker',
        clip_actions=clip_actions([(0x0008, mousemove_marker_action)], version=6)) +
    doAction(mousemove_host_actions) + tag(1) + tag(1) * 4)
(out/'loaded-level-mousemove-demo.swf').write_bytes(
    swf(movie(mousemove_host_root, frames=5), version=6))

# Mouse clip events propagate from the topmost sibling down. The later, deeper
# clip runs first, then the lower clip overwrites the shared root marker.
# This pins the sibling order used by RabbitKiller's overlapping Wanze/timer
# ClipEventMouseMove handlers (Wanze is at the higher depth).
def mousemove_order_action(value):
    return (avm1_long_action(0x96, b'\0_root.mouseOrder\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value)) +
            bytes([0x1d, 0]))
mousemove_order_low = swf_builder.addDefineSprite(
    3, 1, swf_builder.addPlaceObject2(1, 1) + tag(1) + swf_builder.addEnd())
mousemove_order_high = swf_builder.addDefineSprite(
    4, 1, swf_builder.addPlaceObject2(1, 1) + tag(1) + swf_builder.addEnd())
mousemove_order_root = (
    tag(32, square(shape_id=1)) + mousemove_order_low + mousemove_order_high +
    doAction(avm1_long_action(0x96, b'\0_root.mouseOrder\0') +
             avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
             bytes([0x1d, 0])) +
    swf_builder.addPlaceObject2(
        1, 3, name='low', clip_actions=clip_actions(
            [(0x0008, mousemove_order_action(1))], version=6)) +
    swf_builder.addPlaceObject2(
        2, 4, name='high', clip_actions=clip_actions(
            [(0x0008, mousemove_order_action(2))], version=6)) + tag(1))
(out/'avm1-sibling-mousemove-order-demo.swf').write_bytes(
    swf(movie(mousemove_order_root, frames=1), version=6))

# A loaded level clip answers the debug `width`/`height` pair from its OWN attached display
# list at its current frame: rabbitkiller's `level2.swf` places nothing on its root frame 1
# (its first DefineShape comes after the fourth ShowFrame) and its playhead stays parked
# there, so the reference answers `_level2.width`/`height` 0 while NSR folded a later frame.
# The level's OWN authored Stop: AVM1 `Stop` (0x07, `docs/avm1-action-catalog.json:1313`
# `Stop`, no operands) executed by a DoAction on the level's frame 2 parks that clip's playhead
# four frames short of its timeline, so a level parked at its LAST frame (NSR's clamp) and a
# cycling level (the reference before this gate) both answer differently from the Stop park.
# rabbitkiller's panel level proves the cost: `_level10` has 108 frames but the reference parks
# at `avm1.clip._level10.currentFrame` 4 with `playing` still 1.
empty_first_level2 = swf(movie(tag(1) +
                    tag(1) +
                    tag(1) +
                    tag(1) +
                    tag(32, square(40, 80, 240)) +
                    tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) +
                    doAction(bytes([0x07])) +
                    tag(1) +
                    tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) +
                    tag(1), frames=6), version=4)
(out/'stack-empty-lvl2-demo.swf').write_bytes(empty_first_level2)
empty_level_stack_actions = (avm1_long_action(0x83, b'stack-empty-lvl2-demo.swf\0_level2\0') +
                             avm1_long_action(0x83, b'level-goto-lvl3-demo.swf\0_level3\0') +
                             avm1_long_action(0x8b, b'_level3\0') +
                             avm1_long_action(0x96, b'\0_x\0') +
                             avm1_long_action(0x96, b'\0' + b'0\0') +
                             bytes([0x1d]) + avm1_long_action(0x8b, b'\0'))
empty_level_stack_root = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                          tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) +
                          doAction(empty_level_stack_actions) + tag(1) + tag(1) + tag(1) + tag(1) + tag(1) + tag(1) + tag(1))
# The host loops FIVE frames against a three-frame level, so a level clip that wrapped instead
# of parking at its authored last frame would answer 1/2/3 again on the later stages while the
# reference stays at 3 (`docs/swf-spec-19.txt:1157-1163` `Play frame: ... stays on the last
# frame`; rabbitkiller's `_level2`/`_level3` answered 87/88 against 1/1 because NSR wrapped
# them, drawing end-game panel rows over the playfield).
(out/'level-empty-first-frame-demo.swf').write_bytes(
    swf(movie(empty_level_stack_root, frames=8), version=4))

# rabbitkiller's host frame both PLACES a sprite and ends its action stream with the authored
# Play/Stop pairs plus a trailing Stop aimed at the root. The reference runs the placed sprite's
# frame-1 script at its authored position, BEFORE that later Stop, so the sprite's own counter
# still answers; NSR runs the trailing Stop ahead of the placed clip's script, so the placed
# clip's frame actions never land in that host frame (the duel's missing `_root.schild` script at
# trace index 27, which is what froze the rabbits and chickens). Single host frame on purpose:
# a stopped host never loops, so this fixture cannot be folded into level-empty-first-frame-demo
# and its multi-frame pins.
stop_child_bump = clip_bump('schildHit')
stop_child_sprite = (u16(90) + u16(2) +
                     doAction(stop_child_bump) + tag(1) +
                     tag(32, square(red=40, green=220, blue=80, shape_id=2)) + tag(1) + tag(0))
# Frames 2 and 3 carry child-only navigation actions. The root's frame-1 action list below ends with
# one ActionEnd after its root-targeted Stop; the child continues through the player's clip list, while
# the stopped root never advances to those later host frames.
stop_child_nav = (avm1_long_action(0x8b, b'_root.schild\0') +
                  avm1_long_action(0x81, u16(0)) + bytes([0x06, 0]))
# ActionEnd belongs only at the end of this list. An End after either Play would make the later level
# navigation and the root Stop unreachable.
stop_host_actions = (avm1_long_action(0x83, b'stack-level3-demo.swf\0_level3\0') +
                     avm1_long_action(0x8b, b'_level3\0') + avm1_long_action(0x81, u16(0)) +
                     bytes([0x06]) +
                     avm1_long_action(0x8b, b'_level2\0') + avm1_long_action(0x81, u16(0)) +
                     bytes([0x06]) +
                     avm1_long_action(0x8b, b'\0') +
                     bytes([0x07, 0]))
stop_host_root = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                  tag(39, stop_child_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(90) + matrix(2000, 2000) + b'schild\0') +
                  doAction(stop_host_actions) + tag(1) +
                  doAction(stop_child_nav) + tag(1) + doAction(stop_child_nav) + tag(1))
(out/'stop-after-placed-child-demo.swf').write_bytes(
    swf(movie(stop_host_root, frames=3), version=4))
# RabbitKiller's menu loop: EVERY host frame's action block re-`getURL`s the same level and then navigates it
# (`SetTarget _level3` 0x8b, `GotoFrame 0` 0x81, `Play` 0x06), and the host walks several frames before its stream
# ends with the root-aimed `Stop` (0x07 0). The reference replaces the level clip on each load (`../RuffleTrace
# core/src/avm1/activation.rs:1298 get_or_create_level plus load_movie_into_clip`, `loader.rs:1794 replace_with_
# movie`, which resets `current_frame` to 0 and sets the PLAYING flag at `movie_clip.rs:391-404`) yet its entry
# counter only bumps while the clip plays (`movie_clip.rs:454-472`), so the level's clock stays near its own
# timeline length while the host's root stops; NSR drew 88 against the reference's 4 on the game. Values below
# come from the reference worker on this fixture.
menu_level_actions = (avm1_long_action(0x83, b'stack-level3-demo.swf\0_level3\0') +
                      avm1_long_action(0x8b, b'_level3\0') + avm1_long_action(0x81, u16(0)) +
                      bytes([0x06, 0]))
menu_host_root = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                  doAction(menu_level_actions) + tag(1) +
                  doAction(menu_level_actions) + tag(1) +
                  doAction(menu_level_actions + bytes([0x07, 0])) + tag(1))
(out/'menu-loop-level-reload-demo.swf').write_bytes(
    swf(movie(menu_host_root, frames=3), version=4))
# SWF 5 regression: a same-block SetTarget to an asynchronously loading
# `_level3` must not fall back to the host root for its following GotoFrame.
(out/'menu-loop-level-reload-swf5-demo.swf').write_bytes(
    swf(movie(menu_host_root, frames=3), version=5))
# A stage stopped by a root-aimed Stop (0x07) accumulates no player frames, so a loaded level
# stops being credited and its clock freezes until an authored GotoAndPlay (0x81) restarts the
# stage (`../RuffleTrace core/src/player.rs:559-565` returns before `frame_accumulator += time
#` when `is_playing()` is false; `../RuffleTrace core/src/avm1/execution.rs` action_goto_and_pla
# y calls `play()` on the target clip, and `movie_clip.rs:3375-3416 stop()` cleared only the STAG
# E clip here). rabbitkiller is this shape: its menu root walks to its last frame, its `getURL`e
# d levels answer 4-8 there, and only the click's goto restarts them (its `_level10` later reach
# es 88). Frame 2 carries the root Stop and frame 3 the restart goto, so the schedule below can
# show the freeze and the resumption in one run.
stopped_stage_actions = (avm1_long_action(0x83, b'stack-level3-demo.swf\0_level3\0') +
                         avm1_long_action(0x8b, b'_level3\0') + bytes([0x06, 0]))
stopped_stage_root = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                      doAction(stopped_stage_actions) + tag(1) +
                      doAction(bytes([0x07, 0])) + tag(1) +
                      doAction(avm1_long_action(0x81, u16(1))) + tag(1))
(out/'stopped-stage-level-freeze-demo.swf').write_bytes(
    swf(movie(stopped_stage_root, frames=3), version=4))

# A stopped loaded-level root remains a member of the player's AVM1 execution
# list, as do its already placed child clips. The level root's Stop parks only
# its own playhead; the three-frame `runner` clip must continue to receive
# player-frame entries. This isolates the distinction from the host root's
# frame credit and the loaded level root's own frame-entry counter.
stopped_level_child = swf_builder.addDefineSprite(108, 3,
    swf_builder.addPlaceObject2(depth=1, character_id=1, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() +
    swf_builder.addPlaceObject2(depth=2, character_id=2, x=800) +
    swf_builder.addShowFrame() +
    swf_builder.addRemoveObject2(depth=2) +
    swf_builder.addShowFrame() + swf_builder.addEnd())
stopped_level_tags = (tag(32, square(red=240, shape_id=1)) +
                      tag(32, square(blue=235, shape_id=2)) +
                      stopped_level_child +
                      swf_builder.addPlaceObject2(depth=1, character_id=108,
                                                  name=b'runner') +
                      swf_builder.addDoAction(swf_builder.addStop()) +
                      tag(1) + tag(1) + tag(1))
(out/'stopped-level-child-clock.swf').write_bytes(
    swf(movie(stopped_level_tags, frames=3), version=4))
stopped_level_host_actions = (
    avm1_long_action(0x83, b'stopped-level-child-clock.swf\x00_level3\x00') +
    avm1_long_action(0x8b, b'_level3\x00') +
    avm1_long_action(0x81, u16(0)) + swf_builder.addPlay() +
    avm1_long_action(0x8b, b'\x00'))
stopped_level_host = (doAction(stopped_level_host_actions) + tag(1) +
                      doAction(swf_builder.addStop()) + tag(1) + tag(1) + tag(1))
(out/'stopped-loaded-level-child-clock-demo.swf').write_bytes(
    swf(movie(stopped_level_host, frames=4), version=4))

# A host can navigate a loaded level to a frame that places a child after that
# level has already had its player-frame pass. Ruffle runs the child's frame-1
# actions from the placement during the same player frame; the host root's Stop
# does not defer the newly placed child's entry to the next pass.
reentered_level_child = tag(
    39, u16(180) + u16(1) + swf_builder.addPlaceObject2(1, 181) +
    doAction(swf_builder.addStop()) + tag(1) + tag(0))
reentered_level_tags = (
    tag(32, square(shape_id=181)) + reentered_level_child + tag(1) +
    swf_builder.addPlaceObject2(1, 180, name="newChild") + tag(1))
(out/'reentered-level-child-stop.swf').write_bytes(
    swf(movie(reentered_level_tags, frames=2), version=4))
reentered_level_load = avm1_long_action(
    0x83, b'reentered-level-child-stop.swf\x00_level3\x00')
reentered_level_nav = (
    avm1_long_action(0x8b, b'_level3\x00') +
    avm1_long_action(0x81, u16(1)) + swf_builder.addPlay() +
    avm1_long_action(0x8b, b'\x00'))
reentered_level_host = (
    doAction(reentered_level_load) + tag(1) +
    doAction(reentered_level_nav + swf_builder.addStop()) + tag(1) + tag(1))
(out/'host-reenter-level-child-entry-demo.swf').write_bytes(
    swf(movie(reentered_level_host, frames=3), version=4))
# The keeper for rabbitkiller's menu frame: a host frame places a sprite and THEN runs a DoAction that
# loads a level and navigates it, and the STOP belongs to the LEVEL's own stream, not the host's (`../Ru
# ffleTrace core/src/avm1/display_object/movie_clip.rs:1574-1580` instantiates a placed child and runs i
# ts frame-1 tags at the placing tag, `core/src/avm1/runtime.rs:510-524` walks the clip execution list i
# n list order, and `core/src/avm1/activation.rs:395-406` initialises the pool's `target_clip` to the po
# ol's base clip so a Stop inside the LEVEL's stream stops that level). rabbitkiller shows this as its st
# age running the placed sprite's `opcode=0x96` at trace index 27 with its Stop landing on `_level3.time
# r`, while NSR froze every level animation (`avm1.clip._level2.frameEntries` 88-90 against the referenc
# e's 4-8). The host stream is the proven-decodable one from stop-after-placed-child-demo with the trai
# ling root-aimed Stop removed; `walk-order-stop-level.swf` carries the Stop in its own frame instead.
walk_stop_level_root = (tag(9, bytes([200, 20, 20])) +
                        tag(32, square(30, 120, 120, shape_id=3)) +
                        doAction(bytes([0x07, 0])) + tag(1))
(out/'walk-order-stop-level.swf').write_bytes(
    swf(movie(walk_stop_level_root, frames=1), version=4))
walk_host_actions = (avm1_long_action(0x83, b'walk-order-stop-level.swf\0_level3\0') +
                     avm1_long_action(0x8b, b'_level3\0') + avm1_long_action(0x81, u16(0)) +
                     bytes([0x06, 0]))
walk_host_root = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                  tag(39, stop_child_sprite) +
                  tag(26, bytes([0x26]) + u16(1) + u16(90) + matrix(2000, 2000) + b'schild\0') +
                  doAction(walk_host_actions) + tag(1) + tag(1) + tag(1))
(out/'host-walk-order-level-stop-demo.swf').write_bytes(
    swf(movie(walk_host_root, frames=3), version=4))
# RabbitKiller's shape as a gate: the host re-`getURL`s the SAME level file AND re-navigates it (`SetTarg
# et _level3` + `GotoFrame 0` + `Play`) on EVERY frame, five frames deep. The reference answers `_level3.
# frameEntries` that stops growing while `_level3.currentFrame` keeps being re-armed, whereas NSR's count
# er follows the host frames (rabbitkiller itself reads 88-90 against 4-8, `duel-lvlstop.probe.txt`). Pi
# ns for this fixture come from the reference's own sweep replay, never from NSR.
reget_host_root = (tag(9, bytes([17, 41, 63])) + tag(32, square(250, 30, 30)) +
                  doAction(walk_host_actions) + doAction(walk_host_actions) +
                  doAction(walk_host_actions) + doAction(walk_host_actions) + tag(1))
(out/'host-regeturl-level-demo.swf').write_bytes(
    swf(movie(reget_host_root, frames=5), version=4))
# Same gate, widened to the entry-count rule: the level is LOADED once (host frame 1) and then
# re-navigated (`SetTarget _level3` + `GotoFrame 0` + `Play`) on every later host frame, and this
# time the level never runs a Stop, so its OWN playing flag stays set. The reference's clip
# execution list enters that level once per host player frame and `../RuffleTrace core/src/display_
# object/movie_clip.rs:465-470` accrues `avm1_frame_entries` only inside `if self.playing()`, so the
# entries climb with the host frames while a stopped level's stay put; NSR instead climbs its level
# counter with `advanceFrames(credit)` (src/avm_session_playhead.cpp:933), which rabbitkiller shows as
# `_level2.frameEntries` 88-90 against the reference's 4-8 (`debug-tmp/duel-lvlstop.probe.txt`). The
# level here has three real frames and no Stop, so the clock also keeps walking.
# Each level frame carries its own square at a different x extent, so the level clip's content
# bounds (`avm1.clip._level3.width`/`height`) move with the frame: the reference re-presents the
# destination frame on every host re-navigation, so the bounds keep answering the frame's own box
# rather than an empty clip. NSR answering 0 is rabbitkiller's `_level2.width`/`height` 0 against
# 559.1/122.75 (debug-tmp/duel-rk-lvlhost.txt).
walk_playing_level_root = (tag(9, bytes([200, 20, 20])) +
                           tag(32, square(red=220, shape_id=95)) +
                           tag(26, bytes([6]) + u16(1) + u16(95) + matrix(12000, 12000)) +
                           tag(1) +
                           tag(32, square(red=20, shape_id=96)) +
                           tag(26, bytes([6]) + u16(2) + u16(96) + matrix(20000, 4000)) +
                           tag(1) +
                           tag(32, square(red=90, shape_id=97)) +
                           tag(26, bytes([6]) + u16(3) + u16(97) + matrix(28000, 2000)) +
                           tag(1) + tag(1))
reget_level_load = (avm1_long_action(0x83, b'level-nav-continues-playing.swf\0_level3\0') +
                    avm1_long_action(0x8b, b'_level3\0') + avm1_long_action(0x81, u16(0)) +
                    bytes([0x06, 0]))
reget_level_actions = (avm1_long_action(0x8b, b'_level3\0') + avm1_long_action(0x81, u16(0)) +
                      bytes([0x06, 0]))
(out/'level-nav-continues-playing.swf').write_bytes(
    swf(movie(walk_playing_level_root, frames=3), version=4))
reget_playing_root = (tag(9, bytes([17, 41, 63])) + tag(32, square(250, 30, 30)) +
                     doAction(reget_level_load) + doAction(reget_level_actions) +
                     doAction(reget_level_actions) + doAction(reget_level_actions) + tag(1))
(out/'host-regeturl-level-playing-demo.swf').write_bytes(
    swf(movie(reget_playing_root, frames=5), version=4))
# The park must PRESENT the parked frame: rabbitkiller's `_level2` parks at its own last frame (NSR
# answers `clock=23 tick=4 paused=1` in the credit walk) with `avm1.clip._level2.childCount` 15, `width`
# 533.4 and `height` 139.05 in the reference against NSR's 0/0/0, and the NSR_TRACE_LEVEL_PLACEMENT
# digest shows its root still carrying only the eight FRAME-1 children with NONE placed (debug-tmp/duel
# -audit/rabbitkiller/nsr-fpr.worker.log, debug-tmp/duel-rk-fkr.txt) - no unplace path fires at all (deb
# ug-tmp/duel-rk-ut.txt), so the parked frame's OWN placements are never bound. `park-place-level.swf`
# places one square per frame at a different x extent and parks with the level's OWN Stop (0x07, docs/a
# vm1-action-catalog.json:1313) ON the frame that places, so the parked frame is a frame with content:
# the reference presents that frame's display list (the placements from the frames it walked stay on th
# e list, ../RuffleTrace core/src/display_object/container.rs:582 mutated only by PlaceObject/RemoveObj
# ect, and `stop` parks with `goto_frame` which preserves the survivors, core/src/display_object/movie_
# clip.rs:3375-3416). Pins come from the reference worker's own answer (debug-tmp/duel-audit/park-place
# /ruffle-park-place-p1.json).
# Each level frame ENDS with the level's OWN `ActionGotoFrame`+`Play` pair (0x81 0x06,
# docs/avm1-action-catalog.json:1281) exactly as rabbitkiller's `level2.swf` does (the duel trace
# shows that pair at `offset=0 opcode=0x81`/`offset=5 opcode=0x06` for `_level2` on EVERY visit,
# debug-tmp/duel-rk-navdisp.txt), so the level walks itself to its last real frame instead of wai
# ting for the stage; frame 4 then places a WIDE square and stops on that same frame, which is th
# e parked frame with content.
park_place_level = swf(movie(tag(1) +
                         tag(32, square(shape_id=111)) +
                         tag(26, bytes([6]) + u16(1) + u16(111) + matrix(12000, 2000)) +
                         doAction(avm1_long_action(0x81, u16(1)) + bytes([0x06, 0])) +
                         tag(1) +
                         tag(32, square(shape_id=112)) +
                         tag(26, bytes([6]) + u16(2) + u16(112) + matrix(20000, 4000)) +
                         doAction(avm1_long_action(0x81, u16(2)) + bytes([0x06, 0])) +
                         tag(1) +
                         tag(32, square(shape_id=113)) +
                         tag(26, bytes([6]) + u16(3) + u16(113) + matrix(28000, 6000)) +
                         doAction(avm1_long_action(0x81, u16(3)) + bytes([0x06, 0])) +
                         tag(1) +
                         tag(32, square(red=200, shape_id=114)) +
                         tag(26, bytes([6]) + u16(4) + u16(114) + matrix_scale(200, 100, 12000, 2000)) +
                         doAction(bytes([0x07])) +
                         tag(1), frames=5), version=4)
(out/'park-place-level.swf').write_bytes(park_place_level)
park_host_load = (avm1_long_action(0x83, b'park-place-level.swf\0_level2\0') +
                  avm1_long_action(0x8b, b'_level2\0') + avm1_long_action(0x81, u16(0)) +
                  bytes([0x06, 0]))
# ONE navigation, then host frames only: the level walks its own frames and parks at its
# OWN Stop, exactly as rabbitkiller's `_level2` does after the menu click (NSR clock 23, tick 4, paused
# 1). A re-navigation every frame would pin the re-arm rule `host-regeturl-level-demo` already covers.
park_host_root = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                  doAction(park_host_load) + tag(1) + tag(1) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'host-park-place-level-demo.swf').write_bytes(
    swf(movie(park_host_root, frames=5), version=4))

# RabbitKiller's LEVEL frame shape as a gate: its `_level3` frame-1 block STARTS with WaitForFrame
# followed by the Push actions and the SetFrame (`>> 48 ruf: offset=0 opcode=0x8a target=_level3`,
# then `0x96` at offsets 6 and 26 and `0x1d` at 32, debug-tmp/duel-rk-navdisp.txt), so the level's OWN
# stream decides whether that frame runs, while NSR re-runs the level's frame-1 block once per elapsed
# host visit instead of once per host navigation (NSR repeats its `offset=0 opcode=0x81` nav pair to
# trace index 88 with `avm1.clip._level2.frameEntries` 90 against the reference's 8). The host re-`getURL`s
# and re-navigates the SAME level on every one of its four frames like host-regeturl-level-playing-demo,
# and the level's frame 1 waits for a frame the level DOES have so the wait is satisfied and the level
# advances by itself. Pins come from the reference's own sweep replay, never from NSR.
wait_level_root = (tag(9, bytes([11, 22, 33])) +
                   doAction(avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
                            avm1_long_action(0x8a, u16(1) + bytes([1])) + bytes([0x06])) +
                   tag(32, square(shape_id=101)) +
                   tag(26, bytes([6]) + u16(1) + u16(101) + matrix(12000, 4000)) + tag(1) +
                   tag(32, square(red=200, shape_id=102)) +
                   tag(26, bytes([6]) + u16(2) + u16(102) + matrix(20000, 4000)) + tag(1) +
                   tag(1))
(out/'wait-frame-level.swf').write_bytes(
    swf(movie(wait_level_root, frames=3), version=4))
wait_nav_actions = (avm1_long_action(0x8b, b'_level3\0') + avm1_long_action(0x81, u16(0)) +
                    bytes([0x06, 0]))
wait_host_root = (tag(9, bytes([17, 41, 63])) + tag(32, square(250, 30, 30)) +
                  doAction(avm1_long_action(0x83, b'wait-frame-level.swf\0_level3\0') + wait_nav_actions) + tag(1) +
                  doAction(wait_nav_actions) + tag(1) + doAction(wait_nav_actions) + tag(1) +
                  doAction(wait_nav_actions) + tag(1))
(out/'host-regeturl-wait-frame-level-demo.swf').write_bytes(
    swf(movie(wait_host_root, frames=4), version=4))

# WaitForFrame operand SHAPE gate: docs/swf-spec-19.txt:1832-1838 fixes the action as UI16 `Frame` then UI8
  #`SkipCount` with Length always 3, so in a six-frame movie a wait on frame 260 is UNSATISFIED and the two
  #following record (the single `ActionStop` 0x07) must be SKIPPED, so the root KEEPS playing: `avm1.clip._root.
  #playing` stays 1 and its clock keeps crediting. NSR treats EVERY wait as satisfied (its runtime path logs
  #the words satisfied offline WaitForFrame action and never reads the skip count, src/session_avm1_actions_
  #helpers.cpp:2095-2115), so its Stop ran and the root answers `playing` 0. The reference skips it (
  #../RuffleTrace core/src/avm1/activation.rs:2376-2399 discards num_actions_to_skip when frames_loaded <
  #min(exprIndex, header_frames); docs/swf-spec-19.txt:1832-1838 fixes UI16 Frame + UI8 SkipCount). Pins are
  #the reference worker's own answers (debug-tmp/duel-waitoperand-stop.txt).
wait_operand_root = (tag(9, bytes([12, 34, 56])) +
                     tag(32, square(60, 30, 30)) +
                     doAction(avm1_long_action(0x8a, u16(260) + bytes([1])) + bytes([0x07, 0])) +
                     tag(1) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'wait-frame-operand-shape.swf').write_bytes(
    swf(movie(wait_operand_root, frames=6), version=4))

# Progressive root preloading: each frame's WaitForFrame(120) guards Stop, while batches of
# shape definitions make Ruffle's streaming preload budget yield between ShowFrame tags. Early
# frames should see the wait unsatisfied; frame 120 should see it satisfied once that frame is
# actually parsed. This observes both sides of readiness without relying on wall-clock sleeps.
progressive_wait_frame = 150
progressive_actions = (avm1_long_action(0x8a, u16(progressive_wait_frame) + bytes([1])) +
                       bytes([0x07, 0]))
progressive_tags = [tag(9, bytes([14, 28, 42])),
                    doAction(progressive_actions), tag(1)]
progressive_shape_id = 600
for progressive_frame in range(2, 161):
    for _ in range(40):
        progressive_tags.append(tag(32, square(shape_id=progressive_shape_id)))
        progressive_shape_id += 1
    progressive_tags.extend([doAction(progressive_actions), tag(1)])
(out/'progressive-frame-readiness-demo.swf').write_bytes(
    swf(movie(b''.join(progressive_tags), frames=160), version=4))

# Local-file readiness across a large embedded definition. Beermat's frame-2
# preloader is `WaitForFrame(18, 1); GotoFrame(13)`. Adobe Player 32 reports
# `_framesloaded=24` when that action runs for the local SWF, and Ruffle reaches
# the same count in its first preload pass. The first 14 frame boundaries fit
# before a large unused symbol definition; the remaining frames follow it. A
# fixed per-host-frame byte quota therefore invents a temporary network delay
# for an SWF whose full local file is already available.
local_readiness_actions = (avm1_long_action(0x8a, u16(18) + bytes([1])) +
                           avm1_long_action(0x81, u16(13)) + bytes([0x07]))
local_readiness_tags = [tag(9, bytes([18, 36, 54])), tag(1),
                        doAction(local_readiness_actions), tag(1)]
local_readiness_tags.extend(tag(1) for _ in range(12))  # through root frame 14
local_readiness_tags.append(tag(87, u16(300) + u32(0) + bytes(140 * 1024)))
local_readiness_tags.extend(tag(1) for _ in range(10))  # root frames 15 through 24
(out/'local-file-frame-readiness-demo.swf').write_bytes(
    swf(movie(b''.join(local_readiness_tags), frames=24), version=9))

# GotoFrame2 (0x9F) authored INSIDE a placed sprite's own frame-1 stream. docs/swf-spec-19.txt:2284-2300 fixes
# ActionGotoFrame2 as UI8 flags (bit 1 = frame from stack, bit 2 = scene offset from stack) plus an optional UI16
# scene offset, and the action belongs to the CLIP whose stream runs it, not to the stage. ../RuffleTrace
# core/src/avm1/activation.rs:1499 action_goto_frame_2 navigates THAT clip to (stack frame + sceneOffset) with the
# play flag. rabbitkiller authors it three times in `Huhn.swf` at `offset=16` inside `_level3.Huhn` (debug-tmp/duel-
# audit/rabbitkiller/ruffle-ws-t1.normalized.log) while NSR's non-root branch only logs the words ignored target-frame
# navigation (src/session_avm1_actions_helpers.cpp:585), so the sprite never moves and its counter answers the
# authored progression instead. Sprite 90 frame 1 pushes 3 and jumps ITSELF to frame 3, so the reference's
# `avm1.clip._root.ball.currentFrame` leads the sprite's own playhead while NSR trails it (debug-tmp/duel-goto-frame2.txt).
# The jump goes BACKWARDS (frame 4 pushes 2) so a stream that never navigated can only keep
                 #counting to 5 and stay clamped there, while the reference loops 2,3,4,5 and lands elsewhere:
                 #a forward jump to 3 is indistinguishable from ordinary playhead advance at the same tick.
frame2_sprite = (u16(90) + u16(5) +
                 tag(1) +
                 tag(32, square(red=210, green=40, blue=40, shape_id=2)) + tag(1) +
                 tag(32, square(red=40, green=210, blue=40, shape_id=3)) + tag(1) +
                 doAction(avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 2)) +
                          avm1_long_action(0x9f, bytes([1]))) +
                 tag(1) +
                 tag(32, square(red=40, green=40, blue=210, shape_id=4)) + tag(1) + tag(0))
frame2_host_root = (tag(9, bytes([11, 23, 37])) +
                    tag(39, frame2_sprite) +
                    tag(26, bytes([0x26]) + u16(1) + u16(90) + matrix(0, 0) + b'ball\0') +
                    tag(1) + tag(1) + tag(1) + tag(1))
(out/'goto-frame2-target-sprite.swf').write_bytes(
    swf(movie(frame2_host_root, frames=4), version=4))
# Gate for NSR's EXTRA Stop at trace index 27: the host's DoAction block navigates a loaded level (`getU
# RL ... _level3` + `SetTarget _level3` + `GotoFrame 0` + `Play`) and then keeps acting IN THE SAME bloc
# k, `SetTarget _root.schild` + `GotoFrame 2` + `Play`. The reference runs that continuation (its opcode
# stream there is a call on `_root.schild`, `duel-levpath.probe.txt` index 27 onward) while NSR inserts 
# an extra `offset=0 opcode=0x07 target=_root` and stops the stage, which is what holds `first_div` at 
# 27 and drives every level clock to 88-90. The pins come from the reference's own sweep replay, so a g
# reen sweep means the stage keeps playing and its named child reaches `avm1.clip._root.schild.currentF
# rame` 2 while NSR leaves it at 1.
nav_continues_sprite = tag(39, u16(91) + u16(3) +
                           swf_builder.addPlaceObject2(1, 92) + tag(1) +
                           swf_builder.addPlaceObject2(1, 92) + tag(1) +
                           swf_builder.addPlaceObject2(1, 92) + tag(1) + tag(0))
# rabbitkiller's `_level3` is `maske.swf`, whose root frame 1 DoAction (debug-tmp/maske-walk.txt tag
# #00003) is the preloader `0x8A WaitForFrame(3)` then Push `_level0/:level3`, Push `1`, Less, and w
# hose frame 2 DoAction (tag #00005) is `0x81 GotoFrame` + `0x06 Play`. The reference keeps that leve
# l's clock at 1 and re-emits the frame-1 group once per host frame, never the frame-2 self loop, w
# hile NSR has no AVM1 `case 0x8a` (src/session_avm1_actions.cpp:2917 handles 0x8b only) so execution
# stops at the level's first action and the credit loop walks the level to frame 2 - the fixture's l
# evel previously had no frame-1 block at all, so it could not express the shape.
# rabbitkiller's level frame-1 block OPENS with this WaitForFrame preamble (0x8a + Push + Play, seen as
# `>> 48 ruf: offset=0 opcode=0x8a target=_level3` in debug-tmp/duel-rk-revert.txt), and its frame stays
# pinned by the host's re-navigation, so the reference re-runs the WHOLE block on every processed player
# frame (../RuffleTrace core/src/avm1/runtime.rs:510-527 iterating clip_exec_list, with core/src/display_
# object/movie_clip.rs:453-470 running the tags under the clip's own playing flag). Measured over four host
# ticks of tests/fixtures/host-extra-stop-after-nav-demo.swf: the reference ran the level's 0x8a and its
# offset=32 0x1d FOUR times each while NSR ran each ONE time (debug-tmp/duel-preload-p5.txt and the
# offset=32 opcode=0x1d target=_level3 counts in debug-tmp/duel-audit/preloop5/{nsr,ruffle}-p5.worker.log),
# and on rabbitkiller NSR emitted that preamble 5 times against the reference's 15 with target=_level3
# lines 295 against 6825 (debug-tmp/duel-rk-revert.txt). The block's own records never advance its clock,
# so re-running it must not charge a player-frame entry (movie_clip.rs:491 charges only on the exec-list
# pass, and a goto-driven re-run goes through run_goto outside that increment).
nav_level_preload = bytes([
    0x8a, 0x03, 0x00, 0x02, 0x00, 0x03, 0x96, 0x11, 0x00, 0x00,
    0x5f, 0x6c, 0x65, 0x76, 0x65, 0x6c, 0x30, 0x2f, 0x3a, 0x6c,
    0x65, 0x76, 0x65, 0x6c, 0x33, 0x00, 0x96, 0x03, 0x00, 0x00,
    0x31, 0x00, 0x1d, 0x00])
nav_level_selfloop = bytes([0x81, 0x02, 0x00, 0x00, 0x00, 0x06, 0x00])
# rabbitkiller's loaded levels (`maske.swf`, `Huhn.swf`) place NAMED children on their own frames, which is
# what makes the park/box divergence visible at all: a parked level answers `avm1.clip._levelN.width`/`height`/
# `childCount` 0/0/0 in the reference while NSR kept the placed box, and after the host re-navigates the level
# the reference reports the children again (its `_level2.childCount` 15 against NSR's 0, debug-tmp/rk-parked-
# divergence.md, debug-tmp/duel-rk-charge.txt). Frame 2 places `huhn`, frame 3 places `tafel`, frame 4 removes
# `huhn`, so a park inside the level and a re-navigation answer with different child counts.
nav_level_root = (tag(9, bytes([19, 29, 39])) + tag(32, square(red=190, shape_id=93)) +
                  doAction(nav_level_preload) + tag(1) +
                  swf_builder.addPlaceObject2(2, 93, name="huhn") +
                  doAction(nav_level_selfloop) + tag(1) +
                  swf_builder.addPlaceObject2(3, 93, name="tafel") + tag(1) +
                  swf_builder.addPlaceObject2(2, move=True) + tag(1) +
                  tag(32, square(red=90, shape_id=94)) +
                  tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'level-nav-continues.swf').write_bytes(
    swf(movie(nav_level_root, frames=6), version=4))
# rabbitkiller's `_level2` is loaded ONCE and ADVANCES with the host (its clock reaches 87) and its frames carry
# the placed children the reference shows (`avm1.clip._level2.childCount` 15, `_level2.cloner.currentFrame` 4)
# while NSR answers 0 with no key at all (debug-tmp/duel-rk-postfix.txt, debug-tmp/rk-parked-divergence.md).
# Codex read of the reference (debug-tmp/codex-parkpx.round2.out, VERIFY GREEN) says childCount counts the CLIP'S
# OWN render list, `replace_with_movie` resets a re-loaded container and `run_goto` applies the placements it
# passes, so the level's children must bind as its own clock walks forward. This pair isolates that shape: the
# level has NO action block and no goto of its own (five frames placing `huhn` at frame 2 and removing it at
# frame 4), and the host loads it once on its frame 1 with `getURL` + `SetTarget` + `GotoFrame 1` + `Play`.
adv_level_root = (tag(9, bytes([13, 27, 41])) + tag(32, square(red=200, green=40, blue=40, shape_id=96)) +
                  tag(1) +
                  swf_builder.addPlaceObject2(2, 96, name="huhn") + tag(1) + tag(1) +
                  swf_builder.addPlaceObject2(2, move=True) + tag(1) + tag(1))
adv_host_actions = (avm1_long_action(0x83, b'level-advances-children.swf\x00_level3\x00') +
                    avm1_long_action(0x8b, b'_level3\x00') + avm1_long_action(0x81, u16(1)) +
                    swf_builder.addPlay() +
                    avm1_long_action(0x8b, b'\x00'))
adv_host_root = (tag(9, bytes([15, 39, 57])) + tag(32, square(red=150, shape_id=92)) +
                 tag(1) + doAction(adv_host_actions) + tag(1) + tag(1) + tag(1))
(out/'level-advances-children.swf').write_bytes(
    swf(movie(adv_level_root, frames=5), version=4))
(out/'host-plays-level-children.swf').write_bytes(
    swf(movie(adv_host_root, frames=4), version=4))

# A loaded-level six-frame clip loops from its last frame to frame 1. Each
# frame-1 entry consumes one RNG value and replaces a same-depth CloneSprite,
# making the loop's frame-entry timing observable on both runners.
rng_loop_source = swf_builder.addDefineSprite(232, 1, tag(1) + tag(0))
rng_loop_child = swf_builder.addDefineSprite(
    230, 6,
    doAction(avm1_push_s32(100) + bytes([0x30, 0x17]) +
             avm1_push_string('/source') + avm1_push_string('probeClone') +
             avm1_push_s32(16384) + bytes([0x24, 0])) + tag(1) +
    tag(1) + tag(1) + tag(1) + tag(1) +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06, 0])) +
    tag(1) + tag(0))
rng_loop_level_root = (
    rng_loop_source + rng_loop_child +
    swf_builder.addPlaceObject2(1, 232, name='source') +
    swf_builder.addPlaceObject2(2, 230, name='cloner') +
    doAction(bytes([0x07, 0])) + tag(1))
rng_loop_host_root = (
    tag(9, bytes([15, 39, 57])) + tag(32, square(red=150, shape_id=231)) +
    doAction(avm1_long_action(
        0x83, b'loaded-level-rng-loop.swf\0_level3\0') + bytes([0x07, 0])) +
    tag(1))
(out/'loaded-level-rng-loop.swf').write_bytes(
    swf(movie(rng_loop_level_root, frames=1), version=4))
(out/'loaded-level-rng-loop-demo.swf').write_bytes(
    swf(movie(rng_loop_host_root, frames=1), version=4))

# RabbitKiller runs the stage root while its loaded gameplay level has stopped.
# Keep the same looping child and level, but leave the host player running on a
# 30-frame timeline so it does not loop back to the one-time load action during
# the 20-tick observation. This separates stopped-host level scheduling from
# running-host level scheduling.
rng_loop_running_host_root = (
    tag(9, bytes([15, 39, 57])) + tag(32, square(red=150, shape_id=231)) +
    doAction(avm1_long_action(
        0x83, b'loaded-level-rng-loop.swf\0_level3\0')) + tag(1) + tag(1) * 29)
(out/'loaded-level-rng-loop-running-host-demo.swf').write_bytes(
    swf(movie(rng_loop_running_host_root, frames=30), version=4))

# A loaded level's explicit goto must move its display list and frame-action
# cursor together on later player passes. The host loads the level on frame 1,
# then seeks it to frame 1 on frame 3. On the next pass, the level advances to
# frame 2, places `late`, and stops. A level-only explicit-frame hold can run
# frame 2's Stop while still binding frame 1's empty display list.
goto_bind_level_root = (tag(9, bytes([13, 27, 41])) +
                        tag(32, square(red=200, green=40, blue=40, shape_id=110)) +
                        tag(1) +
                        swf_builder.addPlaceObject2(1, 110, name="late") +
                        doAction(swf_builder.addStop()) + tag(1))
(out/'level-goto-frame-binding.swf').write_bytes(
    swf(movie(goto_bind_level_root, frames=2), version=4))
goto_bind_load = avm1_long_action(
    0x83, b'level-goto-frame-binding.swf\x00_level3\x00')
goto_bind_nav = (avm1_long_action(0x8b, b'_level3\x00') +
                 avm1_long_action(0x81, u16(0)) + swf_builder.addPlay() +
                 avm1_long_action(0x8b, b'\x00'))
goto_bind_host_root = (tag(9, bytes([15, 39, 57])) +
                       tag(32, square(red=150, shape_id=111)) +
                       doAction(goto_bind_load) + tag(1) + tag(1) +
                       doAction(goto_bind_nav) + tag(1) + tag(1))
(out/'host-level-goto-frame-binding-demo.swf').write_bytes(
    swf(movie(goto_bind_host_root, frames=4), version=4))

def reentry_set_x(value):
    push_target = avm1_long_action(0x96, b'\0\0')
    push_index = avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0))
    push_value = avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))
    return push_target + push_index + push_value + bytes([0x23])

# Frame 2 resets `_x` and jumps back to frame 1. Ruffle's frame-entry trace
# reveals whether the destination frame-1 action executes in the same player
# pass; NSR must bind the same observable property.
reentry_level_frame2 = (reentry_set_x(0) + avm1_long_action(0x81, u16(0)) +
                        swf_builder.addPlay())
reentry_level_root = (tag(9, bytes([13, 27, 41])) +
                      doAction(reentry_set_x(77)) + tag(1) +
                      doAction(reentry_level_frame2) + tag(1))
reentry_host_load = avm1_long_action(
    0x83, b'level-goto-action-reentry.swf\x00_level3\x00')
reentry_host_root = (tag(9, bytes([15, 39, 57])) +
                     doAction(reentry_host_load) + tag(1) +
                     tag(1) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'level-goto-action-reentry.swf').write_bytes(
    swf(movie(reentry_level_root, frames=2), version=4))
(out/'host-level-goto-action-reentry-demo.swf').write_bytes(
    swf(movie(reentry_host_root, frames=6), version=4))

# A stopped host still processes its player's clip-execution list. When the
# loaded level's frame-2 script jumps back to frame 1, that destination action
# must drain after the player pass even though the host root is parked.
stopped_reentry_level_frame1 = (
    avm1_long_action(0x8a, u16(2) + bytes([3])) + reentry_set_x(77))
stopped_reentry_level_frame2 = (
    reentry_set_x(0) + avm1_long_action(0x81, u16(0)) +
    swf_builder.addPlay())
stopped_reentry_level_root = (
    tag(9, bytes([13, 27, 41])) +
    doAction(stopped_reentry_level_frame1) + tag(1) +
    doAction(stopped_reentry_level_frame2) + tag(1))
stopped_reentry_host_root = (
    tag(9, bytes([15, 39, 57])) +
    doAction(avm1_long_action(
        0x83, b'level-stopped-self-goto.swf\x00_level3\x00')) + tag(1) +
    doAction(swf_builder.addStop()) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'level-stopped-self-goto.swf').write_bytes(
    swf(movie(stopped_reentry_level_root, frames=2), version=4))
(out/'host-stopped-level-self-goto-demo.swf').write_bytes(
    swf(movie(stopped_reentry_host_root, frames=5), version=4))

# The host's frame-2 placement is newer than a loaded-level child. The host
# child, existing level child, level root, and a newly placed level child all
# write `_level3._x`; this pins the root action between existing and new clips.
def set_level_x(value):
    return (avm1_long_action(0x96, b'\0_level3\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value)) +
            bytes([0x23]))

order_level_child = swf_builder.addDefineSprite(
    191, 2, tag(1) + doAction(set_level_x(10)) + tag(1) + tag(0))
order_level_late_child = swf_builder.addDefineSprite(
    193, 1, doAction(set_level_x(40)) + tag(1) + tag(0))
order_level_root = (order_level_child + order_level_late_child +
                    swf_builder.addPlaceObject2(1, 191, name='levelChild') +
                    tag(1) + doAction(set_level_x(30)) +
                    swf_builder.addPlaceObject2(2, 193, name='newChild') + tag(1))
order_host_child = swf_builder.addDefineSprite(
    192, 2, tag(1) + doAction(set_level_x(20)) + tag(1) + tag(0))
order_host_root = (
    order_host_child +
    doAction(avm1_long_action(0x83, b'entry-order-level.swf\0_level3\0')) +
    tag(1) +
    swf_builder.addPlaceObject2(1, 192, name='hostChild') +
    tag(1) + tag(1))
(out/'entry-order-level.swf').write_bytes(swf(movie(order_level_root, frames=2), version=4))
(out/'host-loaded-level-entry-order-demo.swf').write_bytes(
    swf(movie(order_host_root, frames=3), version=4))

# A newly placed clip in a later-loaded level runs its first frame while that
# level processes the placement. The player's global AVM1 clip list then
# continues to the older level. Ruffle performs the child's first frame from
# MovieClip::place_object before returning to the list walk, so the older level
# action is the final writer (`../RuffleTrace/core/src/display_object/movie_clip.rs`).
fresh_order_level2_root = (
    tag(1) + doAction(set_level_x(10)) + tag(1) + tag(1))
fresh_order_level3_child = swf_builder.addDefineSprite(
    194, 1, doAction(set_level_x(30)) + tag(1) + swf_builder.addEnd())
fresh_order_level3_root = (
    fresh_order_level3_child + tag(1) + doAction(set_level_x(20)) +
    swf_builder.addPlaceObject2(1, 194, name='freshChild') + tag(1) + tag(1))
(out/'fresh-order-level2.swf').write_bytes(
    swf(movie(fresh_order_level2_root, frames=3), version=4))
(out/'fresh-order-level3.swf').write_bytes(
    swf(movie(fresh_order_level3_root, frames=3), version=4))
fresh_order_host_root = (
    tag(9, bytes([10, 24, 38])) + tag(32, square(240, 40, 40)) +
    doAction(avm1_long_action(0x83, b'fresh-order-level2.swf\0_level2\0') +
             avm1_long_action(0x83, b'fresh-order-level3.swf\0_level3\0')) +
    tag(1) + tag(1) + tag(1))
(out/'fresh-level-child-order-demo.swf').write_bytes(
    swf(movie(fresh_order_host_root, frames=3), version=4))

# CloneSprite appends its fresh frame action to the active player action queue.
# A child placed after the level root's DoAction has already queued its own
# entry by the time that DoAction runs; therefore the clone's frame-1 action is
# ordered after that child. This isolates FIFO preservation across the loaded
# level boundary (the clone must be the final writer, x=99).
loaded_clone_source = swf_builder.addDefineSprite(
    196, 1, doAction(set_level_x(99)) + tag(1) + swf_builder.addEnd())
loaded_clone_late_child = swf_builder.addDefineSprite(
    197, 1, doAction(set_level_x(30)) + tag(1) + swf_builder.addEnd())
loaded_clone_level_root = (
    loaded_clone_source + loaded_clone_late_child +
    swf_builder.addPlaceObject2(1, 196, name='source') + tag(1) +
    doAction(avm1_push_string('/source') + avm1_push_string('clone') +
             avm1_push_s32(3) + bytes([0x24])) +
    swf_builder.addPlaceObject2(2, 197, name='lateChild') + tag(1) + tag(1))
(out/'loaded-clone-order-level.swf').write_bytes(
    swf(movie(loaded_clone_level_root, frames=3), version=4))
loaded_clone_order_host = (
    doAction(avm1_long_action(0x83, b'loaded-clone-order-level.swf\0_level3\0')) +
    tag(1) + tag(1) + tag(1))
(out/'loaded-level-clone-entry-order-demo.swf').write_bytes(
    swf(movie(loaded_clone_order_host, frames=3), version=4))

# A level-2 clone created before level 3 is loaded must retain its older
# player-list position. On each subsequent pass, the newer level-3 child writes
# first and the older clone writes last. This models RabbitKiller's cross-level
# order between its loaded mask clips and previously created rabbit clones.
def set_level2_x(value):
    return (avm1_long_action(0x96, b'\0_level2\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value)) +
            bytes([0x23]))

ordered_clone_source = swf_builder.addDefineSprite(
    280, 2, tag(1) + doAction(set_level2_x(99)) + tag(1) +
    swf_builder.addEnd())
ordered_level3_child = swf_builder.addDefineSprite(
    281, 2, doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
ordered_clone_level2_root = (
    ordered_clone_source +
    swf_builder.addPlaceObject2(1, 280, name='source') +
    doAction(avm1_long_action(0x8b, b'/source\0') + swf_builder.addStop() +
             avm1_long_action(0x8b, b'\0') +
             avm1_push_string('/source') + avm1_push_string('oldClone') +
             avm1_push_s32(3) + bytes([0x24]) +
             avm1_long_action(0x83, b'ordered-clone-level3.swf\0_level3\0') +
             swf_builder.addStop()) + tag(1) + tag(1))
ordered_clone_level3_root = (
    ordered_level3_child +
    swf_builder.addPlaceObject2(1, 281, name='newChild') +
    doAction(swf_builder.addStop()) + tag(1) + tag(1))
(out/'ordered-clone-level2.swf').write_bytes(
    swf(movie(ordered_clone_level2_root, frames=2), version=4))
(out/'ordered-clone-level3.swf').write_bytes(
    swf(movie(ordered_clone_level3_root, frames=2), version=4))
ordered_clone_host_root = (
    doAction(avm1_long_action(0x83, b'ordered-clone-level2.swf\0_level2\0')) +
    tag(1) + tag(1) + tag(1) * 29)
(out/'loaded-level-clone-player-order-demo.swf').write_bytes(
    swf(movie(ordered_clone_host_root, frames=30), version=4))

# Here the level-2 cloner creates its clone during a player pass. CloneSprite
# enters that new clip's frame 1 before the level-3 child's next frame action;
# the later child action is therefore the final write.
inline_clone_source = swf_builder.addDefineSprite(
    282, 1, doAction(set_level2_x(99)) + tag(1) + swf_builder.addEnd())
inline_clone_cloner = swf_builder.addDefineSprite(
    283, 2, tag(1) +
    doAction(avm1_push_string('/source') + avm1_push_string('lateClone') +
             avm1_push_s32(4) + bytes([0x24]) + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
inline_clone_level3_child = swf_builder.addDefineSprite(
    284, 2, doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
inline_clone_level2_root = (
    inline_clone_source + inline_clone_cloner +
    swf_builder.addPlaceObject2(1, 282, name='source') +
    swf_builder.addPlaceObject2(2, 283, name='cloner') +
    doAction(avm1_long_action(0x8b, b'/source\0') + swf_builder.addStop() +
             avm1_long_action(0x8b, b'\0') +
             avm1_long_action(0x83, b'inline-clone-level3.swf\0_level3\0') +
             swf_builder.addStop()) + tag(1) + tag(1))
inline_clone_level3_root = (
    inline_clone_level3_child +
    swf_builder.addPlaceObject2(1, 284, name='newChild') +
    doAction(swf_builder.addStop()) + tag(1) + tag(1))
(out/'inline-clone-level2.swf').write_bytes(
    swf(movie(inline_clone_level2_root, frames=2), version=4))
(out/'inline-clone-level3.swf').write_bytes(
    swf(movie(inline_clone_level3_root, frames=2), version=4))
inline_clone_host_root = (
    doAction(avm1_long_action(0x83, b'inline-clone-level2.swf\0_level2\0')) +
    tag(1) + tag(1) + tag(1) * 29)
(out/'loaded-level-inline-clone-order-demo.swf').write_bytes(
    swf(movie(inline_clone_host_root, frames=30), version=4))

# Level 3 runs its sibling action before level 2 is loaded. On the level 2 load
# pass, CloneSprite adds a fresh frame action behind level 3's already queued
# action in Ruffle's player FIFO.
queued_clone_source = swf_builder.addDefineSprite(
    285, 1,
    doAction(avm1_push_string('') + avm1_push_string('13') + bytes([0x22]) +
             avm1_push_string('lateClone') + bytes([0x13]) +
             bytes([0x12]) +
             avm1_long_action(0x9d, struct.pack('<h', len(set_level2_x(99)))) +
             set_level2_x(99)) + tag(1) + swf_builder.addEnd())
queued_clone_maker = swf_builder.addDefineSprite(
    286, 1,
    doAction(avm1_push_string('/source') + avm1_push_string('lateClone') +
             avm1_push_s32(4) + bytes([0x24]) + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
queued_clone_sibling = swf_builder.addDefineSprite(
    287, 1, doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
queued_clone_level2_root = (
    queued_clone_source + queued_clone_maker +
    swf_builder.addPlaceObject2(1, 285, name='source') +
    swf_builder.addPlaceObject2(2, 286, name='cloneMaker') + tag(1))
(out/'queued-clone-level2.swf').write_bytes(
    swf(movie(queued_clone_level2_root, frames=1), version=4))
queued_clone_level3_root = (
    queued_clone_sibling + swf_builder.addPlaceObject2(1, 287, name='queuedSibling') + tag(1))
(out/'queued-clone-level3.swf').write_bytes(
    swf(movie(queued_clone_level3_root, frames=1), version=4))
queued_clone_host_root = (
    doAction(avm1_long_action(0x83, b'queued-clone-level3.swf\0_level3\0')) +
    tag(1) + tag(1) + tag(1) +
    doAction(avm1_long_action(0x83, b'queued-clone-level2.swf\0_level2\0')) +
    tag(1) + tag(1))
(out/'loaded-level-queued-clone-order-demo.swf').write_bytes(
    swf(movie(queued_clone_host_root, frames=6), version=4))

# A stopped Level-2 root continues its children. The older Level-3 timer,
# Wanze's frame-2 seek and destination action, and a cloned Hase's frame-11
# seek overlap at the stopped-root handoff.
drain_late_hase = swf_builder.addDefineSprite(
    360, 11,
    doAction(set_level2_x(77)) + tag(1) + tag(1) * 9 +
    doAction(set_level2_x(88) + avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) +
    swf_builder.addEnd())
drain_late_hase_parent = swf_builder.addDefineSprite(
    361, 1, drain_late_hase +
    swf_builder.addPlaceObject2(1, 360, name='hase') + tag(1) + swf_builder.addEnd())
drain_level2_cloner = swf_builder.addDefineSprite(
    362, 10, tag(1) * 9 +
    doAction(avm1_push_string('/source') + avm1_push_string('lateHase') +
             avm1_push_s32(4) + bytes([0x24]) + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
drain_level2_root = (
    drain_late_hase_parent + drain_level2_cloner +
    swf_builder.addPlaceObject2(1, 361, name='source') +
    swf_builder.addPlaceObject2(2, 362, name='cloner') +
    doAction(avm1_long_action(0x83, b'drain-order-level3.swf\0_level3\0')) +
    tag(1) + tag(1) * 17 + doAction(swf_builder.addStop()) + tag(1) * 5)
drain_level3_timer = swf_builder.addDefineSprite(
    363, 2, doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
drain_level3_wanze = swf_builder.addDefineSprite(
    364, 2,
    doAction(set_level2_x(31)) + tag(1) +
    doAction(set_level2_x(55) + avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) + swf_builder.addEnd())
drain_level3_root = (
    drain_level3_timer + drain_level3_wanze +
    swf_builder.addPlaceObject2(1, 363, name='timer') +
    swf_builder.addPlaceObject2(2, 364, name='wanze') + tag(1) * 5)
(out/'drain-order-level2.swf').write_bytes(
    swf(movie(drain_level2_root, frames=23), version=4))
(out/'drain-order-level3.swf').write_bytes(
    swf(movie(drain_level3_root, frames=5), version=4))
# RabbitKiller's park is NOT the in-level Stop: maske frame 15 runs
# tellTarget("_level2/") { gotoAndStop("stop"); } - a HOST SetTarget + GotoFrame
# + Stop that parks the level root mid-play (debug-tmp/jpexs-rabbitkiller/maske/
# scripts/frame_15/DoAction.as). In Ruffle the level root's playhead parks while
# the already placed children (cloner, source/hase) keep advancing on the player
# pass, so the clone still instantiates and the Hase/Wanze ordering survives.
# This host DoAction on frame 2 reproduces that park shape: goto _level2 frame
# 2 and stop it there, before the cloner's frame-10 clone or hase's frame-11
# seek can run. The level's own authored Stop later remains in its stream but
# is unreachable while the root is parked.
late_hase_park_host = (
    doAction(avm1_long_action(0x83, b'drain-order-level2.swf\0_level2\0')) +
    tag(1) +
    doAction(avm1_long_action(0x8b, b'_level2\0') +
             avm1_long_action(0x81, u16(1)) + swf_builder.addStop() +
             avm1_long_action(0x8b, b'\0')) +
    tag(1) * 25)
(out/'loaded-level-late-hase-drain-demo.swf').write_bytes(
    swf(movie(late_hase_park_host, frames=28), version=4))

# Exercise the real second-launch queue shape from RabbitKiller: level 2 is
# parked by its host, its frame-10 cloner creates a Hase whose frame-11 action
# seeks and resumes, and a host button advances Level 3's Wanze into its
# self-goto while the timer has a regular frame action pending.
reload_queue_level2_root = (
    drain_late_hase_parent + drain_level2_cloner +
    swf_builder.addPlaceObject2(1, 361, name='source') +
    swf_builder.addPlaceObject2(2, 362, name='cloner') + tag(1) +
    tag(1) * 21)
reload_queue_level3_wanze = swf_builder.addDefineSprite(
    365, 2,
    doAction(set_level2_x(77)) + tag(1) +
    doAction(set_level2_x(88) + avm1_long_action(0x81, u16(0)) +
             swf_builder.addPlay()) + tag(1) + swf_builder.addEnd())
reload_queue_level3_timer = swf_builder.addDefineSprite(
    366, 2,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
reload_queue_level3_root = (
    reload_queue_level3_wanze + reload_queue_level3_timer +
    swf_builder.addPlaceObject2(1, 366, name='timer') +
    swf_builder.addPlaceObject2(2, 365, name='wanze') + tag(1) * 4)
reload_queue_button_actions = (
    avm1_long_action(0x8b, b'_level3/wanze\0') + bytes([0x04, 0x06]) +
    avm1_long_action(0x8b, b'\0'))
reload_queue_button = button2_tag(
    367, button2_state_record[:-1], [(0x0004, reload_queue_button_actions)])
reload_queue_host_root = (
    tag(9, bytes([24, 34, 52])) + tag(32, square()) + reload_queue_button +
    swf_builder.addPlaceObject2(3, 367, x=2000, y=2000) +
    doAction(avm1_long_action(0x83,
                              b'reload-queue-level2.swf\0_level2\0') +
             avm1_long_action(0x83,
                              b'reload-queue-level3.swf\0_level3\0')) +
    tag(1) +
    doAction(avm1_long_action(0x8b, b'_level2\0') +
             avm1_long_action(0x81, u16(1)) + swf_builder.addStop() +
             avm1_long_action(0x8b, b'\0')) + tag(1) * 27)
(out/'reload-queue-level2.swf').write_bytes(
    swf(movie(reload_queue_level2_root, frames=23), version=4))
(out/'reload-queue-level3.swf').write_bytes(
    swf(movie(reload_queue_level3_root, frames=4), version=4))
(out/'loaded-level-wanze-timer-clone-order-demo.swf').write_bytes(
    swf(movie(reload_queue_host_root, frames=29), version=4))

# Two sibling clips enter regular frames during one loaded-level player pass.
# Their writes expose the resulting order of regular entries in the loaded
# level's AVM1 clip execution list.
regular_entry_older = swf_builder.addDefineSprite(
    294, 3,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
regular_entry_newer = swf_builder.addDefineSprite(
    295, 3,
    doAction(set_level2_x(99)) + tag(1) +
    doAction(set_level2_x(99)) + tag(1) +
    doAction(set_level2_x(99)) + tag(1) + swf_builder.addEnd())
regular_entry_order_level_root = (
    regular_entry_older + regular_entry_newer +
    swf_builder.addPlaceObject2(1, 294, name='olderEntry') +
    swf_builder.addPlaceObject2(2, 295, name='newerEntry') + tag(1) * 3)
(out/'regular-frame-entry-order-level.swf').write_bytes(
    swf(movie(regular_entry_order_level_root, frames=3), version=4))
regular_entry_order_host_root = (
    doAction(avm1_long_action(0x83,
                              b'regular-frame-entry-order-level.swf\0_level2\0')) +
    tag(1) * 5)
(out/'loaded-level-regular-frame-entry-order-demo.swf').write_bytes(
    swf(movie(regular_entry_order_host_root, frames=5), version=4))

# Hase's regular frame 1 entry seeks and plays frame 1 while Wanze's regular
# frame action is queued in another loaded level. RabbitKiller's cloner does
# this with hase_3 in level 2 while wanze in level 3 already has an entry queued.
goto_play_regular_hase = swf_builder.addDefineSprite(
    298, 2,
    swf_builder.addDefineSprite(
        300, 1, doAction(set_level2_x(99)) + tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 300, name='nestedEntry') +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06]) +
             set_level2_x(99)) + tag(1) +
    tag(1) + swf_builder.addEnd())
goto_play_regular_wanze = swf_builder.addDefineSprite(
    299, 2,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
goto_play_regular_level2_root = (
    goto_play_regular_hase +
    swf_builder.addPlaceObject2(1, 298, name='hase_3') + tag(1) * 2)
goto_play_regular_level3_root = (
    goto_play_regular_wanze +
    swf_builder.addPlaceObject2(1, 299, name='wanze') + tag(1) * 2)
(out/'goto-play-regular-entry-order-level2.swf').write_bytes(
    swf(movie(goto_play_regular_level2_root, frames=2), version=4))
(out/'goto-play-regular-entry-order-level3.swf').write_bytes(
    swf(movie(goto_play_regular_level3_root, frames=2), version=4))
goto_play_regular_host_root = (
    doAction(avm1_long_action(0x83,
                              b'goto-play-regular-entry-order-level3.swf\0_level3\0') +
             avm1_long_action(0x83,
                              b'goto-play-regular-entry-order-level2.swf\0_level2\0')) +
    tag(1) * 30)
(out/'loaded-level-goto-play-regular-entry-order-demo.swf').write_bytes(
    swf(movie(goto_play_regular_host_root, frames=30), version=4))

# Distinguish the queued sibling's frame-1 and frame-2 action records while a
# level-2 clip performs the same-frame GotoFrame/Play sequence seen in the
# RabbitKiller cloner. The final level-2 x value identifies which Wanze frame
# action ran last after the cross-level queue entries were drained.
goto_play_sibling_frame_hase = swf_builder.addDefineSprite(
    302, 2,
    swf_builder.addDefineSprite(
        304, 1, doAction(set_level2_x(99)) + tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 304, name='nestedEntry') +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06]) +
             set_level2_x(99)) + tag(1) +
    tag(1) + swf_builder.addEnd())
goto_play_sibling_frame_wanze = swf_builder.addDefineSprite(
    303, 2,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(55)) + tag(1) + swf_builder.addEnd())
goto_play_sibling_frame_level2_root = (
    goto_play_sibling_frame_hase +
    swf_builder.addPlaceObject2(1, 302, name='hase_3') + tag(1) * 2)
goto_play_sibling_frame_level3_root = (
    goto_play_sibling_frame_wanze +
    swf_builder.addPlaceObject2(1, 303, name='wanze') + tag(1) * 2)
(out/'goto-play-sibling-frame-level2.swf').write_bytes(
    swf(movie(goto_play_sibling_frame_level2_root, frames=2), version=4))
(out/'goto-play-sibling-frame-level3.swf').write_bytes(
    swf(movie(goto_play_sibling_frame_level3_root, frames=2), version=4))
goto_play_sibling_frame_host_root = (
    doAction(avm1_long_action(0x83,
                              b'goto-play-sibling-frame-level3.swf\0_level3\0') +
             avm1_long_action(0x83,
                              b'goto-play-sibling-frame-level2.swf\0_level2\0')) +
    tag(1) * 30)
(out/'loaded-level-goto-play-sibling-frame-demo.swf').write_bytes(
    swf(movie(goto_play_sibling_frame_host_root, frames=30), version=4))

# Keep a second Wanze frame-action entry queued while Hase repeatedly runs the
# same-frame GotoFrame/Play sequence. The three frame markers and entry counts
# expose whether a delayed action uses the frame that queued it or a later one.
recurring_goto_play_hase = swf_builder.addDefineSprite(
    309, 2,
    swf_builder.addDefineSprite(
        311, 1, doAction(set_level2_x(99)) + tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 311, name='nestedEntry') +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06]) +
             set_level2_x(99)) + tag(1) +
    tag(1) + swf_builder.addEnd())
recurring_goto_play_wanze = swf_builder.addDefineSprite(
    310, 3,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(55)) + tag(1) +
    doAction(set_level2_x(77)) + tag(1) + swf_builder.addEnd())
recurring_goto_play_level2_root = (
    recurring_goto_play_hase +
    swf_builder.addPlaceObject2(1, 309, name='hase_3') + tag(1) * 2)
recurring_goto_play_level3_root = (
    recurring_goto_play_wanze +
    swf_builder.addPlaceObject2(1, 310, name='wanze') + tag(1) * 3)
(out/'goto-play-recurring-frame-entry-level2.swf').write_bytes(
    swf(movie(recurring_goto_play_level2_root, frames=2), version=4))
(out/'goto-play-recurring-frame-entry-level3.swf').write_bytes(
    swf(movie(recurring_goto_play_level3_root, frames=3), version=4))
recurring_goto_play_host_root = (
    doAction(avm1_long_action(0x83,
                              b'goto-play-recurring-frame-entry-level3.swf\0_level3\0') +
             avm1_long_action(0x83,
                              b'goto-play-recurring-frame-entry-level2.swf\0_level2\0')) +
    tag(1) * 40)
(out/'loaded-level-goto-play-recurring-frame-entry-demo.swf').write_bytes(
    swf(movie(recurring_goto_play_host_root, frames=40), version=4))

# Reproduce the first_div overlap: both Hase and Wanze queue regular frame-2
# actions, each seeks to frame 1 and resumes, and their destination actions
# compete in the player-wide queue. Shared level-2 writes expose the final order.
first_div_hase = swf_builder.addDefineSprite(
    320, 2,
    doAction(set_level2_x(77)) + tag(1) +
    doAction(set_level2_x(88) + avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) + swf_builder.addEnd())
first_div_wanze = swf_builder.addDefineSprite(
    321, 2,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(55) + avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) + swf_builder.addEnd())
first_div_level2_root = (
    first_div_hase + swf_builder.addPlaceObject2(1, 320, name='hase_3') + tag(1) * 2)
first_div_level3_root = (
    first_div_wanze + swf_builder.addPlaceObject2(1, 321, name='wanze') + tag(1) * 2)
(out/'first-div-order-level2.swf').write_bytes(
    swf(movie(first_div_level2_root, frames=2), version=3))
(out/'first-div-order-level3.swf').write_bytes(
    swf(movie(first_div_level3_root, frames=2), version=3))
first_div_host_root = (
    doAction(avm1_long_action(0x83, b'first-div-order-level2.swf\0_level2\0') +
             avm1_long_action(0x83, b'first-div-order-level3.swf\0_level3\0') +
             bytes([0x07])) + tag(1) * 20)
(out/'loaded-level-first-div-order-demo.swf').write_bytes(
    swf(movie(first_div_host_root, frames=20), version=3))

# A Level-3 clone trigger runs while Hase and Wanze have regular frame entries
# queued; a later-created host eier_snd action writes after that nested refresh.
# The shared marker exposes where the clone's first nested entry lands.
first_div_refresh_level2_sprite = swf_builder.addDefineSprite(
    323, 2,
    doAction(set_level2_x(77)) + tag(1) +
    doAction(set_level2_x(88) + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
first_div_refresh_level3_sprite = swf_builder.addDefineSprite(
    324, 2,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(55) + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
first_div_refresh_source_nested = swf_builder.addDefineSprite(
    327, 1, doAction(set_level2_x(77) + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
first_div_refresh_source = swf_builder.addDefineSprite(
    326, 1, first_div_refresh_source_nested +
    swf_builder.addPlaceObject2(1, 327, name='nested') + tag(1) +
    swf_builder.addEnd())
first_div_refresh_clone_action = (
    avm1_push_string('_level0/source') + avm1_push_string('Spiegelei_1') +
    avm1_push_s32(16385) + bytes([0x24]))
first_div_refresh_trigger = swf_builder.addDefineSprite(
    329, 2,
    tag(1) +
    doAction(first_div_refresh_clone_action + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
first_div_refresh_host_trigger = swf_builder.addDefineSprite(
    328, 2,
    tag(1) + doAction(set_level2_x(99) + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
first_div_refresh_level2_root = (
    first_div_refresh_level2_sprite +
    swf_builder.addPlaceObject2(1, 323, name='hase_3') + tag(1) * 2)
first_div_refresh_level3_root = (
    first_div_refresh_level3_sprite + first_div_refresh_trigger +
    swf_builder.addPlaceObject2(1, 324, name='wanze') +
    swf_builder.addPlaceObject2(2, 329, name='Eierwurf') + tag(1) * 2)
(out/'first-div-refresh-level2.swf').write_bytes(
    swf(movie(first_div_refresh_level2_root, frames=2), version=4))
(out/'first-div-refresh-level3.swf').write_bytes(
    swf(movie(first_div_refresh_level3_root, frames=2), version=4))
first_div_refresh_host_root = (
    first_div_refresh_source + first_div_refresh_host_trigger +
    doAction(avm1_long_action(0x83, b'first-div-refresh-level2.swf\0_level2\0') +
             avm1_long_action(0x83, b'first-div-refresh-level3.swf\0_level3\0')) +
    swf_builder.addPlaceObject2(1, 326, name='source') +
    tag(1) + swf_builder.addPlaceObject2(2, 328, name='eier_snd') +
    tag(1) * 8)
(out/'loaded-level-first-div-refresh-drain-demo.swf').write_bytes(
    swf(movie(first_div_refresh_host_root, frames=10), version=4))

# Keep the host playhead parked while a loaded-level action resumes a root child.
# The player's global AVM1 clip list still advances that child before the older
# loaded-level Wanze; this is the stopped-host overlap seen at RabbitKiller impact.
first_div_stopped_eier = swf_builder.addDefineSprite(
    340, 2,
    doAction(swf_builder.addStop()) + tag(1) +
    doAction(set_level2_x(99) + avm1_long_action(0x81, u16(0)) +
             swf_builder.addPlay()) + tag(1) + swf_builder.addEnd())
first_div_stopped_source_nested = swf_builder.addDefineSprite(
    343, 1, doAction(swf_builder.addStop()) + tag(1) + swf_builder.addEnd())
first_div_stopped_source = swf_builder.addDefineSprite(
    342, 1, first_div_stopped_source_nested +
    swf_builder.addPlaceObject2(1, 343, name='nested') + tag(1) + swf_builder.addEnd())
first_div_stopped_trigger_action = (
    avm1_long_action(0x8b, b'_level0/eier_snd\0') + swf_builder.addPlay() +
    avm1_long_action(0x8b, b'/\0') + first_div_refresh_clone_action)
first_div_stopped_trigger = swf_builder.addDefineSprite(
    344, 3,
    tag(1) * 2 +
    doAction(first_div_stopped_trigger_action + swf_builder.addStop()) +
    tag(1) + swf_builder.addEnd())
first_div_stopped_hase = swf_builder.addDefineSprite(
    345, 3,
    doAction(set_level2_x(77)) + tag(1) +
    doAction(set_level2_x(88)) + tag(1) +
    doAction(set_level2_x(77)) + tag(1) + swf_builder.addEnd())
first_div_stopped_wanze = swf_builder.addDefineSprite(
    346, 3,
    doAction(set_level2_x(30)) + tag(1) +
    doAction(set_level2_x(55)) + tag(1) +
    doAction(set_level2_x(30)) + tag(1) + swf_builder.addEnd())
first_div_stopped_level2_root = (
    first_div_stopped_hase + swf_builder.addPlaceObject2(1, 345, name='hase_3') +
    doAction(swf_builder.addStop()) + tag(1) * 2)
first_div_stopped_level3_root = (
    first_div_stopped_wanze + first_div_stopped_trigger +
    swf_builder.addPlaceObject2(1, 346, name='wanze') +
    swf_builder.addPlaceObject2(2, 344, name='Eierwurf') +
    doAction(swf_builder.addStop()) + tag(1) * 2)
(out/'first-div-stopped-host-level2.swf').write_bytes(
    swf(movie(first_div_stopped_level2_root, frames=2), version=3))
(out/'first-div-stopped-host-level3.swf').write_bytes(
    swf(movie(first_div_stopped_level3_root, frames=2), version=3))
first_div_stopped_host_root = (
    first_div_stopped_source + first_div_stopped_eier +
    swf_builder.addPlaceObject2(1, 342, name='source') +
    doAction(avm1_long_action(0x83,
                              b'first-div-stopped-host-level3.swf\0_level3\0')) +
    tag(1) + swf_builder.addPlaceObject2(2, 340, name='eier_snd') + tag(1) +
    doAction(avm1_long_action(0x83,
                              b'first-div-stopped-host-level2.swf\0_level2\0') +
             swf_builder.addStop()) + tag(1) * 8)
(out/'loaded-level-first-div-stopped-host-child-demo.swf').write_bytes(
    swf(movie(first_div_stopped_host_root, frames=10), version=3))

# RabbitKiller places `hase_1` as a root child; it creates a nested `hase`
# before the root's later `cloner` sibling. At the shared frame-11/frame-6
# entry, Ruffle visits the later-created cloner before the nested Hase.
first_div_nested_hase = swf_builder.addDefineSprite(
    330, 11,
    tag(1) * 10 +
    doAction(set_level2_x(77) + avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) + swf_builder.addEnd())
first_div_hase_parent = swf_builder.addDefineSprite(
    331, 1,
    swf_builder.addPlaceObject2(1, 330, name='hase') + tag(1) + swf_builder.addEnd())
first_div_root_cloner = swf_builder.addDefineSprite(
    332, 6,
    tag(1) * 5 +
    doAction(set_level2_x(30) + avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) + swf_builder.addEnd())
first_div_nested_level_root = (
    first_div_nested_hase + first_div_hase_parent + first_div_root_cloner +
    swf_builder.addPlaceObject2(1, 331, name='hase_1') +
    swf_builder.addPlaceObject2(29, 332, name='cloner') + tag(1))
(out/'first-div-nested-hase-level.swf').write_bytes(
    swf(movie(first_div_nested_level_root, frames=1), version=4))
first_div_nested_host_root = (
    doAction(avm1_long_action(0x83, b'first-div-nested-hase-level.swf\0_level2\0')) +
    tag(1) * 20)
(out/'loaded-level-nested-hase-cloner-order-demo.swf').write_bytes(
    swf(movie(first_div_nested_host_root, frames=20), version=4))

# CloneSprite's synchronous subtree bind refreshes only the new clone. A loaded
# level's root frame-2 action runs after its level refresh, so binding the clone
# must not reset that root's playhead to frame 1.
clone_parent_source = swf_builder.addDefineSprite(
    330, 1, tag(1) + swf_builder.addEnd())
clone_parent_level_root = (
    clone_parent_source + swf_builder.addPlaceObject2(1, 330, name='source') +
    tag(1) +
    doAction(avm1_push_string('/source') + avm1_push_string('lateClone') +
             avm1_push_s32(4) + bytes([0x24])) + tag(1) + tag(1))
(out/'clone-parent-frame-level.swf').write_bytes(
    swf(movie(clone_parent_level_root, frames=3), version=4))
clone_parent_host_root = (
    doAction(avm1_long_action(
        0x83, b'clone-parent-frame-level.swf\0_level2\0')) + tag(1) * 12)
(out/'avm1-clone-preserves-parent-frame-demo.swf').write_bytes(
    swf(movie(clone_parent_host_root, frames=12), version=4))

# Wanze's second frame seeks back to frame 1 and resumes playback from inside
# its own frame action while Hase repeatedly navigates in another loaded level.
# The destination action competes with regular frame entries across levels.
wanze_self_goto_sprite = swf_builder.addDefineSprite(
    312, 2,
    tag(1) +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06])) +
    tag(1) + swf_builder.addEnd())
wanze_self_goto_level_root = (
    wanze_self_goto_sprite +
    swf_builder.addPlaceObject2(1, 312, name='wanze') + tag(1) * 2)
(out/'wanze-self-goto-play-level.swf').write_bytes(
    swf(movie(wanze_self_goto_level_root, frames=2), version=4))
wanze_self_goto_hase = swf_builder.addDefineSprite(
    313, 2,
    swf_builder.addDefineSprite(
        314, 1, tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 314, name='nestedEntry') +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06])) + tag(1) +
    tag(1) + swf_builder.addEnd())
wanze_self_goto_level2_root = (
    wanze_self_goto_hase +
    swf_builder.addPlaceObject2(1, 313, name='hase_3') + tag(1) * 2)
(out/'hase-self-goto-play-level.swf').write_bytes(
    swf(movie(wanze_self_goto_level2_root, frames=2), version=4))
wanze_self_goto_host_root = (
    doAction(avm1_long_action(0x83, b'wanze-self-goto-play-level.swf\0_level3\0') +
             avm1_long_action(0x83, b'hase-self-goto-play-level.swf\0_level2\0')) +
    tag(1) * 24)
(out/'loaded-level-wanze-self-goto-play-entry-demo.swf').write_bytes(
    swf(movie(wanze_self_goto_host_root, frames=24), version=4))

# Isolate the loaded level's first nested child entry without competing
# GotoFrame/Play actions in another level.
nested_entry_control_level = swf_builder.addDefineSprite(
    316, 1, tag(1) + swf_builder.addEnd())
nested_entry_control_hase = swf_builder.addDefineSprite(
    315, 2,
    nested_entry_control_level +
    swf_builder.addPlaceObject2(1, 316, name='nestedEntry') + tag(1) * 2 +
    swf_builder.addEnd())
nested_entry_control_root = (
    nested_entry_control_hase +
    swf_builder.addPlaceObject2(1, 315, name='hase_3') + tag(1) * 2)
(out/'nested-child-entry-control-level.swf').write_bytes(
    swf(movie(nested_entry_control_root, frames=2), version=4))
nested_entry_control_host_root = (
    doAction(avm1_long_action(0x83, b'nested-child-entry-control-level.swf\0_level2\0')) +
    tag(1) * 8)
(out/'loaded-level-nested-child-entry-control-demo.swf').write_bytes(
    swf(movie(nested_entry_control_host_root, frames=8), version=4))

# CloneSprite must synchronously enter a cloned clip's nested first-frame
# actions before the cloned parent's first-frame action. The nested child sets
# its parent's _x; the parent copies _x to _y on entry. Resetting the source's
# transform before cloning makes the resulting _y prove the entry order.
def clone_order_property_index(index):
    return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', index))

def clone_order_set_property(target, index, value):
    return (avm1_push_string(target) + clone_order_property_index(index) +
            avm1_push_s32(value) + bytes([0x23]))

clone_nested_child = swf_builder.addDefineSprite(
    200, 1, doAction(clone_order_set_property('../', 0, 1) + bytes([0])) +
    tag(1) + tag(0))
clone_nested_parent_actions = (
    avm1_push_string('') + clone_order_property_index(1) +
    avm1_push_string('') + clone_order_property_index(0) +
    bytes([0x22, 0x23, 0]))
clone_nested_parent = swf_builder.addDefineSprite(
    201, 1,
    swf_builder.addPlaceObject2(1, 200, name='nested') +
    doAction(clone_nested_parent_actions) + tag(1) + tag(0))
clone_nested_level_root = (
    clone_nested_child + clone_nested_parent +
    swf_builder.addPlaceObject2(1, 201, name='source') +
    doAction(clone_order_set_property('/source', 0, 0) +
             clone_order_set_property('/source', 1, 0) +
             avm1_push_string('/source') + avm1_push_string('clone') +
             avm1_push_s32(3) + bytes([0x24, 0])) +
    tag(1) + tag(1))
(out/'loaded-clone-nested-entry-level.swf').write_bytes(
    swf(movie(clone_nested_level_root, frames=3), version=4))
clone_nested_host_root = (
    doAction(avm1_long_action(0x83,
                             b'loaded-clone-nested-entry-level.swf\0_level3\0')) +
    tag(1) + tag(1) + tag(1))
(out/'loaded-clone-nested-entry-demo.swf').write_bytes(
    swf(movie(clone_nested_host_root, frames=3), version=4))

# Keep the repeated parent goto clock check inside an asynchronously loaded
# level, where RabbitKiller creates its cloned rabbits.
loaded_clone_nav_leaf = swf_builder.addDefineSprite(222, 1, tag(1) + tag(0))
loaded_clone_nav_child = swf_builder.addDefineSprite(
    220, 4,
    doAction(clone_order_set_property('', 0, 11) +
             avm1_long_action(0x81, u16(3)) + bytes([0x06, 0])) + tag(1) +
    doAction(clone_order_set_property('', 0, 22)) + tag(1) +
    doAction(clone_order_set_property('', 0, 33)) + tag(1) +
    b''.join(swf_builder.addPlaceObject2(depth, 222, name=f'leaf{depth}')
             for depth in range(1, 9)) +
    doAction(clone_order_set_property('', 0, 44)) + tag(1) + tag(0))
loaded_clone_nav_parent = swf_builder.addDefineSprite(
    221, 1,
    swf_builder.addPlaceObject2(1, 220, name='nested') +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06, 0])) +
    tag(1) + tag(0))
loaded_clone_nav_level = (
    loaded_clone_nav_leaf + loaded_clone_nav_child + loaded_clone_nav_parent +
    swf_builder.addPlaceObject2(1, 221, name='source') + tag(1) +
    doAction(avm1_push_string('/source') + avm1_push_string('clone') +
             avm1_push_s32(16384) + bytes([0x24, 0])) +
    tag(1) + tag(1) + tag(1))
(out/'loaded-clone-parent-goto-child-clock-level.swf').write_bytes(
    swf(movie(loaded_clone_nav_level, frames=4), version=4))
loaded_clone_nav_host = (
    doAction(avm1_long_action(
        0x83, b'loaded-clone-parent-goto-child-clock-level.swf\0_level3\0')) +
    tag(1) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'loaded-clone-parent-goto-child-clock-demo.swf').write_bytes(
    swf(movie(loaded_clone_nav_host, frames=5), version=4))

# Keep the child/parent entry-order check independent of loaded-level path
# resolution: the nested child increments root _x, then the cloned parent copies
# that value to _y. The root resets _x immediately before CloneSprite, so the
# marker also detects duplicate child-frame entry.
clone_root_child = swf_builder.addDefineSprite(
    202, 1,
    doAction(avm1_push_string('/') + clone_order_property_index(0) +
             avm1_push_string('/') + clone_order_property_index(0) +
             bytes([0x22]) + avm1_push_s32(1) + bytes([0x0a, 0x23, 0])) +
    tag(1) + tag(0))
clone_root_parent_actions = (
    avm1_push_string('') + clone_order_property_index(1) +
    avm1_push_string('/') + clone_order_property_index(0) +
    bytes([0x22, 0x23, 0]))
clone_root_parent = swf_builder.addDefineSprite(
    203, 1,
    swf_builder.addPlaceObject2(1, 202, name='nested') +
    doAction(clone_root_parent_actions) + tag(1) + tag(0))
clone_root_tags = (
    clone_root_child + clone_root_parent +
    swf_builder.addPlaceObject2(1, 203, name='source') +
    doAction(clone_order_set_property('', 0, 0) +
             avm1_push_string('/source') + avm1_push_string('clone') +
             avm1_push_s32(3) + bytes([0x24, 0])) +
    tag(1))
(out/'avm1-clone-nested-first-entry-swf4-demo.swf').write_bytes(
    swf(movie(clone_root_tags, frames=1), version=4))

# A cloned parent registers its nested clips as independent player timelines.
# Pin the nested clip's playhead on each host frame, including after the source
# and clone share the same authored subtree.
clone_clock_leaf_a = swf_builder.addDefineSprite(215, 1, tag(1) + tag(0))
clone_clock_leaf_b = swf_builder.addDefineSprite(216, 1, tag(1) + tag(0))
clone_clock_leaf_c = swf_builder.addDefineSprite(217, 1, tag(1) + tag(0))
clone_clock_child = swf_builder.addDefineSprite(
    213, 3,
    swf_builder.addPlaceObject2(1, 215, name='leafA') +
    doAction(clone_order_set_property('', 0, 11)) + tag(1) +
    swf_builder.addPlaceObject2(2, 216, name='leafB') +
    doAction(clone_order_set_property('', 0, 22)) + tag(1) +
    tag(28, u16(1)) +
    swf_builder.addPlaceObject2(3, 217, name='leafC') +
    doAction(clone_order_set_property('', 0, 33)) + tag(1) + tag(0))
clone_clock_parent = swf_builder.addDefineSprite(
    214, 1,
    swf_builder.addPlaceObject2(1, 213, name='nested') + tag(1) + tag(0))
clone_clock_root = (
    clone_clock_leaf_a + clone_clock_leaf_b + clone_clock_leaf_c +
    clone_clock_child + clone_clock_parent +
    swf_builder.addPlaceObject2(1, 214, name='source') +
    tag(1) +
    doAction(avm1_push_string('/source') + avm1_push_string('clone') +
             avm1_push_s32(16384) + bytes([0x24, 0])) +
    tag(1) + tag(1))
(out/'avm1-clone-nested-clock-swf4-demo.swf').write_bytes(
    swf(movie(clone_clock_root, frames=3), version=4))

# A cloned parent that navigates to its current frame and resumes on every
# player pass must not suppress its nested clip's independent frame entry.
# RabbitKiller's one-frame hase_3 follows this pattern while its nested hase
# continues advancing.
clone_nav_clock_child = swf_builder.addDefineSprite(
    218, 4,
    doAction(clone_order_set_property('', 0, 11)) + tag(1) +
    doAction(clone_order_set_property('', 0, 22)) + tag(1) +
    doAction(clone_order_set_property('', 0, 33)) + tag(1) +
    doAction(clone_order_set_property('', 0, 44)) + tag(1) + tag(0))
clone_nav_clock_parent = swf_builder.addDefineSprite(
    219, 1,
    swf_builder.addPlaceObject2(1, 218, name='nested') +
    doAction(avm1_long_action(0x81, u16(0)) + bytes([0x06, 0])) +
    tag(1) + tag(0))
clone_nav_clock_root = (
    clone_nav_clock_child + clone_nav_clock_parent +
    swf_builder.addPlaceObject2(1, 219, name='source') +
    tag(1) +
    doAction(avm1_push_string('/source') + avm1_push_string('clone') +
             avm1_push_s32(16384) + bytes([0x24, 0])) +
    tag(1) + tag(1) + tag(1))
(out/'avm1-clone-parent-goto-child-clock-swf4-demo.swf').write_bytes(
    swf(movie(clone_nav_clock_root, frames=4), version=4))

# CloneSprite's nested first-frame action joins a player pass after sibling
# clips whose frame actions were already queued earlier in that pass.
clone_queue_sibling = swf_builder.addDefineSprite(
    207, 2,
    tag(1) + doAction(clone_order_set_property('/source', 0, 1) +
                      bytes([0x07, 0])) + tag(1) + tag(0))
clone_queue_nested = swf_builder.addDefineSprite(
    208, 1, doAction(bytes([0x07, 0])) + tag(1) + tag(0))
clone_queue_source = swf_builder.addDefineSprite(
    209, 1,
    swf_builder.addPlaceObject2(1, 208, name='nested') +
    doAction(avm1_push_string('') + clone_order_property_index(1) +
             avm1_push_string('/source') + clone_order_property_index(0) +
             bytes([0x22, 0x23, 0x07, 0])) + tag(1) + tag(0))
clone_queue_cloner = swf_builder.addDefineSprite(
    210, 2,
    tag(1) + doAction(avm1_push_string('/source') + avm1_push_string('clone') +
                      avm1_push_s32(16384) + bytes([0x24, 0x07, 0])) +
    tag(1) + tag(0))
clone_queue_level_root = (
    clone_queue_sibling + clone_queue_nested + clone_queue_source + clone_queue_cloner +
    swf_builder.addPlaceObject2(1, 209, name='source') +
    swf_builder.addPlaceObject2(2, 207, name='sibling') +
    swf_builder.addPlaceObject2(3, 210, name='cloner') + tag(1) + tag(0))
(out/'avm1-clone-nested-queue-level.swf').write_bytes(
    swf(movie(clone_queue_level_root, frames=1), version=4))
clone_queue_host_root = (
    doAction(avm1_long_action(
        0x83, b'avm1-clone-nested-queue-level.swf\0_level3\0')) + tag(1) * 12)
(out/'avm1-clone-nested-queue-swf4-demo.swf').write_bytes(
    swf(movie(clone_queue_host_root, frames=12), version=4))

# A clip already on the host's execution list precedes a level loaded later in
# the same movie. The player's global AVM1 list prepends newly instantiated
# clips, so on subsequent player frames the loaded-level root runs before this
# host child. Both write the loaded level's x property: the host child should
# win regardless of its owning AvmSession. This catches per-AvmSession frame passes
# that always run host children ahead of loaded-level entries.
global_order_host_child = swf_builder.addDefineSprite(
    194, 2,
    doAction(set_level_x(20)) + tag(1) +
    doAction(set_level_x(21)) + tag(1) + tag(0))
global_order_level_root = (
    doAction(set_level_x(30)) + tag(1) +
    doAction(set_level_x(31)) + tag(1))
global_order_host_root = (
    global_order_host_child +
    swf_builder.addPlaceObject2(1, 194, name='hostChild') +
    doAction(avm1_long_action(0x83, b'entry-order-global-level.swf\0_level3\0')) +
    tag(1) + tag(1) + tag(1))
(out/'entry-order-global-level.swf').write_bytes(
    swf(movie(global_order_level_root, frames=2), version=4))
(out/'host-global-level-exec-order-demo.swf').write_bytes(
    swf(movie(global_order_host_root, frames=4), version=4))

# Sibling clips in a loaded level join the player's global AVM1 execution list
# in placement order, with later placements visited first on the next pass.
# Both frame-2 actions write the same level property, so the earlier sibling
# must be the final writer (x=11).
def make_sibling_order_clip(character_id, first_value, second_value):
    return swf_builder.addDefineSprite(
        character_id, 2,
        doAction(set_level_x(first_value)) + tag(1) +
        doAction(set_level_x(second_value)) + tag(1) + tag(0))

sibling_order_a = make_sibling_order_clip(198, 1, 11)
sibling_order_b = make_sibling_order_clip(199, 2, 22)
sibling_order_level_root = (
    sibling_order_a + sibling_order_b +
    swf_builder.addPlaceObject2(1, 198, name='siblingA') +
    swf_builder.addPlaceObject2(2, 199, name='siblingB') +
    tag(1) + tag(1) + tag(1))
(out/'loaded-level-sibling-exec-order.swf').write_bytes(
    swf(movie(sibling_order_level_root, frames=3), version=4))
sibling_order_host_root = (
    doAction(avm1_long_action(0x83,
                             b'loaded-level-sibling-exec-order.swf\0_level3\0')) +
    tag(1) + tag(1) + tag(1))
(out/'loaded-level-sibling-exec-order-demo.swf').write_bytes(
    swf(movie(sibling_order_host_root, frames=3), version=4))

nav_host_actions = (avm1_long_action(0x83, b'level-nav-continues.swf\x00_level3\x00') +
                    avm1_long_action(0x8b, b'_level3\x00') + avm1_long_action(0x81, u16(0)) +
                    swf_builder.addPlay() +
                    swf_builder.addStop() +  # rabbitkiller's Stop, in the SAME block right after the level
                    # navigation: the reference records it elsewhere and keeps the stage playing here,
                    avm1_long_action(0x8b, b'_root.schild\x00') + avm1_long_action(0x81, u16(2)) +
                    swf_builder.addPlay())
nav_host_root = (tag(9, bytes([15, 39, 57])) + tag(32, square(red=150, shape_id=92)) +
                 nav_continues_sprite +
                 swf_builder.addPlaceObject2(1, 91, x=2000, y=0, name="schild") +
                 doAction(nav_host_actions) + tag(1) + tag(1) + tag(1))
(out/'host-extra-stop-after-nav-demo.swf').write_bytes(
    swf(movie(nav_host_root, frames=3), version=4))
# A loaded level is a movie clip in the host's clip_exec_list, and a movie clip's playhead
# STOPS at its authored last frame rather than wrapping like the stage's looping player
# (`docs/swf-spec-19.txt:1157-1163` `Play frame: ... stays on the last frame`; the reference
# stops the clip's playhead there, `../RuffleTrace/core/src/display_object/movie_clip.rs:1385
# `NextFrame::Same` calling stop). rabbitkiller proves the cost of wrapping: its `_level2`/
# `_level3` answered 87/88 against the reference's 1/1, so end-game panel rows drew over the
# playfield. This gate loads a two-frame level into a looping host: the parked level keeps
# answering frame 2 with frame 2's content, while a wrapping level cycles back to frame 1.
last_frame_level = swf(movie(tag(32, square(240, 40, 40)) +
                    tag(1) +
                    tag(26, bytes([6]) + u16(1) + u16(1) + matrix(1000, 1000)) +
                    tag(1), frames=2), version=4)
(out/'level-last-frame-stop-level.swf').write_bytes(last_frame_level)
last_frame_stop_root = (tag(9, bytes([10, 10, 30])) +
                        tag(32, square(40, 200, 40)) +
                        doAction(avm1_long_action(0x83,
                                                 b'level-last-frame-stop-level.swf\x00_level2\x00')) +
                        tag(1) + tag(1) + tag(1))
(out/'level-last-frame-stop-demo.swf').write_bytes(
    swf(movie(last_frame_stop_root, frames=3), version=4))
# Gate for the placed-clip clock under an authored root Stop: rabbitkiller's halted root answers
# `avm1.clip._root.schild.currentFrame` 6 with `playing` 1 and folds the placed clip's later
# frames into `_root.width`/`height`, while NSR parks the placed clip at the halt.
root_sprite_stop_sprite = swf_builder.addDefineSprite(108, 2,
    swf_builder.addPlaceObject2(depth=1, character_id=1, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() +
    swf_builder.addPlaceObject2(depth=1, character_id=2, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() + swf_builder.addEnd())
root_sprite_stop_tags = (tag(32, square(red=240, shape_id=1)) + tag(32, square(blue=235, shape_id=2)) +
                         root_sprite_stop_sprite +
                         swf_builder.addPlaceObject2(depth=2, character_id=108, name=b'schild') +
                         tag(1) + tag(1) + swf_builder.addDoAction(bytes([0x37, 0, 0])) + tag(1))
(out/'root-sprite-stop-halt-demo.swf').write_bytes(
    swf(movie(root_sprite_stop_tags, frames=3), version=4))
# A MovieClip press starts an unconstrained drag using an empty target path
# (the executing clip), and release ends it. Moving after release must leave
# the display object at its final dragged position.
drag_start_actions = (
    avm1_long_action(0x96, b'\0_root.dragStarted\0' + bytes([5, 1])) +
    bytes([0x1d]) +
    avm1_long_action(0x96, bytes([5, 0, 5, 0]) + b'\0_root.dragger\0') +
    bytes([0x27, 0]))
drag_end_actions = bytes([0x28, 0])
drag_clip_actions = (u16(0) + u32(0x0030) +
                      clip_action_record(0x0010, drag_start_actions) +
                      clip_action_record(0x0020, drag_end_actions) + u32(0))
drag_start_end_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
                       tag(26, bytes([0xA6]) + u16(1) + u16(1) + matrix(2000, 2000) +
                           b'dragger\0' + drag_clip_actions) + tag(1))
(out/'avm1-drag-start-end-demo.swf').write_bytes(swf(movie(drag_start_end_tags)))

# Center-locked horizontal dragging inside a translated parent must assign the
# pointer in the child's parent space, not the root stage space. The start point
# is (210,160) on stage but (110,110) in the parent; after moving to (250,190),
# the child's local position must be (150,100), with y clamped.
nested_drag_start_actions = (
    avm1_long_action(0x96, b'\0_root.dragStarted\0' + bytes([5, 1])) + bytes([0x1d]) +
    avm1_push_s32(0) + avm1_push_s32(100) +
    avm1_push_s32(300) + avm1_push_s32(100) +
    avm1_long_action(0x96, bytes([5, 1, 5, 1])) +
    avm1_push_string('_root.container.dragger') +
    bytes([0x27, 0]))
nested_drag_child = swf_builder.addDefineSprite(
    997, 1,
    swf_builder.addDoAction(nested_drag_start_actions) +
    swf_builder.addPlaceObject2(depth=1, character_id=1, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() + swf_builder.addEnd())
nested_drag_parent = swf_builder.addDefineSprite(
    998, 1,
    swf_builder.addPlaceObject2(
        depth=1, character_id=997, transform=matrix(2000, 2000), name=b'dragger') +
    swf_builder.addShowFrame() + swf_builder.addEnd())
nested_drag_tags = (
    tag(32, square(240, 40, 40, shape_id=1)) + nested_drag_child + nested_drag_parent +
    swf_builder.addPlaceObject2(
        depth=1, character_id=998, transform=matrix(2000, 1000), name=b'container') +
    tag(1))
(out/'avm1-drag-nested-parent-demo.swf').write_bytes(
    swf(movie(nested_drag_tags), version=6))

# `_droptarget` reports the named object under an active dragged clip, not the
# clip itself. Put the dropzone behind the moving dragger so a hit test must
# temporarily ignore the dragger to discover the correct target. Root frame 1
# seeks and stops on frame 2, where the dropzone is placed; advancing the global
# clock must not make hit testing inspect a different root frame.
drop_target_actions = (
    avm1_long_action(0x96, b'\0_droptarget\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0/dropzone\0') + bytes([0x13]) +
    avm1_long_action(0x96, b'\0_root.dropMatched\0') +
    bytes([0x4d, 0x1d, 0x28, 0]))
drop_target_button = button2_tag(
    4, button2_state_record[:-1],
    [(0x0004, drag_start_actions), (0x0008, drop_target_actions)])
drop_dragger_sprite = (
    tag(39, u16(2) + u16(1) +
        tag(26, bytes([0x06]) + u16(1) + u16(4) + matrix(0, 0)) +
        tag(1) + tag(0)))
drop_target_sprite = (
    tag(39, u16(3) + u16(1) +
        tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) +
        tag(1) + tag(0)))
drop_target_tags = (
    tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
    drop_target_button + drop_dragger_sprite + drop_target_sprite +
    tag(26, bytes([0x26]) + u16(2) + u16(2) + matrix(2000, 2000) +
        b'dragger\0') +
    doAction(avm1_long_action(0x81, u16(1))) + tag(1) +
    tag(26, bytes([0x26]) + u16(1) + u16(3) + matrix(4000, 2000) +
        b'dropzone\0') + tag(1))
(out/'avm1-drag-drop-target-swf6-demo.swf').write_bytes(
    swf(movie(drop_target_tags, frames=2), version=6))

# Starting a lock-center drag from a release action must synchronize it to the
# pointer at the end of that event, without requiring a later mouse move.
lock_center_drag_actions = (
    avm1_long_action(0x96, b'\0_root.dragStarted\0' + bytes([5, 1])) +
    bytes([0x1d]) +
    avm1_long_action(0x96, bytes([5, 0, 5, 1]) + b'\0_root.dragger\0') +
    bytes([0x27, 0]))
lock_center_drag_clip_actions = clip_actions([(0x0800, lock_center_drag_actions)], 6)
lock_center_drag_sprite = (
    tag(39, u16(2) + u16(1) +
        tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) +
        tag(1) + tag(0)))
lock_center_drag_tags = (
    tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
    lock_center_drag_sprite +
    tag(26, bytes([0xA6]) + u16(1) + u16(2) + matrix(2000, 2000) +
        b'dragger\0' + lock_center_drag_clip_actions) + tag(1))
(out/'avm1-drag-lock-center-release-demo.swf').write_bytes(
    swf(movie(lock_center_drag_tags), version=6))

# A frame action can start a drag after the pointer has moved. The player applies
# startDrag's final position after running that frame's AVM1 action pass.
lock_center_frame_drag_actions = (
    avm1_long_action(0x96, bytes([5, 0, 5, 1]) + b'\0_root.dragger\0') +
    bytes([0x27, 0]))
lock_center_frame_drag_tags = (
    tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
    tag(39, u16(2) + u16(1) +
        tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) +
        tag(1) + tag(0)) +
    tag(26, bytes([0x26]) + u16(1) + u16(2) + matrix(2000, 2000) +
        b'dragger\0') + tag(1) +
    doAction(lock_center_frame_drag_actions) + tag(1))
(out/'avm1-drag-lock-center-frame-action-demo.swf').write_bytes(
    swf(movie(lock_center_frame_drag_tags, frames=2), version=6))

# A parked root still runs its placed clips. Keep the stage root stopped while
# a child frame action starts a drag, then pin the post-pass pointer sync.
stopped_root_drag_actions = (
    avm1_long_action(0x96, bytes([5, 0, 5, 1]) + b'\0\0') + bytes([0x27, 0]))
stopped_root_drag_sprite = (
    tag(39, u16(2) + u16(2) +
        tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) +
        doAction(stopped_root_drag_actions) + tag(1) + tag(0)))
stopped_root_drag_tags = (
    tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
    stopped_root_drag_sprite +
    tag(26, bytes([0x26]) + u16(1) + u16(2) + matrix(2000, 2000) +
        b'dragger\0') +
    doAction(bytes([0x07, 0])) + tag(1))
(out/'avm1-drag-lock-center-stopped-root-demo.swf').write_bytes(
    swf(movie(stopped_root_drag_tags), version=6))

def constrained_drag_fixture(name, x_min, x_max, y_min, y_max):
    number = lambda value: bytes([7]) + struct.pack('<i', value)
    actions = (
        avm1_long_action(0x96, b'\0_root.dragStarted\0' + bytes([5, 1])) +
        bytes([0x1d]) +
        avm1_long_action(0x96, number(x_min) + number(y_min) + number(x_max) +
                         number(y_max) + bytes([5, 1, 5, 0]) +
                         b'\0_root.dragger\0') +
        bytes([0x27, 0]))
    records = (u16(0) + u32(0x0010) +
               clip_action_record(0x0010, actions) + u32(0))
    tags = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) +
            tag(26, bytes([0xA6]) + u16(1) + u16(1) + matrix(2000, 2000) +
                b'dragger\0' + records) + tag(1))
    (out/name).write_bytes(swf(movie(tags)))

# Equal y bounds constrain the clip to horizontal travel; equal x bounds
# constrain it to vertical travel.
constrained_drag_fixture('avm1-drag-horizontal-demo.swf', 0, 300, 100, 100)
constrained_drag_fixture('avm1-drag-vertical-demo.swf', 100, 100, 0, 300)

# Press and Release ClipActions only exist from SWF 6 on (docs/swf-spec-19.txt:1336-1360
# CLIPEVENTFLAGS: ClipEventPress/ClipEventRelease are "SWF 6 and later", and the 4-byte
# CLIPEVENTFLAGS mask is the SWF 6+ form). The table's rows are MSB-first, so the emitted
# bits follow swf/src/types.rs:474-497 in the reference: LOAD 1, ENTER_FRAME 2, UNLOAD 4,
# MOUSE_MOVE 8, MOUSE_DOWN 0x10, MOUSE_UP 0x20, KEY_DOWN 0x40, KEY_UP 0x80, DATA 0x100,
# INITIALIZE 0x200, PRESS 0x400, RELEASE 0x800. A ClipAction list also attaches only to a
# MovieClip placement, never to a Graphic (core/src/display_object/movie_clip.rs:1551
# `child.as_movie_clip()`), and Press fires through the hit-test hover (core/src/player.rs:1753
# `context.mouse_data.hovered`), so the dragged instance is a DefineSprite that contains the
# square and the pointer has to be inside it when the press arrives.
drag_press_clip_actions = (
    u16(0) + u32(0xc00) +
    clip_action_record(0x400, drag_start_actions) +
    clip_action_record(0x800, drag_end_actions) + u32(0))
drag_sprite = tag(39, u16(2) + u16(1) +
                  tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0))
drag_press_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) + drag_sprite +
                   tag(26, bytes([0xA6]) + u16(1) + u16(2) + matrix(2000, 2000) +
                       b'dragger\0' + drag_press_clip_actions) + tag(1))
(out/'avm1-drag-press-release-swf6-demo.swf').write_bytes(
    swf(movie(drag_press_tags, frames=2), version=6))

# RELEASE_OUTSIDE (0x1000) is a separate CLIPEVENTFLAGS leg from RELEASE (0x800), and the
# reference only answers RELEASE while the pointer is still over the display object it recorded
# at PRESS (core/src/player.rs:1764 `context.mouse_data.pressed(button)` compared with the
# hovered object at core/src/player.rs:1770 `released_inside`; otherwise the else arm pushes
# ClipEvent::ReleaseOutside). An unconstrained drag chases the pointer, so the pointer can never
# leave the box and the inside leg masks the outside one. A clamped drag (`startDrag` with
# constrain=true and pixel bounds, the shape constrained_drag_fixture already proves) lets the
# pointer run past the box, so this fixture presses, drags past the clamp, and releases where the
# pointer is no longer over the instance. One counter per leg proves which flag answered: the
# drive releases OUTSIDE, so v6ReleaseCount must stay absent while v6ReleaseOutsideCount lands,
# and the follow-up mousemove must leave the instance parked because RELEASE_OUTSIDE ran stopDrag.
drag_number = lambda value: bytes([7]) + struct.pack('<i', value)
# `clip_bump` closes its action stream with an explicit End byte, which is fine as the LAST
# record of a ClipAction list but would truncate the rest of a longer handler, so the bump
# helper here leaves termination to the handler's trailing opcode.
def drag_bump(name):
    path = b'\0_root.' + name.encode() + b'\0'
    return (avm1_long_action(0x96, path) + avm1_long_action(0x96, path) + bytes([0x1c]) +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) + bytes([0x47, 0x1d]))
drag_press_out_actions = (
    drag_bump('v6PressCount') +
    avm1_long_action(0x96, b'\0_root.dragStarted\0' + bytes([5, 1])) + bytes([0x1d]) +
    avm1_long_action(0x96, drag_number(0) + drag_number(0) + drag_number(200) +
                     drag_number(200) + bytes([5, 1, 5, 0]) + b'\0_root.dragger\0') +
    bytes([0x27, 0]))
drag_release_in_actions = (
    drag_bump('v6ReleaseCount') +
    avm1_long_action(0x96, b'\0_root.dragStarted\0' + bytes([5, 0])) + bytes([0x1d]) +
    bytes([0x28, 0]))
drag_release_out_actions = (
    drag_bump('v6ReleaseOutsideCount') +
    avm1_long_action(0x96, b'\0_root.dragStarted\0' + bytes([5, 0])) + bytes([0x1d]) +
    bytes([0x28, 0]))
drag_press_outside_clip_actions = (
    u16(0) + u32(0x1c00) +
    clip_action_record(0x400, drag_press_out_actions) +
    clip_action_record(0x800, drag_release_in_actions) +
    clip_action_record(0x1000, drag_release_out_actions) + u32(0))
drag_press_outside_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) + drag_sprite +
                           tag(26, bytes([0xA6]) + u16(1) + u16(2) + matrix(2000, 2000) +
                                b'dragger\0' + drag_press_outside_clip_actions) + tag(1))
(out/'avm1-drag-press-release-outside-swf6-demo.swf').write_bytes(
    swf(movie(drag_press_outside_tags, frames=2), version=6))

# The debug-state observer must not silently drop deep placements. MRS places its
# death clip named `Mort` at depth 309 while 150+ earlier instances are already
# present; a 128-instance cap hid that clip from NSR's probe dump although the
# reference walks the whole live display list. The instance keys sort as text, so
# 150 depths beginning with `1` all precede depth 900, leaving `deep` beyond the
# old cap while staying under the reference's scalar budget.
debug_cap_sprite = (tag(39, u16(2) + u16(1) +
                        tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) +
                        tag(1) + tag(0)))
debug_cap_tags = tag(9, bytes([24, 34, 52])) + tag(32, square(240, 40, 40)) + debug_cap_sprite
for depth in range(1, 151):
    debug_cap_tags += tag(26, bytes([0x26]) + u16(depth) + u16(2) +
                          matrix(depth * 40, 2000) + f'c{depth}\0'.encode())
debug_cap_tags += tag(26, bytes([0x26]) + u16(900) + u16(2) + matrix(0, 2000) + b'deep\0')
debug_cap_tags += tag(1)
(out/'avm1-debug-state-deep-placement-demo.swf').write_bytes(swf(movie(debug_cap_tags)))

# The AVM1 timeline binder must not cut off nested children at the old 4096
# instance ceiling. Each root sprite owns one shape; the last sprite would be
# left as an empty shell when the recursive binding budget is exhausted.
binding_budget_sprite = (tag(39, u16(40) + u16(1) +
                             tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) +
                             tag(1) + tag(0)))
binding_budget_tags = (tag(9, bytes([24, 34, 52])) +
                       tag(32, square(240, 40, 40)) + binding_budget_sprite)
for depth in range(1, 2050):
    is_last = depth == 2049
    flags = 0x26 if is_last else 0x06
    binding_budget_tags += (tag(26, bytes([flags]) + u16(depth) + u16(40) + matrix(0, 0) +
                                (b'late\0' if is_last else b'')))
binding_budget_tags += tag(1)
(out/'avm1-timeline-binding-budget-demo.swf').write_bytes(
    swf(movie(binding_budget_tags)))

# Ruffle applies a goto's Play request BEFORE the destination frame's actions, so
# an authored Stop on that frame wins and the root stays parked. The worker's
# `goto <label> play=1` must therefore leave the root paused here even though it
# asked for Play. Keep a later frame so the buggy post-actions `paused = !play`
# assignment is visible as an advance on the first tick.
avm1_goto_play_stop_tags = (
    tag(9, bytes([0, 0, 0])) +
    tag(1) +
    tag(43, b'Wait\0') +
    doAction(bytes([0x07, 0])) +
    tag(1) +
    tag(1))
(out/'avm1-goto-play-stop-demo.swf').write_bytes(
    swf(movie(avm1_goto_play_stop_tags, frames=3), version=3))

# A parent that loops from its own last frame back to frame 1 re-places the child at depth 1.
# The child's frame-1 entry is a bare Stop, so the fresh instantiation must sit stopped at
# frame 1. MRS's Tableau loops after the chute's `GoToLabel reset`, re-placing VarFumee1
# (sprite 189) at frame 1; Ruffle runs that fresh frame-1 Stop, NSR resumed the re-placed
# instance playing and advanced it to frame 2, whose `GoToLabel Fumee1` hijacked Tableau.
loop_child_c_sprite = (tag(39, u16(96) + u16(3) +
                           doAction(bytes([0x07, 0])) + tag(1) + tag(1) + tag(1) + tag(0)))
loop_child_p_sprite = (tag(39, u16(97) + u16(4) +
                           tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'c\0') +
                           tag(1) + tag(1) + tag(1) + tag(1) + tag(0)))
loop_child_tags = (tag(9, bytes([0, 0, 0])) +
                   tag(32, square(blue=235, shape_id=1)) +
                   loop_child_c_sprite + loop_child_p_sprite +
                   tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'p\0') +
                   tag(1) + tag(1) + tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-parent-loop-child-frame1-entry-demo.swf').write_bytes(
    swf(movie(loop_child_tags, frames=6), version=3))

# The MRS shape adds an authored RemoveObject before the parent loops: VarFumee1 is placed
# on Tableau frame 1 and removed at 1045, so the loop's next pass creates a FRESH instance.
# The fresh instance's frame-1 Stop must still run. Without the removal the same child merely
# survives the rewind and both engines agree, so the removal is the load-bearing difference.
loop_remove_child_p_sprite = (tag(39, u16(97) + u16(4) +
                                  tag(26, bytes([0x26]) + u16(1) + u16(96) + matrix(0, 0) + b'c\0') +
                                  tag(26, bytes([0x06]) + u16(2) + u16(98) + matrix(0, 0)) +
                                  tag(1) + tag(1) +
                                  tag(28, u16(1)) + tag(28, u16(2)) + tag(1) +
                                  tag(1) + tag(0)))
loop_remove_child_tags = (tag(9, bytes([0, 0, 0])) +
                          tag(32, square(blue=235, shape_id=1)) +
                          loop_child_c_sprite +
                          tag(39, u16(98) + u16(1) + tag(1) + tag(0)) +
                          loop_remove_child_p_sprite +
                          tag(26, bytes([0x26]) + u16(1) + u16(97) + matrix(0, 0) + b'p\0') +
                          tag(1) + tag(1) + tag(1) + tag(1))
(out/'avm1-parent-loop-remove-child-frame1-entry-demo.swf').write_bytes(
    swf(movie(loop_remove_child_tags, frames=4), version=3))

# A bare `clip:variable` GetVariable path addresses a named child movie clip even
# without a leading slash. The intro clip sets `done="1"` on its own timeline; the
# root frame-1 script copies `intro:done` to `observedColon` and stays on frame 1
# until the child signal arrives, then advances into the stopped frame 2 menu.
# Treating the whole string as a literal variable name never sees the child value
# and freezes the main menu, as in SnakeMania.swf.
colon_done_sprite = (tag(39, u16(91) + u16(1) +
    doAction(avm1_long_action(0x96, b'\0done\0') +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 1)) +
            bytes([0x1d, 0x07, 0])) +
    tag(1) + tag(0)))
colon_restart_actions = (avm1_long_action(0x96, bytes([7]) + struct.pack('<i', 0)) +
                         avm1_long_action(0x81, u16(0)))
colon_done_root_actions = (
    avm1_long_action(0x96, b'\0observedColon\0') +
    avm1_long_action(0x96, b'\0intro:done\0') + bytes([0x1c, 0x1d]) +
    avm1_long_action(0x96, b'\0intro:done\0') + bytes([0x1c]) +
    avm1_long_action(0x96, b'\0' + b'1' + b'\0') + bytes([0x13]) +
    avm1_long_action(0x9d, struct.pack('<h', len(colon_restart_actions))) +
    colon_restart_actions + bytes([0]))
colon_done_tags = (tag(32, square(blue=235, shape_id=1)) +
                   colon_done_sprite +
                   tag(26, bytes([0x26]) + u16(1) + u16(91) + matrix(0, 0) + b'intro\0') +
                   doAction(colon_done_root_actions) + tag(1) +
                   doAction(bytes([0x07, 0])) + tag(1))
colon_done_body = (rect(0, 13000, 0, 11000) + u16(24 << 8) + u16(2) +
                   colon_done_tags + tag(0))
(out/'avm1-colon-variable-relative-demo.swf').write_bytes(
    swf(colon_done_body, version=4))

# Connect434 writes a timeline variable named `height` in brain2 and reads it
# through `brain2:height` on the next root frame. The intervening display-bound
# refresh must not overwrite an authored variable with geometric bounds.
connect434_brain2_sprite = swf_builder.addDefineSprite(
    997, 2, doAction(
        avm1_push_string('height') + avm1_push_s32(4) + bytes([0x1D, 0])) +
    tag(1) + tag(1) + tag(0))
connect434_root_read_height = (
    avm1_push_string('observed') +
    avm1_push_string('brain2:height') + bytes([0x1C, 0x1D, 0]))
connect434_variable_refresh_tags = (
    connect434_brain2_sprite +
    swf_builder.addPlaceObject2(1, 997, name='brain2') + tag(1) +
    doAction(connect434_root_read_height) + tag(1))
(out/'avm1-connect434-sibling-variable-refresh-demo.swf').write_bytes(
    swf(movie(connect434_variable_refresh_tags, frames=2), version=4))

# ActionCall runs another frame's DoAction tags as a subroutine: it must not move
# the caller's playhead, and execution resumes after the call. The named `helper`
# clip calls its own `sub` label and frame 3 numerically; after both calls it hides
# itself, proving execution resumed. The root then calls `helper:sub2` across the
# clip path, which rotates helper. SnakeMania's player buttons use the bare-label
# form to call `initSnake` on the game clip without leaving the selection frame.
def avm1_call(target):
    return avm1_push_string(target) + avm1_long_action(0x9e)

def avm1_push_property_index(index):
    return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', index))

def avm1_set_property(target, index, value):
    return (avm1_push_string(target) + avm1_push_property_index(index) +
            avm1_push_s32(value) + bytes([0x23]))


# A script-written transform belongs to one placement lifetime. After the clip is
# removed and re-placed at the same depth, the authored matrix must win again.
# The first frame pushes `p` offstage; frame 2 removes it; frame 3 creates a fresh
# placement at a different position. Reusing the old script override leaves it
# invisible in NSR even though the reference starts the new instance at 160,240.
fresh_transform_player = swf_builder.addDefineSprite(
    102, 1,
    swf_builder.addPlaceObject2(1, 101) + tag(1) + tag(0))
fresh_transform_tags = (
    tag(32, square(blue=235, shape_id=101)) + fresh_transform_player +
    swf_builder.addPlaceObject2(143, 102, x=2000, y=1600, name='p') +
    doAction(avm1_set_property('/p', 0, 320) +
             avm1_set_property('/p', 1, -700)) + tag(1) +
    swf_builder.addRemoveObject2(143) + tag(1) +
    swf_builder.addPlaceObject2(143, 102, x=3200, y=4800, name='p') +
    doAction(bytes([0x07])) + tag(1))
(out/'avm1-fresh-placement-resets-transform-demo.swf').write_bytes(
    swf(movie(fresh_transform_tags, frames=3), version=4))


# AVM1 script-set translation is stored in twips, whose signed 32-bit range is
# much wider than a signed 16.16 pixel value. A clip moved beyond +/-1638.4 px
# must keep that coordinate when a later GetProperty reads its _x/_y.
wide_translation_sprite = tag(39, u16(103) + u16(1) + tag(1) + tag(0))
wide_translation_actions = (
    avm1_set_property('/probe', 0, -1852) +
    avm1_set_property('/probe', 1, -1900) +
    avm1_push_string('wideX') + avm1_push_string('/probe') +
    avm1_push_property_index(0) + bytes([0x22, 0x1d]) +
    avm1_push_string('wideY') + avm1_push_string('/probe') +
    avm1_push_property_index(1) + bytes([0x22, 0x1d]))
wide_translation_tags = (
    wide_translation_sprite +
    swf_builder.addPlaceObject2(1, 103, x=0, y=0, name='probe') +
    doAction(wide_translation_actions) + tag(1))
(out/'avm1-wide-script-translation-swf4-demo.swf').write_bytes(
    swf(movie(wide_translation_tags), version=4))


# `_xmouse`/`_ymouse` are the current stage pointer mapped into a clip's local
# coordinates. The child is translated 100x50 and scaled 2x horizontally, so
# a stage pointer at 300x200 must read as 100x150 inside it.
def avm1_read_mouse_property(target, index):
    return avm1_push_string(target) + avm1_push_property_index(index) + bytes([0x22])


mouse_property_sample = (
    avm1_push_string('rootMouseX') + avm1_read_mouse_property('/', 20) + bytes([0x1d]) +
    avm1_push_string('rootMouseY') + avm1_read_mouse_property('/', 21) + bytes([0x1d]) +
    avm1_push_string('childMouseX') + avm1_read_mouse_property('child', 20) + bytes([0x1d]) +
    avm1_push_string('childMouseY') + avm1_read_mouse_property('child', 21) + bytes([0x1d]))
mouse_property_tags = (
    swf_builder.addDefineSprite(997, 1, tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(
        1, 997, transform=matrix_scale(131072, 65536, 2000, 1000), name='child') +
    doAction(mouse_property_sample) + tag(1) +
    doAction(mouse_property_sample) + tag(1))
(out/'avm1-mouse-position-swf4-demo.swf').write_bytes(
    swf(movie(mouse_property_tags, frames=2), version=4))

# All button states use the same square. Its half-pixel edge exercises fixed
# path coverage while ToggleQuality changes only the stage-quality state.
quality_button = (
    tag(9, bytes([24, 34, 52])) + tag(32, square()) +
    button2_tag(100, button2_state_record[:-1], [(0x0004, bytes([0x08]))]) +
    swf_builder.addPlaceObject2(1, 100, x=2010, y=2000, name='switcher') +
    doAction(swf_builder.addStop()) + tag(1))
(out/'avm1-button-toggle-quality-demo.swf').write_bytes(
    swf(movie(quality_button), version=4))

# These are the compact authored visual dependencies of Nerdhunter's Quality button
# (DefineButton2 198): font 189, shapes 82/188, text states 195/196/197, and
# the original ToggleQuality action. The full game SWF is not embedded.
nerdhunter_quality_tags = (
    (10, bytes.fromhex(
        "bd001c001e006200d1004401c4013a029502c302e5027503d2030d045d041000"
        "102d68deb8f92f36b14b358259c2efebfcb35f659c886b6884ec9415207ae782"
        "dc846eccf71b1ad903d6cc6ecc6c9415287ae702dc946eceb71f1ad882d6d06e"
        "df09d000102d6a4ab8f821e9b00037c826df21ff44e161660144212198848100"
        "0381079550125ca44b3161c45ac539dc56c9c53f57aff54dd94eb055640aa229"
        "e0983657f4afce967cdc54eeb123037278f2788372692560f1bc9bee0d5c333c"
        "9fd44ef211baa0f0255ad902d6cc6edf09d000102d67daf6785999015b7264e0"
        "9affcca6dcba2d89fda6cbdb15d2560f1bc9bee0d5c333c9fd44ef211baa0ee2"
        "fa457f20990927f5815a95b2336ff06000704f9360006f904dbe43fe89c2c2cc"
        "028842433109020006e39769525ec306dd6b5d47f3200010f04c43be0379c33d"
        "cdff79bfbe00102d47a5fddc5e6ea524052e4993922fff72c525e0f3c49cee05"
        "db31f20168fc483f08800a88b99b810cd298ba464b45f8c0cd174da2ee4165ac"
        "0328e9730fe6926f3250041980108349251a94d0e94d8f55ff71bb2340a1ac88"
        "6a5c788b58865b8a4d7e6bcbf7380adbb0c9802f78f865c582181e095b6faa96"
        "b5ddf5a8fc00102d669ab8f58753b40d0f65cf2334eb467a463d6afed36fdb92"
        "996180c47e6e21f0043dd6fcc00863c3f29e3ef406e37e450037390dd05b3116"
        "b16b77163afcd797ee7015b96eeee5101532535c88fe39120e4fe970a0b20297"
        "24c9c917ffb96292f079e24e7702ee1bee402e1f7907e1107713c000102d4c94"
        "d7911fc72241c9fd2d963dc92eccec805c3ef20fc220ee278150831f4dc43e00"
        "87badf98010c787e53c7de80e06e36875769885d3303c16549783cf1273c016e"
        "cd57031bbb649802f78f865c586180e0aca5860311f000102d610abef65cf715"
        "9b31bb9540541e491b40d0f8509dbfa87afca9dc6349de1f4f2fdce02b70d17b"
        "944d61d480102d63c6b8f7289ac3a9da0687c2dbedfd43d7e54ee31a4ef0fa79"
        "7ee7015b96ee80102d4804d7dc446964790727f4b8507dbfa87afca9dc636bf3"
        "5e5fb9c056e1be6402e1f7d2c73b888912fc72241c9fd2e141f6fea1ebf2a771"
        "8dafcd797ee7015b76193005ef1f0cb8b0c301b93492aff32e4d0ad5a938972d"
        "a5e5dad81dc85e9b02cf1467a3f4eec626d7f27ee53b58753b40d0f8509dbfa8"
        "7afca9dc636bf35e5fb9c056e1be6402e1f7907e110400102d46bc3fdca76b0e"
        "a7681a1f0a13b7f50f5f953b8c6d7e6bcbf7380adc37cc805c3ef20fc220ee26"
        "2447f1c89072404b8507dbfa87afca9dc6349de1f4f2fdce02b6ec32600bde2e"
        "1971618603724b255fe65c9a17bb989b5fc9e000102d6172de7658f628f651f6"
        "17785129805187c8653e85b00e041b68854ebba236df81ec5bc9483aed26da81"
        "1f0dc7b8add9b9dca9ecc36fa705c0102d09bc394f1f7a0371b722c09bac866a"
        "4c988b58463b8b293bc3e9e5fb9c056e1a2f7289ac3a9da0687c283c8025c932"
        "7245ffee5a24bc1e78939dc0bb868ddca26b0ea7681a1eebd2600431e1f00010"
        "2d09fc594f9e6c0371b1a55f634f8f9d265fa49a31a5b2db200eec549a974ffb"
        "91adb7df9aeaf9da1aafc0d7cad801fbf30fef80dcf2df1dca16b128b486df0a"
        "7f181983e9a46dcb247406751e320a70d09b943d62516909be14d2502d4f1d00"
    )),
    (13, bytes.fromhex(
        "bd001153657270656e74696e65204d656469756d1020454751616465696c6d6e"
        "747579"
    )),
    (2, bytes.fromhex(
        "520065f79b2f9f08500100ff00000010156d979f785cce888ae18d3a1dd800"
    )),
    (2, bytes.fromhex(
        "bc005d8f4e9d5c55000100666666021400cccccc1400000000123569abb0ee14"
        "ffa2cbc8786c1e84d100"
    )),
    (11, bytes.fromhex(
        "c3006191bcd822094816c5800004098fbd00ffffff0100f70018010736562d51"
        "61053729da1f56a000"
    )),
    (11, bytes.fromhex(
        "c4006191bcd822094816c5800004098fbd00ffff000100f70018010736562d51"
        "61053729da1f56a000"
    )),
    (11, bytes.fromhex(
        "c5006191bcd822094816c5800004098fbd000000000100f70018010736562d51"
        "61053729da1f56a000"
    )),
    (34, bytes.fromhex(
        "c60000440003bc000100c969a2400007eeb40401c3000200195c1ef80402c400"
        "0200195c1ef8040cbc000100ca965ec00007eeb40404c5000200195d9f100408"
        "52000200000400000004000800"
    )),
)
quality_button_visuals = b"".join(
    tag(code, payload) for code, payload in nerdhunter_quality_tags
)

def quality_circle_shape(shape_id=300, radius=480, segments=32):
    """Build a filled low-resolution polygon circle for the quality-toggle fixture."""
    points = [
        (round(radius * math.cos(2 * math.pi * index / segments)),
         round(radius * math.sin(2 * math.pi * index / segments)))
        for index in range(segments)
    ]
    records = Bits()
    records.put(1, 4)
    records.put(0, 4)
    start_x, start_y = points[0]
    move_bits = max(abs(start_x).bit_length() + 1, abs(start_y).bit_length() + 1)
    records.put(0, 1)
    records.put(5, 5)
    records.put(move_bits, 5)
    records.put(start_x, move_bits)
    records.put(start_y, move_bits)
    records.put(1, 1)
    current_x, current_y = start_x, start_y
    for next_x, next_y in points[1:] + [points[0]]:
        delta_x, delta_y = next_x - current_x, next_y - current_y
        edge_bits = max(abs(delta_x).bit_length() + 1,
                        abs(delta_y).bit_length() + 1)
        records.put(1, 1)
        records.put(1, 1)
        records.put(edge_bits - 2, 4)
        records.put(1, 1)
        records.put(delta_x, edge_bits)
        records.put(delta_y, edge_bits)
        current_x, current_y = next_x, next_y
    records.put(0, 6)
    bounds = rect(min(x for x, _ in points), max(x for x, _ in points),
                  min(y for _, y in points), max(y for _, y in points))
    fill = bytes([1, 0, 55, 190, 235, 255, 0])
    return tag(32, u16(shape_id) + bounds + fill + records.data())

quality_circle_init = (
    avm1_push_string('/') + avm1_push_property_index(19) +
    avm1_push_string('Low') + bytes([0x23]) + swf_builder.addStop()
)
quality_circle_movie = (
    swf_builder.addHeader(10000, 7000, 30, 1) +
    tag(9, bytes([8, 12, 22])) +
    quality_button_visuals +
    quality_circle_shape() +
    swf_builder.addPlaceObject2(1, 300, x=5000, y=3500, name='circle') +
    swf_builder.addPlaceObject2(
        2, 198, transform=matrix_scale(62259, 62259, 9179, 118), name='quality') +
    doAction(quality_circle_init) + tag(1) + tag(0)
)
(out/'avm1-quality-toggle-circle-demo.swf').write_bytes(
    swf(quality_circle_movie, version=4))

# The two legacy property indices describe the same stage on every clip.
# Record numeric answers so that the reference's scalar dump can check both
# string spelling and _highquality, including the return to Best after Low.
def quality_observations(expected):
    child = avm1_push_string('child')
    read_quality = child + avm1_push_property_index(19) + bytes([0x22])
    read_high = avm1_push_string('/') + avm1_push_property_index(16) + bytes([0x22])
    member = child + bytes([0x1c]) + avm1_push_string('_highquality') + bytes([0x4e])
    return (avm1_push_string('namedQuality') + read_quality +
            avm1_push_string(expected) + bytes([0x13, 0x1d]) +
            avm1_push_string('numericQuality') + read_high + bytes([0x1d]) +
            avm1_push_string('memberHigh') + member + bytes([0x1d]) +
            avm1_push_string('readQuality') + avm1_push_string('_quality') +
            bytes([0x1c]) + avm1_push_string(expected) + bytes([0x13, 0x1d]))

quality_steps = [
    (b'', 'HIGH'),
    (avm1_set_property('child', 16, 2), 'BEST'),
    (bytes([0x08]), 'LOW'),
    (bytes([0x08]), 'BEST'),
    (avm1_push_string('/') + avm1_push_property_index(19) +
     avm1_push_string('mEdIuM') + bytes([0x23]), 'MEDIUM'),
    (avm1_push_string('child') + bytes([0x1c]) + avm1_push_string('_quality') +
     avm1_push_string('high') + bytes([0x4f]), 'HIGH'),
    (avm1_push_string('_highquality') + avm1_push_s32(0) + bytes([0x1d]), 'LOW'),
    (avm1_push_string('_quality') + avm1_push_string('invalid') + bytes([0x1d]), 'LOW'),
    (avm1_push_string('_quality') + avm1_push_string('best') + bytes([0x1d]), 'BEST'),
]
quality_properties = (
    swf_builder.addDefineSprite(101, 1, tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 101, name='child') +
    b''.join(doAction(actions + quality_observations(expected)) + tag(1)
             for actions, expected in quality_steps))
(out/'avm1-stage-quality-properties-demo.swf').write_bytes(
    swf(movie(quality_properties, len(quality_steps)), version=5))

# A MovieClip keeps receiving player-frame entries after AVM1 `_visible` hides
# it. Visibility only affects drawing and hit testing; it does not remove the
# clip from the player's execution list or suppress its frame actions.
def hidden_frame_marker(value):
    return avm1_set_property('/', 0, value) + bytes([0])

hidden_frame_sprite = swf_builder.addDefineSprite(
    991, 3,
    doAction(hidden_frame_marker(11)) + tag(1) +
    doAction(hidden_frame_marker(22)) + tag(1) +
    doAction(hidden_frame_marker(33)) + tag(1) + swf_builder.addEnd())
hidden_frame_root = (
    hidden_frame_sprite +
    swf_builder.addPlaceObject2(1, 991, name='hidden') +
    doAction(avm1_set_property('hidden', 7, 0) + bytes([0x07, 0])) +
    tag(1) * 3)
(out/'avm1-hidden-clip-frame-actions-demo.swf').write_bytes(
    swf(movie(hidden_frame_root, frames=4), version=3))

# Writing MovieClip._name changes the target path used by later AVM1 actions.
# The root renames a placed clip, seeks it through the new name, and parks the
# root. This isolates the rename-to-SetTarget path used by Barbjump's gameplay
# initialization without relying on any game assets.
rename_target_sprite = tag(
    39, u16(990) + u16(3) +
    tag(1) +
    doAction(bytes([0x07, 0])) + tag(1) +
    tag(1) + tag(0))
rename_target_actions = (
    avm1_push_string('oldName') + avm1_push_property_index(13) +
    avm1_push_string('renamed') + bytes([0x23]) +
    avm1_long_action(0x8b, b'renamed\0') +
    avm1_long_action(0x81, u16(1)) + bytes([0x06]) +
    avm1_long_action(0x8b, b'/\0') + bytes([0x07, 0]))
rename_target_tags = (
    rename_target_sprite +
    tag(26, bytes([0x26]) + u16(1) + u16(990) + matrix(0, 0) + b'oldName\0') +
    doAction(rename_target_actions) + tag(1))
(out/'avm1-setproperty-rename-target-demo.swf').write_bytes(
    swf(movie(rename_target_tags, frames=1), version=3))

call_helper_frame1 = (
    avm1_call('sub') +
    avm1_push_s32(3) + avm1_long_action(0x9e) +
    avm1_set_property('', 7, 0) +
    bytes([0x07, 0]))
call_helper_frame2 = avm1_set_property('', 0, 11) + bytes([0])
call_helper_frame3 = avm1_set_property('', 1, 22) + bytes([0])
call_helper_frame4 = avm1_set_property('', 10, 33) + bytes([0])
call_helper_sprite = (tag(39, u16(92) + u16(4) +
    tag(43, b'entry\0') +
    doAction(call_helper_frame1) +
    tag(1) +
    tag(43, b'sub\0') +
    tag(43, b'sub-alias\0') +
    doAction(call_helper_frame2) +
    tag(1) +
    doAction(call_helper_frame3) +
    tag(1) +
    tag(43, b'sub2\0') +
    doAction(call_helper_frame4) +
    tag(1) + tag(0)))
call_root_frame2 = avm1_call('helper:sub2') + bytes([0x07, 0])
call_tags = (tag(9, bytes([0, 0, 0])) +
             tag(32, square(blue=235, shape_id=1)) +
             call_helper_sprite +
             tag(26, bytes([0x26]) + u16(1) + u16(92) + matrix(0, 0) + b'helper\0') +
             tag(1) +
             doAction(call_root_frame2) + tag(1))
(out/'avm1-action-call-demo.swf').write_bytes(swf(movie(call_tags, frames=2), version=4))

# ActionCall's optional /: clip path must resolve a root frame label using
# AVM1's case-insensitive label matching. Psychedelic Kitten Snake calls
# "/:Clear" from a child clip while the authored root label is "clear".
root_case_call_sprite = tag(
    39, u16(93) + u16(1) +
    doAction(avm1_call('/:CLEAR') + bytes([0])) +
    tag(1) + tag(0))
root_case_call_init = (
    avm1_push_string('rootCallCount') + avm1_push_s32(0) + bytes([0x1d, 0x07, 0]))
root_case_call_target = (
    avm1_push_string('rootCallCount') + avm1_push_s32(1) + bytes([0x1d, 0]))
root_case_call_tags = (
    root_case_call_sprite +
    doAction(root_case_call_init) +
    tag(26, bytes([0x26]) + u16(1) + u16(93) + matrix(0, 0) + b'caller\0') +
    tag(1) + tag(1) +
    tag(43, b'clear\0') + doAction(root_case_call_target) + tag(1))
(out/'avm1-action-call-root-label-case-swf4-demo.swf').write_bytes(
    swf(movie(root_case_call_tags, frames=3), version=4))
# AVM1 RandomNumber must follow the reference generator (avmplus MathUtils' fast/pure
# pair), not a machine-local PRNG: the shared seed gate both players expose pins the
# sequence, so five draws of random(1000) answer 754/318/477/488/855 for seed 12345.
# Draws 6 and 7 also drive `_root._x`/`._y` so a dual-engine probe can read them
# through the display-property surface both players answer.
def rng_draw(index, maximum):
    return (avm1_long_action(0x96, b'\0r%d\0' % index) +
            avm1_long_action(0x96, bytes([7]) + struct.pack('<i', maximum)) +
            bytes([0x30, 0x1d]))

def rng_property_draw(property_index, maximum):
    return order_property_set('/', property_index,
                              order_number(maximum) + bytes([0x30]))

rng_root_actions = (b''.join(rng_draw(k, 1000) for k in range(1, 6)) +
                    rng_property_draw(0, 1000) + rng_property_draw(1, 1000) +
                    bytes([0x07, 0]))
rng_movie = (order_shapes + doAction(rng_root_actions) + tag(1))
(out/'avm1-random-number-shared-seed-demo.swf').write_bytes(
    swf(movie(rng_movie, frames=1), version=4))
# AVM1 numeric coercion must keep a movie clip's NaN in every SWF version: the SWF 1-4
# rule that turns NaN into zero belongs to a failed *string* parse only, so the SWF 4
# guard `if (!(egg == 0))` around a placed clip variable stays false in the reference
# (NaN == 0 is false) and its If jumps. SnakeMania's loop guard fell through because
# the runner zeroed the clip, so the egg-randomize block ran every frame. The branch
# outcomes land on the placed clip's `_x`/`_y` so both debug workers answer them.
def avm1_clip_numeric_coercion_actions():
    actions = b''

    def push_name(name):
        return avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')

    def push_number(value):
        return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))

    def read(name):
        return push_name(name) + bytes([0x1c])

    def compare_with_zero(name):
        return read(name) + push_number(0) + bytes([0x0e])

    def set_property(name, index, value):
        return push_name(name) + push_number(index) + push_number(value) + bytes([0x23])

    # A placed sprite is a movie clip: it coerces to NaN in every SWF version, so
    # `clip == 0` is false. ActionIf branches when its condition is false, so the
    # false condition jumps past the block and `_x` keeps its initial 11.
    actions += set_property('clip', 0, 11)
    taken = set_property('clip', 0, 12)
    actions += compare_with_zero('clip') + avm1_long_action(0x9d, struct.pack('<h', len(taken)))
    actions += taken
    # SnakeMania's guard chain Equals -> Not -> If: NaN == 0 is false, Not is true, so
    # the reference does not branch and the block answers 22 in `_y`.
    actions += set_property('clip', 1, 21)
    taken = set_property('clip', 1, 22)
    actions += compare_with_zero('clip') + bytes([0x12])
    actions += avm1_long_action(0x9d, struct.pack('<h', len(taken))) + taken
    # A placed shape is a plain display object: SWF 1-4 coerce objects to 0, so the
    # same source answers the opposite way. This keeps the fix from over-applying the
    # movie-clip rule to every object. The outcome is recorded on the clip's scale
    # slots because SetProperty resolves its first operand as a target path and a
    # placed shape is not addressable as one: writing it to `shape` silently retargets
    # `_root`, which would make the fixture measure the wrong thing.
    actions += set_property('clip', 2, 31)
    taken = set_property('clip', 2, 32)
    actions += compare_with_zero('shape') + avm1_long_action(0x9d, struct.pack('<h', len(taken)))
    actions += taken
    actions += set_property('clip', 3, 41)
    taken = set_property('clip', 3, 42)
    actions += compare_with_zero('shape') + bytes([0x12])
    actions += avm1_long_action(0x9d, struct.pack('<h', len(taken))) + taken
    return actions

clip_coercion_sprite = tag(39, u16(3) + u16(2) + tag(32, square(shape_id=2)) + tag(1) + tag(1) + tag(0))
clip_coercion_tags = (clip_coercion_sprite +
                      tag(32, square()) +
                      tag(26, bytes([0x26]) + u16(1) + u16(3) + matrix(0, 0) + b'clip\0') +
                      tag(26, bytes([0x26]) + u16(2) + u16(1) + matrix(0, 0) + b'shape\0') +
                      tag(1) +
                      doAction(avm1_clip_numeric_coercion_actions() + bytes([0x07, 0])) +
                      tag(1))
# A script variable and a placed instance can share a name in the same clip:
# SnakeMania's `game` clip places a child named `whiteegg` and its own frame
# scripts also assign a variable named `whiteegg`. The reference keeps the
# placement in the clip's display list, addressed only through target paths, and
# reads the name as the clip's dynamic property, so the script value is what the
# guard sees. NSR binds the placement into the clip's property map, so the guard
# sees the child object instead and takes the other branch.
def avm1_instance_name_variable_collision_actions():
    def push_name(name):
        return avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')

    def push_number(value):
        return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))

    def read(name):
        return push_name(name) + bytes([0x1c])

    def compare_with_zero(name):
        return read(name) + push_number(0) + bytes([0x0e])

    def set_variable(name, value):
        return push_name(name) + push_number(value) + bytes([0x1d])

    def set_self_property(index, value):
        return push_name('') + push_number(index) + push_number(value) + bytes([0x23])

    # The clip's own `_x`/`_y` record which branch each guard took, so both debug
    # workers answer them. SnakeMania's guard chain is Equals -> Not -> If.
    init = set_variable('egg', 1)
    test = set_self_property(0, 11)
    taken = set_self_property(0, 12)
    test += compare_with_zero('egg') + bytes([0x12])
    test += avm1_long_action(0x9d, struct.pack('<h', len(taken))) + taken
    test += set_self_property(1, 21)
    taken = set_self_property(1, 22)
    test += compare_with_zero('egg')
    test += avm1_long_action(0x9d, struct.pack('<h', len(taken))) + taken
    return init, test

collision_egg_content = tag(39, u16(1) + u16(1) + tag(32, square(shape_id=5)) + tag(1) + tag(0))
collision_egg_clip = tag(39, u16(2) + u16(1) +
                         tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0))
collision_init, collision_test = avm1_instance_name_variable_collision_actions()
# The variable is assigned in the clip's first frame, the child is placed in the
# next one, and the guard reads the name in the frame after that: the order the
# authored game uses, where the placement is bound after the assignment.
collision_tags = (collision_egg_content + collision_egg_clip +
                  doAction(collision_init) + tag(1) +
                  tag(26, bytes([0x26]) + u16(1) + u16(2) + matrix(0, 0) + b'egg\0') + tag(1) +
                  doAction(collision_test) + tag(1) + tag(1))
(out/'avm1-instance-name-variable-collision-swf4-demo.swf').write_bytes(
    swf(movie(collision_tags, frames=4), version=4))

# Same display list without the script assignment: a bare GetVariable of a placed
# instance name must answer the same in both engines, so the guard records whether
# the name reads as the placed object (which coerces to 0 in SWF 4) or not.
bare_push_name = lambda name: avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')
bare_push_number = lambda value: avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))
bare_self_set = lambda index, value: (bare_push_name('') + bare_push_number(index) +
                                      bare_push_number(value) + bytes([0x23]))
bare_read_zero = bare_push_name('egg') + bytes([0x1c]) + bare_push_number(0) + bytes([0x0e])
bare_taken = bare_self_set(0, 11)
bare_test = bare_self_set(0, 12) + bare_read_zero
bare_test += avm1_long_action(0x9d, struct.pack('<h', len(bare_taken))) + bare_taken
bare_tags = (collision_egg_content + collision_egg_clip +
             tag(26, bytes([0x26]) + u16(1) + u16(2) + matrix(0, 0) + b'egg\0') + tag(1) +
             doAction(bare_test) + tag(1) + tag(1))
(out/'avm1-instance-name-bare-read-swf4-demo.swf').write_bytes(
    swf(movie(bare_tags, frames=4), version=4))

# Adobe introduced `keyPress` button conditions in SWF 4 (docs/swf-spec-19.txt:5501
# "CondKeyPress | UB[7] | SWF 4 or later: key code / Otherwise: always 0"), so the
# fixture carries that version: an earlier movie cannot legally trap a key. The
# spec's own table is the oracle for the host-key translation -- 1 = left arrow,
# 2 = right arrow, 14 = up arrow, 15 = down arrow, 13 = enter, 32 to 126 follows
# ASCII, and for the ASCII range "the key event that is trapped is composite--it
# takes into account the effect of the Shift key", so a lowercase 'w' (119) is a
# different handler from an uppercase 'W' (87). SnakeMania's 16 player keys are
# 16 DefineButton2 keyPress handlers, not KeyPress/KeyIsDown opcodes, so this
# sweep is the fixture the input module is built against: one button per trapable
# key, each recording the key code it was authored for into the marker clip's
# `_x`/`_y` pair. `_x` answers WHICH handler ran, `_y` answers WHICH step of the
# sweep ran, so a press that reaches no handler or the wrong one shows up as a
# pair that is not the step's expected one.
def keypress_button(button_id, key_code, step):
    """One DefineButton2 whose only handler is a keyPress condition for `key_code`.

    ActionOffset counts from the start of its own UI16 field, so with no visual
    states the actions begin 3 bytes past it; the single BUTTONCONDACTION carries
    a zero CondActionSize because it is the last one. CondKeyPress occupies bits
    9-15 of the condition flags, matching the reference's KEY_PRESS mask. The
    actions address `/marker` absolutely because a button's own script target is
    the button, whose container holds only the button's visual children.
    """
    actions = (push_name('/marker') + push_number(0) + push_number(key_code) + bytes([0x23]) +
               push_name('/marker') + push_number(1) + push_number(step) + bytes([0x23]))
    return tag(34, u16(button_id) + bytes([0]) + u16(3) + bytes([0]) +
               u16(0) + u16(key_code << 9) + actions + (b'' if actions.endswith(b'\0') else b'\0'))

keypress_push_name = lambda name: avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')
keypress_push_number = lambda value: avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))
push_name, push_number = keypress_push_name, keypress_push_number
# The spec's trapable codes: the four arrows, enter, space, the ASCII digits and
# the lowercase letters a real keyboard press produces without Shift.
keypress_codes = [1, 2, 14, 15, 13, 32] + list(range(0x30, 0x3a)) + list(range(0x61, 0x7b))
keypress_buttons = b''.join(keypress_button(100 + index, code, index + 1)
                            for index, code in enumerate(keypress_codes))
# The marker is a sprite so the probe can address it as an instance path on both
# engines; the buttons are placed beside it because a keyPress handler only runs
# for a button that is on the display list.
keypress_tags = (tag(32, square(shape_id=1)) +
                 tag(39, u16(2) + u16(1) +
                     tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0)) +
                 keypress_buttons +
                 tag(26, bytes([0x26]) + u16(1) + u16(2) + matrix(0, 0) + b'marker\0') +
                 b''.join(tag(26, bytes([0x02]) + u16(2 + index) + u16(100 + index))
                          for index in range(len(keypress_codes))) +
                 tag(1) * 4)
(out/'avm1-keypress-button-code-report-swf4-demo.swf').write_bytes(
    swf(movie(keypress_tags, frames=5), version=4))
# A `pause = !pause`-style keyPress toggle exactly as SnakeMania authors it: its
# player button's only pause handler is a BUTTONCONDACTION with condition 0x4000,
# i.e. CondKeyPress for code 32 with no transition bits (decoded straight from
# debug-tmp/snakemania/walk.txt: tag#00370 is the only button trapping 32). The
# counter lives at the root because a button runs its actions relative to its
# placing clip. One probe press AND release of a printable token must answer
# TWO `keyPress` records in the reference: the probe worker
# (../RuffleTrace/core/examples/avm1_debug_worker.rs:582-591) emits `TextInput`
# for both press and release, while the desktop frontend
# (../RuffleTrace/desktop/src/app.rs:283-297) emits it only for
# `ElementState::Pressed`. The handler bump budget per press+release cycle is
# therefore a protocol decision, not an engine one: a probe cycle bumps twice,
# a GUI-shaped cycle (a release that carries no typed character) bumps once.
# A release that fires the handler in a GUI-shaped cycle is what makes SnakeMania's
# pause stay engaged only while SPACE is held.
# SWF 4 separates a target and variable with ':'. Dots are literal here.
keypress_toggle = button2_tag(200, b'', [(0x4000, clip_bump('toggleCount', '/:'))])
(out/'avm1-keypress-toggle-gui-release-swf4-demo.swf').write_bytes(
    swf(movie(tag(32, square(shape_id=1)) + keypress_toggle +
              tag(26, bytes([0x02]) + u16(1) + u16(200)) + tag(1) * 4, frames=5), version=4))
# A button's action record runs relative to the button's PARENT clip, not the button
# itself and not the stage. The reference states this in its own words (core/src/
# display_object/avm1_button.rs: "Note that AVM1 buttons run actions relative to their
# parent, not themselves."). Games depend on that because they build the variable name
# they read out of the current target: the idiom is `_level0:` + GetProperty(13, '') +
# 'dir', and index 13 is `_name` (core/src/avm1/object/stage_object.rs PROPERTIES, 0
# based), so the handler reads the variable the PLACING CLIP named. The fixture
# reproduces that idiom end to end: the clip named `snake` assigns `_level0:snakedir`,
# and the keyPress handler only skips its marker write when the read answers "right".
# A handler that ran relative to the stage would read `_level0:dir` instead and take
# the other branch.
def avm1_button_keypress_target_actions():
    def push_name(name):
        return avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')

    def push_number(value):
        return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))

    def target_name():
        # GetProperty(index 13 = `_name`, path '' = the current execution target).
        return push_name('') + push_name('13') + bytes([0x22])

    def dir_name():
        return push_name('_level0:') + target_name() + bytes([0x21]) + push_name('dir') + bytes([0x21])

    def read_dir():
        return dir_name() + bytes([0x1c])

    def set_dir(value):
        return dir_name() + push_name(value) + bytes([0x1d])

    def set_self_property(index, value):
        return push_name('') + push_number(index) + push_number(value) + bytes([0x23])

    def set_marker_property(index, value):
        return push_name('/marker') + push_number(index) + push_number(value) + bytes([0x23])

    # The clip's own frame script: `_name` is the placement name, so this writes the
    # per-instance variable the handler later reads.
    init = set_dir('right')

    # Still in the clip, so the same idiom must read back what it wrote: the marker is
    # written only when the read answers "right".
    marked = set_marker_property(0, 7)
    verify = read_dir() + push_name('right') + bytes([0x13]) + bytes([0x12])
    verify += avm1_long_action(0x9d, struct.pack('<h', len(marked))) + marked

    # The handler: the game's guard chain is Equals -> Not -> Not -> If, and the If
    # jumps when the popped value is truthy, so an equal read skips the first write.
    # Both writes address the current target, which is only observable when the
    # handler ran relative to the clip that placed the button.
    skipped = set_self_property(0, 11)
    after = set_self_property(1, 22)
    guard = read_dir() + push_name('right') + bytes([0x13]) + bytes([0x12]) + bytes([0x12])
    handler = guard + avm1_long_action(0x9d, struct.pack('<h', len(skipped))) + skipped + after
    return init, verify, handler


def keypress_target_button(button_id, key_code, actions):
    """The same DefineButton2 framing as the key-code report fixture."""
    return tag(34, u16(button_id) + bytes([0]) + u16(3) + bytes([0]) +
               u16(0) + u16(key_code << 9) + actions + (b'' if actions.endswith(b'\0') else b'\0'))


button_init, button_verify, button_handler = avm1_button_keypress_target_actions()
# The button is a child of the clip, so the clip is the object a relative target
# resolves against; the marker sits in the stage because an absolute path is the
# only way a clip-level script can address it.
keypress_target_tags = (tag(32, square(shape_id=1)) +
                        tag(39, u16(2) + u16(1) +
                            tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0)) +
                        keypress_target_button(3, 14, button_handler) +
                        tag(39, u16(4) + u16(2) +
                            doAction(button_init) +
                            tag(26, bytes([0x02]) + u16(1) + u16(3)) +
                            tag(1) +
                            doAction(button_verify) +
                            tag(1) + tag(0)) +
                        tag(26, bytes([0x26]) + u16(1) + u16(2) + matrix(0, 0) + b'marker\0') +
                        tag(26, bytes([0x26]) + u16(2) + u16(4) + matrix(0, 0) + b'snake\0') +
                        tag(1) * 2)
(out / 'avm1-button-keypress-parent-target-swf4-demo.swf').write_bytes(
    swf(movie(keypress_target_tags, frames=3), version=4))

# AVM1 SetProperty resolves its first operand as a target path, so a display
# property write aimed at a *named placed instance* has to reach the child the
# display list bound for that name, not a variable of the same name and not the
# clip that ran the script. SnakeMania's snake clip hides its body segment
# (`SetProperty('body', 7, 0)`, index 7 = `_visible` per core/src/avm1/object/
# stage_object.rs PROPERTIES, 0 based) and moves its eggs
# (`SetProperty('whiteegg', 0, ...)`, index 0 = `_x`) from the frame script of
# the clip that placed them; the reference keeps the write on the instance for
# the rest of its life, so a later placement of the same depth that carries no
# IsVisible flag must not resurrect a hidden child. The runner wrote these
# somewhere else, which left the body drawn as a translucent shadow and left
# every egg parked at its authored position.
def avm1_set_property_named_instance_actions():
    def push_name(name):
        return avm1_long_action(0x96, b'\0' + name.encode('ascii') + b'\0')

    def push_number(value):
        return avm1_long_action(0x96, bytes([7]) + struct.pack('<i', value))

    def set_property(name, index, value):
        return push_name(name) + push_number(index) + push_number(value) + bytes([0x23])

    # The placing clip's own frame script: the writes address the child named
    # `body`, so they only land when target-path resolution reaches the
    # display list. Hiding it is index 7, moving it is indices 0 and 1.
    init = set_property('body', 7, 0) + set_property('body', 0, 11) + set_property('body', 1, 22)
    # The next frame re-places the child without touching visibility, and the
    # marker records that the frame ran at all so a stalled timeline cannot
    # pass by accident.
    verify = set_property('/marker', 0, 7)
    return init, verify

snake_init, snake_verify = avm1_set_property_named_instance_actions()
# The body is a clip that places a shape, so it also answers a non-empty
# `_width`/`_height` pair: the reference reports the shape's extents for an
# instance whose own frame carries no drawing.
body_clip = tag(39, u16(2) + u16(1) +
                tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0))
marker_clip = tag(39, u16(4) + u16(1) +
                  tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0))
snake_clip = tag(39, u16(3) + u16(2) +
                 doAction(snake_init) +
                 tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) +
                 tag(26, bytes([0x26]) + u16(12) + u16(2) + matrix(0, 0) + b'body\0') +
                 tag(1) +
                 doAction(snake_verify) +
                 tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) +
                 tag(26, bytes([0x26]) + u16(12) + u16(2) + matrix(0, 0) + b'body\0') +
                 tag(1) + tag(0))
set_property_tags = (tag(32, square(shape_id=1)) + body_clip + marker_clip + snake_clip +
                     tag(26, bytes([0x26]) + u16(1) + u16(4) + matrix(0, 0) + b'marker\0') +
                     tag(26, bytes([0x26]) + u16(2) + u16(3) + matrix(0, 0) + b'snake\0') +
                     tag(1) * 3)
(out / 'avm1-set-property-named-instance-swf4-demo.swf').write_bytes(
    swf(movie(set_property_tags, frames=3), version=4))

# A child timeline writes `_visible` on a named sibling through a parent-relative
# target path. The string "1" must be numerically coerced and restore visibility.
parent_visible_write = (avm1_push_string('../no_click') +
                        avm1_push_s32(7) + avm1_push_string('1') + bytes([0x23, 0]))
parent_visible_hide = avm1_set_property('', 7, 0) + bytes([0])
parent_visible_tags = (
    tag(32, square(shape_id=1)) +
    tag(39, u16(200) + u16(1) + doAction(parent_visible_hide) +
        tag(26, bytes([0x06]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) + tag(0)) +
    tag(39, u16(201) + u16(1) + doAction(parent_visible_write) + tag(1) + tag(0)) +
    tag(26, bytes([0x26]) + u16(1) + u16(200) + matrix(0, 0) + b'no_click\0') +
    tag(26, bytes([0x26]) + u16(2) + u16(201) + matrix(0, 0) + b'brain\0') +
    tag(1) * 2)
(out / 'avm1-setproperty-parent-visible-string-swf4-demo.swf').write_bytes(
    swf(movie(parent_visible_tags, frames=2), version=4))

# -----------------------------------------------------------------------------
# 456. DefineMorphShape self-bounds. The reference's `self_bounds` for a
# MorphShape (core/src/display_object/morph_shape.rs:122) answers
# `shared.start.shape_bounds` for BoundsMode::Script -- the DECLARED StartBounds
# rectangle off the tag, not an interpolation and not the edges -- which is what
# `getBounds()` and the debug worker's `node.bounds(BoundsMode::Script)` ask for.
# SnakeMania's snake `body` is exactly this: sprite 113 places morph 28, whose
# declared start box is 10.0x6.15 px, and the reference reports that pair for the
# instance while NSR answered 0/0 because its character-bounds table only knew
# DefineShape, DefineBits, text and button assets.
morph_shape = tag(46, (
    u16(2) +
    rect(0, 200, 0, 123) +
    rect(0, 300, 0, 180) +
    # U32 offset to EndEdges: bytes of the start shape's styles + records, which
    # is where both readers stop the start shape and begin the end shape.
    u32(13) +
    bytes([1, 0x00]) + b'\x00\x00\xff\xff' + b'\xff\x00\x00\xff' +
    bytes([0]) +
    # Empty shape record streams: the NumFillBits/NumLineBits byte, then the
    # End record (a 0 bit for "not an edge" plus five 0 flag bits, padded to a
    # byte).
    bytes([0x00, 0x00]) +
    bytes([0x00, 0x00])
))
morph_sprite = tag(39, u16(3) + u16(1) +
                   tag(26, bytes([0x06]) + u16(1) + u16(2) + matrix(0, 0)) +
                   tag(1) + tag(0))
morph_clip = tag(39, u16(4) + u16(1) +
                 tag(26, bytes([0x06]) + u16(1) + u16(3) + matrix(0, 0)) +
                 tag(1) + tag(0))
morph_tags = (morph_shape + morph_sprite + morph_clip +
              tag(26, bytes([0x26]) + u16(1) + u16(4) + matrix(0, 0) + b'body\0') +
              tag(1))
# A gradient fill carrying a PlaceObject2 color transform, which is how SnakeMania
# paints its eggs: one DefineShape3 whose only fill is a radial white->black
# gradient, placed twice, once untouched and once with the reference's mul/add.
# The style list is byte-aligned and separate from the bit-packed SHAPESTREAM
# (swf/src/read.rs:1484 read_define_shape -> :1555 read_shape_styles), so the
# U8 lineCount and the U8 numBits sit between the styles and the record bits;
# the older gradient fixtures omit them, which is why the reference reader
# reports their fill as SOLID. The FILLSTYLEARRAY and SHAPE record order follows
# docs/swf-spec-19.txt:3518-3568 and 3570-3582 (MoveTo fields precede FillStyle1).
def gradient_fill_shape(shape_id=1):
    b = Bits()
    b.put(1, 4); b.put(0, 4)  # NumFillBits = 1, NumLineBits = 0
    b.put(0, 1); b.put(5, 5)  # StyleChange: MoveTo | SetFillStyle1
    b.put(1, 5); b.put(0, 1); b.put(0, 1); b.put(1, 1)  # MoveTo(0,0), then FillStyle1
    for dx, dy in [(800, 0), (0, 800), (-800, 0), (0, -800)]:
        n = 11
        b.put(1, 1); b.put(1, 1); b.put(n - 2, 4); b.put(1, 1)  # straight, not axis aligned
        b.put(dx, n); b.put(dy, n)
    b.put(0, 6)  # EndShapeRecord
    styles = (bytes([1, 0x12]) + matrix(0, 0) +
              # flags: SpreadMode=pad, InterpolateColor=rgb, NumColors=2
              bytes([0x02, 0, 255, 255, 255, 255, 255, 0, 0, 0, 255]) +
              bytes([0]))  # NumLineStyles = 0
    return u16(shape_id) + rect(0, 800, 0, 800) + styles + b.data()

# SnakeMania's snake body: an offscreen "body" template lives inside a nested clip, and the
# game duplicates that template (and each of its duplicates) at depths above the authored
# placement, repositioning every copy with `_x`/`_y`. Nothing at the parked template paints,
# so the only visible body pixels must come from the runtime duplicates. The template also
# draws through a nested child, mirroring the game's body -> segment clip chain.
# The segment clip animates: its three frames paint three generations of the
# same box (black, green, black) separated by RemoveObject2 so each frame's
# content is unambiguous. SnakeMania's body does the same thing through per-frame
# morph ratios inside its segment clip, so the observable behavior this fixture
# isolates is the segment's OWN advancing playhead beneath a parked host.
sb_segment = tag(39, u16(31) + u16(3) +
                 tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) + tag(1) +
                 tag(28, u16(1)) +
                 tag(26, bytes([6]) + u16(1) + u16(2) + matrix(0, 0)) + tag(1) +
                 tag(28, u16(1)) +
                 tag(26, bytes([6]) + u16(1) + u16(3) + matrix(0, 0)) + tag(1) + tag(0))
sb_template = tag(39, u16(113) + u16(1) +
                  tag(26, bytes([6]) + u16(1) + u16(31) + matrix(0, 0)) +
                  # SnakeMania's body clip answers currentFrame 1 and playing 0: its one
                  # frame closes with ActionStop (docs/swf-spec-19.txt:1823 ActionCode 0x07),
                  # so the host parks while its placed segment keeps advancing on the
                  # session clock.
                  doAction(bytes([0x07])) + tag(1) + tag(0))
sb_reposition = (
    avm1_set_property('/snake/body1', 0, 100) + avm1_set_property('/snake/body1', 1, 100) +
    avm1_set_property('/snake/body2', 0, 200) + avm1_set_property('/snake/body2', 1, 100))
sb_snake_actions = (
    avm1_set_property('/snake/body', 7, 0) +
    avm1_push_string('/snake/body') + avm1_push_string('body1') + avm1_push_s32(16385) + bytes([0x24]) +
    avm1_push_string('/snake/body1') + avm1_push_string('body2') + avm1_push_s32(16386) + bytes([0x24]) +
    sb_reposition + bytes([0x00]))
sb_snake_movie = tag(39, u16(120) + u16(2) +
                     tag(26, bytes([0x2E]) + u16(12) + u16(113) + matrix(-12000, -10000) +
                          cform(mul=(256, 256, 256, 256), add=(153, 0, 0, 0)) +
                          b'body\0') +
                     doAction(sb_snake_actions) + tag(1) + tag(1) + tag(0))
sb_snake_tags = (tag(9, bytes([0, 0, 0])) +
                 tag(32, square(red=0, green=0, blue=0, shape_id=1)) +
                 tag(32, square(red=0, green=120, blue=0, shape_id=2)) +
                 tag(32, square(red=0, green=0, blue=200, shape_id=3)) +
                 sb_segment + sb_template + sb_snake_movie +
                 tag(26, bytes([0x26]) + u16(1) + u16(120) + matrix(200, 1100) +
                      b'snake\0') +
                 # Six loaded root frames so the six-tick duel window never reaches
                 # the root's end of movie in either engine; the placed `snake`
                 # persists and its playhead advances once per root frame.
                 tag(1) * 6)
(out/'avm1-clone-offscreen-body-swf4-demo.swf').write_bytes(
    swf(movie(sb_snake_tags, frames=6), version=4))

# An AVM1 timer can store ordinary x/y variables on a translated parent.
# Only _x/_y position the duplicate. The button inside it reports its own
# parent's local _x, so a press must use the live instance as action target.
def clone_read_property(target, index):
    return avm1_push_string(target) + avm1_push_property_index(index) + bytes([0x22])

clone_field_report = (
    avm1_push_string('/:parentX') + clone_read_property('', 0) + bytes([0x1d]) +
    avm1_push_string('/:parentY') + clone_read_property('', 1) + bytes([0x1d]) +
    avm1_push_string('/:scriptX') + avm1_push_string('x') + bytes([0x1c, 0x1d]) +
    avm1_push_string('/:scriptY') + avm1_push_string('y') + bytes([0x1c, 0x1d]))
clone_field_actions = (
    avm1_set_property('source', 7, 0) +
    avm1_push_string('source') + avm1_push_string('copy') +
    avm1_push_s32(16384) + bytes([0x24]) +
    avm1_push_string('x') + avm1_push_s32(360) + bytes([0x1d]) +
    avm1_push_string('y') + avm1_push_s32(300) + bytes([0x1d]) +
    avm1_set_property('copy', 0, 40) + avm1_set_property('copy', 1, 60) +
    avm1_set_property('copy', 2, 50) + avm1_set_property('copy', 3, 50))
clone_field = (
    tag(9, bytes([24, 34, 52])) + tag(32, square()) +
    button2_tag(100, button2_state_record[:-1], [
        (0x0004, avm1_push_string('/:hit') + clone_read_property('', 0) + bytes([0x1d]))]) +
    swf_builder.addDefineSprite(101, 1, swf_builder.addPlaceObject2(1, 100) +
                                tag(1) + swf_builder.addEnd()) +
    swf_builder.addDefineSprite(102, 2,
        swf_builder.addPlaceObject2(1, 101, name='source') +
        doAction(clone_field_actions + clone_field_report) + tag(1) +
        doAction(avm1_set_property('', 0, 200) + clone_field_report +
                 swf_builder.addStop()) + tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(9, 102, x=2000, y=2400, name='field') +
    tag(1) * 3)
(out/'avm1-clone-parent-position-swf4-demo.swf').write_bytes(
    swf(movie(clone_field, frames=3), version=4))

# Read a child under a half-width, double-height container. A duplicate
# starts with the source's placement in that same coordinate system.
def child_metric(name, target, index):
    return avm1_push_string('/:' + name) + clone_read_property(target, index) + bytes([0x1d])

def set_fraction(target, index, value):
    return (avm1_push_string(target) + avm1_push_property_index(index) +
            avm1_long_action(0x96, bytes([1]) + struct.pack('<f', value)) + bytes([0x23]))

scaled_measures = (
    child_metric('childWidth', 'box', 8) + child_metric('childHeight', 'box', 9) +
    child_metric('sx', 'box', 2) + child_metric('sy', 'box', 3) +
    avm1_push_string('box') + avm1_push_string('copy') + avm1_push_s32(16384) + bytes([0x24]) +
    child_metric('copyStart', 'copy', 0) + child_metric('copyScale', 'copy', 2) +
    set_fraction('copy', 0, -40.9375) + set_fraction('copy', 1, 43.546875) +
    child_metric('copyX', 'copy', 0) + child_metric('copyY', 'copy', 1) + swf_builder.addStop())
scaled_parent = (
    tag(32, square()) +
    swf_builder.addDefineSprite(2, 1, swf_builder.addPlaceObject2(1, 1) + tag(1) + swf_builder.addEnd()) +
    swf_builder.addDefineSprite(3, 1, swf_builder.addPlaceObject2(1, 2, x=400, y=600, name='box') +
                                doAction(scaled_measures) + tag(1) + swf_builder.addEnd()) +
    swf_builder.addPlaceObject2(1, 3, name='holder',
        transform=swf_builder.matrix(2000, 2400, 32768, 131072)) + tag(1))
(out/'avm1-scaled-parent-metrics-swf4-demo.swf').write_bytes(swf(movie(scaled_parent), version=4))

gradient_transform_shape = tag(32, gradient_fill_shape(1))
gradient_transform_tags = (
    tag(9, bytes([51, 51, 51])) +
    gradient_transform_shape +
    tag(26, bytes([0x2E]) + u16(1) + u16(1) + matrix(0, 0) +
        cform() + b'plain\0') +
    tag(26, bytes([0x2E]) + u16(2) + u16(1) + matrix(3000, 0) +
        cform(mul=(154, 154, 154, 256), add=(102, 0, 0, 0)) + b'tinted\0') +
    tag(1))
(out / 'avm1-gradient-fill-color-transform-swf4-demo.swf').write_bytes(
    swf(movie(gradient_transform_tags, frames=1), version=4))

# PlaceObject2 optional-field inheritance on a depth that already holds a child.
# SnakeMania's pause overlay is exactly this: inside its per-player clips the
# FrameLabel 'pause' carries `PlaceObject2 (chid: 117, dpt: 3) len=5 bytes 03 03 00 75 00`,
# i.e. flags 0x03 = PlaceFlagMove + PlaceFlagHasCharacter and NO HasMatrix, while
# depth 3 has held a matrix-bearing placement since the clip's first frame and was
# never RemoveObject2'd. docs/swf-spec-19.txt:982-983 says the Move+HasCharacter pair
# "removes the character at the specified Depth, and places a new character", and the
# reference keeps every PlaceObject field optional (swf/src/read.rs:1941 only reads a
# matrix when PlaceFlag::HAS_MATRIX is set, so PlaceObject.matrix stays None), so
# apply_place_object (core/src/display_object.rs:2557-2573) assigns matrix / color
# transform / ratio ONLY when they are Some: the standing child at that depth keeps its
# own matrix and color transform across the replacement. A placement at a depth that
# has never been occupied is a fresh instantiation whose matrix defaults to identity
# (core/src/display_object.rs:349 Matrix::default), so the pair of Replace tags below
# pins both halves of the rule: the occupied depth 3 keeps (5000,2000) and the fresh
# depth 9 stays at the parent origin.
replace_tags = (
    tag(32,square(240,40,40,shape_id=1)) +
    tag(32,square(40,40,240,shape_id=2)) +
    tag(26,bytes([0x26])+u16(3)+u16(1)+matrix(5000,2000)+b'overlay\0') +
    tag(1) +
    tag(26,bytes([3])+u16(3)+u16(2)) +
    tag(26,bytes([0x23])+u16(9)+u16(2)+b'fresh\0') +
    tag(1))
(out/'avm1-placeobject2-replace-inherits-matrix-swf3-demo.swf').write_bytes(
    swf(movie(replace_tags,frames=2)))

# Rebuild the legacy load-bearing SWF 4 morph fixture from structured tags.
# DefineMorphShape StartBounds is 200x123 twips; its one-frame sprite freezes
# both its own and the placed morph playheads. Spec: DefineMorphShape fields
# and start/end SHAPE streams, docs/swf-spec-19.txt:3988-4051; DefineSprite
# minimum/version and frame structure, docs/swf-spec-19.txt:6485-6543.
morph_bounds_demo = (
    u16(28) + rect(0, 200, 0, 123) + rect(0, 200, 0, 123) +
    u32(11) + bytes([0, 0]) + bytes([0, 0]) + bytes([0, 0])
)
morph_bounds_sprite = swf_builder.addDefineSprite(113, 1,
    tag(26, bytes([0x06]) + u16(1) + u16(28) + matrix(0, 0)) + tag(1) + tag(0))
morph_bounds_tags = (tag(46, morph_bounds_demo) + morph_bounds_sprite +
    tag(26, bytes([0x26]) + u16(1) + u16(113) + matrix(0, 0) + b'body\0') + tag(1))
(out / 'avm1-morph-shape-script-bounds-swf4-demo.swf').write_bytes(
    swf(movie(morph_bounds_tags), version=4))

# Probe root Stop parking on a valid three-frame root with a placed two-frame sprite.
stop_park_sprite = swf_builder.addDefineSprite(113, 2,
    swf_builder.addPlaceObject2(depth=1, character_id=1, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() +
    swf_builder.addPlaceObject2(depth=1, character_id=2, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() + swf_builder.addEnd())
stop_park_tags = (tag(32, square(red=240, shape_id=1)) + tag(32, square(blue=235, shape_id=2)) +
                  stop_park_sprite +
                  swf_builder.addPlaceObject2(depth=1, character_id=113, name=b'body') +
                  tag(1) + tag(1) + swf_builder.addDoAction(swf_builder.addStop()) + tag(1))
(out / 'stop-parks-placed-clip-demo.swf').write_bytes(
    swf(movie(stop_park_tags, frames=3), version=4))

# Every movie clip answers the load pair the reference's debug worker inserts for clips only
# (`core/examples/avm1_debug_worker.rs:361 ("framesLoaded", clip.frames_loaded())`,
# `:362 ("totalFrames", clip.header_frames())`): rabbitkiller's root answers 16/16, its
# `Hilfe#54` sprite 32/32 and `tafel#1` 10/10, while NSR answered neither key anywhere
# (`nsr-op9-state.before.json` has 0 framesLoaded keys against the reference's 32). A placed
# DefineSprite is a movie clip, so it answers its declared frame count for both; a shape
# placement does not.
frames_pair_sprite = swf_builder.addDefineSprite(113, 2,
    swf_builder.addPlaceObject2(depth=1, character_id=1, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() +
    swf_builder.addPlaceObject2(depth=1, character_id=2, transform=matrix(0, 0)) +
    swf_builder.addShowFrame() + swf_builder.addEnd())
frames_pair_tags = (tag(32, square(red=240, shape_id=1)) + tag(32, square(blue=235, shape_id=2)) +
                    frames_pair_sprite +
                    swf_builder.addPlaceObject2(depth=1, character_id=113, name=b'body') +
                    tag(1))
(out / 'sprite-frames-loaded-pair-demo.swf').write_bytes(
    swf(movie(frames_pair_tags, frames=3), version=4))

# RabbitKiller's `_level2.hase_1` guard reads two variables, dereferences a
# property, then applies SWF 4 Less -> Not -> If. For SWF 4, an undefined
# target coerces to the empty path and ActionGetProperty reads the current
# target's _x. With _x=10, ActionLess compares 0 < 10, Not yields zero, and
# ActionIf falls through. This pins the canonical value/path behavior without
# depending on RabbitKiller's loaded-level scheduling.
undefined_less_branch = (
    avm1_push_string('missingLimit') + bytes([0x1c]) +
    avm1_push_string('missingName') + bytes([0x1c]) +
    avm1_push_s32(0) + bytes([0x22, 0x0f, 0x12])
)
undefined_branch_taken = (avm1_push_string('branchWasTaken') +
                          avm1_push_s32(1) + bytes([0x1d]))
undefined_branch_not_taken = (avm1_push_string('branchWasTaken') +
                              avm1_push_s32(0) + bytes([0x1d]))
undefined_if = avm1_long_action(
    0x9d, struct.pack('<h', len(undefined_branch_not_taken) +
                      len(avm1_long_action(0x99, b'\0\0'))))
undefined_jump = avm1_long_action(0x99,
                                  struct.pack('<h', len(undefined_branch_taken)))
undefined_less_actions = (avm1_set_property('', 0, 10) +
                          undefined_less_branch + undefined_if +
                          undefined_branch_not_taken + undefined_jump +
                          undefined_branch_taken + bytes([0x07, 0]))
(out / 'avm1-undefined-less-not-branch-swf4-demo.swf').write_bytes(
    swf(movie(doAction(undefined_less_actions) + tag(1)), version=4))
NEGATIVE_FIXTURES=frozenset({
    'asset-placeholder-demo','interactive-placeholder-demo','exportassets-demo',
    'text-placeholder-demo','oversize','unsupported-tag-matrix','opaque-tag-demo',
    'deep-nesting-demo','nested-depth-demo','morph-malformed-edge-demo',
    'morph-malformed-playback-demo',
    'morph-unsupported-fill-demo','morph-recoverable-edge-demo','morph-unequal-open-demo',
    'morph-contour-count-mismatch-swf3-demo',
    'morph-contour-long-start-swf3-demo',
    'morph-record-count-mismatch-swf3-demo',
    'frame-label-pre-v6-demo','placeobject3-visibility-demo',
    'button-state-truncated-demo','button-state-unterminated-demo',
    'button2-partial-tail-demo','button2-unknown-filter-demo','button2-filter-overflow-demo','button2-color-overflow-demo',
    'clip-action-demo','sound-info-truncated-boundary-demo',
    'sound-stream-mp3-truncated-head-demo',
    # This well-formed character graph is cyclic and intentionally rejected by
    # NSR; the Ruffle debug worker overflows its stack while attempting to load it.
    'cyclic-sprite',
    # Containers/tags the corpus exists to reject: a ZWS stream under a pre-13 version,
    # a FileLength past the reader limit, and a DefineMorphShape shipped as its 2-byte
    # character ID alone.
    'square-Z','resource-limit-demo','morph-demo',
})

# The action-jump boundary check runs only in the named corpus gate; these fixtures deliberately
# encode an out-of-range or mid-record branch target to prove NSR's own diagnosis.
# Fixtures whose action blocks DELIBERATELY carry a bad operand or a branch delta that does not
# land on a record boundary (they prove NSR's own diagnosis), plus blocks that close with an
# interior ActionEnd followed by more records, which the boundary walk cannot model. Every other
# payload check still runs on them.
swf_builder.VALIDATOR_EXCLUDE = {'avm1-branch-recovery-demo', 'avm1-branch-mid-record-demo',
                                 'avm1-demo', 'nested-frame-branch-end-demo',
                                 'avm1-equivalent-frame-goto-demo'}

def _negative_fixture(stem):
    return (stem.startswith(('bad-','truncated-')) or '-bad-' in stem or
            '-truncated' in stem or stem in NEGATIVE_FIXTURES)

def validate_fixtures():
    offenders=[]
    valid=set()
    for path in sorted(out.glob('*.swf')):
        try:
            swf_builder.setValidationTarget(path.stem)
            swf_builder.validateSWF(path.read_bytes())
            valid.add(path.stem)
        except swf_builder.SWFBuildError as exc:
            if not _negative_fixture(path.stem):
                offenders.append((path.stem,str(exc).splitlines()[0]))
    for name in ('morph-interpolate-demo', 'morph-color-transform-swf3-demo'):
        assert name in valid, f'{name} must validate clean'
    print('Positive fixture validation failures:',len(offenders))
    if offenders:
        for stem,message in offenders:print(f'{stem}: {message}')
        raise SystemExit(1)

def import_ruffle_fixtures():
    """Copy fixtures supported by the local Ruffle trace adapter into generated inputs."""
    from import_ruffle_fixtures import RUFFLE_SWFS, discover

    destination = fixture_dir / 'ruffle-import'
    shutil.rmtree(destination, ignore_errors=True)
    ready, deferred = discover(None)
    for fixture in ready:
        relative = fixture['path'].relative_to(RUFFLE_SWFS / 'avm1')
        target = destination / relative

        def ignore_metadata(directory, names):
            return {name for name in names
                    if name in {'test.toml', 'output.txt', 'output.ruffle.txt'}}

        shutil.copytree(fixture['path'], target, ignore=ignore_metadata,
                        symlinks=True)
    print('Imported', len(ready), 'Ruffle trace fixtures into', destination)
    print('Deferred', len(deferred), 'Ruffle fixtures pending adapter support')

def _fixture_swf_version(path):
    head = path.read_bytes()[:4]
    return head[3] if head[:3] in (b'FWS', b'CWS', b'ZWS') else 99

def _make_swf_version_group(source_version, asVer, destination=None):
    """Install one source-version group using the requested SWF header version."""
    if not source_version <= asVer <= 19:
        raise ValueError('asVer must be between the source version and 19')
    destination = fixture_dir if destination is None else Path(destination)
    copied = []
    destination.mkdir(parents=True, exist_ok=True)
    for path in sorted(out.glob('*.swf')):
        if _fixture_swf_version(path) != source_version:
            continue
        data = path.read_bytes()
        if asVer != source_version:
            data = data[:3] + bytes([asVer]) + data[4:]
        target = destination / path.name
        target.write_bytes(data)
        copied.append(path.name)
        assertion = fixture_dir / (path.stem + '.assertions.json')
        if destination.resolve() != fixture_dir.resolve() and assertion.is_file():
            shutil.copy2(assertion, destination / assertion.name)
    return copied

# Keep these makers explicit: each source-version group can later move into its
# own module without changing the generation dispatcher.
def make_ver_1(asVer=1, destination=None): return _make_swf_version_group(1, asVer, destination)
def make_ver_2(asVer=2, destination=None): return _make_swf_version_group(2, asVer, destination)
def make_ver_3(asVer=3, destination=None): return _make_swf_version_group(3, asVer, destination)
def make_ver_4(asVer=4, destination=None): return _make_swf_version_group(4, asVer, destination)
def make_ver_5(asVer=5, destination=None): return _make_swf_version_group(5, asVer, destination)
def make_ver_6(asVer=6, destination=None): return _make_swf_version_group(6, asVer, destination)
def make_ver_7(asVer=7, destination=None): return _make_swf_version_group(7, asVer, destination)
def make_ver_8(asVer=8, destination=None): return _make_swf_version_group(8, asVer, destination)
def make_ver_9(asVer=9, destination=None): return _make_swf_version_group(9, asVer, destination)
def make_ver_10(asVer=10, destination=None): return _make_swf_version_group(10, asVer, destination)
def make_ver_11(asVer=11, destination=None): return _make_swf_version_group(11, asVer, destination)
def make_ver_12(asVer=12, destination=None): return _make_swf_version_group(12, asVer, destination)
def make_ver_13(asVer=13, destination=None): return _make_swf_version_group(13, asVer, destination)

SWF_VERSION_MAKERS = {
    1: make_ver_1, 2: make_ver_2, 3: make_ver_3, 4: make_ver_4,
    5: make_ver_5, 6: make_ver_6, 7: make_ver_7, 8: make_ver_8,
    9: make_ver_9, 10: make_ver_10, 11: make_ver_11,
    12: make_ver_12, 13: make_ver_13,
}

VERSION_TABLE = fixture_dir.parent / 'fixture_version.txt'

def write_fixture_version_table(groups, only_version=None, asVer=None):
    """Write [VerN]fixture.swf[VerM] entries for source and emitted versions."""
    records = []
    if only_version is not None and VERSION_TABLE.is_file():
        records = [line for line in VERSION_TABLE.read_text().splitlines()
                   if not line.startswith(f'[Ver{only_version}]')]
    for source_version, names in groups.items():
        target_version = source_version if asVer is None else asVer
        records.extend(
            f'[Ver{source_version}]{name}[Ver{target_version}]' +
            ('[Negative]' if _negative_fixture(Path(name).stem) else '')
            for name in names)
    VERSION_TABLE.write_text('\n'.join(sorted(records)) + ('\n' if records else ''))

if __name__=='__main__':
    # Corpus authors import this module to reuse its encoders (probe builders under
    # debug-tmp/ do the same), so the gate and the report run only for the sweep itself.
    if options.onlyVer is not None and options.onlyVer not in SWF_VERSION_MAKERS:
        _parser.error('--onlyVer must be between 1 and 13')
    validate_fixtures()
    generated = {path.name for path in out.iterdir() if path.is_file()}
    if options.onlyVer is not None:
        destination = options.output_dir.resolve() if options.output_dir else fixture_dir
        if destination != fixture_dir.resolve() and destination.exists() and any(destination.iterdir()):
            _parser.error('--output-dir must be empty or not exist')
        maker = SWF_VERSION_MAKERS[options.onlyVer]
        asVer = options.onlyVer if options.asVer is None else options.asVer
        selected = maker(asVer=asVer, destination=destination)
        for path in out.iterdir():
            if path.is_file() and path.suffix != '.swf':
                shutil.copy2(path, destination / path.name)
        if destination == fixture_dir.resolve():
            write_fixture_version_table({options.onlyVer: selected}, options.onlyVer, asVer)
        print('Generated', len(selected), 'SWFs from source version', options.onlyVer,
              'as version', asVer, 'in', destination)
        if selected:
            subprocess.run([sys.executable, str(Path(__file__).with_name('emit_assertions.py')),
                            '--only-ver', str(options.onlyVer),
                            '--fixture-dir', str(destination)], check=True)
        _generation.cleanup()
    else:
        versions = sorted({_fixture_swf_version(out / name) for name in generated
                           if name.endswith('.swf')})
        grouped = {}
        for version in versions:
            maker = SWF_VERSION_MAKERS.get(version)
            if maker is not None:
                grouped[version] = maker(asVer=version, destination=fixture_dir)
        for name in generated:
            if not name.endswith('.swf'):
                (out / name).replace(fixture_dir / name)
        stale = [path for path in fixture_dir.iterdir()
                 if path.is_file() and path.suffix in {'.swf', '.abc', '.bin'}
                 and path.name not in generated]
        retire_fixtures(fixture_dir, stale)
        if set(name for names in grouped.values() for name in names) != {
                name for name in generated if name.endswith('.swf')}:
            raise SystemExit('Some generated SWFs were not assigned to a version group')
        write_fixture_version_table(grouped)
        _generation.cleanup()
        import_ruffle_fixtures()
        print('Generated', sum(name.endswith('.swf') for name in generated),
              'root fixture SWFs in', fixture_dir)
        subprocess.run([sys.executable, str(Path(__file__).with_name('emit_assertions.py'))],
                       check=True)

"""Original, generated test movies; no third-party game assets."""
from pathlib import Path
import struct, zlib, lzma, math
out=Path(__file__).parent/'fixtures';out.mkdir(exist_ok=True)
def u16(v):return struct.pack('<H',v)
def u32(v):return struct.pack('<I',v)
def var(v):
    b=[]
    while True:
        byte=v&127;v>>=7;b.append(byte|(128 if v else 0))
        if not v:return bytes(b)
class Bits:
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
def alpha_transform(alpha=128):
    b=Bits();b.put(0,1);b.put(1,1);b.put(10,4)
    for value in (256,256,256,alpha): b.put(value,10)
    return b.data()
def rgb_transform():
    b=Bits();b.put(1,1);b.put(1,1);b.put(10,4)
    for value in (128,256,256,256): b.put(value,10)
    for value in (32,0,0,0): b.put(value,10)
    return b.data()
def tag(code,data=b''):
    return u16((code<<6)|len(data))+data if len(data)<63 else u16((code<<6)|63)+u32(len(data))+data
def movie(tags,frames=1):return rect(0,13000,0,11000)+u16(30*256)+u16(frames)+tags+tag(0)
def swf(body,kind=b'F'):
    h=kind+b'WS'+bytes([13])+u32(8+len(body))
    if kind==b'F':return h+body
    if kind==b'C':return h+zlib.compress(body)
    packed=lzma.compress(body,format=lzma.FORMAT_ALONE)
    # ZWS stores LZMA properties and payload, omitting the 8-byte size field.
    return h+u32(len(packed)-8)+packed[:5]+packed[13:]
def square(red=55,green=201,blue=235,shape_id=1,gradient=False):
    b=Bits();b.put(1,4);b.put(0,4);b.put(0,1);b.put(5,5);b.put(1,5);b.put(0,1);b.put(0,1);b.put(1,1)
    for dx,dy in [(800,0),(0,800),(-800,0),(0,-800)]:
        n=11;b.put(1,1);b.put(1,1);b.put(n-2,4);b.put(1,1);b.put(dx,n);b.put(dy,n)
    b.put(0,6)
    if gradient:
        fill = bytes([1, 0, 0x10]) + matrix(0, 0) + bytes([0x02, 0, red, green, blue, 255,
                                                            255, 255, 255, 255, 255])
    else:
        fill = bytes([1, 0, red, green, blue, 255, 0])
    return u16(shape_id)+rect(0,800,0,800)+fill+b.data()
def square_bitmap(bitmap_id=10,shape_id=20):
    b=Bits();b.put(1,4);b.put(0,4);b.put(0,1);b.put(5,5);b.put(1,5);b.put(0,1);b.put(0,1);b.put(1,1)
    for dx,dy in [(800,0),(0,800),(-800,0),(0,-800)]:
        n=11;b.put(1,1);b.put(1,1);b.put(n-2,4);b.put(1,1);b.put(dx,n);b.put(dy,n)
    b.put(0,6)
    fill=bytes([1,0x41])+u16(bitmap_id)+matrix(0,0)+bytes([0])
    return u16(shape_id)+rect(0,800,0,800)+fill+b.data()
def abc():
    a=u16(16)+u16(46)+bytes([0,0,0]) # int,uint,double pools
    a+=bytes([3])+var(4)+b'void'+var(6)+b'Number'
    a+=bytes([2,0x16,0,0,3,7,1,1,7,1,2]) # namespace, ns set, multinames
    a+=bytes([2,0,1,0,0,1,2,2,0,0]) # two methods
    a+=bytes([0,0,1,0,0,2]) # metadata, classes, script (init 0, no traits), bodies
    for method,stack,locals_,code in [(0,1,1,bytes([0x24,7,0x29,0x47])),(1,2,2,bytes([0xd1,0x24,2,0xa2,0x24,5,0xa0,0x48]))]:
        a+=bytes([method,stack,locals_,0,0])+var(len(code))+code+bytes([0,0])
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
static=movie(base+tag(26,bytes([6])+u16(1)+u16(1)+matrix(2000,2000))+tag(1))
for kind in (b'F',b'C',b'Z'):(out/f'square-{kind.decode()}.swf').write_bytes(swf(static,kind))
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
# Streamed ADPCM uses the same per-block bitstream decoder as DefineSound.
sound_adpcm_stream = tag(45, bytes([0, 0x10, 2, 0])) + tag(19, bytes.fromhex('00000000'))
(out/'sound-stream-adpcm-demo.swf').write_bytes(
    swf(movie(sound_adpcm_stream + base + tag(1))))
# Video stream metadata and one encoded frame are retained for a future
# backend, while parsing remains useful on systems without a video codec.
video_stream = tag(60, u16(80) + u16(1) + u16(16) + u16(16) + bytes([0x08, 2]))
video_frame = tag(61, u16(80) + u16(0) + b'video-frame-payload')
(out/'video-stream-demo.swf').write_bytes(
    swf(movie(video_stream + video_frame + base + tag(1))))
import_assets2 = tag(57, b'local-library.swf\0' + u16(0) + u16(1) +
                     u16(81) + b'ImportedShape\0')
(out/'import-assets2-demo.swf').write_bytes(
    swf(movie(import_assets2 + base + tag(1))))
# DefineButtonSound contains four state-transition sound slots. The first
# slot below has loop metadata; the remaining slots are empty.
button_sound = sound + tag(17, u16(2) + u16(7) + bytes([0x04]) + u16(2) +
                              u16(0) + u16(0) + u16(0))
(out/'button-sound-demo.swf').write_bytes(
    swf(movie(button_sound + base + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))))
bad_button_sound = sound + tag(17, u16(2) + u16(7) + bytes([0x08, 33]))
(out/'bad-button-sound-demo.swf').write_bytes(swf(movie(bad_button_sound)))
# Recognized but unsupported tag forms remain a bounded negative fixture.
unsupported_tag_matrix = tag(91, b'') + tag(999, b'future')
(out/'unsupported-tag-matrix.swf').write_bytes(swf(movie(unsupported_tag_matrix + tag(1))))
(out/'bad-font4-demo.swf').write_bytes(swf(movie(tag(91, b''))))
# Non-PCM stream data remains encoded until the platform decoder takes it.
# The payload is intentionally short/invalid so tests exercise safe decoder
# fallback without bundling copyrighted audio.
mp3_stream = tag(45, bytes([0, 0x20, 1, 0, 0, 0])) + tag(19, u16(1152) + b'\xff\xfb\x90\x64stream')
(out/'sound-stream-mp3-demo.swf').write_bytes(swf(movie(mp3_stream + base + tag(1))))
# DefineBinaryData is a common loader resource; retain its opaque bytes.
binary_data = tag(87, u16(42) + u32(0) + b'embedded-loader-data')
(out/'binary-data-demo.swf').write_bytes(swf(movie(binary_data + base + tag(1))))
# Scene/frame labels and metadata are loader-facing timeline resources.
scene_labels = tag(86, var(1) + var(0) + var(4) + b'root' +
                   var(1) + var(0) + var(8) + b'gameplay')
metadata = tag(77, b'<demo version="1"/>')
font_name = tag(88, u16(5) + b'DemoFont\0copyright\0')
scaling_grid = tag(78, u16(1) + rect(100, 700, 100, 700))
font_align = tag(73, u16(1) + b'align-zones')
csm_settings = tag(74, u16(1) + b'csm-settings')
font4 = tag(91, u16(9) + bytes([0]) + b'DemoFont4\0cff-data')
(out/'timeline-metadata-demo.swf').write_bytes(
    swf(movie(scene_labels + metadata + font_name + base + scaling_grid + font_align +
             csm_settings + font4 + tag(1))))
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
nested_frame_action = tag(39, u16(3) + u16(1) + tag(12, bytes([7, 0])) +
                           tag(26, bytes([6]) + u16(1) + u16(1) + matrix(0, 0)) +
                           tag(1) + tag(0))
(out/'nested-frame-action-demo.swf').write_bytes(
    swf(movie(base + nested_frame_action +
              tag(26, bytes([6]) + u16(1) + u16(3) + matrix(2000, 2000)) + tag(1))))
(out/'unsupported.swf').write_bytes(swf(movie(tag(999,b'future')+tag(1))))
(out/'opaque-tag-demo.swf').write_bytes(swf(movie(tag(253, b'producer-metadata') +
                                                  tag(25, b'legacy-postscript') +
                                                  tag(93, b'telemetry-config') + tag(1))))
(out/'opaque-high-tag-demo.swf').write_bytes(swf(movie(tag(1002, b'producer-metadata') + tag(1))))
(out/'truncated.swf').write_bytes(swf(static,b'C')[:-4])
(out/'truncated-fws.swf').write_bytes(swf(static,b'F')[:-4])
(out/'truncated-zws.swf').write_bytes(swf(static,b'Z')[:-4])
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
# Bitmap placed beneath a display-list clip depth to exercise clipped bitmap paths.
clipped_bitmap_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                       tag(20, u16(10) + lossless[0][2]) +
                       tag(26, bytes([70]) + u16(1) + u16(1) + matrix(0, 0) + u16(2)) +
                       tag(26, bytes([6]) + u16(2) + u16(10) + matrix(2000, 2000)) + tag(1))
(out/'clipped-bitmap-demo.swf').write_bytes(swf(movie(clipped_bitmap_tags)))
transform_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                  tag(26, bytes([6]) + u16(1) + u16(1) + matrix_scale(2 * 65536, 2 * 65536, 1000, 1000)) + tag(1))
(out/'transform-demo.swf').write_bytes(swf(movie(transform_tags)))
place3_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
               tag(70, bytes([6, 0]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'placeobject3-demo.swf').write_bytes(swf(movie(place3_tags)))
place3_metadata = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                   tag(70, bytes([6, 0x1f]) + u16(1) + b'DemoSprite\0' + u16(1) +
                       matrix(2000, 2000) + bytes([1, 2, 0])) + tag(1))
(out/'placeobject3-metadata-demo.swf').write_bytes(swf(movie(place3_metadata)))
place3_visibility = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                     tag(70, bytes([6, 0x60]) + u16(1) + u16(1) + matrix(2000, 2000) + bytes([1, 0])) + tag(1))
(out/'placeobject3-visibility-demo.swf').write_bytes(swf(movie(place3_visibility)))
place3_filter = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                 tag(70, bytes([6, 0x10]) + u16(1) + u16(1) + matrix(2000, 2000) +
                     bytes([1, 1]) + bytes(9)) + tag(1))
(out/'placeobject3-filter-demo.swf').write_bytes(swf(movie(place3_filter)))
gradient_filter = bytes([4, 1]) + bytes(4) + bytes([128]) + bytes(16) + bytes(2) + bytes([0])
convolution_filter = bytes([5, 1, 1]) + bytes(8) + bytes(4) + bytes(4) + bytes([0])
place3_variable_filters = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                           tag(70, bytes([6, 0x10]) + u16(1) + u16(1) + matrix(2000, 2000) +
                               bytes([2]) + gradient_filter + convolution_filter) + tag(1))
(out/'placeobject3-variable-filters-demo.swf').write_bytes(swf(movie(place3_variable_filters)))
blend_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(32, square(235, 90, 55, 2)) +
              tag(70, bytes([6, 0]) + u16(1) + u16(1) + matrix(2000, 2000)) +
              tag(70, bytes([6, 8]) + u16(2) + u16(2) + matrix(2000, 2000) + bytes([3])) + tag(1))
(out/'blend-mode-demo.swf').write_bytes(swf(movie(blend_tags)))
multi_depth = (tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(32, square(235, 90, 55, 2)) +
               tag(26, bytes([6]) + u16(1) + u16(1) + matrix(1000, 1000)) +
               tag(26, bytes([6]) + u16(2) + u16(2) + matrix(5000, 1000)) + tag(1) +
               tag(28, u16(1)) + tag(1))
(out/'multi-depth-demo.swf').write_bytes(swf(movie(multi_depth, 2)))
alpha_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
              tag(26, bytes([14]) + u16(1) + u16(1) + matrix(2000, 2000) + alpha_transform()) + tag(1))
(out/'alpha-transform-demo.swf').write_bytes(swf(movie(alpha_tags)))
color_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
              tag(26, bytes([14]) + u16(1) + u16(1) + matrix(2000, 2000) + rgb_transform()) + tag(1))
(out/'color-transform-demo.swf').write_bytes(swf(movie(color_tags)))
gradient_tags = (tag(9, bytes([24, 34, 52])) + tag(32, square(55, 201, 235, 1, True)) +
                 tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'gradient-demo.swf').write_bytes(swf(movie(gradient_tags)))
clipped_fill=(tag(20,u16(10)+lossless[0][2])+tag(32,square_bitmap())+
              tag(26,bytes([6])+u16(1)+u16(20)+matrix(2000,2000))+tag(1))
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
avm1 = tag(12, bytes([0x96, 0x01, 0x00, 0x00, 0x00]))
(out/'avm1-demo.swf').write_bytes(swf(movie(avm1 + base + tag(1))))
# A longer AVM1 action stream keeps legacy bytecode coverage independent from
# the AVM2 corpus while remaining deterministic and safe for the interpreter.
# NextFrame is part of the portable AVM1 subset and gives the stream a real
# executable body without depending on unsupported stack/string operations.
avm1_long_actions = bytes([0x04]) * 96 + bytes([0])
(out/'avm1-long-demo.swf').write_bytes(swf(movie(tag(12, avm1_long_actions) + base + tag(1))))
frame_script = tag(12, bytes([0x81, 2, 0, 1, 0, 0]))
(out/'frame-script-demo.swf').write_bytes(swf(movie(frame_script + base + tag(1) + tag(1), 2)))
# DoInitAction executes a bounded AVM1 startup action for a target sprite.
init_action = tag(59, u16(3) + bytes([0x07, 0]))
(out/'init-action-demo.swf').write_bytes(swf(movie(init_action + base + tag(1))))
empty_movie = tag(9, bytes([12, 34, 56])) + tag(1)
(out/'empty-timeline-demo.swf').write_bytes(swf(movie(empty_movie)))
bad_placement = tag(9, bytes([24, 34, 52])) + tag(32, square()) + tag(26, bytes([6]) + u16(1) + u16(1)) + tag(1)
(out/'bad-placement-demo.swf').write_bytes(swf(movie(bad_placement)))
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
start_morph=morph_edges([(0,0),(800,0),(800,800),(0,800)])
end_morph=morph_edges([(0,0),(1200,0),(900,1000),(-200,700)])
morph_payload=u16(14)+rect(0,800,0,800)+rect(-200,1200,0,1000)+u32(2+len(start_morph))+bytes([0,0])+start_morph+end_morph
morph_interp=(tag(46,morph_payload)+tag(26,bytes([6])+u16(14)+u16(1)+matrix(2000,2000)+u16(32768))+tag(1))
(out/'morph-interpolate-demo.swf').write_bytes(swf(movie(morph_interp)))
multi_fill_styles = bytes([2, 0, 255, 0, 0, 255, 0, 0, 255, 0, 255, 0, 0, 255])
multi_fill_payload = (u16(18) + rect(0, 800, 0, 800) + rect(0, 800, 0, 800) +
                      u32(2 + len(start_morph)) + multi_fill_styles + bytes([0]) +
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
# Unequal and open edge streams verify deterministic resampling without
# requiring both contours to have the same number of points or a closing edge.
unequal_start = morph_edges([(0, 0), (800, 0), (800, 800), (0, 800)])
unequal_end = morph_edges([(0, 0), (500, 0), (900, 400), (700, 900), (200, 700), (-200, 300)])
unequal_payload = (u16(17) + rect(-200, 900, 0, 900) + rect(-200, 900, 0, 900) +
                   u32(2 + len(unequal_start)) + bytes([0, 0]) + unequal_start + unequal_end)
unequal_tags = (tag(46, unequal_payload) +
                tag(26, bytes([22]) + u16(1) + u16(17) + matrix(2000, 2000) + u16(32768)) + tag(1))
(out/'morph-unequal-open-demo.swf').write_bytes(swf(movie(unequal_tags)))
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
interactive_demo = (tag(9, bytes([24, 34, 52])) + tag(7, u16(20) + bytes([6, 7, 0])) + tag(37, u16(21)) + tag(1))
(out/'interactive-placeholder-demo.swf').write_bytes(swf(movie(interactive_demo)))
button2_condition = tag(34, u16(22) + bytes([0, 0, 0, 4, 0, 1, 0, 6, 0, 0, 0])) + tag(1)
(out/'button2-condition-demo.swf').write_bytes(swf(movie(button2_condition)))
button2_key_condition = tag(34, u16(24) + bytes([0, 0, 0, 5, 0, 0x40, 1, 65, 6, 0, 0, 0])) + tag(1)
(out/'button2-key-condition-demo.swf').write_bytes(swf(movie(button2_key_condition)))
button2_rollover_condition = tag(34, u16(25) + bytes([0, 0, 0, 4, 0, 0x80, 0, 6, 0, 0, 0])) + tag(1)
(out/'button2-rollover-condition-demo.swf').write_bytes(swf(movie(button2_rollover_condition)))
button2_rollout_condition = tag(34, u16(26) + bytes([0, 0, 0, 4, 0, 0, 1, 6, 0, 0, 0])) + tag(1)
(out/'button2-rollout-condition-demo.swf').write_bytes(swf(movie(button2_rollout_condition)))
button2_ordered_conditions = tag(34, u16(27) + bytes([
    0, 0, 0, 4, 0, 4, 0, 6, 0,
    4, 0, 8, 0, 7, 0,
    0, 0])) + tag(1)
(out/'button2-ordered-conditions-demo.swf').write_bytes(swf(movie(button2_ordered_conditions)))
# Button2 state-specific actions: the same hit target has distinct press and
# release handlers so Session input can prove condition filtering and ordering.
button2_state_record = bytes([0x0f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0])
button2_state_actions = (u16(99) + bytes([0]) + u16(len(button2_state_record)) +
                         button2_state_record +
                         u16(4) + u16(0x0004) + bytes([4, 0]) +
                         u16(4) + u16(0x0040) + bytes([5, 0]) + u16(0))
button2_state_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                      tag(34, button2_state_actions) +
                      tag(26, bytes([6]) + u16(1) + u16(99) + matrix(2000, 2000)) +
                      tag(1) + tag(1))
(out/'button2-state-actions-demo.swf').write_bytes(swf(movie(button2_state_demo, 2)))
# Button2 filter-list records retain their hit/state geometry while the
# renderer safely ignores the backend filter payload.
button2_filter_record = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) +
                         bytes([1, 1]) + bytes(9))
button2_filter_demo = (tag(32, square()) +
                       tag(34, u16(101) + bytes([0]) + u16(len(button2_filter_record)) +
                           button2_filter_record + u16(0)) +
                       tag(26, bytes([6]) + u16(1) + u16(101) + matrix(2000, 2000)) + tag(1))
(out/'button2-filter-record-demo.swf').write_bytes(swf(movie(button2_filter_demo)))
button2_unknown_filter = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) +
                           bytes([1, 8]) + bytes(16))
(out/'button2-unknown-filter-demo.swf').write_bytes(
    swf(movie(tag(32, square()) +
              tag(34, u16(104) + bytes([0]) + u16(len(button2_unknown_filter)) +
                  button2_unknown_filter + u16(0)) +
              tag(26, bytes([6]) + u16(1) + u16(104) + matrix(2000, 2000)) + tag(1))))
button2_filter_overflow = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([33]))
(out/'button2-filter-overflow-demo.swf').write_bytes(
    swf(movie(tag(32, square()) +
              tag(34, u16(105) + bytes([0]) + u16(len(button2_filter_overflow)) +
                  button2_filter_overflow + u16(0)) +
              tag(26, bytes([6]) + u16(1) + u16(105) + matrix(2000, 2000)) + tag(1))))
button2_color_overflow = (bytes([0x1f]) + u16(1) + u16(1) + matrix(0, 0) + bytes([1, 4, 33]))
(out/'button2-color-overflow-demo.swf').write_bytes(
    swf(movie(tag(32, square()) +
              tag(34, u16(106) + bytes([0]) + u16(len(button2_color_overflow)) +
                  button2_color_overflow + u16(0)) +
              tag(26, bytes([6]) + u16(1) + u16(106) + matrix(2000, 2000)) + tag(1))))
# A producer-specific truncated tail must not discard a valid preceding state.
button2_partial_tail = (tag(34, u16(102) + bytes([0]) +
                             u16(len(button2_state_record) + 1) +
                             button2_state_record + bytes([0xff])) + tag(1))
(out/'button2-partial-tail-demo.swf').write_bytes(swf(movie(button2_partial_tail)))
button2_empty = tag(34, u16(103) + bytes([0, 0, 0, 0])) + tag(1)
(out/'button2-empty-demo.swf').write_bytes(swf(movie(button2_empty)))
# Button2 rollover/rollout actions exercise hover transitions independently of
# press capture. Entering the hit area advances; leaving it goes back one frame.
button2_hover_actions = (u16(100) + bytes([0]) + u16(len(button2_state_record)) +
                         button2_state_record +
                         u16(4) + u16(0x0080) + bytes([4, 0]) +
                         u16(4) + u16(0x0002) + bytes([5, 0]) + u16(0))
button2_hover_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                      tag(34, button2_hover_actions) +
                      tag(26, bytes([6]) + u16(1) + u16(100) + matrix(2000, 2000)) +
                      tag(1) + tag(1))
(out/'button2-hover-actions-demo.swf').write_bytes(swf(movie(button2_hover_demo, 2)))
# PlaceObject2 clip-action payload preservation. The payload is intentionally
# opaque here; execution is a later runtime feature.
clip_action = tag(9, bytes([24, 34, 52])) + tag(26, bytes([128]) + u16(1) + bytes([6, 0])) + tag(1)
(out/'clip-action-demo.swf').write_bytes(swf(movie(clip_action)))
clip_action_short_flags = (tag(9, bytes([24, 34, 52])) +
                           tag(26, bytes([128]) + u16(1) + u16(0) + u16(0x80) +
                               u16(0x80) + u32(2) + bytes([65, 6]) + u16(0)) + tag(1))
(out/'clip-action-short-flags-demo.swf').write_bytes(swf(movie(clip_action_short_flags)))
clip_action_truncated_tail = (tag(9, bytes([24, 34, 52])) +
                              tag(26, bytes([128]) + u16(1) + u16(0) + u32(1) +
                                  u32(1) + u32(2) + bytes([4, 0]) +
                                  u32(2) + u32(100)) + tag(1))
(out/'clip-action-truncated-tail-demo.swf').write_bytes(swf(movie(clip_action_truncated_tail)))
text_demo = tag(9, bytes([24, 34, 52])) + tag(11, u16(30) + b"Static Demo\0") + tag(1)
(out/'text-placeholder-demo.swf').write_bytes(swf(movie(text_demo)))
# Editable text payload with a printable NUL-terminated field value.
edit_text_demo = (tag(9, bytes([24, 34, 52])) +
                  tag(37, u16(31) + rect(0, 1000, 0, 400) + u16(0) + b'Bubble Tanks\0') +
                  tag(26, bytes([6]) + u16(1) + u16(31) + matrix(2000, 2000)) + tag(1))
(out/'edit-text-demo.swf').write_bytes(swf(movie(edit_text_demo)))
edit_text_multiline_demo = (tag(9, bytes([24, 34, 52])) +
                            tag(37, u16(32) + rect(0, 1000, 0, 600) + u16(0x20) + b'Line\0') +
                            tag(26, bytes([6]) + u16(1) + u16(32) + matrix(2000, 2000)) + tag(1))
(out/'edit-text-multiline-demo.swf').write_bytes(swf(movie(edit_text_multiline_demo)))
edit_text_focus_demo = (tag(9, bytes([24, 34, 52])) +
                        tag(37, u16(33) + rect(0, 1000, 0, 400) + u16(0) + b'First\0') +
                        tag(37, u16(34) + rect(0, 1000, 0, 400) + u16(0) + b'Second\0') +
                        tag(26, bytes([6]) + u16(1) + u16(33) + matrix(1000, 1000)) +
                        tag(26, bytes([6]) + u16(2) + u16(34) + matrix(3000, 1000)) + tag(1))
(out/'edit-text-focus-demo.swf').write_bytes(swf(movie(edit_text_focus_demo)))
edit_text_flags_demo = (tag(9, bytes([24, 34, 52])) +
                        tag(37, u16(35) + rect(0, 1000, 0, 400) + u16(0x09) + b'Secret\0') +
                        tag(37, u16(36) + rect(0, 1000, 0, 400) + u16(0x51) + u16(3) + b'Locked\0') +
                        tag(26, bytes([6]) + u16(1) + u16(35) + matrix(1000, 1000)) +
                        tag(26, bytes([6]) + u16(2) + u16(36) + matrix(3000, 1000)) + tag(1))
(out/'edit-text-flags-demo.swf').write_bytes(swf(movie(edit_text_flags_demo)))
# Embedded DefineFont2 outline plus a DefineText run that references glyph 0.
# The glyph is a small closed triangle, encoded in the SWF shape bit stream;
# this verifies that rendering does not require a host/system font.
glyph_bits = Bits(); glyph_bits.put(0, 4); glyph_bits.put(0, 4)
glyph_bits.put(1, 1); glyph_bits.put(3, 5); glyph_bits.put(0, 3); glyph_bits.put(0, 3)
for dx, dy in ((800, 0), (-400, 700), (-400, -700)):
    glyph_bits.put(1, 1); glyph_bits.put(1, 1); glyph_bits.put(9, 4)
    glyph_bits.put(1, 1); glyph_bits.put(dx, 10); glyph_bits.put(dy, 10)
glyph_bits.put(0, 1); glyph_bits.put(0, 5)
glyph_shape = glyph_bits.data()
font_id = 50
font_name = b'Embedded'
font_offset = u16(0) + u32(2 + 4 + len(glyph_shape))
define_font2 = (u16(font_id) + bytes([0x00, 0x00, len(font_name)]) + font_name + u16(1) +
                font_offset + glyph_shape + bytes([65]))
text_bits = Bits(); text_bits.put(0, 1); text_bits.put(8 & 0xff, 8)
define_text = (u16(51) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([1, 8, 8]) +
               u16(font_id) + u16(800) + bytes([1]) + text_bits.data())
embedded_text = tag(48, define_font2) + tag(11, define_text) + tag(26, bytes([6]) + u16(1) + u16(51) + matrix(2000, 2000))
(out/'embedded-font-text-demo.swf').write_bytes(swf(movie(embedded_text + tag(1))))
# Compatibility form used by some exporters: glyph offsets are relative to
# the offset-table start rather than the shape-table start.
alt_font_offset = u16(6) + u32(2 + 4 + len(glyph_shape))
alt_define_font2 = (u16(54) + bytes([0x00, 0x00, len(font_name)]) + font_name + u16(1) +
                    alt_font_offset + glyph_shape + bytes([65]))
alt_define_text = (u16(55) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([1, 8, 8]) +
                   u16(54) + u16(800) + bytes([1]) + text_bits.data())
(out/'embedded-font-alternate-offset-demo.swf').write_bytes(
    swf(movie(tag(48, alt_define_font2) + tag(11, alt_define_text) +
              tag(26, bytes([6]) + u16(1) + u16(55) + matrix(2000, 2000)) + tag(1))))
# Wide DefineFont2 tables exercise 32-bit glyph offsets, 16-bit character
# codes, and a DefineText run containing more than one glyph.
wide_glyph_shape = glyph_shape
wide_glyphs = wide_glyph_shape + wide_glyph_shape
wide_font_offset = u32(8 + 4 + len(wide_glyphs))
wide_define_font2 = (u16(52) + bytes([0x0c, 0x00, len(font_name)]) + font_name + u16(2) +
                     u32(0) + u32(len(wide_glyph_shape)) + wide_font_offset + wide_glyphs +
                     u16(65) + u16(66))
wide_text_bits = Bits(); wide_text_bits.put(0, 2); wide_text_bits.put(8, 8)
wide_text_bits.put(1, 2); wide_text_bits.put(8, 8)
wide_define_text = (u16(53) + rect(0, 1800, 0, 1000) + matrix(0, 0) + bytes([2, 8, 8]) +
                    u16(52) + u16(800) + bytes([2]) + wide_text_bits.data())
wide_embedded_text = (tag(48, wide_define_font2) + tag(11, wide_define_text) +
                      tag(26, bytes([6]) + u16(1) + u16(53) + matrix(2000, 2000)))
(out/'embedded-font-wide-demo.swf').write_bytes(swf(movie(wide_embedded_text + tag(1))))
# Legacy DefineFont (version 1) uses an offset table and receives character
# codes from the separate DefineFontInfo tag.
legacy_font = tag(10, u16(60) + u16(2) + glyph_shape)
legacy_info = tag(13, u16(60) + bytes([8]) + font_name + bytes([0, 65]))
legacy_text_bits = Bits(); legacy_text_bits.put(0, 1); legacy_text_bits.put(8, 8)
legacy_text = (u16(61) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([1, 8, 8]) +
               u16(60) + u16(800) + bytes([1]) + legacy_text_bits.data())
legacy_tags = (legacy_font + legacy_info + tag(11, legacy_text) +
               tag(26, bytes([6]) + u16(1) + u16(61) + matrix(2000, 2000)))
(out/'embedded-font-legacy-demo.swf').write_bytes(swf(movie(legacy_tags + tag(1))))
# A zero offset table is malformed but should remain a diagnostic asset.
(out/'embedded-font-malformed-demo.swf').write_bytes(
    swf(movie(tag(10, u16(62) + u16(0)) + tag(1))))
# DefineText references a glyph index absent from the embedded font. The
# loader must preserve the run and use its replacement character safely.
missing_text_bits = Bits(); missing_text_bits.put(1, 1); missing_text_bits.put(8, 8)
missing_text = (u16(63) + rect(0, 1000, 0, 1000) + matrix(0, 0) + bytes([1, 8, 8]) +
                u16(50) + u16(800) + bytes([1]) + missing_text_bits.data())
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
event_display_demo = (tag(9, bytes([24, 34, 52])) + tag(7, u16(40) + bytes([6, 0])) +
                      tag(32, square()) + tag(26, bytes([6]) + u16(1) + u16(1) + matrix(2000, 2000)) + tag(1))
(out/'event-display-demo.swf').write_bytes(swf(movie(event_display_demo)))
# A real ClipAction key-down record drives nextFrame through Session input.
clip_event_records = (u16(0) + u32(3) +
                      u32(2) + u32(2) + bytes([4, 0]) +
                      u32(2) + u32(2) + bytes([4, 0]) +
                      u32(1) + u32(2) + bytes([5, 0]) + u32(0))
input_event_demo = (tag(9, bytes([24, 34, 52])) + tag(32, square()) +
                    tag(26, bytes([0x82]) + u16(1) + u16(1) + clip_event_records) +
                    tag(1) + tag(1))
(out/'input-clip-event-demo.swf').write_bytes(swf(movie(input_event_demo, 2)))
# DefineButton2 mouse-down action: the queued press advances the timeline.
button_input_actions = (bytes([0, 0, 0]) + u16(4) + u16(1) + bytes([4, 0]) + u16(0))
button_input_demo = (tag(9, bytes([24, 34, 52])) + tag(34, u16(23) + button_input_actions) +
                     tag(1) + tag(1))
(out/'button-input-event-demo.swf').write_bytes(swf(movie(button_input_demo, 2)))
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
(out/'frame-label-demo.swf').write_bytes(swf(movie(labels, 2)))
bad_label = tag(9, bytes([24, 34, 52])) + tag(43, b'unterminated') + tag(1)
(out/'bad-frame-label-demo.swf').write_bytes(swf(movie(bad_label)))
label_edges = (tag(43, 'same\0'.encode()) + tag(1) +
               tag(43, 'ümlaut\0'.encode()) + tag(1) +
               tag(43, 'same\0'.encode()) + tag(1))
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
product_debug = tag(41, b'producer\0version\0') + tag(63, bytes(range(16))) + tag(1)
(out/'producer-debug-metadata-demo.swf').write_bytes(swf(movie(product_debug)))
# DefineButton state record with a valid up/hit character and a tiny stop action.
button_state = u16(41) + bytes([0x09]) + u16(1) + u16(1) + matrix(0, 0) + bytes([0, 7, 0])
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
print('Generated', len(list(out.iterdir())), 'fixtures in', out)

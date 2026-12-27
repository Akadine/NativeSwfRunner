# AVM1 and AVM2 Runtime Notes

This document records bytecode framing and operand widths that matter when reading or changing NativeSwfRunner. It separates standard bytecode contracts from this runner's compatibility behavior. The source and generated regression fixtures remain authoritative for what the current build executes; this reference is not a claim of full Flash Player compatibility. Measured experiments that were reverted are collected in [`RULED_OUT.md`](RULED_OUT.md).

## Reference sources

- Adobe, [ActionScript Virtual Machine 2 (AVM2) Overview](https://burgerlib.readthedocs.io/en/latest/avm2overview.pdf), especially sections 2.5, 3.3, and 5. It defines AVM2 instructions and ABC operand encodings.
- Adobe, [SWF File Format Specification v19 mirror and references](https://open-flash.github.io/documentation/), for SWF tags, AVM1 action records, and ABC embedding.
- Open Flash, [AVM1 representation notes](https://open-flash.github.io/documentation/avm1/), for the limitations of treating AVM1 as a simple linear list of actions.
- Jindra Petrik, [AVM2 instruction list](https://jindrapetrik.github.io/as3_pcode_instructions.en.html), a useful secondary index that labels undocumented and non-Flash-Player opcodes. Treat it as a lead, not a normative source.

## Ruffle gap-marker audit

The local Ruffle checkout was scanned with `rg -n 'known_failure|FIXME|TODO|HACK|avm1_stub!|avm2_stub!' core tests tools` on 2026-12-15. The scan returned 1,955 matching lines; the overlapping marker counts were 521 `known_failure`, 181 `FIXME`, 1,137 `TODO`, 2 `HACK`, 115 `avm1_stub!`, and 0 `avm2_stub!`. These are triage leads, not 1,955 confirmed runtime defects: many matches are test metadata, comments, or intentionally unsupported APIs.

For AVM1, Ruffle is the strongest and most complete known behavior comparison; use its implementation, tests, and observed outputs as the primary runtime reference. Cross-check Adobe's SWF/AVM documentation and focused fixtures where they can expose a Ruffle defect or clarify intent, then add an NSR regression pin. Do not treat any single implementation as infallible. For AVM2, Adobe's AVMPlus may provide a closer behavioral reference. Ruffle's `Player::run_frame` preloads before AVM1 actions and `MovieClip::frames_loaded()` feeds `WaitForFrame`. NSR parses the full timeline at open and approximates progressive readiness with a deterministic per-frame root-tag budget. This replaces the prior fixed-byte advance, which treated opaque payload size as timeline parsing work. Adobe Player 32 reports all 24 root frames loaded when Beermat's frame-2 `WaitForFrame(18)` runs; its 275 root tags fit NSR's initial 800-tag budget, matching Adobe and Ruffle. A current Beermat duel has no normalized opcode divergence on the first host frame (13/13 records match); both park at root frame 14 with 24 frames loaded and the wait satisfied. `local-file-frame-readiness-demo.swf` pins a large opaque payload with few timeline tags. The 6,682-tag `progressive-frame-readiness-demo.swf` remains incomplete at startup and becomes ready after eight ticks. The 800-tag budget is a work approximation, not a measured copy of Adobe's scheduler; expand Adobe-backed coverage before treating it as a general timing rule.

## AVM1 action records

AVM1 is the ActionScript 1/2 virtual machine. Its bytecode appears in SWF action blocks and is not AVM2 ABC bytecode. A SWF action stream consists of action records:

| Record kind | Encoding | Meaning |
| --- | --- | --- |
| Short action (`opcode < 0x80`) | `opcode:U8` | No length field; the action has no encoded payload. |
| Long action (`opcode >= 0x80`) | `opcode:U8`, `length:U16LE`, then `length` payload bytes | The payload's internal encoding depends on that action. |

The `0x00 End` action ends the current action block. `0x99 Jump` and `0x9D If` have a signed 16-bit displacement in their payload; the displacement is relative to the end of the action record (including the header and payload). Ruffle's reader clamps relative seeks outside the action byte slice to its end; NativeSwfRunner follows that recovery for out-of-range targets and still requires in-range targets to match a decoded action boundary. `0x96 Push` is a sequence of typed values, not a single scalar operand: each value begins with a type byte, then has a type-specific payload (for example, a null-terminated string or a fixed-width number). `0x88 ConstantPool` starts with a U16LE count followed by that many null-terminated strings. `0x81 GotoFrame` carries a U16LE frame index; `0x8C GotoLabel` carries a null-terminated string; `0x87 StoreRegister` carries one U8 register index. Other actions have their own payload structures, so always honor the outer record length before decoding a
payload.

Action blocks can contain nested function, `with`, and try/catch/finally bodies, and valid control flow may jump over bytes or into non-linear regions. A scanner that assumes every record runs in file order can misdecode valid programs. Bounds-check nested blocks and branch destinations; do not use an unknown opcode's presumed payload width to continue decoding.

The standard no-bytecode-operand AVM1 actions include `End` (0x00); 0x04–0x15 except reserved 0x16; 0x17–0x18; 0x1C–0x1D; 0x20–0x2C; 0x30–0x37; 0x3A–0x55; 0x60–0x69; and `Call` (0x9E, whose record has a zero-length payload). These actions still read arguments from or write results to the runtime stack. The action codes and names in those ranges were checked against Adobe SWF v19's action catalog and RuffleTrace `swf/src/avm1/opcode.rs`; they are not a list of actions implemented by this runner.

The catalog's `safely_bounded_ignored` status records a known action encoding and payload boundary; it does not promise that runtime execution continues past the action. Each opcode has a `runtimeDisposition`. A fresh comparison found a switch case for every catalog row marked `dispatch_runtime_action`; `StrictMode` (0x89) stays validate-and-ignore, while `Call` (0x9E) is now a dispatched action whose zero-length payload is followed by a runtime stack operand. This keeps byte-boundary knowledge separate from execution support.

Four structured actions make the next record start differ from `opcode + ActionLength`: `DefineFunction` (0x9B), `DefineFunction2` (0x8E), `With` (0x94), and `Try` (0x8F). For the function actions, `ActionLength` covers name/parameter/register metadata and the UI16 `CodeSize`, while the function body follows that declared payload. `With` declares a UI16 body size in its two-byte payload, then places that body after the declared payload. `Try` declares three UI16 body sizes and the catch destination in its payload, then places try, catch, and finally bytes after that payload. The record's total span therefore adds the separately sized body bytes to the declared `ActionLength`. Adobe SWF v19 describes the fields; RuffleTrace's reader adjusts its length for all four actions; JPEXS `SWFInputStream.java` dispatches 0x8F and 0x94 to dedicated readers with the action length. A truncated nested body must reject the action block instead of exposing its bytes as sibling actions.

For `ActionTry`, RuffleTrace `99182b51` and Lightspark `c24acca` both read the flags, three U16 sizes, and catch destination; RuffleTrace expands the action length by all three bodies. Adobe specifies that `CatchSize` and `FinallySize` always occur, and that the catch destination is selected by `CatchInRegisterFlag` even when `CatchBlockFlag` is clear. RuffleTrace accepts a declared action length below seven bytes as an empty Try before resynchronizing to that declared outer boundary, while NativeSwfRunner rejects malformed metadata. Lightspark tracks try/catch offsets from the sizes but its interpreter explicitly leaves `finally` handling unimplemented. NativeSwfRunner's record-width decision follows the Adobe layout; execution remains marked unsupported. `bad-avm1-try-catch-name-boundary-demo.swf` clears `CatchBlockFlag`, omits the still-required CSTRING terminator, and places a `Play` byte next; the decoder must reject it without borrowing that byte as the name.

`bad-avm1-function2-parameter-name-boundary-demo.swf` applies the same check to a counted `DefineFunction2` parameter name: the CSTRING is truncated at `ActionLength` immediately before a following `Play`, so the decoder must reject instead of consuming the next action as metadata. Positive Function2 fixtures independently verify counted parameters, code size outside `ActionLength`, and the next action offset.

`DefineFunction2` executes its zero-flag form and the isolated `PreloadRootFlag` (wire mask `0x0040`). The packed field order specifies `PreloadThis=0x0001`, `SuppressThis=0x0002`, `PreloadArguments=0x0004`, `SuppressArguments=0x0008`, `PreloadSuper=0x0010`, `SuppressSuper=0x0020`, `PreloadRoot=0x0040`, `PreloadParent=0x0080`, and `PreloadGlobal=0x0100`; current Ruffle `FunctionFlags` uses these same masks. Parameter register zero binds by name; nonzero parameter registers bind in a private register array. `RegisterCount` includes reserved index zero, and a nonzero parameter register must be below the count. Adobe specifies up to 255 slots numbered 0–254, and Ruffle allocates `0..register_count`; Lightspark action code reads but does not use `RegisterCount`. The preload-root fixture verifies that register 1 receives the root object and that the following action stays aligned. `SuppressArgumentsFlag` (`0x0008`) remains unsupported: the runner does not yet model the ordinary `arguments`
object, so executing this flag would hide that gap. The root `_parent` + `_global` fixture uses `0x0180` and remains bounded because the Ruffle root-timeline quirk (skip undefined `_parent`, then preload `_global` into the next register) needs explicit evidence in our own call frame. Adobe describes six preload flags and three suppress flags, forbids setting both flags for the same variable, and orders preloaded registers as `this`, `arguments`, `super`, `_root`, `_parent`, `_global`. Ruffle's runtime tolerates combined preload/suppress bits: for `this` and `super` it preloads `undefined`, while for `arguments` the combined case behaves like preload. On a root timeline Ruffle skips the missing `_parent` register, so `_global` uses the next register; this is also recorded in Ruffle's spec errata. Lightspark's preload-register initialization is not yet confirmed. JPEXS issue 64 illustrates compiled AS2 functions with preload and suppression flags but is not evidence of player semantics.
`avm1-function2-register-demo.swf` returns parameter register 2 and verifies that the action after the function body remains aligned.

References: [Adobe SWF v10 specification](https://www.flashrealtime.com/content/dam/Adobe/en/devnet/swf/pdf/swf_file_format_spec_v10.pdf), [Ruffle DefineFunction2 runtime](https://github.com/ruffle-rs/ruffle/blob/master/core/src/avm1/function.rs#L159-L253), [Ruffle FunctionFlags wire masks](https://github.com/ruffle-rs/ruffle/blob/master/swf/src/avm1/types.rs#L158-L177), [Ruffle AVM specification errata](https://github.com/ruffle-rs/ruffle/wiki/SWF-AVM-Specification-Errata), [JPEXS issue 64](https://www.free-decompiler.com/flash/issues/64-resolving-registers-for-definefunction2-in-as-1-2).

`DefineFunction`'s counted parameter-name sequence now has an independent
decoder-boundary fixture: `avm1-function-boundary-demo.swf` carries one
parameter, a one-byte body, and a following `Play` action at offset 11.
`bad-avm1-function-parameter-demo.swf` declares one parameter but ends its
ActionLength before the parameter name; decoding rejects it without borrowing
bytes from the following body/action stream. The existing execution fixture
also checks one-parameter function behavior. `avm1-function-parameter-counts-demo.swf`
places two-parameter DefineFunction and DefineFunction2 actions consecutively
and checks both separately sized bodies and the following action offset.

### AVM1 identifier case sensitivity

Adobe's *Learning ActionScript 2.0 in Flash* states that Flash Player 7 and later
are case-sensitive, and that this rule is per SWF: a Flash 6-format movie loaded
by a later player remains case-insensitive. The documented identifier categories
include variable and property names. NSR applies the SWF-version threshold to
AVM1 variable lookup and assignment: versions below 7 match existing names
without regard to case, while version 7 and later require exact case. The
SWF 4/6/7 fixture matrix was checked against Adobe Flash Player 32 and Ruffle.
The Sideswipe SWF 4 route's former `Lives`/`lives` divergence now has matching
opcode traces through frame 120.

Reference: [Adobe, *Learning ActionScript 2.0 in Flash*, “About case
sensitivity”](https://open-flash.github.io/mirrors/learning-as2.pdf#page=117).

### Display instance names are not AVM1 variables

A placed MovieClip's instance-name metadata is separate from its AVM1 variable
scope. `_name` (GetProperty index 13) reads the display identity, while a plain
`GetVariable("name")` or an EditText `VariableName="name"` reads only an
explicit script binding; assigning that variable must not rename the clip.
NSR keeps the script binding separate when it shadows the internal `name`
metadata. `edit-text-variable-demo.swf` places a field bound to `name` inside a
clip named `main` and pins that the field stays blank when no script variable
exists. The `destdeux` `name-submit` dual probe now has matching normalized AVM1
traces with `first_div=None`.

### SWF 5 root movie loading and stage focus rectangle

`CallMethod` (0x52) has no encoded operands; the method name, receiver, and
arguments come from the AVM1 stack. Root `MovieClip.loadMovie(url)` now routes
through `loadAvm1Level`, which accepts local assets under the host movie's asset
root and keeps remote requests inert. A newly requested root movie skips the
player pass that issued the load. The imported `focusrect_property_swf5` fixture
verifies that the loaded movie observes the host's `_focusrect` state (`0`) and
that its frame-1 trace runs once. `_focusrect` is stored on the top-level host
root so loaded-level sessions share reads and writes. Root loading still uses
the existing `_level1` session representation rather than replacing the host
root timeline in place.

Separately, `GetURL2` with `LOAD_TARGET` now accepts a placed MovieClip target
as well as an `_levelN` target. A local SWF under the host asset root replaces
the target's child timeline while retaining its placed instance; its loaded
timeline runs with the loaded SWF's AVM1 version and resolves `_root` to the
host movie. Member-function calls preserve the clip/root execution context
across a SWF 5-to-SWF 6 boundary. The generated target-clip fixture and imported
`swf5_to_6_cross_call` trace pin the local load and callback path. Pending local
level and target-clip loads settle before a player pass and at each boundary
between frames in `advanceFrames(n)`, so startup loads and loads requested by a
frame do not depend on loader-thread scheduling. The generated two-tick
target-clip fixture and imported `swf5_xml_event_handler_context` trace pin the
handoff.

### AVM1 / AS1-AS2 opcode status ledger

The action-record envelope is shared by ActionScript 1 and 2; their runtime
semantics and SWF-version introductions are tracked separately below. The
bounded session interpreter currently dispatches `0x01`, `0x04–0x07`,
`0x0A–0x15`, `0x17–0x18`, `0x1C–0x1D`, `0x22–0x23`,
`0x29`, `0x31`, `0x35`, `0x3C–0x3F`, `0x41–0x44`, `0x46–0x52`, `0x55`,
`0x66–0x68`, `0x81`, `0x83`, `0x87–0x8D`, `0x94`, `0x96`, `0x99–0x9B`,
`0x9D`, and `0x9F`. `0x00 End` is handled by the record decoder as a block
terminator. `0x01` is a reserved short record currently treated as a no-op.
`0x89 StrictMode` is accepted as a one-byte action by this runner and JPEXS
labels it a Flash Lite action; Ruffle's current standard AVM1 opcode enum does
not list it. Its flag does not change runner semantics.

This dispatch inventory is not full semantic support. For example,
`callFunction`, `callMethod`, display properties, and timeline navigation have
limited behavior. A dispatched action with ignored behavior is marked in the
table below. All other standard Ruffle action codes are known to the format but
not executed here: their encoded boundary is still known, so dispatch logs an
unsupported-action diagnostic and stops that action block. The raw action
decoder has already kept the next record aligned.

| Status | Actions |
| --- | --- |
| **Implemented or intentionally consumed** | 0x08 `ToggleQuality`, 0x09 `StopSounds`; 0x04 `NextFrame`; 0x05 `PreviousFrame`; 0x06 `Play`; 0x07 `Stop`; 0x0A `Add`; 0x0B `Subtract`; 0x0C `Multiply`; 0x0D `Divide`; 0x0E `Equals`; 0x0F `Less`; 0x10 `And`; 0x11 `Or`; 0x12 `Not`; 0x13 `StringEquals`; 0x14 `StringLength`; 0x15 `StringExtract`; 0x17 `Pop`; 0x18 `ToInteger`; 0x1C `GetVariable`; 0x1D `SetVariable`; 0x20 `SetTarget2`; 0x21 `StringAdd`; 0x22 `GetProperty`; 0x23 `SetProperty`; 0x24 `CloneSprite`; 0x25 `RemoveSprite`; 0x26 `Trace`; 0x27 `StartDrag`; 0x28 `EndDrag`; 0x29 `StringLess`; 0x30 `RandomNumber`; 0x31 `MBStringLength`; 0x34 `GetTime`; 0x35 `MBStringExtract`; 0x3B `Delete2` (known action accepted across SWF versions per Ruffle; deletes supported variable bindings and returns a Boolean); 0x3C `DefineLocal`; 0x3D `CallFunction`; 0x3E `Return`; 0x3F `Modulo`; 0x40 `NewObject` (user-defined `DefineFunction` constructors only); 0x41 `DefineLocal2`; 0x42 `InitArray`; 0x43 `InitObject`; 0x44 `TypeOf`;
0x46 `Enumerate`; 0x47 `Add2`; 0x48 `Less2`; 0x49 `Equals2`; 0x4A `ToNumber`; 0x4B `ToString`; 0x4C `PushDuplicate`; 0x4D `StackSwap`; 0x4E `GetMember`; 0x4F `SetMember`; 0x50 `Increment`; 0x51 `Decrement`; 0x52 `CallMethod`; 0x55 `Enumerate2`; 0x66 `StrictEquals`; 0x67 `Greater`; 0x68 `StringGreater`; 0x81 `GotoFrame`; 0x83 `GetURL`; 0x87 `StoreRegister`; 0x88 `ConstantPool`; 0x8A `WaitForFrame`; 0x8B `SetTarget`; 0x8C `GotoLabel`; 0x8D `WaitForFrame2`; 0x8E `DefineFunction2` (zero preload/suppress flags); 0x94 `With`; 0x96 `Push`; 0x99 `Jump`; 0x9A `GetURL2`; 0x9B `DefineFunction`; 0x9D `If`; 0x9E `Call` (runs the resolved frame's DoAction records as a subroutine, then resumes); 0x9F `GotoFrame2`. |
| **Known and safely ignored while execution continues** | 0x89 `StrictMode` (the runner consumes the Flash Lite flag and keeps its current strictness). |
| **Known, safely bounded, but execution stops** | 0x2A `Throw`; 0x2B `CastOp`; 0x2C `ImplementsOp`; 0x2D `FSCommand2` (JPEXS Flash Lite extension; short action, one byte total); 0x32 `CharToAscii`; 0x33 `AsciiToChar`; 0x36 `MBCharToAscii`; 0x37 `MBAsciiToChar`; 0x3A `Delete`; 0x45 `TargetPath`; 0x53 `NewMethod`; 0x54 `InstanceOf`; 0x61 `BitOr`; 0x63 `BitLShift`; 0x64 `BitRShift`; 0x65 `BitURShift`; 0x69 `Extends`; 0x8F `Try`. |
| **Unknown/reserved code** | Any opcode not assigned in the current Adobe/Ruffle AVM1 catalog or the identified JPEXS Flash Lite extensions. The generic action record can still be bounded from the high bit and ActionLength; execution stops at the first such action. If an extension has bytes outside ActionLength and no verified extension rule, do not infer its body size or execute past it. |

`Trace` (0x26) is a one-byte `ACTIONRECORDHEADER`; its operand is a runtime stack value. The runner pops the value, emits its string form under the `avm1.trace` logger scope, and continues. The fixture verifies that the next action executes and that decoding resumes one byte after Trace. Ruffle maps the action without payload and documents its `trace()` output through the `avm_trace` logging target; JPEXS mapping evidence confirms recognition and width only.

`StartDrag` (0x27) and `EndDrag` (0x28) are operandless SWF 4 records; their
arguments are AVM1 stack values, not bytes after the opcode. `StartDrag` pops
target, lock-center, and constrain values, then conditionally pops four bounds
in reverse stack order. `EndDrag` has no stack inputs. The catalog records this
separately from the encoded operand shape. `avm1-drag-start-end-demo.swf`,
`avm1-drag-horizontal-demo.swf`, and `avm1-drag-vertical-demo.swf` check
unconstrained and constrained movement, grab offset, and drag termination. `avm1-drag-press-release-swf6-demo.swf` places the `startDrag` inside a SWF 6 ClipAction so a `ClipEventPress 0x400` record starts the drag through a mouse transition, and `avm1-drag-press-release-outside-swf6-demo.swf` releases past the constrained bounds: the drag clamps at 200 twips, the release answers `ClipEventReleaseOutside 0x1000` (counter 1) while `ClipEventRelease 0x800` stays silent, and the instance stays frozen at 200 afterwards. A drag writes the script `x`/`y` the same way `sprite._x = …` does, so the display matrix cache is re-synced after the write; leaving it stale lets the next refresh re-bind the authored placement matrix and answers the instance's original position on the debug surface and in the render chain.

Drag pointer samples and the initial grab offset are expressed in the dragged
clip's parent coordinates, not stage coordinates. For center-locked or
constrained drags inside transformed clips, the stage pointer is mapped through
the parent's full transform before it becomes the clip's local `x`/`y`.
`avm1-drag-nested-parent-demo.swf` pins a center-locked horizontal drag under a
translated parent; the child's `y` remains clamped while the pointer moves in
both axes.

AVM1 display property index 14 (`_droptarget`) resolves the frontmost named
display object under the dragged clip, excluding the dragged subtree itself.
The hit test uses bound transforms and the same explicitly selected root frame
as rendering, so a stopped or sought root does not accidentally test the global
clock's adjacent frame. `avm1-drag-drop-target-swf6-demo.swf` places its named
dropzone on root frame 2, seeks and stops there, advances the global clock, then
drags over the dropzone; its release action pins the slash target `/dropzone`.

`GetProperty` indices 20 and 21 (`_xmouse` and `_ymouse`) read the latest stage
pointer position in the target clip's local coordinates. The calculation
inverts the clip's full placement chain, including parent translation, scale,
and rotation. `avm1-mouse-position-swf4-demo.swf` pins root coordinates and a
translated, horizontally scaled child; absent pointer input reads as zero.

Script writes to `_x`/`_y` are rounded to the nearest SWF twip and then
reflected in the cached translation used by `GetProperty` and matrix
composition. Unlike the linear matrix terms, translation is a signed 32-bit
twip coordinate; its cached 16.16-twip value must not be clamped to a signed
32-bit fixed-point value (which would cap positions at +/-1638.4 px).
`avm1-wide-script-translation-swf4-demo.swf` sets `_x=-1852` and `_y=-1900`
and reads both back through `GetProperty`.

Adobe defines `ToggleQuality` (0x08) as an operandless stage switch
(`swf-spec-19.txt` lines 1824–1827). NSR starts at High. A press in
`avm1-button-toggle-quality-demo.swf` selects Low immediately, release keeps
Low, and the next press restores High. A previous Best setting survives the
round trip. A stage change invalidates cached layers and requests a redraw
even on a stopped timeline.

The stage is shared by all clips and loaded AVM1 levels. The numeric property
`_highquality` (index 16) reads 1 at High, 2 at Best and 0 otherwise.
The named property `_quality` (index 19, SWF 5+) returns uppercase names.
`avm1-stage-quality-properties-demo.swf` checks property, variable and member
access from the root and a child. Invalid names leave the mode unchanged.
RuffleTrace `1bd3b7b5` exposes the requested sampling level for comparisons.
Qt provides a single coverage mode above Low. The GUI's optional final
scaling filter defaults off and operates independently of the SWF.

The headless NSR worker captures at the desktop's physical-pixel scale,
defaulting to `NSR_SWBACKEND_SCALE_FACTOR=2.25` (rounding each dimension;
500×350 becomes 1125×788). The live GUI worker uses the screen device-pixel
ratio (capped at that default) rather than oversampling to the full widget size,
unless the environment variable is explicitly set. Probe input and resize
coordinates remain in logical stage pixels and are scaled at the worker
boundary. Stage quality is independent:
Low samples each physical pixel once, while High uses a 2×2 coverage grid per
physical pixel. This preserves small glyph gaps at desktop scale. It matches the
Ruffle worker's capture dimensions, but the Nerdhunter frame comparison still has
exact pixel differences in gradients, the green bar and sprites.

AVM1 sprite navigation queues a destination frame's `StartSound` tags before
its actions can move the playhead again. A seek past the last frame skips that
frame's cues. Seeking to the current frame preserves the play state requested
by the caller without replaying cues. `avm1-sprite-sound-goto-demo.swf` checks
startup, repeated entry, stop requests, and the absence of duplicate events.

`BitAnd` (0x60) and `BitXor` (0x62) are one-byte `ACTIONRECORDHEADER`s with
two runtime stack inputs and no encoded payload. Adobe specifies conversion to
32-bit unsigned operands and a signed 32-bit result; Ruffle's reader agrees on
the empty payload, and its runtime uses ECMAScript `ToInt32` coercion. The
runner applies AVM1's version-aware numeric coercion, wraps modulo 2^32, and
pushes the signed result. A SWF 5 fixture checks negative operands, string
numeric conversion, both operators, and the following `SetVariable` record;
boundary assertions require the next record to start exactly one byte later.
JPEXS recognizes both action mappings (width evidence only). The inspected
Lightspark sources did not establish an AVM1 handler, so its execution semantics
remain unverified.

`SetTarget2` (0x20) is a one-byte `ACTIONRECORDHEADER` whose runtime operand
comes from the stack: it pops one value and selects that MovieClip as the active
target for subsequent AVM1 actions in the current block. Empty-string targets
restore the block's base clip. For an undefined target, Ruffle resets to the base
clip through SWF 6 and uses an invalid target from SWF 7 onward; the runner follows
that version split. Adobe's SWF v10 action model specifies the stack pop and says
this behaves like `SetTarget` with an expression-produced target. Ruffle's current
activation source implements the pop, string conversion, and version split.
JPEXS's reader identifies opcode 0x20 as `ActionSetTarget2`; it is a format reader,
not runtime evidence. Lightspark's runtime handling remains unconfirmed. The
`avm1-set-target2-demo.swf` fixture checks the short-action width and next-record
offset, switching between sibling clips from the original base clip, and restoring
the base timeline. Its SWF 6/7 companions check the undefined-target version split.

References: [Adobe SWF v10 specification](https://www.flashrealtime.com/content/dam/Adobe/en/devnet/swf/pdf/swf_file_format_spec_v10.pdf), [Ruffle AVM1 activation](https://github.com/ruffle-rs/ruffle/blob/master/core/src/avm1/activation.rs#L1888-L1918), [JPEXS SWF reader](https://github.com/jindrapetrik/jpexs-decompiler/blob/master/libsrc/ffdec_lib/src/com/jpexs/decompiler/flash/SWFInputStream.java).

`StopSounds` (0x09) is a one-byte `ACTIONRECORDHEADER`; it stops all currently
playing sounds and does not stop timeline execution. The runtime emits a global
`stopAll` sound event, and the launcher stops tracked runtime channels including
stream channels. Root and sprite `Stop` actions, timeline gotos, and clip
unplacement also enqueue targeted stream-stop events for started segments
before destination cues; each segment is stopped once, and stream starts use
one active voice per segment.
Stream playback starts when the playhead enters the first `SoundStreamBlock`
frame, rather than when it encounters `SoundStreamHead`; the delayed-block
fixtures pin this for root and sprite timelines. The current
MP3 path keeps a stream through missing blocks while its sample buffer lasts,
then starts a new stream at the next block; non-MP3 streams restart after the
first empty frame. An explicit root goto into a later block now starts the
segment at the destination, and the mixer decodes only that block and later
blocks instead of replaying the segment prefix. `sound-stream-goto-resume-demo.swf`
pins both script-authored and worker-driven navigation. Restarting after
`StopSounds` is also pinned: once the stop-all event clears the active voice,
the next root `SoundStreamBlock` starts the segment from that later block.
`sound-stream-stop-sounds-resume-demo.swf` checks the frame-2 stop and frame-3
restart. Ruffle's current `StreamTagReader` also ignores each block's
`SeekSamples` value, which NSR preserves but likewise does not apply.
Adobe SWF v19 defines the opcode as payload-free and documents the stop-all effect. RuffleTrace's
AVM1 reader maps it directly to `Action::StopSounds`; the activation dispatches
to its stop-sounds handler and its audio backend exposes `stop_all_sounds`. JPEXS
`cde1cc2`'s SWF version diff lists it under SWF 2, while Adobe lists it in the
SWF 3 action model. The catalog follows Adobe's cumulative SWF 3 model for the
minimum-version metadata and records JPEXS's conflicting package classification.
Ruffle's reader decodes the standard opcode without using the SWF header version
to enforce its minimum, so that reader alone does not settle the conflict. The
local Lightspark `c24acca` AVM1 interpreter has an explicit 0x09 case that calls
`audioManager->stopAllSounds()`. The compatibility decoder still reads and
executes this known opcode in lower-version movies; only schema availability is
versioned.

A source-to-catalog audit maps all 81 rows marked `dispatch_runtime_action`
to either the direct `AvmSession::executeActionRecords` action cases or the shared
`lowerAvm1Action` VM table; no dispatch row is missing from both paths. `End`
is consumed as a block terminator by the record decoder before dispatch.
Explicit special cases also validate-and-ignore `StrictMode` (0x89); `Call`
(0x9E) validates its zero-length payload and dispatches the runtime subroutine
semantics described below. This checks dispatch classification only; it does
not establish complete semantics for each action.

### Runtime semantic audit findings (2026-12-14)

The source-to-catalog inventory is not a proof that all 81 dispatched
opcodes match Adobe and Ruffle. The focused timing/navigation pass found and
removed two non-canonical behaviors. `GetTime` (0x34) had been synthesized
from processed host frames and forced to increase on every read to make a
RabbitKiller 20 ms branch pass despite NSR's slower execution. It now returns
elapsed monotonic milliseconds from `AvmSession::open`, wraps to the reference's
unsigned 32-bit result, loaded-level sessions share the host player's clock,
and save/restore carries the elapsed base. Repeated reads may return the same
value within one millisecond; Adobe specifies elapsed milliseconds, not a
per-read increment.
Do not use a fixed branch outcome or `first_div` from a traced run as a
`GetTime` conformance pin; opcode tracing changes player cost. Adobe's
definition is at `docs/swf-spec-19.txt:2422-2429`. RuffleTrace also measures
an `Instant` delta, but its AVM1 handler adds one millisecond to a fake-time
offset every fifth call after the twentieth (`core/src/avm1/activation.rs:1250-1263`)
to advance delay loops. Adobe specifies elapsed integer milliseconds and no
call-count adjustment, so NSR deliberately does not copy that heuristic or
special-case RabbitKiller. In the seed-13 probe, child actions run before the
host-root Stop through record 34; at record 35, NSR takes the `GetTime`-conditioned
`ToggleQuality` branch while Ruffle skips it. NSR now settles pending local
level loads before the next player pass and after each `AvmSession::advance` pass,
matching the boundary where the Ruffle worker calls `run_until_stalled()` after
`Player::tick`. This moves the
trace's first divergence from record 15 to 35 and makes `_level3` available at
the route's `levels-ready` checkpoint. NSR's first two child clock reads were
1250 and 4952 ms (3702 ms apart); the archived Ruffle reads were 7569 and 7654
ms (85 ms apart, fake-time offset 0). Ruffle's `load_movie_into_clip` future
fetches the bytes, installs the movie, and gives preloading a 1 ms budget per
executor pass (`../RuffleTrace/core/src/loader.rs:688-780, 1725-1860`). NSR
parses the full local SWF on a worker thread before publishing it, so awaiting
the task holds the player for the parse duration. `GetTime` remains elapsed
player time on both sides; the remaining clock and level-entry differences need
generic investigation, not a RabbitKiller branch pin.

The `WaitForFrame` (0x8A) unlowered fallback had a title-derived operand
interpretation: it used only the low byte of the UI16 frame and read the high
byte as the skip count. It now validates UI16 frame + UI8 skip count and uses
the same readiness decision as the normal VM path. The remaining known
compatibility gap is progressive loading: NSR currently treats all parsed
timeline frames as loaded, while Ruffle compares against its live
`frames_loaded` count (`core/src/avm1/activation.rs:2381-2399`). `WaitForFrame2`
(0x8D) also currently treats an offline wait as satisfied without comparing
the dynamic target's loaded frame count; its target/count semantics need a
separate fixture and audit. These gaps must not be papered over with
title-specific operand or scheduling rules.

The navigation audit still has an unverified `GotoFrame` (0x81) behavior gap:
it must replay the selected clip's frame delta as the reference does. For
`GotoFrame2` (0x9F), numeric stack targets and bare root frame-label strings
now navigate with the authored play flag; the root scene offset is applied
after resolving a string label. `goto-frame2-root-label-demo.swf` pins the
previously ignored root-label case and Pearl's frame-17 trace/sound checks now
match Ruffle. Stack strings that encode a target path remain a separate
coverage gap. `CloneSprite`/`RemoveSprite` (0x24/0x25) have known limits around
collisions with authored children and clone property copying; their current
fixtures cover runtime-created clone replacement and removal only. Other
intentional limits are recorded at the opcode entries and must not be
reclassified as canonical support based only on the dispatch inventory.

The 81 dispatched rows were checked against their Adobe operand/semantic
references and the pinned Ruffle AVM1 decoder/runtime evidence recorded in
`avm1-action-catalog.json`. No movie-name or title-name condition was found in
the AVM1 action execution paths. RabbitKiller names in source are comments or
filters behind opt-in trace switches. Remaining known partial areas include
legacy multibyte string indexing (0x14/0x15/0x31/0x35), incomplete
`SetProperty` IDs (0x23), clone/remove edge cases (0x24/0x25),
`CallFunction`/`CallMethod`/`NewObject` function and method coverage
(0x3D/0x40/0x52), and progressive frame readiness for `WaitForFrame` and
`WaitForFrame2` (0x8A/0x8D). External `GetURL`/`GetURL2` navigation remains
offline under the repository's security boundary; `GetURL2` can load local
assets into `_levelN` or a placed MovieClip target. `GetURL2` with LoadVariables enabled
can read a local form-encoded asset under the movie's asset root; it decodes
names and values using the SWF header version and rejects network or escaping
paths. The imported SWF 5 `form_loader_encoding_2` fixture pins the Windows-1252
behavior. These are open coverage items, not reasons to add title-specific
behavior.

`ActionSetProperty` property ID 13 is `_name` in Adobe's SWF v19 table
(`docs/swf-spec-19.txt`, pp. 87-88). Setting it changes the live movie-clip
name used for target-path lookup; NSR now removes the clip's stale automatic
parent alias, binds the new name, and refreshes its descendants' target paths.
`avm1-setproperty-rename-target-demo.swf` pins rename, SetTarget, and a seek
through the new name against Ruffle. Barbjump uses this behavior when it
renames its placed player from `hiphoper` to `hopper`; the NSR capture now
renders the player and advances it through repeated SPACE continuations.

The earlier 2026-11-12 AVM1-focused scan found 337 unsupported-action stops
across 142 movies. After adding `StringAdd`, the count fell to 272 across 118
movies; adding user-defined `NewObject` construction reduced it to 107
diagnostics across 54 movies. After the zero-preload/suppress-flags subset of
`DefineFunction2`, the five-second filtered scan found 46 diagnostics across 33
movies. The scan after `StopSounds` found 37 diagnostics across 24 movies.
After `SetTarget2`, the latest 1.5-second scan found 26 diagnostics across 21
movies (757 inspected; 725 parsable, 22 not parsable, 10 timeouts).
This corpus scan is historical and predates `CloneSprite`, `Trace`, and
`StartDrag` runtime support; rerun the focused scan before using its unsupported
counts as a current baseline. `CloneSprite` (0x24) and `RemoveSprite` (0x25) are
operandless SWF 4 actions: each occupies one byte, and the generated operandless
action stream verifies the following-record boundary. The fixture generator
previously emitted U16 action lengths after short opcodes 0x24 and 0x25; those
zero bytes acted as ActionEnd and prevented later records from running. The
fixtures now emit one-byte `CloneSprite` and `RemoveSprite` opcodes, and the
runtime checks verify that the later actions execute. Adobe specifies
`CloneSprite` stack inputs `[source, target, depth] -> []`; runtime pops depth,
target, then source. Ruffle also decodes it without payload and creates a fresh
movie clip beside the source at the requested depth. NativeSwfRunner now creates
a depth-ordered sibling dynamic clip, replaces a prior runtime clone at an
occupied depth, starts the replacement at frame 1, advances its timeline, and
removes it through `RemoveSprite`. Active clones now enter the regular AVM1
player-frame list: each pass advances the clone's own frame, records its entry,
and queues the DoAction tags on the frame it enters. The old render-only
subtree-age override has been removed because it advanced nested artwork without
following the clone's authored frame actions. The generated
`avm1-clone-playhead-swf4-demo.swf` verifies creation, first-frame start,
advancement, wraparound, and removal; `avm1-clone-depth-replacement-swf4-demo.swf`
checks replacement and fresh playhead state. The new
`avm1-clone-frame-entry-swf4-demo.swf` verifies that successive clone frame
actions change the clone's x property on the same player passes as Ruffle. The
nested child-art timeline still needs a dedicated rendered fixture and RabbitKiller
validation. Current limits: collisions with statically authored children at the
requested depth, copied properties, and invalid source/depth values remain to be
cross-checked against Ruffle;
`RemoveSprite` deliberately removes only runtime-created clones, not statically
authored timeline instances. JPEXS
recognizes both SWF 4 action classes; the pinned Lightspark snapshot does not
settle their runtime behavior. Sources: [Adobe SWF v10](https://www.flashrealtime.com/content/dam/Adobe/en/devnet/swf/pdf/swf_file_format_spec_v10.pdf), [Open Flash CloneSprite reference](https://open-flash.github.io/documentation/avm1/actions/clone-sprite/), [Ruffle AVM1 reader](https://github.com/ruffle-rs/ruffle/blob/master/swf/src/avm1/read.rs#L1414-L1450), [Ruffle runtime](https://github.com/ruffle-rs/ruffle/blob/master/core/src/avm1/activation.rs#L3517-L3535), and [JPEXS parser mapping](https://github.com/jindrapetrik/jpexs-decompiler/blob/master/libsrc/ffdec_lib/src/com/jpexs/decompiler/flash/SWFInputStream.java).
Adobe SWF v10 tables define `NewObject`,
`RandomNumber`, and `GetTime` as only an `ACTIONRECORDHEADER`; their arguments
and results use the runtime stack, so their former stop status was a semantic
gap rather than a missing bytecode operand. RuffleTrace `99182b51` likewise
decodes these actions as operandless variants. `ActionGetTime` (`0x34`) now
pushes elapsed real milliseconds since AVM1 player startup, narrowed modulo
2^32 and independent of frame advancement. Adobe specifies integer
milliseconds since Player start; RuffleTrace uses a monotonic `Instant` and
u32 result, with a separate busy-loop offset heuristic. NSR does not synthesize
time per read, and save states preserve elapsed AVM1 time across restore. Lightspark
`c24acca` and JPEXS `cde1cc2` were cross-checked for action classification,
but their runtime timing behavior was not reverified in this pass. The new
runtime fixture checks that the observed value increases; the shared
short-action boundary stream verifies its one-byte span and following offsets.
`StringAdd` (0x21) is now dispatched as an operandless SWF 4 stack action. Adobe
defines it as concatenating the two popped strings; the runner coerces both
values through its AVM1 string conversion and preserves the left-to-right
result. RuffleTrace's AVM1 activation also pops and string-coerces both values
before concatenation. `avm1-string-add-demo.swf` verifies left plus right and
that the following `SetVariable` runs. The shared short-action boundary stream
verifies its one-byte width and next-record offset.

`NewObject` (0x40) is also operandless. Adobe specifies stack order as the
constructor name, argument count, then arguments, and requires a newly created
`this` object whose value is pushed after the constructor return is discarded.
RuffleTrace reads the same name/count/arguments and invokes the resolved
constructor. NativeSwfRunner now supports user-defined functions created by
`DefineFunction`: it binds the new instance as local `this`, executes the body,
discards its return, and pushes that instance. Native and other constructor
types remain explicitly unsupported and stop the action block. The 256-argument
runtime limit rejects out-of-range counts rather than silently changing the
stack shape. `avm1-new-object-demo.swf` verifies constructor argument passing,
`this` mutation, discarded return, and the operandless next-action boundary.
JPEXS FFDec's `ActionNewObject` class confirms the opcode's zero-byte payload;
its current executor allocates and pushes a plain object, but the constructor
lookup and call are explicitly left as a TODO. Lightspark's runtime path remains
unchecked for this action, so no agreement is claimed there.

`GetTime` and `RandomNumber` are now dispatched. `RandomNumber` follows
Adobe's documented result range, while its PRNG sequence remains runner-local
because Adobe does not specify the generator. RuffleTrace `99182b51` uses a
32-bit maximum and returns zero for nonpositive values; NativeSwfRunner follows
those observed edge semantics and stores its own RNG state in save states. The
fixture checks an integer within the authored range and sequence continuity
across restore. Lightspark `c24acca` and JPEXS `cde1cc2` confirm action
classification; no exact cross-player random sequence is claimed. `GetTime`
stops fell from 25 to zero. See the filtered corpus summary in
[`ARCHIVE_SCAN.md`](ARCHIVE_SCAN.md).

The independent local JPEXS reader snapshot (`cde1cc2`) dispatches `0x30`,
`0x34`, and `0x40` to no-argument action constructors, while `0x8E` is passed
to its length-aware `ActionDefineFunction2` reader. Lightspark (`c24acca`)
implements `0x30`, `0x34`, and `0x40` using stack values and has a distinct
metadata/body path for `0x8E`. This supports the operandless classification of
the frequent short actions and the separately counted long-action form; it
does not establish complete runtime semantics in NativeSwfRunner.

[`avm1-action-catalog.json`](avm1-action-catalog.json) records all 256 byte
values individually. It contains all 100 standard Ruffle action codes, the
identified 0x2D/0x89 Flash Lite actions, the runner's 0x01 reserved no-op, and
explicit unknown rows for unassigned values. Unknown rows describe only the
outer record boundary; they do not assign an internal operand shape to an
unverified extension. The standard AVM1 boundary inventory is verified: all
100 standard opcodes have version and payload classifications, all 18 standard
long actions have structured payload schemas, and all 81 non-End standard
short actions are checked for one-byte advancement into a following record;
End is verified separately as a decoder terminator. Semantic compatibility,
legacy string/version nuances, and producer-specific extensions remain open.
The catalog carries machine-readable `operandShape`, `recordLayout`, and
explicit `introducedSwfVersion` fields. The generator validates and copies
these definitions into inherited SWF 1–7 profiles; C++ loads those profiles at
runtime without an opcode-specific operand-shape table. JPEXS Flash Lite
actions 0x2D/0x89 and the runner-local 0x01 no-op are listed separately in
`providerExtensions`; their minimum SWF file versions are not inferred from a
default.

The current catalog audit found a `payloadSchema` for every assigned AVM1 long
action, including the zero-length `Call` contract and the conditional/counting
forms. Unassigned long opcodes have only the verified outer `ActionLength`
boundary and stop the block; their inner payload is not guessed. The generated
fixture/assertion set covers valid widths, malformed or truncated payloads,
and following-record offsets for the currently handled long-action forms.
Standard operandless short actions are checked as a stream before a following
long record, since their encoded size is exactly one byte.
`tools/generate_avm1_schemas.py` now rejects catalogs that omit an opcode byte,
contradict `status` and `runtimeDisposition`, omit an assigned action's
machine-readable operand shape, omit an assigned long action's payload schema,
or fail to bound unknown semantics.

The catalog's standard-action introduction versions match the earliest Adobe
SWF 3–7 phase-set entries. The only recognized rows outside those phase sets
are runner-local `0x01` and the JPEXS-identified Flash Lite extensions
`0x2D`/`0x89`; the exact release and minimum SWF file version for the latter
remain unknown, and are intentionally not represented as standard version
introductions.

For the **known but unsupported** list, all values below `0x80` are one-byte
short actions with no encoded operands. The two remaining high-byte forms have
distinct contracts: `0x8E` and `0x8F` add their declared function/try body sizes
to the outer ActionLength boundary. Those records are framed before execution
and stop at the unsupported opcode. `0x9E Call` also has an ActionLength of
zero, but it is now dispatched: its operand comes from the runtime stack and
the target frame's DoAction runs as a subroutine. The generated
`avm1-unknown-long-action-demo.swf` places action-like bytes inside an unknown
`0x80` payload and verifies that decoding resumes at the declared end; its
truncated companion must be rejected.
`avm1-unknown-short-action-demo.swf` checks that unassigned short opcode
`0x02` occupies exactly one byte, preserves the following `Play` record at
offset 1, and stops execution at the unknown action.

Cross-reference snapshot: Adobe SWF v19 defines the action-record envelope
and standard action catalog; RuffleTrace `99182b51`
(`swf/src/avm1/opcode.rs`, `read.rs`) uses `opcode >= 0x80` for ActionLength
and retains unknown action bytes inside that length. JPEXS FFDec `cde1cc2`
(`SWFInputStream.readAction`) also uses `>= 0x80`, dispatches unknown codes to
an ActionUnknown record, and labels 0x2D/0x89 as Flash Lite actions. Lightspark
`c24acca` (`src/scripting/avm1_interpreter.cpp`) advances over ActionLength for
`opcode > 0x80`; this differs at reserved code 0x80. Our generated 0x80
length-prefix fixture verifies the Adobe/Ruffle/JPEXS framing rule. Lightspark
also pops the frame target for WaitForFrame2 (0x8D); NativeSwfRunner now does
the same even when a fully loaded offline movie makes the wait immediately
satisfied.

An exhaustive case-label comparison of JPEXS FFDec `cde1cc2`
`SWFInputStream.readAction` against the catalog found exactly 101 mapped codes:
all 99 Ruffle standard action codes other than the separately handled End,
plus Flash Lite 0x2D/0x89. There are no additional built-in JPEXS switch cases
among the catalog's unknown rows. JPEXS then offers a SWF-profile extension
hook before falling back to `ActionUnknown`, so this comparison does not rule
out profile-specific producer actions.

An independent set comparison of RuffleTrace `99182b51`'s `OpCode` enum against
the catalog also matches exactly: all 100 standard entries are present, with
no catalog-only standard claims or missing Ruffle opcodes. The runner-local
0x01 no-op and JPEXS Flash Lite 0x2D/0x89 rows are excluded from that standard
set comparison.

The arithmetic cluster is already implemented: legacy numeric `add` (0x0A), `subtract` (0x0B), `multiply` (0x0C), `divide` (0x0D), `modulo` (0x3F), and SWF 5+ `add2` (0x47), plus the implemented comparison actions. `avm1-arithmetic-demo.swf` covers 0x0A–0x0D and stack operand order. A bounded Squirrel1 frame-5 trace after GO! executes 0x0B, 0x0C, 0x0D, 0x47, 0x48, and 0x49; it does not encounter legacy 0x0A in that gameplay path. The SWF is version 6, where string-capable addition is represented by `add2`. [Ruffle's AVM1 `Value::primitive_as_number`](https://github.com/ruffle-rs/ruffle/blob/master/core/src/avm1/value.rs#L140-L159) documents undefined/null as zero through SWF 6 and NaN beginning in SWF 7; the runner now applies that version rule to `add2`. `avm1-undefined-add2-swf6-demo.swf` and `avm1-undefined-add2-swf7-demo.swf` pin the transition using a missing-member read. This fixed Squirrel1's NaN horizontal-position write, but player landing/collision remains broken. Trace:
`debug-tmp/squirrel1/opcode-trace.log`.

The supported action payload shapes are:

| Action | Encoded payload | Notes |
| --- | --- | --- |
| Standard no-payload actions listed above, including 0x42 `initArray` and 0x43 `initObject` | zero bytes for short actions | Operands for these actions are runtime stack values. The runner represents array literals with numeric-name properties and `length`; prototype behavior and full Array methods remain unsupported. |
| 0x9E `call` | `ActionLength = 0`; frame label/number popped from the stack | A string operand may carry a right-most `:` or `.` clip path; the frame is resolved numerically first and then as a case-insensitive label on the resolved root/sprite timeline. Every FrameLabel alias on a frame is retained, so one label cannot shadow another label at the same frame. The target frame's DoAction records execute in that clip's context with the caller's constant pool, the caller's playhead is unchanged, execution resumes after the call, unresolved targets/frames are no-ops, and recursion is capped at 32. `avm1-action-call-demo.swf` (SWF 4) pins bare-label, numeric-frame and `helper:sub2` cross-clip calls plus two aliases on one frame; `avm1-action-call-root-label-case-swf4-demo.swf` pins case-insensitive `/:CLEAR` root-label lookup on both engines. |
| 0x1C `getVariable`; 0x1D `setVariable` | one null-terminated name | Adobe SWF v19 uses `:` as the target-path/variable separator (`docs/swf-spec-19.txt:2226-2246`); Ruffle's `get_variable()` splits at the right-most `:` in SWF 4 and at `:` or `.` in SWF 5+, then resolves the target as an ordinary relative path (`../RuffleTrace/core/src/avm1/activation.rs`). NSR resolves explicit target paths against the current execution clip and keeps that clip's variables in its own scope. Duplicate named children resolve to the first in render order (lowest depth), including nested target-variable writes; `avm1-nested-duplicate-target-variable-write-demo.swf` pins the lower-depth face receiving the write while the higher-depth duplicate stays unchanged. An unqualified child read does not inherit a parent's variables: Adobe Player 32 traces `undefined` after the child writes and reads the same root value through `..:score`, and Ruffle agrees; `avm1-root-path-write-global-read-swf4-demo.swf` pins this. Display instance-name metadata is not an implicit variable; explicit script properties remain independently readable/writable, including when their name is `name`. Dotted names stay ordinary names for now: moving SWF 5 `.` variable paths onto the object graph is a separate audit. `avm1-colon-variable-relative-demo.swf` (SWF 4) pins a bare `clip:var` path through a shared `avm1.root.observedColon` debug scalar and a stopped frame-2 playhead. |
| 0x83 `getURL` | URL C string, target C string | Both strings and exact payload end are validated. The action has no return value; an `_levelN` target loads or unloads a sibling SWF from the local asset root, and the loaded level is exposed through its MovieClip properties (including `_framesloaded` and `_totalframes`). Its artwork is composited after the host timeline explicitly navigates that level with `GotoFrame`/`GotoLabel`; this keeps pre-navigation host menu/loading frames clear while external levels preload. The gate landed as `Avm1LoadedLevel::navigated` (set only when `childNavigation` resolves a seek into a loaded level session, consumed by the compositing loop in `AvmSession::renderFrame`): the reference parks a loaded level at frame 0 with frame-1 tags unapplied and never auto-advances stage children (loader.rs:1791 calls replace_with_movie, movie_clip.rs:370-399 sets `current_frame 0`, runtime.rs:510 walks the clip execution list), so RabbitKiller's `level2.swf`/`maske.swf`
preloads no longer paint over its menu (duel menu frames went 63.2% to 6.2% whole-frame diff); headless reference fetches stay blocked (`NetworkingAccessMode::None` at examples/avm1_debug_worker.rs:443) and their loader errors are untraced, so navigated-level compositing remains NSR's local-load extension the headless reference cannot answer. Level sound gating after load stays open. External navigation remains offline. |
| 0x83 `getURL` | URL C string, target C string | Both strings and exact payload end are validated. The action has no return value; an `_levelN` target loads or unloads a sibling SWF from the local asset root, and the loaded level is exposed through its MovieClip properties (including `_framesloaded` and `_totalframes`). Its artwork is composited after the host timeline explicitly navigates that level with `GotoFrame`/`GotoLabel`; this keeps pre-navigation host menu/loading frames clear while external levels preload. The gate landed as `Avm1LoadedLevel::navigated` (set only when `childNavigation` resolves a seek into a loaded level session, consumed by the compositing loop in `AvmSession::renderFrame`): the reference parks a loaded level at frame 0 with frame-1 tags unapplied and never auto-advances stage children (loader.rs:1791 calls replace_with_movie, movie_clip.rs:370-399 sets `current_frame 0`, runtime.rs:510 walks the clip execution list), so RabbitKiller's `level2.swf`/`maske.swf`
preloads no longer paint over its menu (duel menu frames went 63.2% to 6.2% whole-frame diff); headless reference fetches stay blocked (`NetworkingAccessMode::None` at examples/avm1_debug_worker.rs:443) and their loader errors are untraced, so navigated-level compositing remains NSR's local-load extension the headless reference cannot answer. Level sound gating after load stays open. External navigation remains offline. |
| 0x87 `storeRegister` | UI8 register index | Fixed one-byte payload; positive register use continues through the following Push/SetVariable actions, while an empty payload is rejected by execution. |
| 0x8A `waitForFrame` | UI16 frame, UI8 skip count | Fixed three-byte payload. Adobe states the test as content readiness — "wait until the specified frame; otherwise skips the specified number of actions" (`docs/swf-spec-19.txt:1832-1838`) — and what that test is about in the wild is a SWF 4+ movie's external levels, sounds and assets, not its own frames: local-only content parses before the first action runs, so the wait is satisfied and the `SkipCount` branch never applies there. `i-pong2.swf` (SWF 4, same-folder external levels `SoundFx.swf`, `IntroMusic.swf` and `GameMusic.swf`) shows the case that does matter: with those files absent the reference **crashes**, while the native runtime keeps `_framesloaded` at what actually parsed and the authored loading loop parks the playhead on its loading frames until the content arrives, so the reference's clamp-to-`header_frames` reading of the readiness test is a documented conflict rather than a native one and the skip branch is an 
| 0x8B `setTarget`; 0x8C `gotoLabel` | one null-terminated string | Exactly one terminated string is required. A bare target name resolves against the executing clip's own placements, so a name authored at two levels is two targets and the sibling wins over the same-named clip further up (`docs/swf-spec-19.txt:5597-5602`, where `Bert` names SpriteA1 seen from SpriteA while `/Jack/Bert` is the absolute path from the main file; `:927` and `:5574-5576` for the PlaceObject2 Name string that makes a placement reachable at all). The seek applies to a child the same frame places, before or after the `DoAction` (`avm1-set-target-child-goto-frame-demo.swf`, `avm1-set-target-place-order-demo.swf`), and it still selects the container's own child when an unnamed container and the main file both place an `a` while each takes a different playhead (`avm1-duplicate-name-unnamed-container-demo.swf`). The handle an unnamed placement carries landed with that lookup: an unnamed movie-clip instance now 
answers through a player-wide `instanceN` handle (`__timelineInstanceHandle`, `src/avm_session.cpp`), which is what lets a target path into that level, a `../` hop out of it, and that level's own debug-state path resolve at all — `avm1-unnamed-instance-handle-demo.swf` pins the handle (`_root.instance1` takes the seek to frame 2 while the second unnamed clip and the root stay put) and `avm1-unnamed-parent-hop-demo.swf` pins the hop two levels deep (the MIDDLE timeline moves, so an instance model and a flattened context model disagree). The handle is the compatibility target rather than Adobe canon: Adobe states only that a placement is reachable through its PlaceObject2 Name string and says nothing about the unnamed case, while the reference numbers every unnamed display object (`../RuffleTrace/core/src/display_object.rs:2818-2824`, `set_default_instance_name`); NSR numbers MOVIE-CLIP, AVM1-BUTTON, and EDITTEXT instances, at first placement in add order — the reference's AVM1 naming site is
`post_instantiation` (`movie_clip.rs:2765`) and `avm1_button.rs:275` plus `edit_text.rs:2577` name AVM1 buttons and EditText unconditionally, while static shape/text variants name only for AVM2 movies (`graphic.rs:302`), so an unnamed shape stays nameless and its debug path collapses onto the parent's while the sprite behind it answers `instance1` (`avm1-unnamed-instance-numbering-demo.swf` re-pinned), which is what makes a shared debug-state key such as `_root.instance3.a.x` name the same object on both engines. An empty `SetTarget` string restores the DoAction's own timeline rather than `_root` (`setAvm1Target`'s empty-target branch in `src/session_avm1_actions.cpp`), so a clip's timeline script reaches a global only through a `_root.`-qualified variable name (`storeAvm1Variable`/`readAvm1Variable`'s `_root.` branch, pinned by `clip-entry-order-demo.swf`); a nameless placement's debug path still collapses onto its parent's key, and the placement-depth scalar is what disambiguates the collision's winners. A path whose first element is `_levelN` (or `_levelN/` with trailing slash) names the loaded level ROOT: the reference activates such a target through `parse_level` (`../RuffleTrace/core/src/avm1/activation.rs:2755-2760`), so `SetTarget _level2` + `GotoFrame` + `Stop` parks the level and its root answers `playing` false and `GotoAndStop` semantics through that bare token; NSR previously rejected the bare level token through the placed-clip owner guard in `resolveAvm1TargetObject`, so the guard now admits a first-element level resolution (`resolvedLevelRoot`) - measured by `loaded-level-late-hase-drain-demo.swf`, whose parked `_level2` root pins (frame 2, entry 1, `playing` false) and rabbitkiller's `tellTarget("_level2/")` label park both went green with it.
| 0x89 `strictMode` | UI8 flag | The bounded runner does not vary behavior by this flag. |
| 0x8A `waitForFrame` | UI16 frame, UI8 skip count | Fixed three-byte payload. Adobe states the test as content readiness — "wait until the specified frame; otherwise skips the specified number of actions" (`docs/swf-spec-19.txt:1832-1838`) — and what that test is about in the wild is a SWF 4+ movie's external levels, sounds and assets, not its own frames: local-only content parses before the first action runs, so the wait is satisfied and the `SkipCount` branch never applies there. `i-pong2.swf` (SWF 4, same-folder external levels `SoundFx.swf`, `IntroMusic.swf` and `GameMusic.swf`) shows the case that does matter: with those files absent the reference **crashes**, while the native runtime keeps `_framesloaded` at what actually parsed and the authored loading loop parks the playhead on its loading frames until the content arrives, so the reference's clamp-to-`header_frames` reading of the readiness test is a documented conflict rather than a native one and the skip branch is an 
unexercised semantic here (our movies drive waits through `_framesloaded` and jumps). The dispatch stays canon: the action executes and its satisfied wait is logged. The reference resolves the frame-loaded test while it builds the tag list and never dispatches the action, so its opcode trace omits 0x8A; both engines agree on the packet layout (code, UI16 length 3, Frame UI16, SkipCount UI8, next action at offset 6) and on continuing to that next action, so the absent reference line is diagnostic only and the canon dispatch is kept instead of a no-op fast path. A separate local-file ordering case is now pinned by `local-file-frame-readiness-demo.swf`: Adobe Player 32 logs `_framesloaded=24` at the frame-2 wait after a large embedded symbol, and Ruffle loads all 24 frames in its first player pass; NSR's tag-work approximation now exposes all 24 and executes GotoFrame(13). Keep this distinct from `progressive-frame-readiness-demo.swf`, whose many parsed tags exercise later readiness.
| 0x8B `setTarget`; 0x8C `gotoLabel` | one null-terminated string | Exactly one terminated string is required. A bare target name resolves against the executing clip's own placements, so a name authored at two levels is two targets and the sibling wins over the same-named clip further up (`docs/swf-spec-19.txt:5597-5602`, where `Bert` names SpriteA1 seen from SpriteA while `/Jack/Bert` is the absolute path from the main file; `:927` and `:5574-5576` for the PlaceObject2 Name string that makes a placement reachable at all). The seek applies to a child the same frame places, before or after the `DoAction` (`avm1-set-target-child-goto-frame-demo.swf`, `avm1-set-target-place-order-demo.swf`), and it still selects the container's own child when an unnamed container and the main file both place an `a` while each takes a different playhead (`avm1-duplicate-name-unnamed-container-demo.swf`). The handle an unnamed placement carries landed with that lookup: an unnamed movie-clip instance now 
answers through a player-wide `instanceN` handle (`__timelineInstanceHandle`, `src/avm_session.cpp`), which is what lets a target path into that level, a `../` hop out of it, and that level's own debug-state path resolve at all — `avm1-unnamed-instance-handle-demo.swf` pins the handle (`_root.instance1` takes the seek to frame 2 while the second unnamed clip and the root stay put) and `avm1-unnamed-parent-hop-demo.swf` pins the hop two levels deep (the MIDDLE timeline moves, so an instance model and a flattened context model disagree). The handle is the compatibility target rather than Adobe canon: Adobe states only that a placement is reachable through its PlaceObject2 Name string and says nothing about the unnamed case, while the reference numbers every unnamed display object (`../RuffleTrace/core/src/display_object.rs:2818-2824`, `set_default_instance_name`); NSR numbers MOVIE-CLIP, AVM1-BUTTON, and EDITTEXT instances, at first placement in add order — the reference's AVM1 naming site is
`post_instantiation` (`movie_clip.rs:2765`) and `avm1_button.rs:275` plus `edit_text.rs:2577` name AVM1 buttons and EditText unconditionally, while static shape/text variants name only for AVM2 movies (`graphic.rs:302`), so an unnamed shape stays nameless and its debug path collapses onto the parent's while the sprite behind it answers `instance1` (`avm1-unnamed-instance-numbering-demo.swf` re-pinned), which is what makes a shared debug-state key such as `_root.instance3.a.x` name the same object on both engines. An empty `SetTarget` string restores the DoAction's own timeline rather than `_root` (`setAvm1Target`'s empty-target branch in `src/session_avm1_actions.cpp`), so a clip's timeline script reaches a global only through a `_root.`-qualified variable name (`storeAvm1Variable`/`readAvm1Variable`'s `_root.` branch, pinned by `clip-entry-order-demo.swf`); a nameless placement's debug path still collapses onto its parent's key, and the placement-depth scalar is what disambiguates the collision's winners. A path whose first element is `_levelN` (or `_levelN/` with trailing slash) names the loaded level ROOT: the reference activates such a target through `parse_level` (`../RuffleTrace/core/src/avm1/activation.rs:2755-2760`), so `SetTarget _level2` + `GotoFrame` + `Stop` parks the level and its root answers `playing` false and `GotoAndStop` semantics through that bare token; NSR previously rejected the bare level token through the placed-clip owner guard in `resolveAvm1TargetObject`, so the guard now admits a first-element level resolution (`resolvedLevelRoot`) - measured by `loaded-level-late-hase-drain-demo.swf`, whose parked `_level2` root pins (frame 2, entry 1, `playing` false) and rabbitkiller's `tellTarget("_level2/")` label park both went green with it.
| 0x8D `waitForFrame2` | UI8 skip count | Fixed one-byte payload; consumes the frame target from the runtime stack. The target is checked against current progressive frame readiness; later actions are skipped while it is unavailable. |
| 0x8E `defineFunction2` | function name C string; UI16 parameter count; UI8 register count; UI16 packed flags; repeated (UI8 parameter register, parameter-name C string); UI16 code size; then that many body bytes outside `ActionLength` | The body-size extension is decoded, but function2 execution is not implemented. |
| 0x8F `try` | UI8 packed flags; UI16 try, catch, and finally body sizes; catch destination (UI8 register when flag 0x04 is set, otherwise C string); then concatenated body bytes outside `ActionLength` | The byte boundary is decoded and truncated bodies rejected; exception execution is not implemented. `avm1-try-blocks-boundary-demo.swf` gives all three bodies distinct nonzero sizes and checks the next action; its truncated companion checks aggregate body-size rejection. Both catch-destination encodings have next-action boundary coverage. |
| 0x9B `defineFunction` | function name C string; UI16 parameter count; parameter-name C strings; UI16 code size; then that many body bytes outside `ActionLength` | Code size is inside the declared payload; the body bytes follow it and contribute to the record's total span. |
| 0x9F `gotoFrame2` | UI8 flags: bit 0 is Play, bit 1 is SceneBiasFlag, bits 2–7 are reserved; UI16 scene offset follows only when bit 1 is set | Adobe SWF v19 and RuffleTrace's reader agree on the conditional UI16. NativeSwfRunner rejects reserved bits and requires exactly one or three payload bytes; tests cover flag combinations, malformed lengths, and the next-action offset. Numeric targets follow the active target. Root targets also resolve bare string frame labels, then apply scene offset; `goto-frame2-root-label-demo.swf` pins label navigation and Stop behavior. Stack strings containing target paths are not yet covered. |
| 0x94 `with` | UI16 body size in the declared payload; then that many body bytes outside `ActionLength` | The body executes in a nested object scope. Null/undefined skip the body; primitive boxing and lexical closure capture remain partial. |
| 0x96 `push` | repeated type byte plus type-dependent payload | String: C string; float: 32-bit IEEE little-endian; null/undefined: none; register: UI8; boolean: UI8; double: SWF `DOUBLE` (two little-endian U32 words, high word first); integer: UI32 bit pattern interpreted as signed int; constant-pool reference: UI8/UI16. The implemented runtime handles known types and rejects unknown types. |
| 0x9A `getURL2` | UI8 flags | Pops target first, then URL. With `LOAD_TARGET`, `_levelN` targets load/unload sibling levels and placed MovieClip targets replace their child timeline from the local asset root. Pending local level and target-clip loads settle before the next player pass, including the initial pass after startup, and between frames during batched advances. Network navigation remains offline. Ruffle's flag definitions note that the SWF v19 field ordering is reversed in the spec; the runner uses the load-target bit for local loads. |
| 0x99 `jump`; 0x9D `if` | SI16 displacement | Base is the first byte after the complete action record; `if` pops one stack value. |

Six malformed SWF fixtures now check the fixed payload widths for `GetURL2`,
`Jump`, and `If`: each action has both a short and overlong payload followed by
`Play`. The decoder keeps the following record at its declared offset, and
execution stops at the malformed action. A branch with the wrong payload width
or a target inside a record now returns a controlled action-block failure
instead of throwing out of movie startup.

`ActionIf` (0x9D) is a SWF 4 action with a signed S16 branch offset. Adobe
documents that SWF 4 compares its condition to numeric zero instead of first
converting it to Boolean. RuffleTrace and Lightspark refine the string rule by
file version: numeric coercion through SWF 6, then nonempty-string truthiness
from SWF 7. NativeSwfRunner previously used generic truthiness for every
version, so the nonempty string `"0"` incorrectly branched in SWF 4–6. The
runner now applies the provider-supported version split. SWF 4, 6, and 7
fixtures exercise `"0"` while branching over a valid assignment block to the
action terminator. The signed operand width and branch base remain covered by
the branch-boundary cases.

`avm1-store-register-boundary-demo.swf` asserts the one-byte register operand,
following action offset, and stored value. Its malformed companion has a zero-
byte payload followed by another action; framing preserves that action's offset,
while execution stops at the malformed StoreRegister.

Adobe's SWF v10 ActionPush table restricts types 0–1 to SWF 4 and adds types
2–9 in SWF 5. `Movie::decodeActionRecords` now accepts the source SWF version
and stores it on each action record. Timeline, button, clip, and nested action
decode paths propagate the owning movie's version; execution rejects Push
types unavailable in that version. Version 0 is retained only for synthetic,
versionless `ActionRecord` callers. Regression cases check type 0 at the SWF
3/4 boundary and type 2 at the SWF 4/5 boundary, including the following
record offset.

The imported SWF 4 Boolean traces and a live Adobe Player 32 capture
confirm that `Equals`, `Less`, `And`, `Or`, `Not`, `StringEquals` and
`StringLess` retain Boolean values. SWF 4 string conversion yields "1"
or "0". StrictEquals and TypeOf distinguish these from actual numbers.
This corrects the earlier interpretation of the Adobe format documentation.
Numeric action coercion accepts decimal prefixes in SWF 4 and preserves
typed NaN. A function body uses at least SWF 5 semantics.

AVM1 placement transforms are parent-relative. Bare x and y variables
are independent of _x and _y. Duplicate placement, nested button hit
testing, local width/height, and fractional twip truncation are covered
by the generated clone and scaled-parent fixtures.

The machine-readable catalog now indexes the Adobe SWF 3 and 4 action tables,
the SWF 5 action-model additions, and the SWF 7 AVM1 additions separately.
It records `introducedSwfVersion` for actions listed by those version tables,
including the separate SWF 6 group: `InstanceOf` (0x54), `Enumerate2`
(0x55), `StrictEquals` (0x66), `Greater` (0x67), and `StringGreater` (0x68).
Cross-checking the full Adobe SWF v10 SWF 4 table found and restored two
omissions from the phase inventory: `WaitForFrame2` (0x8D) and `GotoFrame2`
(0x9F). Their existing generated fixtures already check valid payloads,
truncation, and following-record alignment. `ActionStrictMode` (0x89) is a
one-byte Flash Lite extension that this runtime ignores safely; the positive
stream test now checks its following record, and empty/overlong payload
fixtures check its exact length.
The SWF 7 table distinguishes the three bytecodes Adobe identifies as AS2
language support (`CastOp`, `ImplementsOp`, and `Extends`) from other SWF 7
actions (`Throw`, `DefineFunction2`, and `Try`). Adobe places DefineFunction2
in the SWF 7 action model and separately states that Flash Player 6 release 65
and later support it. [JPEXS's version list](https://github.com/jindrapetrik/flacomdoc/blob/master/SWF_VERSION_DIFF.md)
also groups the opcode under SWF 7, and its [current release notes](https://github.com/jindrapetrik/jpexs-decompiler/releases)
say its editor avoids emitting it for SWF versions below 7. That authoring
policy does not prove that Flash Player 6 rejects an SWF v6 file containing the
opcode. RuffleTrace's AVM1 reader maps `0x8E` through its parser without a SWF
version check (`Reader.version` is unused there), which proves decoder
acceptance but not runtime compatibility. The catalog keeps player-release
and SWF-file-version claims separate pending a runtime experiment.

The remaining SWF 7 actions `Throw` (0x2A), `CastOp` (0x2B), `ImplementsOp`
(0x2C), and `Extends` (0x69) are each `ACTIONRECORDHEADER` only in Adobe SWF
v10: they have no encoded operands. Their arguments and results come from the
AVM1 stack; in particular, `ImplementsOp`'s interface count is a stack value,
not a variable-length instruction payload. RuffleTrace `99182b51` maps each
opcode directly to its action variant, and FFDec `cde1cc2` recognizes each as
a built-in action. The shared operandless-action test verifies empty payloads
and continuation to the following long record.
`ActionPush` remains a SWF 4 opcode; SWF 5 adds operand subtypes rather than a
new opcode. These phase lists record format generations, not exclusive action
use in a movie. Adobe's SWF
v10 action model is the primary source; the independent Open Flash action
reference helps identify SWF 6.65 producer variants and action-version nuances.

`ActionInstanceOf` (0x54) is one encoded byte (`ACTIONRECORDHEADER`) according
to Adobe; RuffleTrace's opcode enum and reader map it to an operandless action.
JPEXS FFDec `cde1cc2` also recognizes 0x54 as a built-in action. Adobe places
the opcode in SWF 6, then adds interface-instance semantics in SWF 7; that
change does not add instruction bytes. The shared short-action boundary test
includes 0x54 and checks its empty payload and the next record's alignment.

For `GotoFrame2`, RuffleTrace `99182b51` reads the scene offset only when flag
bit 1 is set and serializes it as a three-byte payload when present. This
matches the conditional field in Adobe SWF v19. The runner's rejection of
nonzero reserved bits is an input-validation policy; those bits add no encoded
operands.

Unknown `ActionPush` value types are a separate boundary case. The outer
ActionLength gives the end of the Push record, but an unrecognized type has no
verified value width within that record. RuffleTrace `99182b51`
(`swf/src/avm1/read.rs`, `read_push`) warns and continues by treating the
following byte as another type; its source comments describe this as lenient
compatibility for older players and note that newer Flash Player versions
exit. NativeSwfRunner rejects the Push action and stops that action block
rather than treating an unknown value's bytes as more type tags. A regression
checks that the next action's outer-record offset is still known while
execution stops at the malformed Push.

The generated Push-width assertions cover each defined value type 0–9,
including constant8 and constant16 indices across a 257-entry pool. Every
payload-bearing type has a truncated-value rejection case; valid values check
that the following `Play` record begins at the declared Push end. Types 2 and
3 have no value bytes, so they have positive cases but no truncation form.

The action decoder itself only uses the long-action U16 payload length as its
byte boundary. This table audits the additional internal counts and widths for
the subset NativeSwfRunner interprets. The generated
`avm1-get-url2-demo.swf` fixture checks that a one-byte GetURL2 action consumes
URL/target stack values, stays offline, and allows following actions to
execute. `avm1-wait-frame-demo.swf` checks both wait-action payloads,
StrictMode's one-byte field, and the WaitForFrame2 stack pop; malformed-width
fixtures check both waits, GetURL, StrictMode, SetTarget, and GotoLabel.
Additional GetURL, SetTarget, and GotoLabel fixtures use valid terminated
strings followed by an extra byte and a `Play` action; execution rejects each
overlong payload while the decoder preserves the following record's offset.

### Recognized actions with ignored or partial behavior

| Action or path | What the runner currently consumes | Behavior still ignored or limited |
| --- | --- | --- |
| 0x01 reserved action | Short action record, no operands | No-op. |
| 0x83 `getURL` | Two validated C strings | `_levelN` targets load local sibling SWFs; external URL navigation is offline. `FSCommand:fullscreen` accepts `true`/`false` and sends a bounded fullscreen request to the GUI. |
| 0x89 `strictMode` | One flag byte | The flag is validated and logged but does not alter runtime coercion/comparison behavior. |
| 0x81 `gotoFrame`, 0x8C `gotoLabel`, 0x9F `gotoFrame2` | Their encoded frame/label/flags and any stack frame value | Root and child-target navigation are both applied. A child-target entry installs its destination atomically: the destination frame's entry DoAction runs in the same navigation pass (bounded by a 16-level navigation-depth guard); unresolved navigations remain logged. Clip ENTRY ORDER is pre-order like the reference: a clip binds its placed children, runs its own frame action, then descends into those children, so a container's own `StopSounds`/seek precedes its children's cues and an ancestor-authored `GotoFrame`+`Play` on a child only moves that child's playhead (its destination frame's entry actions wait for the child's next advance; pinned by `clip-entry-order-demo.swf`). The DESCENT after the seek must follow the moved playhead, not the bind pass's stale local tick: a seeked clip descends at its own `currentFrame`, so its pre-seek frame's entry actions never replay 
(a frame-1 `Stop` otherwise re-stops the clip and freezes every remove behind it), and the seek stamps its own tick as the child's last-advanced tick so the child's next tick advances normally — pinned by `avm1-ancestor-seek-stop-reentry-demo.swf`. A placement's first-frame ENTRY likewise waits for its own playhead: the bind pass attaches every authored placement at load, but the refresh runs a child's frame scripts only once `__timelinePlayheadStarted` is set — which happens at the placing tick (`localTick >= placement.birth`) — so a clip placed beyond frame 1 keeps its frame-1 actions (a `Stop` included) out of the startup ticks; the reference ran leo56's container-placed `a` entry only after the placement landed, and ours ran it at startup in root context, freezing the root behind it — pinned by `avm1-placed-child-entry-defer-demo.swf` (duel-e6: the placing tick's stream `Stop, SetTarget, GotoFrame, Play` aligns to the reference's first four opcodes). The seek-back re-entry variant 
is pinned as MATCH with no engine change: `avm1-seek-back-reentry-demo.swf` (SWFv3) has the container seek a placed clip back to its frame 1 at the container's frame 5, the re-entered frame's ENTRY re-runs — its leading `Stop` included — and the `Stop` ends that DoAction's record sequence, so the entry's trailing `SetTarget`/`GotoFrame`/`Play` never run and the shared child keeps its frame-2 answer; duel-cf9i shows both engines emitting the same 18-opcode stream (three `Stop` records, the third mirroring leo56's `bl` tail at the ruffle-d52 step-1), and `runtime_tests.cpp` pins the clip stopped at 4 with `playing` false at tick 9. The same-frame seek of a freshly placed grandchild is pinned by `avm1-seek-fresh-grandchild-entry-demo.swf` (cf10): the placement's frame-1 entry loses to the seek, the destination frame's placements still install, and its ENTRY — a `Stop` included — runs in the seek pass. A fresh instantiation restarts the playhead: the placement visit's fresh branch resets 
`__timelinePlayheadStarted` false, `currentFrame` 1 and `playing` true, so a loop's re-placement after an unplace is a NEW object at frame 1 that re-runs its frame-1 entry (cf17 `avm1-fresh-replacement-entry-restart-demo.swf`: the re-placed `c` sits stopped at 1 on every loop pass; the goto's explicit-frame mark from the instance that left the display list must NOT survive onto the replacement, while a seek in the SAME refresh overwrites the fresh playhead below — cf10's `m/c` goto parks `c` at its frame-3 entry; clearing `__timelineExplicitFrame` at the fresh branch instead regressed cf10 and was reverted). The drain leg cf16 `avm1-seek-replacement-after-remove-entry-demo.swf` pins the seek re-placement of a removed grandchild: the frame-1 entry runs AT the placement refresh, the frame-2 RemoveObject2 drops `c`, and the frame-3 `k`→1 / `k/c`→2 seek leaves `c` stopped at its seek frame 2. An authored `RemoveObject2` is the discriminator for BUTTON-driven seeks too: 
`unplaceRemovedTimelineSubtree` stamps `__timelineRemovedByTag` at each tag-driven unplace and the placement visit clears it, so the seeked-placement descendant-entry gate admits a re-instantiated child's frame-1 entry even when `avm1TimelineScriptSource` is false (an event, not a timeline DoAction). A child that merely appears in the seeked frame still runs no entry — the room-manager Button2 fixture's `rope` stays unset — while `avm1-button-seek-removed-child-entry-demo.swf` (SWFv3, verified on the reference first) answers with the re-placed `box.t` stopped by its frame-1 `Stop` at the end of the button action sequence; leo56's hub-exit button seek of `bl` then re-runs the removed `t`'s `Stop` (d143 false/0.0, d142/d145 no `t.playing` split). |
| 0x8D `waitForFrame2` | UI8 skip count and one stack frame target | The target is popped and the wait is satisfied after full local load; no actions are skipped. |
| 0x9A `getURL2` | One flags byte plus target and URL stack values | `_levelN` and placed MovieClip targets load/unload from the local asset root when `LOAD_TARGET` is set; external navigation remains offline. `FSCommand:fullscreen` uses the target operand as its `true`/`false` argument and sends a bounded fullscreen request to the GUI. |
| 0x23 `setProperty` | Value, property index, target | Invalid targets/indices and properties without setters are ignored with a diagnostic. Writable indices are implemented. |
| 0x81 `gotoFrame`, 0x8C `gotoLabel`, 0x9F `gotoFrame2` | Their encoded frame/label/flags and any stack frame value | Root and child-target navigation are both applied. A child-target entry installs its destination atomically: the destination frame's entry DoAction runs in the same navigation pass (bounded by a 16-level navigation-depth guard); unresolved navigations remain logged. Clip ENTRY ORDER is pre-order like the reference: a clip binds its placed children, runs its own frame action, then descends into those children, so a container's own `StopSounds`/seek precedes its children's cues and an ancestor-authored `GotoFrame`+`Play` on a child only moves that child's playhead (its destination frame's entry actions wait for the child's next advance; pinned by `clip-entry-order-demo.swf`). The DESCENT after the seek must follow the moved playhead, not the bind pass's stale local tick: a seeked clip descends at its own `currentFrame`, so its pre-seek frame's entry actions never replay 
(a frame-1 `Stop` otherwise re-stops the clip and freezes every remove behind it), and the seek stamps its own tick as the child's last-advanced tick so the child's next tick advances normally — pinned by `avm1-ancestor-seek-stop-reentry-demo.swf`. A placement's first-frame ENTRY likewise waits for its own playhead: the bind pass attaches every authored placement at load, but the refresh runs a child's frame scripts only once `__timelinePlayheadStarted` is set — which happens at the placing tick (`localTick >= placement.birth`) — so a clip placed beyond frame 1 keeps its frame-1 actions (a `Stop` included) out of the startup ticks; the reference ran leo56's container-placed `a` entry only after the placement landed, and ours ran it at startup in root context, freezing the root behind it — pinned by `avm1-placed-child-entry-defer-demo.swf` (duel-e6: the placing tick's stream `Stop, SetTarget, GotoFrame, Play` aligns to the reference's first four opcodes). The seek-back re-entry variant 
is pinned as MATCH with no engine change: `avm1-seek-back-reentry-demo.swf` (SWFv3) has the container seek a placed clip back to its frame 1 at the container's frame 5, the re-entered frame's ENTRY re-runs — its leading `Stop` included — and the `Stop` ends that DoAction's record sequence, so the entry's trailing `SetTarget`/`GotoFrame`/`Play` never run and the shared child keeps its frame-2 answer; duel-cf9i shows both engines emitting the same 18-opcode stream (three `Stop` records, the third mirroring leo56's `bl` tail at the ruffle-d52 step-1), and `runtime_tests.cpp` pins the clip stopped at 4 with `playing` false at tick 9. The same-frame seek of a freshly placed grandchild is pinned by `avm1-seek-fresh-grandchild-entry-demo.swf` (cf10): the placement's frame-1 entry loses to the seek, the destination frame's placements still install, and its ENTRY — a `Stop` included — runs in the seek pass. A fresh instantiation restarts the playhead: the placement visit's fresh branch resets 
`__timelinePlayheadStarted` false, `currentFrame` 1 and `playing` true, so a loop's re-placement after an unplace is a NEW object at frame 1 that re-runs its frame-1 entry (cf17 `avm1-fresh-replacement-entry-restart-demo.swf`: the re-placed `c` sits stopped at 1 on every loop pass; the goto's explicit-frame mark from the instance that left the display list must NOT survive onto the replacement, while a seek in the SAME refresh overwrites the fresh playhead below — cf10's `m/c` goto parks `c` at its frame-3 entry; clearing `__timelineExplicitFrame` at the fresh branch instead regressed cf10 and was reverted). The drain leg cf16 `avm1-seek-replacement-after-remove-entry-demo.swf` pins the seek re-placement of a removed grandchild: the frame-1 entry runs AT the placement refresh, the frame-2 RemoveObject2 drops `c`, and the frame-3 `k`→1 / `k/c`→2 seek leaves `c` stopped at its seek frame 2. An authored `RemoveObject2` is the discriminator for BUTTON-driven seeks too: 
`unplaceRemovedTimelineSubtree` stamps `__timelineRemovedByTag` at each tag-driven unplace and the placement visit clears it, so the seeked-placement descendant-entry gate admits a re-instantiated child's frame-1 entry even when `avm1TimelineScriptSource` is false (an event, not a timeline DoAction). A child that merely appears in the seeked frame still runs no entry — the room-manager Button2 fixture's `rope` stays unset — while `avm1-button-seek-removed-child-entry-demo.swf` (SWFv3, verified on the reference first) answers with the re-placed `box.t` stopped by its frame-1 `Stop` at the end of the button action sequence; leo56's hub-exit button seek of `bl` then re-runs the removed `t`'s `Stop` (d143 false/0.0, d142/d145 no `t.playing` split). |
| 0x3D `callFunction` with unsupported `eval` expressions | Function name, count, and arguments | A non-simple `eval` expression logs a diagnostic, pushes `undefined`, and continues. Other unresolved function names stop the action block. |

Queued AVM1 frame entries are checked against their full timeline placement
chain again when drained. If a sibling or ancestor Goto unplaces a clip after
its destination was queued, the detached clip's stale frame action is skipped,
matching Ruffle's action queue even when the descendant still has a local
`__timelinePlaced` flag. `avm1-removed-clip-goto-stop-order-demo.swf` pins the
regular sibling result at `order=2`; `avm1-goto-child-call-parent-gotolabel-order-demo.swf`
pins the ancestor-rewind case at `order=34` on both engines.

SWF 5 adds dot-qualified target paths, but the `..` parent token remains a single
component even when the variable separator is `:`. NSR now recognizes that token
before splitting the remaining path on dots. The SWF 5 copies
`avm1-removed-clip-goto-stop-order-swf5-demo.swf` and
`avm1-root-path-write-global-read-swf5-demo.swf` pin parent-target navigation and
variable writes across the SWF 4→5 boundary.

A SWF 5 `SetTarget _levelN` issued in the same DoAction as a local `GetURL` must
not use the SWF 5 invalid-path fallback to retarget the host while that known
level is still loading. NSR now preserves the unresolved pending level target;
`menu-loop-level-reload-swf5-demo.swf` pins the host playhead continuing to frame
3 while the reloaded level remains at frame 0.

Within a live Goto destination cohort, entries for clips already in the
destination timeline stay ahead of the destination action, while a genuinely
fresh placement born on that destination frame runs after the destination's
DoAction. Descendant ties follow the authored placement path, not queue
insertion order. `avm1-live-gotolabel-parent-before-fresh-child-demo.swf` pins
parent-before-fresh-child (`order=34`) and the existing child/player-pass
fixtures guard the earlier-child ordering. The Alphabase56 menu → demo-room →
Up → Right → SPACE trace now matches Ruffle through all 126,478 normalized
actions (`first_div=None`); its sound-event snapshots also match at each sampled
route step.

Landed with the loaded-level frame-1 action rule (`AvmSession::loadAvm1Level` queues the level's own frame-1 block as a
`DeferredFrameScript::Kind::Level` entry drained in the host's action-record sequence rather than running it while
loading, the level `AvmSession` inherits the host's opcode trace so its records appear in the shared stream, and
`validateAvm1Operands` in `src/avm1_schema.cpp` grew a `repeatUntil: "ActionLength"` branch): `ActionPush` (0x96) is not a fixed operand record, it is a repeated sequence of typed values bounded by the
outer `ACTIONRECORDHEADER` length (`docs/swf-spec-19.txt` action record rules, `docs/AVM1_AVM2.md:12` typed-value note),
so each entry starts with a `U8` type byte and consumes exactly its catalog variant (`docs/avm1-action-catalog.json:2569`
lists `0` CSTRING, `1` FLOAT32LE, `2`/`3` empty, `4` U8 register, `5` U8 boolean, `6` SWF_DOUBLE, `7` UI32LE,
`8`/`9` constant indices): an unknown type byte logs `ActionPush has unknown type byte` once and stops the block,
and the entry count is bounded by the payload size. That rule is what let a loaded level's frame-1 block execute at all:
pre-fix the validator had no branch for a shape with no `kind`, so every `0x96` in a level's `DoAction` reported
`action 150 violates its resolved operand shape` (`src/session_avm1_actions.cpp:1208`) and the block stopped. The gate is
the existing keeper `level-goto-lvl3-demo.swf` (SWF 4, loaded as `_level3` by `level-empty-first-frame-demo.swf`) whose
frame 1 now writes root `_x` with `SetProperty` (0x23) after its `Push` sequence plus a `WaitForFrame` (0x8A);
  A level INSTANTIATED during a host visit does not move its playhead in that visit even if the same block
  aims a `GotoFrame` + `Play` at it, and its debug `currentFrame` starts at 1 for a first load (0 only for a
  `GetURL` REPLACEMENT): the reference took that frame's clip_exec_list snapshot before the new clip (`../RuffleTrace
  core/src/avm1/runtime.rs:510-512`) and `post_instantiation` leaves `current_frame` at 1 (`../RuffleTrace core/src
  /display_object/movie_clip.rs:2835-2846`), so src/session_avm1_actions_helpers.cpp's `navigateAvm1LoadedLevel`
  routes such a goto through the current-frame path (guarded by src/avm_session.h's `avm1LevelInstantiatedThisVisit`,
  set at src/avm_session.cpp's level-load site and cleared in src/avm_session_playhead.cpp's post-frame walk) and the load
  site publishes `currentFrame` 1 unless the level replaced an occupant. `tests/fixtures/host-plays-level-children.swf
  ` pins the pair (frames/entries/children 3,3,1 at stage 3 for BOTH engines, and the probe route agrees at f2 and
  f3, debug-tmp/duel-levelphase-fix2.txt and debug-tmp/duel-audit/levelphase/ruffle-tr-state.f1.json); before the
  fix NSR answered the clock one player frame ahead (2,3,4 against 1,2,3, debug-tmp/duel-levelchildren-adv.txt).
  A loaded level clip charges ONE `frameEntries` per processed host player frame under its OWN playing flag read
  BEFORE that frame's tags run (`../RuffleTrace core/src/display_object/movie_clip.rs:459-466`, which sets
  `avm1_playing_at_exec_pass` and then increments `avm1_frame_entries` and runs `run_frame_internal` inside
  `if self.playing()`), and the charge does NOT depend on the playhead moving: `tests/fixtures/host-extra-stop-
  after-nav-demo.swf` re-`GetURL`s its level on every host frame yet the reference answers
  `avm1.clip._level3.frameEntries` 1,2,3,4 (NSR answered 1,1,2,3 under the old playhead-moved test, debug-tmp/
  duel-credit-route.txt against debug-tmp/duel-credit-charge.txt). The clip also binds ONLY the frame its playhead
  names: `docs/swf-spec-19.txt:1157-1163` and `../RuffleTrace core/src/display_object/movie_clip.rs:453` index
  `frames[current_frame - 1]` with no search for the next populated frame, so a level parked at a frame with no
  authored placements answers `childCount` 0 and a ZERO box (the extended fixture pins that in
  tests/emit_assertions.py; the stage's own first-frame skip stays, and removing it everywhere broke 1,618 of the
  2,185 C++ assertions, debug-tmp/build-foldskip.txt).
  BEFORE that frame's tags run (`../RuffleTrace core/src/display_object/movie_clip.rs:459-466`, which sets
  `avm1_playing_at_exec_pass` and then increments `avm1_frame_entries` and runs `run_frame_internal` inside
  `if self.playing()`), and the charge does NOT depend on the playhead moving: `tests/fixtures/host-extra-stop-
  after-nav-demo.swf` re-`GetURL`s its level on every host frame yet the reference answers
  `avm1.clip._level3.frameEntries` 1,2,3,4 (NSR answered 1,1,2,3 under the old playhead-moved test, debug-tmp/
  duel-credit-route.txt against debug-tmp/duel-credit-charge.txt).
  `WaitForFrame` now honours its UI8 skip count (`docs/swf-spec-19.txt:1837-1838` fixes Frame UI16 then SkipCount UI8
  and the reference discards that many following records when `framesLoaded < min(Frame, headerFrames)`,
  `../RuffleTrace core/src/avm1/activation.rs:2376-2399`): an unsatisfied wait reports the count through `avm1PendingWaitSkips`
  and the action-record loop advances past the skipped records, so `tests/fixtures/wait-frame-operand-shape.swf`
  answers `avm1.clip._root.playing` 1 on both engines instead of NSR's earlier 0 (commit `bf0fd4d`); the
reference answers `avm1.clip._level3.currentFrame` 7, `avm1.clip._level3.width` 290 and `avm1.clip._level3.x` 77 three
host frames in while its display list at the instantiation frame stays empty (`avm1.clip._level2.width` 0 stays pinned),
and the sweep goes to `fixture_tests: 51 fixtures x 2 engines, 0 failures`. Ordering landed on the existing keeper too:
the level block now enters the SAME host frame after the records that performed the load, newest instantiated level
first (`push_front` of the level entry), with the level `AvmSession` sharing the host's opcode trace and a completed
action block emitting its `End` (0x00) record so the streams line up. On the seed-pinned duel the first opcode
difference moved from trace index 15 to 25 (`duel-opGate.probe.txt`, `raw_nsr` 85 against `raw_ruffle` 93,
`norm_nsr` 63 against `norm_ruffle` 68): NSR matches the reference through the `_level3` and `_level2` frame-1
blocks and their `Play`/`Stop` pair (`ruf offset=0 opcode=0x81 target=_level2` at 38) but then re-enters `_level3`'s
`WaitForFrame` block a second time in the same host frame (`nsr offset=0 opcode=0x8a target=_level3` at line 38),
where the reference moves on to the host's `_root.schild` frame script - that re-entry is the next first difference,
and the g1 shot is still 205,405 px of 428,000 (48%).

The frame-entry counter published on both engines' scalar debug surfaces names the same gap as a number: the reference
counts `avm1_frame_entries` once per entered frame-action block in `../RuffleTrace/core/src/display_object/movie_clip.rs:468`
(inside `if self.playing()` in `run_frame_avm1`, accessor at :973) and publishes `avm1.clip.<path>.frameEntries` from `emit_clips`
in `../RuffleTrace/core/examples/avm1_debug_worker.rs:363`; NSR counts `AvmSession::runFrameScript` entries in `avm1FrameEntries`
and publishes `avm1.clip._root.frameEntries` plus the per-level `avm1.clip._levelN.frameEntries`. Pinned on the extended stack
gate the reference answers `avm1.clip._level2.frameEntries` 2 at three host ticks, 8 at twenty-three and 14 at forty-seven,
and `avm1.clip._level3.frameEntries` 3, 23 and 47 - one entry per processed host frame while the clip plays - so a loaded
level must be visited, and its frame script re-run, on every host player frame the host actually processed even after its
own `Stop` parks the playhead, while the frame that loaded it already counted its single frame-1 entry through the deferred
level drain. NSR answered 5 / 32 / 64 and 2 / 2 / 2 before the counter rule and 4 / 24 / 48 with `_level2` still at 2 after
the first credit rule, and the landed loaded-level rule closes it: `AvmSession::loadAvm1Level` (`src/avm_session.cpp:1305`) re-opens a
same-path `_levelN` once that level is playing or has advanced past frame 2 - the reference instantiates the level clip again at
the same target (`../RuffleTrace core/src/avm1/loader.rs:1791` replacing the movie, `movie_clip.rs:2767 post_instantiation`
joining the clip execution list once per instance) - and CARRIES the level session's `avm1FrameEntries` across that re-open so
the counter reads the level's life rather than a fresh instance, while an authored `Play` (0x81) on a `_levelN` target
(`src/session_avm1_actions.cpp:1542`) clears the owner's game pause so the parked level re-enters its own frame block on that
host frame. `level-empty-first-frame-demo.swf` then answers `avm1.clip._level2.frameEntries` 2 / 8 / 14 and `avm1.clip._level3.frameEntries`
3 / 23 / 47 on both engines (`fixture_tests: 51 fixtures x 2 engines, 0 failures`, `runtime-tests` 2146 assertions, `ctest -E audio` 3/3)
and the seed-pinned duel moved its first opcode difference to 25 (`debug-tmp/gate-final.out`, g1 shot 38,435 px of 428,000 at 9.0%).

Landed with `6404c32 Fold crossed-frame placements at a forward goto`, gate `level-empty-first-frame-demo.swf`
(`level-goto-lvl3-demo.swf` loaded as `_level3`): a forward `GotoFrame` (0x81) on a clip's own timeline folds
the placement deltas of every crossed frame into the placement state the landing frame's refresh keeps.
A frame map is a set of authored placement deltas, not a complete display list, so a `PlaceObject`/`PlaceObject2`
authored on a skipped frame stays on the display list until an authored `RemoveObject` addresses its depth:
`refreshBoundTimeline` takes a `foldFromFrame` bound, `visitPlacements` scans `foldFromFrame+1..landing` (latest
frame wins for a wanted instance key), the bind stamps `__timelineGotoFoldedPlacement` when a bound placement's
authored birth lies strictly inside that range, and the three unplace sites keep such a child bound unless
`timelineDepthRemovedOnFrame` or `__timelineRemovedByTag` says otherwise. The reference accumulates the same
deltas once (`../RuffleTrace core/src/display_object/movie_clip.rs:1659-1764` builds `goto_commands`, `:1795-1844`
applies them). The fold stays confined to the goto's own refresh: the default unplace rule is unchanged, so the
loaded-level pin that a freshly loaded level's display list is empty until its own playhead runs (`avm1.clip._level2.width`
0) and the pinned instance-handle add-order rules still pass.

Other unimplemented AVM1 action codes reach the default diagnostic and stop the
current action block. They are not silently skipped using an assumed operand
width. This inventory separates intentionally offline behavior from semantic
gaps that can affect gameplay, especially nested timeline navigation and
unsupported `SetProperty` indices.

`avm1-add2-demo.swf` checks numeric addition, string concatenation order, and
mixed string/number addition. Adobe's AVM1 description and Ruffle's
`action_add_2` both pop arg1 then arg2 and concatenate arg2 before arg1 when
either primitive is a string. This runner handles ordinary primitives and
stringifies plain objects; custom `valueOf`/`toString` execution remains
incomplete. `avm1-subtract-demo.swf` checks the no-payload `arg2 - arg1`
operation. Adobe's SWF v19 text says nonnumeric operands become zero. The
runner now applies RuffleTrace's version-gated coercion: invalid numeric
strings become zero before SWF 5 and NaN from SWF 5 onward. Paired coercion
fixtures cover Subtract and the other legacy arithmetic/comparison actions.

AVM1 string opcodes use the matching version-gated ToString rule: Undefined
stringifies to `""` before SWF 7, and Boolean to `"1"`/`"0"` before SWF 5
(`../RuffleTrace/core/src/avm1/value.rs`, `coerce_to_string`). The shared
`legacyString` helper in `src/avm1_vm_ops.h` applies this at `StringEquals`,
`StringLength`, `StringAdd`, `StringLess`, `StringGreater`, `StringExtract`,
`ToString`, `Add2`, and variable/member-name coercion; versionless synthetic
instructions keep the typed behavior. Three generated fixtures
(`avm1-string-coercion-swf4/5/7-demo.swf`) verify the rule first on Ruffle and
then on NSR by writing the results to display properties: SWF 4 answers
`true/0/1/1`, SWF 5 answers `true/0/4/1`, and SWF 7 answers `false/9/4/10`.
This is the generic rule behind I-Pong's SWF 4 `recordcount ne ""` guard; it is
not a title-specific exception.

`avm1-unicode-string-actions-demo.swf` checks `StringLength`,
`MBStringLength`, `StringExtract`, and `MBStringExtract` on a SWF 6 UTF-8
string containing a two-byte BMP character. Adobe's SWF v10 text describes
MBStringLength as multi-byte aware and counts a double-byte character once.
RuffleTrace's `action_string_extract` comments distinguish locale-dependent SWF 5-and-earlier
characters from UTF-16 code units in SWF 6+, while its StringLength code still
marks the legacy byte-length rule as TODO. Lightspark's AVM1 interpreter
explicitly logs MBStringLength/MBStringExtract as not checking multibyte
strings. NativeSwfRunner currently uses QString UTF-16 code units for both
paths. The SWF 6 fixture locks down BMP behavior and byte boundaries; behavior
for locale-dependent SWF 5-and-earlier strings remains unresolved and must not
be inferred from the modern fixture.

`CharToAscii` (0x32), `AsciiToChar` (0x33), `MBCharToAscii` (0x36), and
`MBAsciiToChar` (0x37) are also operandless SWF 4 actions. Adobe's SWF v10
describes their stack operations and high-byte-first double-byte packing;
RuffleTrace distinguishes byte behavior through SWF 5 from UTF-16 code units
in SWF 6+, with legacy implementation TODOs. Lightspark implements related
paths but marks multibyte handling incomplete, and its empty `CharToAscii`
result is -1. NativeSwfRunner currently bounds these records as one byte and
stops execution because it has no semantic handlers. The shared operandless
boundary test includes all four before a following long record. JPEXS's
standard-action mapping corroborates their classification, not player
semantics. Keep the version and empty-string behavior open until an experiment
or stronger reference resolves the differences.

`avm1-arithmetic-demo.swf` checks numeric ActionAdd, ActionSubtract,
ActionMultiply, and ActionDivide together, including stack operand order.
Adobe's [SWF v19 action text](https://open-flash.github.io/mirrors/swf-spec-19.pdf)
describes nonnumeric operands as zero. RuffleTrace's pinned
[`coerce_to_f64` and `string_to_f64` implementation](https://github.com/ruffle-rs/ruffle/blob/99182b51/core/src/avm1/value.rs)
uses versioned string conversion: malformed numeric strings
become zero before SWF 5 and NaN from SWF 5 onward. The runner now applies that
file-version rule to legacy arithmetic, comparisons, and logical actions.
Generated SWF 4/5 fixtures check the resulting values and types; this records
the Ruffle behavior and the Adobe wording difference for later player-based
experiments. `ActionDivide` additionally returns `#ERROR#` for a zero divisor
in SWF 4, then IEEE NaN/infinity in SWF 5 and later; Adobe and RuffleTrace
agree on that transition. `ActionAdd`'s SWF 4 availability and SWF 5
transition to `ActionAdd2` are recorded as a dialect distinction.

`avm1-greater-demo.swf` checks numeric and string comparison order for the
no-payload ActionGreater opcode. Adobe documents arg2 > arg1, and Ruffle's
implementation derives the same operand order through abstract less-than.

`ActionPush` type 6 is a special byte-order case. Adobe's v10 table describes
the value as a little-endian `DOUBLE`, but the independently maintained
readers in Ruffle, Lightspark, and JPEXS interpret the payload as two
little-endian 32-bit words with the high word first. Their implementations
make this transformation differently; NativeSwfRunner now assembles the two
words explicitly. The generated `avm1-push-double-demo.swf` stores 1.5 as
`00 00 F8 3F 00 00 00 00` and asserts the resulting AVM1 variable equals 1.5.
This is an observed wire-format nuance where the brief Adobe field description
does not fully specify ordering within the 64-bit field; keep this exception
local to AVM1 `DOUBLE`, not all SWF or ABC 64-bit values.

### Loaded-level entry accounting and Stop scoping (RabbitKiller shape)

A loaded level accrues an AVM1 frame entry only while its clip plays (`AvmSession::runFrameScript` counts
inside the `playing` test, mirroring `run_frame_avm1` at `../RuffleTrace/core/src/display_object/movie_
clip.rs:453-472`; the counter is owned by the clip's data at `:207-212`, `:236-250`). A host that re-`get
URL`s the same level file and re-navigates it with `SetTarget _levelN` + `GotoFrame 0` + `Play` every fr
ame does not re-enter or re-credit that level: `host-regeturl-level-demo.swf` (five host frames, the acti
on trio on each; generator in `tests/make_fixtures.py`, pinned in `tests/fixtures/host-regeturl-level-de
mo.assertions.json` from the reference's own sweep replay, never from NSR) answers `_root.currentFrame` 1,
 `_root.frameEntries` 2, `_root.playing` 0, `_level3.currentFrame` 1, `_level3.frameEntries` 1, `_level3.p
laying` 0, `_level3.childCount` 0. RabbitKiller shows the same shape as `avm1.clip._level2/3/10.frameEnt
ries` 4-8 while its clock is re-armed each host frame.

The dumped `avm1.clip._levelN.frameEntries` is the LEVEL SESSION's own `AvmSession::avm1FrameEntries`, not a
placed-clip property: `src/avm_session_debug.cpp:79` publishes `avm1.clip._root.frameEntries` from that counter and
`src/avm_session_debug.cpp:138-147` copies a level session's whole `avm1.clip._root.*` surface onto the `avm1.clip._levelN.*`
spelling. The host-side `__avm1ClipFrameEntries` increments in `AvmSession::refreshBoundTimeline` (`src/avm_session_timeline.cpp:1384-1416`)
never run for a loaded level, because that branch needs `movie->sprites` to contain the placed character id and a loaded level has no
sprite in the HOST movie: `NSR_TRACE_ENTRY_CREDIT` answers 347 host-increment lines over a rabbitkiller duel, every one under `_root.*`
(`_root.hase_1.hase` 88, `_root.schild` 37, six timer-shaped clips 20), and none for `_level2`/`_level3`
(`debug-tmp/duel-audit/rabbitkiller/nsr-entrytrace.worker.log`). Gate the charge where the level session counts instead: the
`avm1FrameEntries` increment in `AvmSession::runFrameScript` (`src/avm_session.cpp:1836-1846`, the `[session.entry] entry guard` line that
`NSR_TRACE_TIMELINE` prints) and the credit walk in `src/avm_session_playhead.cpp:855-875`. rabbitkiller measures the gap: the level
sessions credit once per processed HOST player-frame visit (90, with `credit=1 navigated=0 clipPlaying=1 clock=0 tick=0` per visit)
while the host itself credits 9 and the reference answers 4 at `levels-ready` and 8 at `after-start`.

An untargeted `Stop` (0x07) in a level's own action stream stops that level, not the stage: the action a
ctivation's `target_clip` starts at the pool's base clip (`../RuffleTrace core/src/avm1/activation.rs:305-
336`) and `action_stop` stops that clip (`:2131-2142`, read by `target_clip`/`target_clip_or_root` at `:30
91-3101`); a `SetTarget _levelN` moves that default to the level's clip (`docs/swf-spec-19.txt:1761-1766`).
Accordingly a `GotoFrame`/`Play` whose current target names a loaded level runs the destination frame in t
hat level's activation (`AvmSession::isLoadedLevelTargetPath`), so its Stop lands on `_level3.timer` (referen
ce `offset=98`) rather than stopping the stage (`offset=0 target=_root`, NSR's trace at `first_div=27`).

A newly placed one-frame child is not stopped during its placement pass. Ruffle's `instantiate_child`
calls `run_frame_avm1` after instantiation (`core/src/display_object/movie_clip.rs:1648`); that pass
constructs frame 1. On its next clip-execution-list visit, `run_frame_avm1` counts the visit while the
clip is still playing, then `run_frame_internal` finds no next frame and stops it (`:480-496`,
`:1429-1471`; the list walk is `core/src/avm1/runtime.rs:510-543`). NSR previously forced
`playing=false` during placement and skipped this second visit. Removing that early stop makes
`loaded-level-nested-child-entry-control-demo.swf` and
`loaded-level-wanze-self-goto-play-entry-demo.swf` match Ruffle's two child entries; the one-frame
morph runtime check still observes the child stopped after its elapsed tick. Adobe's SWF19 ActionPlay
description establishes that Play starts the timeline, but does not specify this internal visit count;
the cadence is therefore recorded as measured Ruffle behavior, not an Adobe-defined counter contract.

Rejected variants (measured, reverted): skipping a Game-paused level's player-frame CREDIT (`src/sessio
n_playhead.cpp:856-861`) wrecked the render - rabbitkiller's `[framecmp g1] changed=282,290` of 428,000 p
ixels (66.0 %) against 9.0 % - and also froze `level-empty-first-frame-demo`'s clock at 1 against 2; runn
ing the level navigation entry with `playerFrameEntry=false` (`src/session_avm1_actions.cpp:62`) matched r
abbitkiller's early counters (0,2,4) but broke nine pinned fixtures whose navigation IS an entry (`host-w
alk-order-level-stop-demo` 0 against 1, `stop-after-placed-child-demo` 0 against 2, `level-empty-first-f
rame-demo` 1/4/7 against 2/8/14 and 2/22/46 against 3/23/47, sweep 10 failures); narrowing `case 0x07` so
a level entered during the current host sequence owns an untargeted Stop (`src/session_avm1_actions.cpp:1
604-1626`) was inert (the per-command counters unchanged at 1,3,5,6,8,10 against 0,2,4,4,4,4).
## AVM2 and ABC bytecode

AVM2 is the ActionScript 3 virtual machine. `DoABC` / `DoABCDefine` tags carry ABC data. In each method body, bytecode is a sequence of one-byte opcodes and opcode-specific operands. ABC variable-length integers are little-endian base-128 groups: each byte contributes seven low bits; its high bit says another byte follows. Standard `u30` uses one to five bytes and may not set bits above bit 30. `s32` is signed variable-length; branch offsets are different: they are fixed-width, little-endian signed `s24` values.

AVM2 operand widths are not interchangeable. `u30` is not a fixed four-byte integer; a `u8` must not be read with the varint reader. For ordinary branches (`jump` and conditional branches), the S24 offset is added to the address immediately after the three-byte operand. `lookupswitch` is the special case: its default and case S24 offsets are relative to the address of the opcode itself. The switch encodes default S24, `case_count` as U30, then `case_count + 1` S24 case offsets.

`MethodInfo.NEED_ACTIVATION` (`0x02`) means the method may use `newactivation`; it does not make a method call conditional or act as a level-access lock. Adobe says the flag must be present when the method uses opcode `0x57`. Ruffle creates an activation class from the method body's traits and rejects `newactivation` during verification when the flag is absent. The runner now parses those body traits, has `newactivation` place a trait-initialized object on the operand stack, and checks the flag before executing that opcode. A flagged method without `newactivation` remains callable, including through native compilation when its body otherwise fits that backend. Current limits: activation methods/accessors are rejected, and the missing-flag check occurs at opcode execution rather than in a complete pre-execution verifier. Generated `activation-trait-demo.abc` coverage checks parsed method flags/body traits, a valid activation object, and rejection when the flag is absent. References:
[Adobe AVM2 Overview](https://jmendeth.com/snapshot/aa45ee3f904d62505f09ef2969d1885e8844859f/media/2014-05-17-reverse-engineering-flash/avm2overview.pdf), [Ruffle verifier](https://github.com/ruffle-rs/ruffle/blob/master/core/src/avm2/verify.rs), [Ruffle activation runtime](https://github.com/ruffle-rs/ruffle/blob/master/core/src/avm2/activation.rs).

### Standard AVM2 operand reference

The table lists the encoded operand sequence after the opcode. `none` means the instruction consumes no instruction-stream bytes. Runtime-stack operands are not encoded instruction operands. For example, `callproperty` has two encoded U30 values (multiname index and argument count), regardless of how many arguments the runtime call consumes.

| Encoded operand form | Standard opcodes |
| --- | --- |
| `none` | 0x01 bkpt, 0x02 nop, 0x03 throw, 0x07 dxnslate, 0x09 label, 0x1C pushwith, 0x1D popscope, 0x1E nextname, 0x1F hasnext, 0x20 pushnull, 0x21 pushundefined, 0x23 nextvalue, 0x26 pushtrue, 0x27 pushfalse, 0x28 pushnan, 0x29 pop, 0x2A dup, 0x2B swap, 0x30 pushscope, 0x34 pushdnan (later pool), 0x35–0x3E domain-memory operations, 0x47 returnvoid, 0x48 returnvalue, 0x50–0x52 sign-extension operations, 0x57 newactivation, 0x64 getglobalscope, 0x70–0x78 conversions/XML escapes/filter check, 0x81–0x85 and 0x88–0x89 coercions, 0x87 astypelate, 0x90 negate, 0x91 increment, 0x95 typeof, 0x96 not, 0x97 bitnot, 0x98 concat, 0xA0–0xAF arithmetic/comparison/bitwise operations, 0xB1 instanceof, 0xB3 istypelate, 0xB4 in, 0xC0–0xC1 integer increment/decrement, 0xC4 negate_i, 0xC5–0xC7 integer arithmetic, and 0xD0–0xD7 fixed local access. |
| `U8` | 0x24 pushbyte (one-byte operand; signedness of the resulting value is disputed); 0x65 getscopeobject (scope index). |
| `U30` | 0x04 getsuper; 0x05 setsuper; 0x06 dxns; 0x08 kill; 0x22 pushfloat (later pool); 0x25 pushshort; 0x2C pushstring; 0x2D pushint; 0x2E pushuint; 0x2F pushdouble; 0x31 pushnamespace; 0x33 pushdecimal (later pool); 0x40 newfunction; 0x41 call (argument count); 0x42 construct (argument count); 0x49 constructsuper (argument count); 0x53 applytype (type-argument count); 0x54 pushfloat4 (later pool); 0x55 newobject (property count); 0x56 newarray (element count); 0x58 newclass; 0x59 getdescendants; 0x5A newcatch; 0x5D findpropstrict; 0x5E findproperty; 0x5F finddef; 0x60 getlex; 0x61 setproperty; 0x62 getlocal; 0x63 setlocal; 0x66 getproperty; 0x67 getouterscope; 0x68 initproperty; 0x6A deleteproperty; 0x6C getslot; 0x6D setslot; 0x6E getglobalslot; 0x6F setglobalslot; 0x80 coerce; 0x86 astype; 0x8F negate_p; 0x92 inclocal; 0x94 declocal; 0xB2 istype; 0xB5–0xB9 precision-context arithmetic; 0xC2 inclocal_i; 0xC3 declocal_i; 0xF0 debugline; 0xF1 debugfile; 0xF2 bkptline. |
| `S24` | 0x10 jump; 0x0C–0x0F and 0x11–0x1A conditional branches. Signed, fixed three-byte displacement. |
| `S24 + U30 + S24[n]` | 0x1B lookupswitch: default offset, `case_count`, then `case_count + 1` offsets. All offsets base at the opcode address. |
| `U30 + U30` | 0x32 hasnext2 (two local-register indices); 0x43 callmethod (dispatch id, argument count); 0x44 callstatic (method index, argument count); 0x45 callsuper (multiname index, argument count); 0x46 callproperty (multiname index, argument count); 0x4A constructprop (multiname index, argument count); 0x4C callproplex (multiname index, argument count); 0x4E callsupervoid (multiname index, argument count); 0x4F callpropvoid (multiname index, argument count). |
| Mixed | 0xEF debug: `debug_type:U8`, `name_index:U30`, `register:U8`, `extra:U30`. |

The interpreter also recognizes these nonstandard or later-dialect spellings.
They are recorded separately so they cannot silently redefine a standard
opcode's operand contract:

| Project-recognized spelling | Operand form consumed | Status |
| --- | --- | --- |
| 0x00 `bkpt` | none | Reserved/debug hint; no operand contract is assigned by this project. |
| 0x79 `convert_f`, 0x7A `unplus`, 0x7B `convert_f4` | none | Later numeric dialect aliases. |
| 0x8A `checkfilter` | none | Producer spelling alias for 0x78. |
| 0x9A–0x9D arithmetic | none | Legacy producer aliases; tie to concrete producer evidence before reuse. |
| 0x9E–0x9F integer arithmetic | none | Implemented legacy spellings; later standard integer arithmetic is 0xC5–0xC7. |
| 0xD8 `getglobalscope`; 0xD9 `getouterscope` | none; one U30 respectively | Project compatibility spellings. |
| 0xDB–0xDE wide slot operations | one U30 each | Project compatibility spellings for 0x6C–0x6F. |
| 0xDF, 0xE0–0xE7 | none | Project compatibility spellings for conversion/XML/filter operations. |
| 0xE8 `istype`; 0xE9 `istypelate`; 0xEA `in` | one U30; none; none | Project compatibility spellings. |
| 0xEB, 0xED local decrement forms | one U30 local index | Project compatibility spellings. |
| 0xF3 `timestamp`, 0xF5 `verifypass` | none consumed | Undocumented/debug markers; operand contract remains unverified. |
| 0x4B `callsuperid`, 0x4D `callinterface` | two U30 values | Reserved in the base AVM2 table; current implementation treats them as method-id plus argument count. Needs producer/ABC-version evidence before being called standard. |

Reserved values have no standard operand contract. Do not assign a byte length unless a concrete ABC dialect/producer documents it. Later or experimental ABC versions introduce additional instructions and pools absent from Adobe's original AVM2 overview.

### Audited standard forms and project-specific findings

These are high-risk widths, confirmed against the Adobe AVM2 overview and the interpreter/native readers in `src/avm2.cpp` and `src/native.cpp`:

| Opcode | Standard operand bytes | Notes |
| --- | --- | --- |
| `pushbyte` (0x24) | one U8 | Adobe says unsigned byte promoted to int; NativeSwfRunner follows this. Ruffle reads one U8 but its current runtime translator sign-extends to i8, as do Lightspark and JPEXS. Record this as a runtime-semantics disagreement; operand width is not disputed. |
| `pushshort` (0x25) | one U30 | Adobe's original format says U30. This runtime accepts U32 for ASC-4181 producer output, then converts to int32. Keep that producer accommodation explicit. |
| `kill` (0x08), local/pool/slot/multiname index instructions | one U30 | Variable width, not fixed U8/U16. |
| `coerce` (0x80) | one U30 multiname index | The AVM2 interpreter already consumed this operand. The native numeric verifier and lowerer previously treated `0x80` as operandless, so a multiname byte that matched another opcode could desynchronize or reject an otherwise native numeric method. Both native passes now consume the U30; `avm2-coerce-u30-demo.abc` uses index 162 (`A2 01`) and also checks truncated input. |
| `getscopeobject` (0x65) | U8 | Adobe's AVM2 Overview and current Ruffle both specify/read one U8 index; NativeSwfRunner follows that form. Lightspark snapshot `c24acca` and JPEXS FFDec snapshot `cde1cc2` read U30. Given the Adobe/Ruffle agreement and the project's comparison baseline, record the U30 reader as a Lightspark/JPEXS compatibility bug (potentially shared lineage), not as the standard form. Existing BTTD operands are all 1 and do not distinguish widths, but no corpus or generated evidence requires the nonstandard U30 path. |
| `hasnext2` (0x32) | two U30 local indices | Both operands are independently variable-length. |
| `jump`, conditional branches | one S24 | Three bytes, signed little-endian. Base address is the first byte after the operand. |
| `lookupswitch` (0x1B) | S24, U30, then `case_count + 1` S24 | No alignment padding. Offsets are relative to the opcode byte, unlike ordinary branches. |
| `callmethod`, `callstatic`, `callsuper`, `callproperty`, `callproplex`, `callsupervoid`, `callpropvoid`, `constructprop` | two U30 values | Method/name index followed by argument count. Runtime multinames may also consume stack values, but not more bytecode bytes. |
| `newobject`, `newarray`, `construct`, `constructsuper`, `applytype` | one U30 count | Number of stack items / type arguments. |
| `debug` (0xEF) | U8, U30, U8, U30 | Four encoded fields; it is not a single varint. |
| `debugline` (0xF0), `debugfile` (0xF1) | one U30 | Source line or string-pool index. |
| `decrement` (0x93), `increment` (0x91), `negate` (0x90) | none | Do not confuse `decrement` with `declocal` (0x94, one U30). |

Ruffle's and JPEXS's branch readers independently agree with the current branch bases: ordinary S24 targets start at the end of the encoded instruction; `lookupswitch` targets start at its opcode. JPEXS uses a U30 case count between S24 offsets; Ruffle's structured decoder uses the same layout. The source has bounded compatibility handling for producer aliases such as 0x8A and 0x9A–0x9F. These byte values are not a license to assign standard operand contracts: identify the producer and fixture first. Likewise, opcodes for float/decimal/dynamic-number extensions depend on ABC dialect/version. Some execute as bounded fallback values here; this is recovery behavior rather than full semantics.

### Cross-reference provenance

The local source snapshots used for this comparison are Lightspark
`c24acca`, RuffleTrace `99182b51`, and JPEXS FFDec `cde1cc2`. Ruffle is the
preferred implementation cross-check when it agrees with Adobe's published
contract. For `pushbyte`, all three implementations consume one byte, though
Ruffle's runtime, Lightspark, and JPEXS sign-extend it while Adobe specifies
unsigned promotion. For `pushshort`, Ruffle reads U30 and casts to i16,
JPEXS declares signed-short semantics over its variable U30 reader, while
Lightspark explicitly consumes U32 as its ASC-4181 workaround. For
`getscopeobject`, Adobe and Ruffle specify/read U8; Lightspark and JPEXS read
U30, which this project records as a compatibility bug. These comparisons
document the discrepancy and evidence source; they do not turn extensions or
implementation bugs into standard operand contracts.

The `coerce` (0x80) multiname operand was cross-checked independently in the
local source snapshots: RuffleTrace `99182b51` reads a constant-pool index in
`swf/src/avm2/read.rs`; Lightspark `c24acca` calls `peeku30FromPosition` and
advances with `skipu30FromPosition` in
`src/scripting/abc_interpreter_helper.cpp`; JPEXS FFDec `cde1cc2` declares
`DAT_MULTINAME_INDEX` in `CoerceIns.java`. These agree with Adobe's U30 index
contract. The defect was local to NativeSwfRunner's numeric eligibility and
lowering readers, not the AVM2 interpreter or ABC specification.

### Method decoding rules

1. Read the opcode byte, then read exactly the operands specified for that opcode and ABC dialect.
2. Use a bounded U30/U32/S32 reader that reports truncation and overflow. Do not increment the program counter by a guessed constant for a varint.
3. For multinames with runtime name or namespace components, consume those values from the AVM2 value stack according to the multiname kind. They are not extra instruction-stream operands.
4. Decode a whole method into instruction boundaries before validating branch targets. A branch target must land on an instruction boundary and inside the code vector; a relative offset that looks plausible from the wrong base is still wrong.
5. When an opcode/dialect is unsupported, preserve an explicit diagnostic and bounded fallback or reject the method. Never resume linear decoding at an assumed byte offset.
6. Keep interpreter and native compiler operand readers in sync. Native compilation supports a narrower set and must reject unsupported shapes for interpreter fallback rather than silently consuming different widths.

## NativeSwfRunner implementation notes

- AVM1 execution is in `src/avm_session.cpp`; bytecode/action metadata and SWF parsing live in `src/movie.cpp` and `src/abc.cpp`.
- The AVM2 interpreter is in `src/avm2.cpp`; its native subset/decoder is in `src/native.cpp`.
- The project follows “decode the format first, implement behavior second”: unsupported AVM1/AVM2 operations and SWF tags should remain distinguishable from malformed encodings.
- Static text rendering follows the same rule as the reference player: `Movie::buildTextCommands` paints complete `DefineFont` glyph outlines by default and falls back to a host family only when a run is genuinely missing contours (a space's empty contour is authored, not missing). This is a tag-level semantic, not a title workaround: a generated SWF whose `A` outline is a triangle renders as a triangle on both engines without an environment switch. Host-font substitution was previously opt-in-gated the other way around and produced SnakeMania's wrong `SnakeMania` word.
- `PlaceObject2`/`PlaceObject3` `CXFORMWITHALPHA` carries four independent channels. The signed alpha addend is applied after the alpha multiplier and composes through ancestors as `parentAdd + parentMul * placementAdd`; it must survive timeline rebinding, render-item collection, and AVM1 `CloneSprite` just like the RGB transform. `alpha-add-transform-demo.swf` pins the -226 addend through raster output and debug scalars; `avm1-clone-playhead-swf4-demo.swf` checks that CloneSprite preserves a -64 addend on both source and copy.
- AVM2 values currently use a numeric representation that does not fully preserve the `int`, `uint`, and `Number` distinctions. Conversion opcodes are implemented, but complete integer overflow and type-check semantics remain open work.
- `constructprop` reads multiname index and argument count as U30, resolves the named property on its receiver, then extracts `__construct`; global fallback applies only when appropriate. This was a lookup bug, not an operand-width bug.
- Save-state input is capped at 20 MiB by project policy; retaining snapshots and offline service behavior is intentional.
- AVM1 clip events follow Adobe's CLIPEVENTFLAGS layout and widths (`docs/swf-spec-19.txt:1336-1376`): 2 bytes
  through SWF 5 and 4 bytes from SWF 6, Clip Actions only on sprite placements from SWF 5
  (`PlaceFlagHasClipActions`), and the bit order Load 0x01, EnterFrame 0x02, Unload 0x04, MouseMove 0x08,
  MouseDown 0x10, MouseUp 0x20, KeyDown 0x40, KeyUp 0x80, Data 0x100, Initialize 0x200, Press 0x400,
  Release 0x800, ReleaseOutside 0x1000, RollOver 0x2000, RollOut 0x4000, DragOver 0x8000, DragOut 0x10000,
  KeyPress 0x20000, Construct 0x40000 — the spec table prints those fields high-to-low inside each byte, so
  read it bottom-up for bit order; bits above 0x80 are "SWF 6 and later … Otherwise: always 0". A pointer
  edge answers inside-out and keeps bubbling outward: `Movie::clipActionsAtPoint` (`src/movie.cpp`) returns
  the whole hit chain, pointer-most clip first, then every ancestor carrying handlers, with each placement
  answering at most once per edge. That is stop-propagation-to-self, not stop-propagation-all: one object
  cannot consume the same input twice, and an ancestor MovieClip still sees press/release for its own
  `on(press)`/`on(release)` handlers (the reference engine agrees — `core/src/display_object/movie_clip.rs:2949`
  in the pinned `99182b51` checkout returns Handled only for KeyPress, "KeyPress events are consumed by a
  single instance"). Only KeyPress is consumed by a single instance. The load trio stays inside the
  same table: `AvmSession::open` (`src/avm_session.cpp`) dispatches the root placements at load as ClipEventLoad
  0x01 (`docs/swf-spec-19.txt:1349`), ClipEventInitialize 0x200 (`:1362`) and ClipEventConstruct 0x40000
  (`:1367`) — it used 0x4000 for that middle mask, which the same table calls ClipEventRollOut at `:1352`,
  so an `on(rollout)` handler ran once at movie load while an `on(initialize)` handler never did. `clip-event-swf6-init-on-load-demo.swf`
  (SWF 6, AllEventFlags 0x4200, records at 0x0200 and 0x4000) pins the correction: one load pass traces as
  `mask=1`/`mask=512`/`mask=262144` with only 512 matching, `_root.v6InitCount` reads 1 at open and stays
  1 across a tick and a press, and `v6RollOutCount` stays 0. The reference queues INITIALIZE and CONSTRUCT
  per placement at construction (`movie_clip.rs:2044-2062` in the pinned `99182b51` checkout), so per-instance
  initialize/construct for a clip created after movie load, and the header DoAction running after that
  trio instead of before it, remain open.
- The two import tags occupy one version window each (`docs/swf-spec-19.txt:1489-1491`, `:1598`/`:1606`): tag 57 runs SWF 5→7 and "Flash Player 8 or later ignores this tag", while tag 71 replaces it from SWF 8 on. `Movie::parseTags` (`src/movie_tags.cpp`) now skips tag 57 in an SWF 8+ file, so the character dictionary gains no imported symbol while the tag's declared length keeps the following tag aligned. `import-assets-demo.swf` (SWF 6, symbol registered) and `import-assets-swf8-ignored-demo.swf` (SWF 8, identical payload, nothing imported, same `1 shapes` dictionary) pin the two halves of that boundary against each other.
- An unnamed movie-clip placement keeps two identities, because the two things that need an identity need different ones. `__timelineInstanceName` stays the authored Name string — the placement lifetime matching in `refreshBoundTimeline` (`src/avm_session.cpp`) and the `name` property keys on it, and auto-naming there regressed the nested frame-zero sound fixture, which fires exactly once because a re-bound placement still answers to its authored placement. `__timelineInstanceHandle` carries the authored name when there is one and otherwise the `instanceN` name from the player-wide `avm1InstanceCounter` (`src/avm_session.h`) — assigned NOT in the binding walk but at an instance's FIRST PLACEMENT in `refreshBoundTimeline`, in DEPTH-FIRST add order — a first placement numbers its own timeline's current-frame children
  before the sibling sweep continues (`numberPlacedSubtree` in `src/avm_session.cpp`, because the
  reference instantiates a clip's frame children while ADDING the clip, so leo56's sprite 64 at
  depth 73 answers `instance5` and the button 63 inside 64's timeline answers `instance6` right
  behind it) — for movie clips, AVM1 buttons, and EditText fields: the reference names them during
  their respective `post_instantiation` paths (`movie_clip.rs`, `avm1_button.rs`, `edit_text.rs`),
  while static shape/text/morph/bitmap/video variants name only in AVM2 (`graphic.rs:302`). Measured
  at the naming site itself with an instrumented reference worker, leo56 names exactly 0 (root), 10,
  21, 234, 61, …, so the root's frame-1 shape and clip definition consume NOTHING and the container
  (id 234) is `instance3`, the third clip instantiated, rather than the 258th instance a static walk
  would number it (`avm1-add-order-instance-naming-demo.swf` pins that a sprite placed only from
  frame 2 on carries NO handle before its placing frame and takes `instance2` after — the shapes
  inside the frame-1 sprite's timeline consume nothing). `__timelineTargetPath` builds from the
  handle, so an unnamed container's own children report under `_root.instanceN.child`, and
  `AvmSession::executeActionRecords`'s child seek (`src/session_avm1_actions.cpp`) matches either
  identity. The debug-state walk now reports only instances that are ON the display list
  (`__timelinePlaced`), matching the reference's walk of the live render list: at frame 2 the native side
  used to answer 1,632 scalars for the whole bound tree against the reference's 8, which kept the two key sets disjoint. A placement carrying the PlaceFlagHasClipDepth bit (0x40, `docs/swf-spec-19.txt:1032`) defines a clip region instead of joining the display list: it gets no `instanceN` handle, no debug scalars and no render slot, and it consumes no number from the add-order counter (`avm1-clipdepth-not-a-child-demo.swf` pins that a clip definition at depth 1 followed by an unnamed sprite at depth 2 leaves the sprite answering `instance1` as the owner's only child). The clip MASK itself — whether an absent clip placement inherits the previous definition or cancels its clipped children — stays open, so clipped children are currently unclipped. The walk stays on every placed instance, however: the reference's own debug walk answers only `as_movie_clip` nodes, and rather than removing our shape and text scalars to match that narrower surface, the instrumented reference worker
  (`../RuffleTrace/core/examples/avm1_debug_worker.rs`) was widened to answer the same transform fields (`visible`, `x`, `y`, `scaleX`, `scaleY`, `rotation`) for non-clip placements, with the playhead pair (`currentFrame`, `playing`) still only on movie clips — so both surfaces name the same objects and the drag fixture keeps reading a dragged shape's `x`/`y` through debug state. That handle is what makes leo56's unnamed root container reachable at all — the reference calls it `_level0.instance3` and seeks that child's playhead at load while we had no name for it, which is why the fold-away hunt from the symptom end kept missing the root cause. The numbering rule follows the reference rather than Adobe canon — Adobe states only the authored-name half and says nothing about the unnamed case — and NSR now numbers MOVIE-CLIP and AVM1-BUTTON instances at first placement: an unnamed shape placed before an unnamed sprite stays NAMELESS and the sprite answers `instance1`
  (`avm1-unnamed-instance-numbering-demo.swf` re-pinned to that), because the reference names
  movie clips, buttons, and EditText in AVM1 while static shape/text variants name only for AVM2
  (`avm1-unnamed-button-instance-naming-demo.swf` pins an unnamed button taking a number and
  answering no playhead pair; `avm1-edittext-instance-naming-demo.swf` pins EditText's authored-order
  handle). A nameless instance's debug path collapses onto the parent's, exactly like the reference
  worker's `emit_clips` (`name.is_empty() ? path : path.name`), which is why the reference's own debug
  keys show `_root.x=275` duplicates for the root's frame-1 shape. The duel rung that proves the
  alignment is d15 (`duel-d15.probe.txt`, `--raw-keys --ignore-opcode 0x8a`): `shared-keys` went 0 →
  178 with both sides naming `_root.instance3.a`. `avm1-unnamed-instance-handle-demo.swf` and
  `avm1-unnamed-parent-hop-demo.swf` pin the handle and the `../` hop out of an unnamed placement.
- The rabbitkiller rungs (2026-12-06) closed three surface gaps on that numbering rule. The root clip itself now carries `__timelineTargetPath = _root` (set at session open in `src/avm_session.cpp`, mirroring the `_levelN` self-naming loaded levels get at `src/avm_session.cpp:1288`), so the `[avm1.step]` trace and any path read off the root answer `_root` instead of the `undefined` the missing property coerced to. The refresh pre-pass takes handles DEPTH-FIRST over the frame's authored PlaceObject tag order and treats a NAMED placement as a naming stop but NOT a recursion stop: the reference instantiates the child and runs ITS first frame (its placements included) inside the enclosing tag scan (`instantiate_child` at the placement, `core/src/display_object/movie_clip.rs:1566` in the pinned checkout), so rabbitkiller's named `schild`/`Hilfe` subtrees spend `instance2`..`instance7` BEFORE the root's own tags behind them take `instance8`/`instance9`. The pre-pass recurses on the CHILD's own clock
- rabbitkiller level clocks, measured 2026-12-08 and NOT landed (duel `first_div=27`, `[compare before]` 29 shared
  differences, `[framecmp g1]` 38,504 px of 428,000 = 9.0 %): the seed-pinned route agrees through trace index 26
  (`_level2` `0x81 0x06` pair) and at 27 NSR runs a host `Stop` (0x07) aimed at `_root` plus its `End` while the
  reference goes straight to the next host DoAction (`_root.schild` `0x96`). The level clocks behind that answer
  NSR `_level2` 87-98 against the reference's 4-8, and the same shape is the only sweep red: `stop-after-placed-
  child-demo.swf` pins `avm1.clip._level3.frameEntries` 2 with `avm1.clip._root.currentFrame` 1, NSR answers 3.
  Ruled out by measurement: not a header parse (NSR `--inspect` prints `25 FPS`, SWFWalker reads rabbitkiller as
  `FWS` fps 25 declaredFrames 16); not an unbounded credit (NSR's `runFrameScript` bumps `avm1FrameEntries` only
  outside a Game pause, `src/avm_session.cpp:4357`, and the credit walk bounds by `executedFrames`,
  `src/avm_session_playhead.cpp:815-840`). The reference's `Stop` (0x07) is `../RuffleTrace/core/src/avm1/activation.rs:646`
  `Action::Stop => self.action_stop()`, and `:2131-2142` resolves `self.target_clip()`: a movie clip gets
  `movie_clip.rs:3423-3426` `stop()` = `set_playing(false)` on that TARGET only, no target clip warns `Stop: Invalid
  target` and changes nothing, and either way it returns `FrameControl::Continue` - so NSR turning a root-targeted
  Stop into `paused = true; pauseReason = Game` (`src/session_avm1_actions.cpp:1594-1608`) is not that behaviour.
  One reference tick also caps at 5 player frames (`../RuffleTrace/core/src/player.rs:525-536` `MAX_FRAMES_PER_TICK
  = 5` with `clamp(1, MAX_FRAMES_PER_TICK)`, `:567-579` the frame loop and `frames_advanced_total += 1`). Next rung:
  split the two Stop shapes with a fixture - one whose `target_clip()` resolves to nothing against one aimed at the
  root clip itself (`avm1-stop-ends-frame-action-demo` already pins that) - then answer `frames_advanced_total` for
  each shape in the credit walk, holding `python3 tests/fixture_tests.py --runner both` at 52 fixtures x 2 engines
  Measured 2026-12-09 on the rebuilt-at-HEAD tree (sweep 52 fixtures x 2 engines, 1 failure; duel `first_div=27`,
  `raw_nsr=599`, `before` 29, `mid` 150, `g1` 38,394 px of 428,000 = 9.0 %): the reference answers 4.0 for each of
  `avm1.clip._level10.currentFrame`, `avm1.clip._level10.frameEntries`, `avm1.clip._level2.frameEntries` and
  `avm1.clip._level3.frameEntries` at that dump while NSR answers 88 for all four, and `avm1.clip._root.frameEntries
  is 5 in NSR against 6 in the reference. SWFWalker reads rabbitkiller's `level2.swf` as SWF v4, 800x535, fps 25,
  declaredFrames 5 - a 5-frame level - so the reference's 4 is a level near its last frame, and 88 is NSR's
  unbounded credit rather than a header or a target-path artefact.
  Four credit-walk variants were TRIED AND REJECTED with numbers: a host-pause credit gate (`if (paused ||
  executedFrames == 0)`) froze the levels to 2 against the reference's 4 and pushed `[framecmp g1]` to 48.0 %;
  bounding the level's total entries at the host root's entry count minus one gave 6 sweep failures (`level-empty-
  first-frame-demo` `_level3.frameEntries` 2 against 3, 22 against 23, 46 against 47, so that level's clock is NOT
  bounded by the host root's entries at all); capping one advance command at 5 player frames like
  `player.rs:525-536`/`:570-579` left the sweep at its one red but answered `raw_nsr=59` and `g1` 48.0 %; and
  moving the load-frame exclusion from the seed (`lastHostSequence = sim + 1`) to `advanceSkip = 1` changed
  nothing (sweep and duel identical, as the two forms are equivalent).
  Reference behaviour read directly (not copied): `../RuffleTrace/core/src/avm1/activation.rs:1284-1312` `action_get_url`
  with a non-empty URL and an `_levelN` target always calls `get_or_create_level` plus `load_movie_into_clip`;
  `../RuffleTrace/core/src/loader.rs:1794` `replace_with_movie` on a completed load resets the container, sets
  `tag_stream_pos` 0, `flags` PLAYING and `current_frame` 0 (`movie_clip.rs:391-404`); and `movie_clip.rs:454-472`
  `run_frame_avm1` dispatches Load/EnterFrame for EVERY listed clip every player frame but only bumps
  `avm1_frame_entries` and runs timeline tags `if self.playing()` - NSR mirrors that guard at `src/avm_session.cpp:4357`.
  Multi-frame probe (2026-12-09, `debug-tmp/multiframe-probe.txt` = six `tick = 1 dt=0.8` commands against
  `tests/fixtures/stop-after-placed-child-demo.swf`, `probe_runner.py --runner both --tag capdrop`): the reference
  answers `avm1.clip._root.frameEntries` 18-23 and `avm1.clip._level3.frameEntries` 12-14 with `avm1.clip._root
  .currentFrame` 2-3 and `avm1.clip._level3.playing` 1, while NSR answers 144 and 129 - NSR spends every
  elapsed 0.8 s as 20 root clip entries where the reference's `player.rs:525-536` cap plus the accumulator
  clamp at `:580-582` does not. Two rules were TRIED AND REJECTED on that finding: capping one command at
  5 frames and dropping the remainder (`if (frames > 5) { fractional = 0.; frames = 5; }`) moved the probe to
  NSR 30 against the reference's 18 and left the sweep at its one red, but broke the pinned runtime_tests
  assertion `Speed control does not affect timeline` (`ctest -E audio` went to `1 tests failed out of 1`,
  `100% tests passed` after the revert); and freezing player frames while the session is Game-paused (the
  advance guard `if (paused)` instead of `if (paused && pauseReason != PauseReason::Game)`) answered
  rabbitkiller's levels 3 against the reference's 4 but gave `fixture_tests: 52 fixtures x 2 engines,
  20 failures` (`avm1-fresh-playhead-entry-order-demo` `_root.a.currentFrame` 1 against 3, `avm1-existing
  -parent-fresh-nested-entry-order-demo` `_root.x` 0 against 123) and `[framecmp g1] changed_pct=99.2`.
  NSR's per-command elapsed-to-frames conversion is therefore pinned canon, and the sweep fixture's own
  Also TRIED AND REJECTED (2026-12-09): recording the processed host sequence on the level's CREDIT counter at
  the deferred drain, `src/session_avm1_actions.cpp:58` (`loaded->lastHostSequence = simulationFrameSequence`
  next to the existing `lastNavigationEntryHostSequence`), which the earlier clock-rule notes proposed as the
  one-entry-per-host-frame rule. It doubled the exclusion: `stop-after-placed-child-demo` went to 4 against the
  pinned 2 and `level-empty-first-frame-demo` to 4/24/48 against 3/23/47, `fixture_tests: 52 fixtures x 2 engines,
  4 failures` (HEAD already excludes that frame once, at the `lastNavigationEntryHostSequence` decrement in the
  credit walk, `src/avm_session_playhead.cpp:840-842`).
  LANDED 2026-12-09 (`src/avm_session_playhead.cpp`, the advance loop's root entry): a Stop (0x07) aimed at the stage's
  own root clip parks that clip's playhead, so later visits in the same elapsed time must NOT re-run the root's
  frame DoAction. `../RuffleTrace/core/src/display_object/movie_clip.rs:454-472 run_frame_avm1` dispatches the clip's
  Load/EnterFrame event for every listed clip but bumps `avm1_frame_entries` and calls `run_frame_internal` only
  `if self.playing()`, and `stop()` clears only the TARGET clip's flag (`movie_clip.rs:3375-3416`), so a parked
  root re-entering its frame was NSR re-running the host `getURL`: the worker log for the sweep fixture showed
  THREE `loaded local level 3` lines and two `unloaded local level 3` across three host frames (`debug-tmp/stop-
  order-audit/nsr-trace.worker.log`) where the reference loads once. Guarding the root entry on the root clip's
  `playing` flag took the sweep from `fixture_tests: 52 fixtures x 2 engines, 1 failures` to `0 failures` with
  `ctest -E audio` still `100% tests passed, 0 tests failed out of 3`, and `stop-after-placed-child-demo`'s `avm1.
  clip._level3.frameEntries` now answers 2 against the pinned 2. rabbitkiller still answers 88 against 4 there,
  because its root clip is the one the Stop does NOT reach: the probe's `avm1.clip._root.playing` is 1 in NSR
  against 0 in the reference, so the Stop at trace index 27 takes neither NSR branch (`avm1CurrentActionIsRoot`
  false with no resolvable `currentAvm1Target()`, i.e. the reference's `Stop: Invalid target` path) and the root
  clip is re-instantiated per wrap rather than parked - that re-instantiation is what still needs removing.
  LANDED 2026-12-09 (`src/avm_session_playhead.cpp`, the advance loop's root entry): a parked stage root clip must not
  re-run its frame's DoAction on later visits. `case 0x07` already clears only that clip's flag (`session_avm1_
  actions.cpp:1594-1599`), and `../RuffleTrace/core/src/display_object/movie_clip.rs:454-472 run_frame_avm1` calls
  `run_frame_internal` and bumps `avm1_frame_entries` only `if self.playing()`, so re-entering the frame re-ran the
  host `getURL`: the sweep fixture's worker log showed 3 `loaded local level 3` and 2 `unloaded local level 3`
  across 3 host frames where the reference loads once. Guarding that entry took `python3 tests/fixture_tests.py
  --runner both` from `52 fixtures x 2 engines, 1 failures` to `0 failures` (`stop-after-placed-child-demo`'s
  `avm1.clip._level3.frameEntries` now answers 2 against the pinned 2) with `ctest -E audio` still 3/3, and on
  rabbitkiller the same dump's `[compare mid]` went 147 to 99 shared differences while `first_div` stays 27.
  The elapsed-time-to-frames model in `src/avm_session_playhead.cpp` (`fractional += gameSeconds * fps`, run every
  elapsed frame) is the sim-running-full-speed hack: the reference budgets one call. `../RuffleTrace/core/src/pla
  yer.rs:525-536 max_frames_per_tick()` clamps to 1..5 with `MAX_FRAMES_PER_TICK = 5` and `:570-579` runs
  `while frame < max_frames_per_tick && frame_accumulator >= frame_duration`. Measured on stop-after-placed-child-
  demo.swf over six `tick = 1 dt=0.8` commands, the reference answers `avm1.clip._root.frameEntries` 18-23 and
  `avm1.clip._level3.frameEntries` 12-14 against NSR's 144 and 129; capping one command at 5 frames moved NSR to
  30 and 21 but FAILED the pinned assertion `Speed control does not affect timeline` (`tests/runtime_tests.cpp:3441
  `: `s.speed = 2; s.advance(.2); check(s.tick == 12)`), which is a pin of the elapsed-frames model itself - first
  with the backlog dropped, then again with the backlog carried (`ctest -E audio` -> `The following tests FAILED:
  1 - runtime (Failed)` both times, `100% tests passed` after both reverts). So the cap cannot land before that
  pin is re-derived against the reference worker; the sweep stayed at `52 fixtures x 2 engines, 0 failures` throu-
  ghout because its commands ask for one frame each, which no cap touches.
  Index 27 of rabbitkiller's seed-pinned duel is now the actionable difference: NSR records `offset=0 opcode=0x07
  target=_root` while the reference records `offset=0 opcode=0x96 target=_root.schild` and its own Stop for that
  stream lands inside the level, at `_level3.timer` (`debug-tmp/duel-audit/rabbitkiller/ruffle-park3.worker.log:17
  26` `offset=98 opcode=0x07 target=_level3.timer`); the reference's `_root` action stream ends in a `Play` (0x06)
  at offset 26 with NO root Stop at all. So NSR ran the host frame's trailing Stop before the placed sprite's fra
  me-1 script, which is the same ordering the fixture generator documents (`tests/make_fixtures.py`: 'the refere
  nce runs the placed sprite's frame-1 script at its authored position, BEFORE that later Stop'). The next chang
  e is that ordering in `AvmSession::runFrameScript`'s tag scan (`src/avm_session.cpp:3636-3691`, 'DoAction finishes (inc
  luding its Play) before those entries run' must flip for a Stop-terminated pool: a Stop at the end of the host
  pool parks the host playhead before the pool's placed clips get their frame entries).
  New keeper (RED until fixed): `host-walk-order-level-stop-demo.swf` shows why a loaded level's own stop must not
  reach the host - NSR's first command already logs `advance frozen paused=1 reason=unsupported clock=0`, so `_roo
  t.frameEntries` reads 0 against the reference's 7 and `_level3.currentFrame/frameEntries/playing/childCount` are
  MISSING against 0/4/1/0; pinning the reference's values under the sweep replay (`tests/fixtures/host-walk-order
  -level-stop-demo.assertions.json`) makes that a regression keeper rather than a rabbitkiller-only symptom.
  TRIED AND REJECTED next to it: skipping the Stop for a level the same host frame loaded (`loadedAtHostSequence`
  in `case 0x07`, matching the reference's `activation.rs:1298 get_or_create_level` + `load_movie_into_clip` +
  `navigator.spawn_future` and `loader.rs:1794 replace_with_movie`, which leaves the clip at `current_frame` 0 and
  the PLAYING flag at `movie_clip.rs:391-404`). No answer moved at all (`avm1.clip._level3.playing` still 0 against
  1, `avm1.clip._level3.frameEntries` still 4 against 9), because NSR's stopped state there comes from the last-
  frame park at `src/avm_session_playhead.cpp:882` `it->levelObject->set("playing", false)`, not the Stop handler.
  Narrowed the same fixture with a shared-key duel (`debug-tmp/stop-order-probe.txt`, six poll keys plus the placed
  sprite's own state, `probe_runner.py --game tests/fixtures/stop-after-placed-child-demo.swf --runner both --tag
  o3`, `debug-tmp/stop-order-audit/duel-o3.probe.txt`): the dump has `shared-diff=3` only - `avm1.clip._level3.frame
  Entries` nsr=3 ruffle=2.0, `avm1.clip._root.frameEntries` nsr=3 ruffle=4.0, and `avm1.clip._level3.childCount`
  nsr=1 ruffle=0.0 - while `avm1.clip._root.currentFrame`, `avm1.clip._root.playing`, the loaded level's `current
  Frame`/`playing`, and every `avm1.clip._root.schild` key (`currentFrame`, `frameEntries`, `playing`, `width`) all
  agree. So the Stop ordering and the placed sprite's script are already right; what is left is the frame-entry
  counting (the reference entered the root clip 4 times across 3 one-frame commands while the load frame still
  credited the level a third time) and the level's frame-0 content: the host's DoAction carries `SetTarget _level3
  ` (0x8b), `GotoFrame 0` (0x81) and `Play` (0x06), and the reference leaves that level at `currentFrame` 0 with an
  EMPTY display list (childCount 0) where NSR's landed frame-0 clamp answers frame 1 with the frame's content.
  single-frame schedule is the one that matches rabbitkiller's duel (`tick = 90 dt=0.04`), where the level
  gap is 88 against 4 with `avm1.clip._root.frameEntries` 5 against 6.
  with only `stop-after-placed-child-demo.swf` red before the change and 0 after, and keeping the duel's `[framecmp
  g1]` near 9 % because the level-credit bound trials that ran the levels short pushed it to 48-66 %.
  — `currentFrame-1` for an unstarted playhead, the same mapping the first-placement site uses — not the parent refresh's tick: rabbitkiller's named `Hilfe` places its depth-20 button on ITS frame 1, and feeding the root tick landed the walk on Hilfe's frame 2 and left the button `instance9` behind the root tags instead of `instance7` inside them. Pinned by `avm1-named-parent-subtree-instance-order-swf4-demo.swf` (named `box` at depth 1, unnamed sprite 96 inside its timeline answers `instance1#1`, the root's unnamed depth-2 sprite answers `instance2#2`; the root-sibling-first walk answered `instance1#2` and left `instance2#1` in the box). Measured on the rabbitkiller duel, the opcode stream's first divergence moved from index 0 (root target naming) to 7 (subtree order) to 8, where the streams now agree through `_root.schild.instance2` and both engines answer the root tags as `instance8`.
- Move-tween attempt notes (both reverted): (1) baking component-wise matrix blends into parsed frame snapshots for every Move+Matrix re-key, window-bounded by a matrix-equality walk-back from the instance birth, blended whole constant runs and regressed leo56 live; (2) re-scoping the window to the previous authored place/remove keyframe per depth (same-matrix re-keys counted as keyframes) still regressed the live title — the generator prop inside the room disappeared and the full remote floated into the air where the generator opening was rather than sitting on the teleporter pad at Leo's feet in the hub until acquired. Neither symptom appears in the route-probe screenshots, so probe frames are not live evidence. Do not bake blends into parsed snapshots for this title; the remaining holo-on-screen symptom tracks the playhead/nav side (holo frozen at frame 1, `hol` at 15, `0x06` JumpAlways suspect) rather than tween interpolation. - The debug-state surface is WIDENED on both engines
  rather than narrowed: every placed instance answers a per-instance key whose path segment carries the placement depth — `name#depth` for a named placement, `@depth` for a nameless one — because placement depths are unique among siblings, so several placements authored with the same name (leo56's container 234 carries `a` at depths 5, 8 and 45) each answer their own scalars instead of colliding on one key where the last writer wins. The collapsed path key is kept for the AVM1 name lookup's benefit and written ONLY by the placement that lookup resolves to: `child_by_name`/`get_name` take the LOWEST-depth same-named child (`../RuffleTrace/core/src/container.rs:841-869`), and a nameless placement has no name for a path to reach, so it never overwrites its parent's own key. NSR carries the widened path in `__timelineUniquePath` (`src/avm_session.cpp`, set at the bind site and at the first-placement site, so a clip that has just taken `instanceN` answers `instanceN#depth`); the reference
  worker's `emit_clips` threads the same rule through its recursion with a per-parent `seenNames` list, the render list being depth-ordered so its first named occurrence is the lowest depth. `avm1-duplicate-name-depth-keys-demo.swf` pins the rule (one container placing `twin` at depths 1 and 5 with characters 91 and 92: `twin#1` 91, `twin#5` 92, collapsed `twin` 91, the nameless shape inside the depth-1 twin answering `twin#1.@1`). The per-instance FIELD set landed beside that key on the same day: `AvmSession::debugScalarState` answers the reference worker's canon set rather than every property the AVM object carries — the eight transform/display fields for every placed instance, the playhead pair (`currentFrame`, `playing`) ONLY for movie clips (`movie->sprites` membership, matching the reference's `movie_clip.rs` playhead against the graphic variants that carry none), never `name` (the widened key already carries the authored identity), and script `width`/`height` from the ACTIVE
  timeline frame bounds, the same `movie->characterBounds(characterId, currentFrame-1)` read the `_width` built-in uses, with a cached property only as the fallback when those bounds are empty. The fixture pins the negatives (the nameless shape inside `twin#1` answers no playhead pair, no `name` key appears) and the positive (`twin#1.width`/`height` answer from frame bounds although no script ever read `_width`). Placed sprites now publish `frameEntries` from private `__avm1ClipFrameEntries`: it starts on the placement frame when playing and accrues each later monotonic player-frame interval while playing. The former GetTime threshold fixture was removed because its branch pin depended on execution speed rather than opcode semantics. What still differs is VALUE coverage, not field set: the reference answers `width`/`height` for `ausg#3`, `bl#67`, `buch#1`, `display#83`, `es#7`, `grr#97` where our sprite-bounds walk returns EMPTY at those instances' current frames, and the per-instance x/y still drift 0.08–1.23 px on `instance3#1.@13/@14/@15/@16/@66`. - The clip load pair (`framesLoaded`, `totalFrames`) belongs to movie clips only (2026-12-06, `sprite-frames-loaded-pair-demo.swf`):
  the reference's debug worker inserts the pair for every `as_movie_clip` node
  (`core/examples/avm1_debug_worker.rs:361 ("framesLoaded", clip.frames_loaded())`,
  `:362 ("totalFrames", clip.header_frames())`) and not for shapes or texts, so the root
  answers the host's declared count, a placed `DefineSprite` answers its own frame count
  for both keys and a shape placement answers neither. NSR published neither key anywhere
  (rabbitkiller's `duel-op9.probe.txt` surface had 32 ruffle-only pair keys), so the
  instance publisher, the root block and the loaded-level mapping now insert it; the duel's
  shared observer surface rose 1674 -> 1718 keys and only two pair keys stay advisory: level 2's
  `Hadl_0#3` pair (the reference's chunked preload, `movie_clip.rs:479 preload` bounded by
  `core/src/limits.rs:21 ExecutionLimit`, had not decoded that sprite yet at the pre-click leg)
  and the recreated empty `_level10` at the mid leg.
- Removed-instance subtree lifetime (landed 2026-11-26, cf15 `avm1-removeobject2-subtree-lifetime-demo.swf` + `runtime_tests.cpp`): RemoveObject (tag 5) and RemoveObject2 (tag 28) take the placement AND its whole attached subtree off the display list — the refresh never descends into an unplaced child, so a stale-placed grandchild kept answering on the debug surface long after its parent left the stage (leo56's `b` removed at instance1 frame 40 left `b#1.@1` reporting for hundreds of ticks, 60 nsr-only keys at d70).
  `Movie::parseTags` records the depth each remove tag addressed per frame (`Timeline::removedDepths` in `src/movie.h`, filled at the tag-5/28 branches in `src/movie_tags.cpp`), and `refreshBoundTimeline`'s three unplace sites (the cache sweep over `activeChildren`, the `activePlacementDepths` fast path, the visitPlacements miss) cascade through `unplaceTimelineSubtree` ONLY when the parent's CURRENT frame authored a remove at the placement's depth (`timelineDepthRemovedOnFrame`; the instance key's last segment `depth:id:nameLen:name` supplies the depth).
  The gate is the discriminator the site traces forced: cf10's seeked `m` and cf15's removed `c` both unplace at the same site, but cf10's absence is a transient (a stale refresh frame / a seeked re-placement) whose descendants are about to be re-placed — cascading there reset `c`'s playhead and regressed the cf10 pin, so a merely-absent placement keeps the node-only unplace. cf15 pins the cascade: root places `b`, `b` frame 1 places `c` at depth 5 which places `d` inside, a root DoAction seeks `b` to its own frame-2 RemoveObject2 — `b` stays placed, `c` and `d` both lose their placed flag, `d` only through the subtree walk.
- Script transform overrides are scoped to one placement lifetime. `refreshBoundTimeline` clears the previous lifetime's `__timelineChanged_*` and `__timelineObserved_*` state when a detached child is bound again, then applies the new authored matrix. A still-placed rebind keeps its script-mutated matrix, matching the reference's single authoritative matrix for that live object. `avm1-fresh-placement-resets-transform-demo.swf` pins a clip moved to `(320,-700)`, removed, then re-placed at `(160,240)`; before the fix NSR retained the offstage position while Ruffle used the fresh placement.
- Morph contour pairing and rendering (2026-12-05 baseline): DefineMorphShape EndEdges have no style bits, so unstyled contours keep the StartEdges fill0 orientation. Matching start/end quadratic structures interpolate control points directly; `src/movie_draw.cpp` rebuilds the curve and lets the rasterizer tessellate after placement. For zero-width morph lines, the renderer applies the reference's one-shape-pixel hairline floor; transparent line colors use the interpolated fill color in the fill draw. `morph-color-transform-swf3-demo.swf` pins SnakeMania's verbatim id=28 payload at 1x and 8x, including tinted interior and hairline pixels. Residual differences are limited to Qt edge/tie behavior and a few scorebar scanlines (the pause-frame diff fell from 4980 to 4969); these are not the earlier winding cancellation, chord approximation, or missing-hairline defects. See `SWF_TAG_AUDIT.md` for decode details.
  Pearl's transient brow/right-eye morph (2026-12-23): equal-count edge records now pair by authored segment order even when a segment changes between line and curve; the straight side uses its midpoint as a quadratic control, as in the Ruffle reference. For StartEdges that select both fill and stroke, an unstyled EndEdges stream is captured in separate fill and stroke contours so a transparent line does not become a second translucent fill. The existing styled-EndEdges line-to-fill fallback remains. `morph-edge-kind-pair-demo.swf` pins record pairing and stroke preservation. In Pearl's blink frames 28/29, the >8-channel-delta count in the face crop fell 2,046→737 and 2,901→653; in the right-eye crop it fell 729→442 and 955→360. See `debug-tmp/pearl/frame10-eyes/morph-window/duel-after-record-stroke-pair.probe.txt`.
  RabbitKiller's chicken outline morph (2026-12-23): when StartEdges and EndEdges have different contour counts, their edges are paired by global ShapeRecord order, not reconstructed contour ordinal. A FillStyle0 MoveTo boundary is deferred across the reversed edge traversal; End-only MoveTo pen offsets are applied to a later Start-only move without shifting the current edge. `morph-record-count-mismatch-swf3-demo.swf` and `morph-fill0-outline-move-demo.swf` pin the record pairing, moved fill, and outline. The focused framecmp against Ruffle fell from 3,369 to 1,108 changed pixels at 650×550; the actual RabbitKiller gameplay capture shows the chicken outline. See `debug-tmp/duel-audit/rabbitkiller/current-investigation/duel-chicken-outline-after-fix-keep.probe.txt`.
  Whites of Their Eyes' loading title (2026-12-23): interpolated contours that share a MorphShape fill style now render as one even-odd compound path, so the counters in O, A, and D remain open; G has no enclosed counter. `morph-compound-fill-counters-demo.swf` pins the behavior with three rings at ratio 32768. On the reported SWF (SHA-256 `7a57545d7bf8ea2421d3f93834f6c5b4e87d0bda9d8db04cb7ecb0bb3ddcebd2`), the initial frame's changed-pixel count versus Ruffle fell from 7,326 (0.5%) to 2,898 (0.2%) at 1440×1080. Remaining differences are outside this counter-fill defect. See `docs/SWF_TAG_AUDIT.md` for the tag-level rule.

## Open audit work

- Expand generated positive/negative fixtures whenever an opcode or unsupported-tag recovery changes. Assert both the decoded endpoint and observable stack/runtime effect.
- Maintain separate lists for standard AVM2, producer-specific aliases, and later/experimental dialect extensions.
- Validate every operand contract against the ABC version and concrete SWF that uses it. Keep direct byte fixtures for variable-length boundaries, signed negative branches, truncation, and malformed tables.
- AVM1 payload descriptions should continue to be filled out from SWF v19 as individual actions become supported; the action-record envelope is not a substitute for each action's payload schema.
- The AVM1 action chapter of `docs/swf-spec-19.txt` carries no version-availability sentence at all — `debug-tmp/opcode-audit/spec_actions.py` now reports all 99 assigned action codes with `min -  max -` (ActionThrow's `min 1` comes from an unrelated sentence inside its section) — so action introduction versions cannot be diffed from this dump; the version sentences belong to the tag chapter, where they precede the `Field | Type | Comment` + `Header | RECORDHEADER | Tag type = N` block. Tag-level windows are the usable canon: the import pair is landed for the SWF-8 retirement of tag 57 and the debugger pair (58/64) needs no change because `Movie::parseTags` has no handler for either, so both are already ignored.
- The SWF 1-3 action model does carry one usable statement and it closes as MATCH: `docs/swf-spec-19.txt:1743` says the "SWF 3 action model consists of eleven instructions for Flash Player" and `:1744-1756` names them (Play, Stop, NextFrame, PreviousFrame, GotoFrame, GotoLabel, WaitForFrame, GetURL, StopSounds, ToggleQuality, SetTarget), restated at `:1768` as "The actions in this section are available in SWF 3." Against the `schemas/avm1/swfN.json` profiles, `swf1.json` carries 0x04 NextFrame (`:1809`), 0x05 PreviousFrame (`:1813`), 0x06 Play (`:1817`), 0x07 Stop (`:1823`), 0x08 ToggleQuality (`:1827`), 0x81 GotoFrame (`:1795` "Length is always 2", Frame UI16 at `:1796`) and 0x83 GetURL (`:1803`, UrlString then TargetString at `:1804-1805`); `swf2.json` inherits `swf1.json` with no additions; `swf3.json` adds 0x09 StopSounds (`:1831`), 0x8A WaitForFrame (`:1836` "Length is always 3", Frame UI16 then SkipCount UI8 at `:1837-1838`), 0x8B SetTarget (`:1853`, TargetName STRING) and 0x8C
  GotoLabel (`:1859`, Label STRING), plus the 0 terminator that `:1849` calls "End of actions. (Action code = 0)". That union is exactly Adobe's eleven and every payload field order matches the dump action for action, so the SWF 3 profile is canon-backed. Two things stay open around it: the dump says nothing about SWF 1 or SWF 2 availability, so keeping those four actions out of `swf1.json`/`swf2.json` is a runner narrowing rather than canon (the reference decodes them at any version); and the two "Length is always N" constraints — GotoFrame at `:1795`, WaitForFrame at `:1836` — are not validated here, because the dump states no player behavior for an ACTIONRECORD whose declared length (the UI16 after a code >= 0x80, `:1787-1789`) disagrees with its canon length. A lockstep duel (`debug-tmp/leo56/probe_runner.py --runner both --keep-going`, 2026-11-22) now puts both engines in one driver that sends the same inputs, requests the same ticks and answers the first difference it finds per
step; over the load-to-first-click window its opcode streams differ by exactly one record, our logged `WaitForFrame` at packet offset 0, which the reference resolves while building its tag list, so that difference is diagnostic only. The duel's shared normalized scalars carry the difference that is not diagnostic: at load plus 470 ticks without a click `avm1.clip._root.a.currentFrame` reads 1 here against 130 in the reference, and after the second authored click our playhead runs `SetTarget`/`GotoFrame`/`Stop`/`NextFrame` (11, 22 and 9 traced actions across three steps) while the reference traces none, our nested `display` 2→16, `es` 2, `grr` 2 and `zahn` 5 against its 1, 1, 1 and 3. What a stopped root timeline permits its child timelines to do is therefore the open timeline question, and it needs a generated fixture before code changes, together with the `Stop` owner-pause check in `src/avm_session_playhead.cpp` and the absent-`clipDepth` inherit-or-cancel item. That rung is now landed:
`avm1-reentry-order-after-seek-demo.swf` (SWF 6) authors a root `Stop` (ActionStop 0x07 at root frame 2 — the spec's ActionStop code is 0x07, `docs/swf-spec-19.txt:1823`, while 0x06 is ActionPlay at `:1817`) over a container whose frame 5 re-enters a placed clip's frame 1 with a `GotoFrame 0` whose tail seeks that clip's child; the reference freezes only the root playhead and runs the re-entered frame's entry AFTER the seeking DoAction's tail (same tick), so `runtime_tests.cpp` asserts the re-entry tick reads the child at the entry's seek (3), not the tail's (5), and the entry-defer check above pins the placing-tick entry. The session fix mirrors both halves: an ancestor-authored seek queues the destination frame's entry into `avm1DeferredClipFrameEntries` and drains it at the end of the seeking action-record sequence (the `ActionExecutionGuard` finish, 16-level cap like the root-script drain), and the advance loop no longer breaks on a Game pause — a root Stop re-enters the loop's
     stopped-root path so
placed clips keep advancing for the rest of the elapsed time instead of the remaining ticks being dropped. The seeked-placement entry variant (leo56 step-1 opcode 34, landed 2026-11-26, cf13 `avm1-seek-fresh-placement-entry-lose-demo.swf` + `runtime_tests.cpp`) extends that drain to placements BORN inside a seek: when a seek refresh re-walks a seeked subtree while an action sequence runs, a placement visited strictly INSIDE that subtree (the walk's `withinSubtree` flag, set once it reaches the seek target root, under `onlySubtree` seek refreshes) whose frame-1 entry is UN-entered in the CURRENT sequence queues its frame-1 entry into the same `avm1DeferredClipFrameEntries` drain. The sequence scope is `avm1ActionSequenceId` (bumped at `executeActionRecords` depth 0) against the per-instance `__timelineEntryMarkerSequence` the refresh's script gate and the goto handler stamp, deduped by `__timelinePendingEntrySequence`; the source gate `avm1TimelineScriptSource` (true around the
     refresh's frame-script loop and the drain's entry execution, false for button/clip-event dispatch) keeps the room-manager nav's button seeks from queueing. The reference re-runs the fresh placement's frame-1 entry at the sequence end AFTER the DoAction's own child seek moved the playhead (cf13: `c` sits stopped at 2, not playing on to 3; `bl.t`'s Stop is leo56's 52nd step-1 opcode), while d64's ancestor re-placements on the walk path, d66's target-root re-queue and d66's already-entered-in-this-sequence re-queue stay out. The next-frame seek variant (cf23 `avm1-seek-fresh-placement-next-frame-entry-lose-demo.swf`, pinned 2026-11-27 as a canon pin — both engines agree) splits the child seek out of the seeking sequence: the fresh re-placement's entry still drains at the SEEKING sequence's end (the instance sits stopped at 1 after that tick), and the NEXT frame's `SetTarget m/c` + `GotoFrame` moves the stopped instance to the seek frame still stopped (no Play) — the entry does not
     wait for a later seek; only a seek inside the SAME sequence orders behind it (cf13's post-seek drain). The stage's own bounds pair follows the same reference rule: a movie clip's `width`/`height` answer `node.bounds(BoundsMode::Script)` — the union of the CURRENT display list's children bounds through their placement matrices, in integer Twips (leo56's `_root` answers 789.1 px = 15782 twips of content against its 400 px header RECT; an all-empty display answers 0) — so `refreshBoundTimeline` recomputes the pair at every refresh rather than storing the RECT once at the root init. The placement-matrix composition ORDER landed with the x/y drift rung (2026-11-26, cf14 `avm1-placement-matrix-order-demo.swf` + `runtime_tests.cpp`): a placement's MATRIX maps the child's local space into the PARENT's space, so the world chain composes local-then-parent — `p * placement.matrix * parentWorld` in the row-vector convention Qt's `QTransform` stores (translation in m31/m32, `map()` applies the
     linear part before adding tx). The reversed product scales the PARENT's translation by the child's matrix coefficients: leo56's depth-13 child answered 2937.3157 twips against the reference's exact 2939 = 13 + 2926, because 13 * 0.8704376220703125 + 2926 is exactly what `parentWorld * placement.matrix` yields. cf14 pins the order: the container sits at tx 13px (260 twips), its frame-2 Move+matrix re-matrices the named child `q` with a=d=57044/65536 and tx 2926 twips, and `q.x` must read (260 + 2926) / 20 = 159.3 px, not 157.6157890869140625. The same swap applies at the bind pass, the dynamicClone (`attachMovie`) re-composition, the display-list collect fallback, and the render-override inverse (`world * inverseParent` converts a world override back to local). A bare Stop (0x07) in a CLIP's own frame action freezes the CLIP at that frame — the reference's leo56 step-1 stream shows `Stop base=_level0.instance3 target_frame=Some(111)` and 234 never advanced past 111 — while the root
     keeps advancing and looping; a trailing Play (0x06) in the same stream resumes the clip (tested on both engines), and the root's own Stop still freezes the root (the Game pause). Pinned by cf18 `avm1-stop-ends-frame-action-demo.swf` (SWFv3, k frozen at its frame-3 Stop across the root's loop).
     The fresh-instantiation subtree numbering canon (cf19 `avm1-fresh-instantiation-subtree-numbering-demo.swf`, pinned 2026-11-27 as a canon pin — both engines already agree): a clip instantiated MID-movie numbers its FRAME-1 children AT the instantiation, in depth-first add order — the reference's `post_instantiation` adds a clip's frame-1 children DURING its instantiation, so the frame-1 sprite takes the next `instanceN` and joins the list BEFORE a late sprite placed deeper in the container's timeline. leo56's depth-71 numbering shift reads off this rule: the reference numbered the container's frame-1 button 61 `instance4` at the instantiation, while a walk landing on the parent's tick numbered the frame-142 button 195 first and pushed 61 to `instance16`.
     The clip bounds pair follows the same integer-Twips discipline as the stage pair: `node.bounds(BoundsMode::Script)` maps each child corner through its placement matrix in INTEGER Twips BEFORE uniting, so a 40 px box placed with a=d=57044/65536 answers 34.8 px (696 twips), not the float accumulation's 34.81689453125 (cf20 `avm1-bounds-union-twip-quantization-demo.swf`, pinned 2026-11-27; leo56's `a.width` 57.92687606811524 against the reference's 57.95 closes on this grid, while the `_root.height` 789.05-vs-789.1 pair is one twip at the stage union and stays open).
     A sprite is a container, not a static picture: the reference's `bounds_with_transform` starts from an empty MovieClip self box and unions the CURRENT display list, while `bounds()` uses an identity chain and the `_width`/`_height` getters use `local_bounds()` with the node's own matrix. NSR therefore keeps two live folds — the debug pair from an identity-chain walk and the script pair from the node's own matrix — and no longer folds the sprite's authored frames into either. cf27 `avm1-live-child-bounds-demo.swf` (SWFv3) pins the separator: a stopped container at frame 1 whose child advances to frame 2 answers 40/40 px, not the stale half-scale 20/20; verified on the reference before the NSR change.
     Bounds measurements stay in private AVM object fields. Writing them into ordinary `width`/`height` entries can overwrite same-named timeline variables during refresh; `avm1-connect434-sibling-variable-refresh-demo.swf` pins that regression after Adobe Player 32 and Ruffle both read `brain2:height` as 4 across a refresh.
      The same live fold must be observable in the worker's immediate-input state: the reference answers button bounds from the CURRENT visual state when the debugger asks, so NSR's `advance(0.)` input path rebinds the timeline without running frame scripts or advancing children. cf37 `avm1-button-live-child-bounds-demo.swf` (SWFv3) folds a scaled Over|Down record while excluding the separate Hit record: idle 0 px, hover 80 px, leave 0 px; `debug-tmp/fixture-sweep/duel-cf37i.probe.txt` is MATCH at every step after the fix.
     The debug position pair follows the same grid: the reference's display-object transform stores positions in INTEGER Twips, so a placement chain's `x`/`y` answer the per-level twip grid — three nested placements each scaled by 57044/65536 at tx 260 twips answer 13 / 24.3 / 34.15 px (683 twips deepest), not the float chain's 34.164647216796875 — and NSR snaps the debug-surface emission to that grid (leo56's `bl.x` 316.84999999999997 against 316.85, `@13.x` 146.95000000000002 against 146.95 close here; cf21 `avm1-debug-position-twip-grid-demo.swf`, pinned 2026-11-27).
     The debug scale triple decomposes the node's OWN matrix, not the composed global one: the reference worker answers each level's placement scale (a chain of 57044/65536, 32768/65536 and 45876/65536 placements answers 0.87042236328125 / 0.5 / 0.70001220703125, not the accumulated 0.8704 / 0.4352 / 0.3046), while `x`/`y` stay the global matrix's translation (leo56's `a#45.@1` scale 1.0 against the accumulated 1.16595458984375 = 76417/65536 closes here; cf22 `avm1-debug-placement-local-scale-demo.swf`, pinned 2026-11-27).
     The logs now place the
  cause better: the reference's container packet closes with `SetTarget { target: "a" }` based at `_level0.instance3` and then `GotoFrame { frame: 129 }` reporting `target=Some("_level0.instance3.a") target_frame=Some(1)`, a seek into the placed child that the native runtime names (`SetTarget a resolved=_root.a character=189`) yet does not apply. An earlier reading took our `SetTarget "../"` trace's `resolved=undefined character=0` as evidence of a lost parent hop, but that is superseded: `avmString(std::monostate)` is the literal `"undefined"`, so that trace is consistent with selecting the root object.
  The generated `avm1-relative-parent-target-demo.swf` and `avm1-nested-button-parent-play-demo.swf` now pin the parent path and the resumed root playhead independently of that ambiguous log text. The stopped parent is ruled out: the reference's `enter_frame` recursion (`../RuffleTrace/core/src/display_object/movie_clip.rs:2533-2563`) recurses into every child before it gates only its own `run_frame_internal` with `playing()`, so children advancing under a stopped parent is reference behavior too.
  The next proof is a generated fixture for that `SetTarget` + `GotoFrame` child seek — the traced
  actions plus the child's `currentFrame` scalar, including whether the seek survives the placing frame — not a leo56-specific patch, and the duel now carries its own home for other titles at `debug-tmp/duel-audit/<title>/` through the driver's `--game` and `--dir` flags. The seek mechanism itself is now pinned as passing rather than assumed: `avm1-set-target-child-goto-frame-demo.swf` (SWF 6, a named 4-frame child placed in frame 1, whose root `DoAction` runs `SetTarget "seek"`, then `GotoFrame` of the zero-based frame 2, then `Play`, then `SetTarget "/"`) asserts through `runtime_tests.cpp` that the child reads `currentFrame` 3 while the root stays at its authored 1, so what remains open on the leo56 side is the identity of an unnamed container — its `instanceN` handle and the `../` parent hop inside it — not the `SetTarget` + `GotoFrame` seek itself. Authored order inside the frame is now pinned as not mattering: `avm1-set-target-place-order-demo.swf` writes the very same action
  list before the named placement it seeks, and the assertion still reads child `currentFrame` 3 against root 1, matching `docs/swf-spec-19.txt:1757-1759` ("The list is executed on a ShowFrame tag") and the DoAction sentence at `:1770-1772` ("performed when the ShowFrame tag is encountered, regardless of where in the frame the DoAction tag appears"), which is leo56's own frame-1 order.
- Malformed-input recovery follows the reference's decode_tags canon (`../RuffleTrace/core/src/tag_utils.rs:74-90`): a tag whose content fails to parse is logged and SKIPPED, decoding continues with the next tag; only a tag whose declared length exceeds the remaining slice stops the walk, and the tags decoded so far still form the movie. No End tag is required anywhere — a body ending at a tag boundary or at input exhaustion loads with what it has. The container header's declared file length is advisory for FWS (a short file keeps the bytes present; an oversized declaration allocates nothing), while the 256 MiB bound applies to zlib/LZMA expansion; a truncated zlib stream keeps its partial inflate output (the reference inflates lazily) but a truncated LZMA stream stays a hard failure, matching the reference's `InvalidSwf` rejection. Sprite nesting keeps its 64-level bound, but exceeding it drops the over-deep sprite with a warning instead of failing the load. Pinned by the
  negative-fixture corpus in `tests/runtime_tests.cpp` (28 of 32 malformed fixtures now load; `oversize.swf` and `truncated-zws.swf` reject on both engines) and by `tests/format_tests.cpp`'s prefix rule: an FWS prefix is rejected exactly when it is shorter than the decoded stage header.
- Import-tag window ends stay open: tag 57 below SWF 5 and tag 71 below SWF 8 still parse in `src/movie_tags.cpp`, and no fixture pins them because the dump states no player behavior for a tag its version table excludes.
- The SWF 6 and later dispatch masks in `src/avm_session_playhead.cpp` now use those bits: press dispatches `0x0010u | 0x0400u` (ClipEventMouseDown plus ClipEventPress, so titles authored before SWF 6 keep their on(press) handlers) and the hover pair dispatches ClipEventRollOut 0x4000 / ClipEventRollOver 0x2000, proven by `clip-event-swf6-flag-bits-demo.swf` (SWF 6, records at 0x0400/0x0800/0x2000, `runtime_tests.cpp` asserts the press runs the Press record and not the RollOver record, the release runs ClipEventRelease, and a move that stays inside the clip runs no hover handler). The load trio in `src/avm_session.cpp` now uses the same table's names too — ClipEventLoad 0x01, ClipEventInitialize 0x200 and ClipEventConstruct 0x40000, proven by `clip-event-swf6-init-on-load-demo.swf` (SWF 6, AllEventFlags 0x4200, records at 0x0200 and 0x4000) showing initialize firing exactly once at load and rollout not at all — and four clip-event legs remain open: the hover dispatch still only runs when a
Button2 target changes, so a clip entered with no button under it gets no ClipEventRollOver/ClipEventRollOut at all; ClipEventRelease 0x800 and ClipEventReleaseOutside 0x1000 answer their own leg: the press edge records both the ClipAction sets that answered it (`AvmSession::pressedClipActionTargets`, kept in the hit test's inside-out order) and the instance key the pointer actually rested on (`AvmSession::pressedClipActionKey`), and a release replays the press-recorded sets with mask 0x0800 when that key is still the hover and 0x1000 when it is not, mirroring the reference keeping the object it recorded at press (`../RuffleTrace/core/src/player.rs:1764` `mouse_data.pressed(button)`) against the hover at `:1785` `released_inside`. The release's hit test reuses the BOUND placement matrices (`Movie::clipActionsAtPoint` takes the render pass's `frameOverrides` and answers the hovered instance key) so a `startDrag` that chased the pointer is still hit-tested under it; without that an
  unconstrained inside release answers no target, never runs its EndDrag and leaves the instance chasing the pointer after the button came up.`avm1-drag-press-release-outside-swf6-demo.swf` proves the split because a constrained `startDrag` clamps before the pointer can leave the box; initialize/construct still cover only the root's own placements at load, while the reference queues them for every placement it constructs, so a clip instance created later (loaded level, dynamic attach) gets neither; and the header DoAction runs after the load trio instead of before it, so that DoAction zeroes a counter the initialize handler has already bumped.
- `GotoFrame`/`GotoFrame2` destination scripts from one action sequence share a single FIFO: root frame actions, ancestor-seeked child entries, and self-gotos authored by AVM1 records all queue as `DeferredFrameScript` and drain in goto call order when the outermost `executeActionRecords` returns. Previously root entries and child entries drained in two separate families, and a script-authored self-goto ran inline; both inverted leo56's exit-click order (the room's frame-112 Leo animation before `bl`'s frame-1 stops). `avm1-button-child-root-entry-order-demo.swf` pins child-then-root order (`_root.x=2, y=0`), and `avm1-button-self-goto-entry-defer-demo.swf` pins a sprite-contained button seeking its own timeline: the button action's `y=1` write is overwritten by the destination frame's `y=2`, matching the reference's `GotoFrame, Play, Stop` stream (duel `selfgoto`). Playhead-driven self-gotos still enter inline. Full-route d162 step 105 opcode streams align; steps 108/135/137/193 are
  the next divergences.
- A loaded-level root goto queues its destination frame action on the host's `DeferredFrameScript` queue and runs it after that host player pass drains its queued clip entries. Ruffle rebuilds the destination display list during `run_goto`, while its frame `DoAction` joins the player's action queue; draining the level entry during `refreshBoundTimeline` ran `_level3`'s destination `WaitForFrame` ahead of `_root.schild`. `host-level-goto-action-reentry-demo.swf` pins the destination action (`_level3.x=77`) on both engines.
- For a host-root `NextFrame` whose destination binding places a nested child, the nested placement refresh can drain the queued root destination action before the bind returns. Apply `NextFrame`'s initial stopped state before that bind, so a later destination `Play` takes effect and the resumed root enters its next frame; keep the post-bind state update for loaded-level roots and other paths whose destination entry drains later. `avm1-nextframe-nested-destination-play-demo.swf` pins the sequence and passes on both engines. Adobe SWF v19 says triggered actions join the action list and processing continues until it is empty (`docs/swf-spec-19.txt:1757-1760`); it defines `ActionNextFrame` as moving to the next frame (`:1806-1809`), `ActionPlay` as starting playback at the current frame (`:1814-1817`), and `ActionStop` as stopping at the current frame (`:1821-1823`). Those clauses support the later queued Play overriding the earlier NextFrame stop, though Adobe does not call out this nested-placement case. **Bin Laden Liquors follow-up (2026-12-18):** the first-click trace's `first_div=2` is a generated target-path alias: `_root.instance5`/`instance7` resolve to character 62 at depth 20 on NSR/Ruffle, and `_root.instance7`/`instance9` resolve to character 74 at depth 38. The second-click and frame-20 opcode windows match. A seeded frame-driven 360-frame gameplay trace also matches (`first_div=None`, 12,156 normalized records); both roots end at frame 28 with 361 entries. That probe's startup frame-sequence counts differ by one (483 vs 484), because its `frame` operation uses exact frame credit in NSR but Ruffle's accumulator-based stepping. The earlier `7 vs 1`/`27 vs 21` entry-count claim came from an unaligned route and is unsupported. An elapsed-time route using 83.333 ms batches also accepted different frame totals due to accumulator phase and Ruffle's five-frame catch-up cap, so it did not establish an AVM1 divergence. Keep the user-reported playability issue open for normal-game reproduction; current evidence does not show a gameplay action-order defect.
- A stopped host root still advances loaded levels and its playing child clips on the player's global execution list. Their frame entries must stay queued while NSR collects the full stopped-root pass: a nested refresh during a loaded-level visit otherwise drains Hase/Wanze before the host's `eier_snd` entry has joined the queue. `loaded-level-first-div-stopped-host-child-demo.swf` pins the Hase → `eier_snd` → Wanze order and passes on both engines. This collection hold is scoped to a stopped host root; the recurring loaded-level GotoFrame/Play pin preserves ordinary playing-root drain behavior. RabbitKiller's aligned impact-window `first_div` moved from 1,796 to no divergence. `loaded-level-rng-loop-demo.swf` continues to pin repeated child self-navigation at four RNG draws after 20 ticks.
- A clip GotoFrame issued by a host AVM1 action against a loaded-level child queues its destination action on the host's active action queue. If it stays only on the loaded AvmSession's queue, the child destination waits until that level's next advance. SWF v19 requires triggered actions to drain after a button state change and to include actions triggered by earlier actions (`docs/swf-spec-19.txt:1757-1760`); Ruffle's `Player::run_actions` drains its FIFO until empty (`../RuffleTrace/core/src/player.rs:2171`). NSR routes the destination to the host queue only while the host is executing an action block; level advances still defer entries to the player pass. `loaded-level-wanze-timer-clone-order-demo.swf` now passes at marker 77/Wanze frame 1, while the 77/30 positive control and late-Hase pin remain green. RabbitKiller's actual reload route still has `first_div=10` and needs a separate ordering explanation.

- Fresh AVM1 children placed by a loaded-level root enter during that root clip's player-list visit. Ruffle's `MovieClip::place_object` calls `child.run_frame_avm1` as part of the PlaceObject tag walk (`../RuffleTrace/core/src/display_object/movie_clip.rs:1642-1649`); therefore a freshly placed child inherits its parent's player-list position. When the loaded root also has a `DoAction` in that frame, compare the child's placement tag order with the root action's tag order. `fresh-level-child-order-demo.swf` pins the sequence: the later-loaded level places a child writing `_level3.x=30`, then the older level writes 10; both Ruffle and NSR must end at 10. Its focused duel passed after NSR added loaded-level fresh child entries to the shared pass and breaks equal-sequence ties by tag order. This is reference behavior; Adobe's SWF tag definitions establish the authored tag sequence but do not specify the cross-clip execution-list ordering.
- When multiple loaded levels enter their first player pass together, process the lower-numbered level before the higher-numbered level. `loaded-level-goto-play-sibling-frame-demo.swf` requests level 3 before level 2; Ruffle's queued first-pass actions still leave Wanze's `_level2.x=30` after Hase's nested entry and GotoFrame/Play. Processing level 3 first left NSR at 99. Ascending level order passes this pin plus the regular loaded-level, clone-order and regular-entry pins. This is a measured Ruffle ordering detail; Adobe documents DoAction timing but not cross-level queue order.
- `loaded-level-goto-play-recurring-frame-entry-demo.swf` carries that overlapping Hase/Wanze pattern across ten host ticks. Three Wanze frame actions write 30, 55 and 77 while Hase repeats its same-frame GotoFrame/Play action; both engines agree on `_level2.x` and `_level3.frameEntries` at each sampled boundary. This is a positive control for recurring frame-specific entries, not a reproduction of RabbitKiller's remaining play-click divergence.
- `CloneSprite` creates a fresh library instance, including its nested timeline subtree (Ruffle
  `globals/movie_clip.rs:958-1008` uses `instantiate_by_id` before copying the display matrix and
  color transform). A clone's nested child timelines must be independent of both the hidden source
  and previous clones that occupied the same depth. NSR binds a fresh descendant tree under a
  clone-lifetime-specific key and uses that same key as the renderer's descent path. Ruffle enters a
  clone's frame 1 immediately and enters each AVM1 child during the placing tag walk
  (`movie_clip.rs:1033`, `:1640-1648`), so NSR now synchronously binds the clone's current display
  list while leaving frame actions on the existing descendants-first queue. When a clone is made
  during a loaded-level player pass, those entries join the host player's FIFO so previously queued
  sibling entries run first. A cross-session target adds an ownership rule: the clone library and
  subtree come from the source object's parent movie (`movie_clip.rs:958`), even when CloneSprite
  executes in another loaded level. NSR resolves the source object's owning AvmSession by identity,
  binds and routes its first-frame entry through that owner, and retains the active session's player
  queue. Before this fix, `loaded-level-first-div-refresh-drain-demo.swf` left NSR's clone without
  its authored child and `_level2.x=55`, while Ruffle created the child and ended at 77; the focused
  fixture now passes on both engines. `loaded-clone-parent-goto-child-clock-demo.swf` caught the
  former one-frame delay in the loaded clone's nested playhead; the standalone repeated-goto fixture
  is its positive control. `loaded-clone-nested-entry-demo.swf`,
  `avm1-clone-nested-first-entry-swf4-demo.swf`, and `avm1-clone-nested-queue-swf4-demo.swf` pin
  entry order, and the clone recreation C++ pin guards against replaying an old descendant tree. The
  C++ suite currently passes 2,496 assertions. RabbitKiller's aligned impact window now has no
  opcode divergence after the stopped-root queue collection fix.
- The remaining seed-13 Hase_4 count difference follows the loaded level's cloner phase. At
  post-click-3, `_level2.currentFrame` is 1 in NSR and 5 in Ruffle. NSR has no `cloner` scalar on
  post-click-4, then resumes it at frame 1 on post-click-5; Ruffle advances the same cloner through
  frames 2-5 and wraps to frame 1 on post-click-8. Hase_4 first appears when the cloner next enters
  frame 1 in each engine: NSR re-enters on post-click-5, while Ruffle wraps on post-click-8. Its
  7-versus-4 `frameEntries` at post-click-11 comes from that three-tick onset difference; once
  present, it advances once per tick in both. `loaded-level-queued-clone-order-demo.swf` also
  exposed a debug-surface gate: a live clone created during a loaded level's first player pass was
  hidden by the rule that withholds authored child scalars until the level reaches frame 2. The
  filter now preserves runtime-created clone scalars under the level's `_root` alias; the fixture's
  counts agree on both engines. Keep `loaded-level-first-div-order-demo.swf` as the 77→30 ordering
  pin.
- Broadcast `ClipEventMouseMove` runs for on-stage MovieClips whenever the pointer moves (ActionScript 2.0 Language Reference, p. 87); Adobe does not specify sibling ordering. Ruffle propagates mouse events from the reverse render list (`../RuffleTrace/core/src/display_object/interactive.rs:233-251`), so higher-depth children run before lower-depth siblings. NSR's timeline-frame `QMap` had been visited low-to-high, putting RabbitKiller's `_level3.timer` (depth 264) before `wanze` (depth 266). `avm1-sibling-mousemove-order-demo.swf` pins the reference order, and NSR now walks the siblings high-to-low for the broadcast mouse-move event. The seed-13 aligned route's second-launch trace changed from `first_div=10` (`timer` before `wanze`) to a 270/270 normalized-opcode match. The aim-click split was a stale Button2 target: Start button 44's `on(rollOut, dragOut)` runs `gotoAndStop(1)`, but the click had removed that placement from the timeline. NSR now dispatches the old hover transition only while that button instance remains placed. `button2-removed-hover-navigation-demo.swf` passes on NSR and Ruffle; Adobe Player 32 also stays on the destination frame after the pointer leaves. With a zero-time hover flush, the RabbitKiller aim-move window, press, flight frame, and release all match (4,392 normalized records in the move window). The probe runner's `hover` step now uses a state query as a barrier because neither worker acknowledges `mousemove` directly.
- A forwarded input event reaches a loaded level during the same player input dispatch. `loaded-level-mousemove-demo.swf` exposed that NSR queued the event until the level's next timeline tick, while Ruffle delivered `ClipEventMouseMove` immediately. The loaded session now consumes forwarded input through `advance(0.)`, which dispatches handlers without advancing its playhead. The fixture passes on both engines; the input is forwarded from the top loaded level toward lower levels in descending level order.

- Hidden placed clips remain on the AVM1 execution list even when `_visible` is false. Ruffle's `Player::run_frame` visits that list independently of display visibility (`../RuffleTrace/core/src/avm1/runtime.rs:513-543`); visibility gates rendering and hit testing. `avm1-hidden-clip-frame-actions-demo.swf` pins a hidden sprite's frame actions across four advances. Before the fix NSR stayed on the first marker; afterward it advances 11, 22, 33, then 11 like Ruffle. The aligned RabbitKiller reload route has no second-launch opcode divergence; its aim-click route now matches after clearing the stale removed-button rollout.
- The aligned impact window now has no opcode divergence after the stopped-root queue collection fix. Set `NSR_TRACE_AVM1_OPCODES=1` when the worker starts so its trace includes opcodes from subsequently loaded level sessions; toggling opcode tracing only after startup omitted those actions and created a false second-launch split. With the startup gate, the aligned route matches at ready, flight, impact, reload, second launch, and aim-click.
- A worker `goto <label> play=1` applies Play BEFORE the destination frame's actions and queues that frame's `DoAction` until the next tick. Ruffle's `goto_frame_now` calls `play()`/`stop()` before `run_goto`, and `run_goto` queues the destination DoAction on the player action queue (`../RuffleTrace/core/src/display_object/movie_clip.rs:935`, `:1856`), where the next `run_frame` drains it before advancing the clip execution list. NSR previously assigned `paused = !play` after running the frame, so an authored `Stop` was overwritten and the root ran past the parked frame; running that `Stop` inline fixed the playhead but emitted the opcode one step early. `AvmSession::gotoLabel` now sets the requested play state, stores the destination frame in `avm1PendingLabelGotoFrames`, and `AvmSession::advance` drains those root entries at tick entry. The generated SWFv3 `avm1-goto-play-stop-demo.swf` shows both engines at frame 2 with `playing=1` immediately after the goto and both emitting `Stop` on
  the first tick; the MRS `Tableau1` probe no longer advances NSR to the life-loss frame 761 while Ruffle parks at 759.
- Regular player-frame entries follow the reference's global clip execution list (`../RuffleTrace/core/src/avm1/runtime.rs:501` `run_frame` captures the next clip before running the current one; `add_to_exec_list` prepends new instances). NSR collects the entries while binding the destination display list, then drains them once after bind in descending `__avm1ClipExecutionSequence`. A child that is newly placed, or whose playhead starts on this Player frame, is grouped with its placing/parent clip rather than keyed to an old placement birth; that distinction fixes leo56 step 83 (container `a` frame 61 before `a.zlinks` frame 1). `avm1-fresh-playhead-entry-order-demo.swf` pins the shape on the reference first (`_root.x=21`: the container's `2` before the fresh child's `1`; old-birth grouping gives `12`). Already-placed siblings keep prepend order (`avm1-existing-sibling-frame-script-order-demo.swf`, x=21). Every sibling `DoAction` tag on one frame remains on the same queue until all
  tags have run (`avm1-sibling-doaction-goto-order-demo.swf` and the root variant, x=398), and a goto past the last authored frame parks the playhead on that frame but suppresses its script (`avm1-child-goto-past-last-frame-demo.swf`, x=13/frame 2). The queue has no 32-entry semantic cap: `ActionQueue::DEFAULT_CAPACITY=32` is a `VecDeque` allocation hint, while `ScriptLimits.MaxRecursionDepth` defaults to 256 (`docs/swf-spec-19.txt:1526-1536`).
- Timeline execution retains whether a sprite stream actually reached its `End` tag; declared frame count alone does not decide looping. A clip with an explicit End can loop, while an unclosed clip advances through its complete loaded frames and then stops. A one-frame clip still consumes a `DoAction` following its final `ShowFrame` once when it reaches the terminal pass, and a sprite with no `ShowFrame` can still enter its frame-0 actions on placement. `looping_child_swf5` now matches the Ruffle 141-line trace, including action-only entries 1–4, trailing actions 11–18, and the distinction between looping 19–21 and unclosed 22–24. `tests/import_ruffle_fixtures.py` treats NSR's startup frame as the first Ruffle `num_frames` pass.
- When several fresh siblings enter together, their first-frame entries use persisted authored placement order; tag order is not available on standing placements after frame parsing. This matches Tetris' `c1..c7` opcode order after a delayed root goto; `avm1-root-delayed-sibling-entry-order-demo.swf` pins that delayed entry shape.
- Initial startup entry order also depends on root-frame tag order. Adobe Player 32 probes confirm child frame 1 runs before the root `DoAction` when `PlaceObject` precedes it, root actions run first when they precede every placement, and the mixed fixture traces `before`, `root`, `after`. NSR retains `frameTagOrder`; for a mixed root frame it queues first-frame child actions at their top-level placement position and drains them around the root `DoAction` tags. `avm1-startup-mixed-tag-order-demo.swf` passes on NSR and Ruffle; the imported Adobe-output pins `execution_order1`, `execution_order3`, `execution_order4`, and `goto_execution_order2` remain green.
- The same tag-order rule applies when a host root enters a frame during regular playback: the player pass collects nested child entries, then leaves entries placed after the first root `DoAction` queued until that root script runs. Nested clips inherit their top-level root placement's tag order. This is limited to host-only passes so loaded levels keep their shared player-list ordering. `avm1-nested-target-variable-navigation-order-demo.swf` pins a Button2 goto into a frame whose root writes `/brick/face:piece` before placing two `brick` clips; the lowest-depth face enters on frame 5 and the other stays on frame 1. Its `GetVariable` readback confirms the targeted write is visible after entry.
- AVM1 `Add2` converts a MovieClip operand to its absolute target path when concatenating with a string. The Adobe AS2 `String` reference documents the same MovieClip target-path conversion; NSR maps its internal root alias `_root` to the exposed `_level0` path while ordinary objects keep `[object Object]`. This fixes `trace(this + ": frame " + _currentframe)` in imported `execution_order4` without changing unrelated SWF4 coercion paths.
- Pointer input stays fractional from the worker boundary, but physical viewport pixels are converted to stage coordinates using the current viewport size before AVM2 pointer hit-testing/event dispatch. `Movie::viewportPointToStage` is shared by AVM1 button/clip hit-testing and editable-text targeting, including nested EditText instances, so the 2.25× worker capture and later resizes do not leak physical-pixel coordinates into game logic. The runtime tests pin a resized/letterboxed AVM2 pointer event and a click-to-focus on a nested EditText. A raw leo56 replay click at `(249.01171875, 223.8984375)` previously truncated to `(0,0)` in NSR (d147); after the fix, both engines hit the same authored button through frame 1210 (d150). `tests/worker_protocol.sh` and `tests/runtime_tests.cpp` pin the fractional path; probe screenshots remain diagnostic aids, not live evidence.
- A goto between two timeline positions whose active placements, removal history, and dynamic-text bindings are equivalent keeps the bound display list instead of recursively rebinding it. This is an implementation of the reference's delta-aggregating `run_goto`: the playhead still moves to the destination and its DoAction still runs/queues in the normal action order, but unchanged children keep their instances, playheads and frame entries. `timelineFramesBindEquivalent` compares authored placement state (and refuses clip actions), and `AvmSession::timelineGotoBindEquivalent` additionally refuses variable-bound text; `NSR_DISABLE_TIMELINE_BIND_SKIP=1` restores full rebinding for A/B diagnosis. The generated `avm1-equivalent-frame-goto-demo.swf` proves both paths preserve the reference's x=1232/y=1 answer with the parent parked at frame 2 and the unchanged child parked at frame 1; this generic rule removed I-Pong's repeated sprite-98 same-placement rebuilds without any title-specific
  branch.
- Frame-label lookup is one-based at the API boundary, matching AVM1 `_currentframe` and the reference's `FrameNumber`: `Movie::frameForLabel("Start game")` answers 149 for I-Pong and `Timeline::frameForLabel` returns the same one-based number. `frameIndexForLabel` is the explicit zero-based timeline index used by `gotoLabel`, root/level/child navigation and nested AVM1 frame scripts. `frame-label-demo.swf` was checked on the reference first (`intro`→1, `play`→2) before NSR's accessor was changed; `runtime_tests.cpp` pins both the one-based lookup and the unchanged zero-based navigation.
- Input route timing uses the monotonic simulation frame count, not the root playhead: `appendInputRecord` writes `AvmSession::simulationFrameSequence` and `drainReplayQueue` releases events at the same count. This is the reference desktop recorder's `player.frames_advanced_total` clock (`RUFFLE_TRACE_INPUT_LOG`), so a click recorded between authored frames cannot collapse onto a stopped or looping root playhead or shift by one when replayed on the other engine. `runtime_tests.cpp` pins both the recorded frame number and the replay drain boundary.
- A DefineButton2 `keyPress` runs its action without changing the button's pointer-controlled visual state. Ruffle's `ClipEvent::KeyPress` returns directly from `run_actions` (`../RuffleTrace/core/src/display_object/avm1_button.rs`), before the mouse-event state transition path. `avm1-button-keypress-pointer-visual-demo.swf` pins a Left-arrow action while the pointer is outside; its Up artwork remains selected.
- Button2 hover conditions also run when timeline playback puts a new hit target under a stationary pointer. `refreshButtonPointerActionTarget` compares the last button that received a condition action with the settled frame's hit target, then dispatches `IdleToOverUp` (`0x0001`) or `OverUpToIdle` (`0x0002`) once; during a held push-button drag it uses the corresponding `OverDownToOutDown`/`OutDownToOverDown` transition on the pressed button. The action target is tracked separately because intermediate timeline binds update the visual hit target before the frame's scripts and display list settle. `avm1-button2-late-hover-swf6-demo.swf` pins no rollover on an empty first frame, then one rollover when the Button2 arrives on frame 2. The first-populated-root-frame Button2 hit-test fallback remains AVM2-only; AVM1 button hit testing follows its current authored frame.
- DefineButton (tag 7) has a legacy unconditioned action block, but DefineButton2 (tag 34) has only its explicitly framed `BUTTONCONDACTION` records. An actionless Button2 therefore has no dispatchable action set; the final-record size of zero is meaningful only after a condition record has begun. Its button-record state byte is not an action stream: `0x0F` selects Up, Over, Down, and HitTest states, while AVM1 `Less` (opcode `0x0F`) is recognized only inside an action block. The parser now limits legacy action recovery and fallback to tag 7. Before the fix, recovered Button2 record bytes fabricated a release handler and `Less` underflowed the stack on a click. `button2-empty-action-click-demo.swf` pins an empty action-set map and two safe press/release cycles.
- DefineButton2 `keyPress` dispatch includes runtime `CloneSprite` branches at their requested depths, not just authored timeline placements. `Movie::buttonForKeyPress` merges each parent's runtime clones with static placements in ascending display-list depth and carries the clone instance path into the handler's parent target. `avm1-clone-nested-keypress-swf4-demo.swf` removes the authored source before sending Left, so only a button inside the surviving clone can increment the counter; it passes on Ruffle and NSR.
- A newly instantiated AVM1 MovieClip must have its parent-specific descendant display list bound before frame-1 entry. `AvmSession::refreshBoundTimeline` now recursively binds missing descendants from each fresh clip and assigns their instance names depth-first, matching Ruffle's post-instantiation walk. On the reported `alphabase56.swf` route, the startup subtree walk exceeded its depth budget before reaching the new `perso/marche` descendants (`corps/tire` and `degrad`); the unparked tire animation produced a shot before SPACE. `avm1-fresh-parent-rebinds-nested-subtree-demo.swf` re-places a parent over a nine-link chain: pre-fix NSR returned `mark=0`, while Ruffle returned `mark=1`; the fixed runner passes on both. `avm1-button2-nested-target-keypress-swf4-demo.swf` pins the nested SPACE target across frame updates.
  The exact no-SPACE route has no projectile on NSR, matching Ruffle. Its scoped Goto-cohort ordering fixes the earlier `first_div=34,910` split without globally promoting preassigned clip sequences; the full timeline-chain check then fixed the detached descendant at 76,313. A per-entry parent/child direction plus authored placement-path tie-break now preserves already-live child Gotos while placing destination-born children after their destination action. The final menu → demo-room → Up → Right → SPACE trace matches all 126,478 normalized actions (`first_div=None`); `avm1-goto-child-call-parent-gotolabel-order-demo.swf` and `avm1-live-gotolabel-parent-before-fresh-child-demo.swf` pin the two queue boundaries. Sound-event snapshots also match Ruffle at all sampled route steps.
  `avm1-goto-preassigned-child-player-pass-order-demo.swf` is the focused non-overpromotion control: a self-Goto to frame 2 first places a cached child, and both engines report `order=32` (parent action before child). SwfWalker reports a valid FWS v3, two declared/root frames, and a complete tag stream. The separate `avm1-goto-destination-stop-player-pass-order-demo.swf` remains green at `order=23` on both engines. Do not use a broad child-entry sort: the attempted global change moved the observed first divergence but reordered an unrelated `degrad` entry.
- A preassigned sequence is provisional for a fresh nested clip that joins during a timeline-authored Goto bind. In the `alphabase56.swf` room-09 hover, both engines emit 4,554 raw / 4,400 normalized actions. Before the fix, NSR's first divergence was row 16 (`neso`, clip sequence 494586, before `degrad`, 457346), while Ruffle ran `degrad` first.
  The nested Goto bind introduced `degrad` after its direct siblings, but NSR retained the earlier preassigned sequence for the later player pass. `refreshBoundTimeline` now takes a new sequence only for a freshly placed preassigned child during a host timeline-Goto bind. It neither promotes entries into the current player pass nor changes loaded-level queue behavior.
  The hover trace now matches with `first_div=None` (`duel-door-hover-goto-resequence.probe.txt`). `avm1-goto-preassigned-nested-sibling-order-demo.swf` reproduces the baseline order (`NSR=21`, Ruffle=12) and pins 12 after the fix; `runtime_tests.cpp` asserts the same result. A separate regular-pass sequence reassignment was measured neutral and reverted (see `TODO.txt`).
  The independent host regular-pass tie-break uses the parent's `frameScriptTagOrders` to order a direct child's frame-1 entry against its parent's `DoAction`; `avm1-nested-player-sibling-pass-order-demo.swf` pins `order=132`. Loaded-level regular-pass sorting retains its previous rule.
- A MovieClip used in the active state of a DefineButton2 record enters frame 1 when instantiated and remains a live AVM1 clip while that state is active. Ruffle's `Avm1Button::set_state` calls `run_frame_avm1` for each new MovieClip child, then the player advances it on later clip-list passes (`../RuffleTrace/core/src/display_object/avm1_button.rs`); NSR binds its nested authored placements before entry, advances the child's own playhead, and removes it when its state is no longer active. A child `Stop` parks that child's playhead without stopping the button or root. `avm1-button-state-child-frame-script-demo.swf` pins immediate nested frame-1 entry plus later child frame actions; `avm1-button-state-child-stop-demo.swf` pins the parked child. `issue_9885` and `button_v5` retain the original transform/context checks, and `avm1-edittext-button-state-cycle-demo.swf` pins RollOut→Up→DragOver→Down re-entry with a fresh state-child handle.
- A key press is an EDGE, not a held state, and the handler budget per press/release belongs to the INPUT FRONTEND, not the engine. `ButtonKeyCode::from_input_event` (`../RuffleTrace/core/src/events.rs:822`) answers a code for `TextInput` and for `KeyDown` but never for `KeyUp`, and the reference DESKTOP frontend (`../RuffleTrace/desktop/src/app.rs:283-297`) emits `TextInput` only for `ElementState::Pressed` (a release answers `KeyUp` alone), so a `keyPress` button handler — SnakeMania's `pause = !pause` toggle — runs exactly once per press and holding the key re-fires only through the host's autorepeat (hence the reference's blinking pause). The reference PROBE WORKER (`../RuffleTrace/core/examples/avm1_debug_worker.rs:582-591`) additionally pairs a `TextInput` with the release of a printable token — a protocol choice the worker front makes, so NSR marks it per event with `InputEvent::hasTextInput` (`src/avm_session.h`) and the gate reads `event.pressed || (flash.codepoint != 0 &&
  event.hasTextInput)`: the worker defaults the carrier to true (probe protocol) and accepts `textinput: false` for GUI-shaped releases, while the Qt front (`src/main.cpp`) sends key identity with `hasTextInput=false` and sends printable text separately as a `text:` event on key press. The session runs editable-key defaults after AVM1/AVM2 key handlers, so Enter cannot clear a field before the game reads it. Games that need held-key state read the separate pressed-key table (`InputState::press/release`, `Key.isDown`), which stays independent of this budget. `avm1-keypress-toggle-gui-release-swf4-demo.swf` (SWF 4, one `button2_tag` with the single CondKeyPress condition `0x4000` — the exact word SnakeMania's pause button carries — bumping a `_root.toggleCount` through the proven `clip_bump` idiom) pins both shapes: two probe press+release cycles answer 4 (twice per cycle, the worker protocol) and two GUI-shaped cycles add only 2 (once per cycle); on the pre-fix gate that fired on every release the GUI assert read 8, which is what made SnakeMania's pause stay engaged only while SPACE was held. The SPACE token carries its typed character (`src/input.cpp` `KeyCodes.typedCode`,
  because `../RuffleTrace/core/src/input.rs:481` answers `LogicalKey::Character(' ')` with `KeyCode::SPACE`) so probe releases of `key:SPACE` keep re-firing per the worker protocol. The `sp5` SnakeMania duel confirms both engines answer the same pause STATE after the press+release (paused-screen residual 3.8% ≈ the 4.0% body residual, i.e. only the morph/scanline noise rungs), and the NSR-only freeze probe (`paused-hold30`/`gui-hold30` stay frozen, `second-hold30` moves) shows the game's own toggle owning the pause. The numpad aliases land in the same shared token table as every other named key (`src/input.cpp` `namedKeys`): `num1`..`num9` answer the navigation keys they draw (End/Down/PageDown/Left/-/Right/Home/Up/PageUp) because `map_to_key_code_logical` (`../RuffleTrace/core/src/input.rs:468`) maps `Named(End/Home/PageUp/PageDown/Arrow*)` to those codes regardless of `KeyLocation`, `num5` has no code, and a single digit still decodes earlier as the typed character, so `key:1` traps
  ASCII 49 rather than num1. `avm1-key-numpad-demo.swf` (SWF 5, one End condition `4<<9` and one typed-1 condition `49<<9`, each handler reading the other space's `Key.isDown` through an `Add2 0` so the answer is a number on both engines' scalar walks) answers the reference at every step: `endPressCount=1` and `endDownNum=1` for `key:num1`, unchanged on its release, `onePressCount` 1 then 2 across typed-`1` press/release with `oneDownNum` 1 then 0, `endSeenNum=0` while a typed 1 is held, and `key:num5` firing neither counter. The fixture is pinned at SWF 5 explicitly because `minVersionFor` only walks DoAction/DoInitAction payloads, not DefineButton2 handler bytes.
- Resuming an authored AVM1 `Stop` on the host stage keeps the root on its parked frame through the zero-time refresh that dispatches `Play`, then advances it on the next player frame. Adobe SWF v19 says ActionPlay starts playing at the current frame (`docs/swf-spec-19.txt:1814-1817`); Ruffle's `action_play` only calls `clip.play()` and the next `run_frame_avm1` performs timeline advancement. NSR marks the root as explicitly clocked, retains its parked `tick` as the origin, and skips refreshes in the same `simulationFrameSequence` as the resume. Loaded-level roots keep their separate scheduler. This avoids applying elapsed stopped-root `avm1Clock` frames to the stage playhead without moving the shared `tick` and fast-forwarding placed clips.
  `avm1-stopped-root-play-resume-placement-demo.swf` pins both boundaries: the zero-time input keeps frame 1 and the following player frame places button 55 at depth 33. A Tetris duel confirms the same button occupies the New Game slot after Start. The earlier MRS parent-Play pin remains `avm1-nested-button-parent-play-demo.swf`; moving `tick` to `avm1Clock` had fast-forwarded MRS's frame scripts and left `Tableau` at 89 against Ruffle's 71, so the stage playhead itself stays parked.
- Ruffle-first SWFv3 fixture `avm1-nested-button-parent-play-demo.swf` pins a stopped root, a nested button's `Play`, and a frame-16 `SetTarget "../"` + `Play`; its runtime pin fails with the stale stamp and passes with the reset. The shared MRS `paper-click-probe.txt` duel now agrees on root 300/301/321/421/521/621/721/759, paper removal and `Tableau` 71; the no-click duel parks both engines at root 300/paper 8, so no auto-disappear behavior was inferred or special-cased.
- When input resumes a stopped stage root, the root keeps its elapsed player clock, but a child first placed by that resume still enters at its own frame 1. An input-only bind pass cannot spend the next player-frame sequence before the child's frame-1 actions run; otherwise a frame-1 `Stop` is skipped and the child appears on frame 2. `avm1-stopped-root-resume-child-entry-demo.swf` pins the Ruffle result. This adjustment is limited to the stage root; applying it to loaded-level roots changed Wanze's recurring frame-entry order.
- A fresh AVM1 clip instantiation must run its own frame-1 `DoAction` even when the player reuses the removed instance's `AvmObject`. On a loop rewind Ruffle instantiates a NEW child and runs its first frame (`../RuffleTrace/core/src/display_object/movie_clip.rs:1504`, `:1644`, `:1880`), so the frame-1 `Stop` fires again; NSR's placement bind used to carry `__lastAvm1FrameScript == "0"` over from the instance that left the display list, suppressing that Stop. MRS's `VarFumee1` (sprite 189) is removed at `Tableau` frame 1045 and re-placed by the loop at frame 1; NSR resumed it playing at frame 2, whose `SetTarget "../"; GoToLabel "Fumee1"; Play` hijacked the parent and produced the life-loss split. `AvmSession::refreshBoundTimeline` now removes the marker in the fresh-instantiation branch only; a frame entry queued in the same bind re-stamps the marker before it executes, so the Stop is still emitted once. The Ruffle-first SWFv3 pins are `avm1-parent-loop-child-frame1-entry-demo.swf` (a
  surviving child on loop — already agreed) and `avm1-parent-loop-remove-child-frame1-entry-demo.swf` (the load-bearing authored removal — NSR previously answered `c.playing=true` at frame 2 against the reference's stopped frame 1). `duel-plr-revert.probe.txt` is the negative control; `duel-plr-final.probe.txt` is MATCH at every step.
- AVM1 display-object scale and rotation properties come from a decomposition that retains an unexposed axis skew. Ruffle's `cache_scale_rotation` derives `scaleX=|x'|`, `scaleY=|y'|`, `rotation=atan2(b,a)` and `skew=atan2(-c,d)-atan2(b,a)`; `_rotation`, `_xscale` and `_yscale` setters rebuild the matrix with the Y axis at `rotation+skew` (`../RuffleTrace/core/src/display_object.rs:486-629`). A horizontal mirror (`a<0`, `d>0`) therefore reports `100,100,180` and stays mirrored when rescaled instead of becoming vertically flipped. NSR now stores that world-matrix skew as `__timelineSkew` beside the timeline observation stamps, and `displayMatrixFromProperties` reconstructs script-overridden local matrices from the same cached angles. The rule applies to render overrides, dynamic clones and the bounds chain; CloneSprite copies the cached skew. Ruffle-first `avm1-mirrored-parent-script-scale-demo.swf` (SWFv3) answers child `x=-25,y=25` on both engines after the fix and failed on NSR
  beforehand with `y=-25`; RabbitHunter's right-entry rabbits are upright with zero transform diffs across 340 shared gameplay keys.

- `PlaceFlagMove` + `PlaceFlagHasCharacter` in a `PlaceObject2` is `PlaceObjectAction::Replace`, and the reference applies that tag to the child that ALREADY stands at the depth, not to a fresh one. `swf/src/read.rs:1929-1938` classifies the action from the two bits and keeps `matrix`, `color_transform` and `ratio` as `Option` — `Some` only when the matching `PlaceFlag` bit is present — so the 5-byte SnakeMania payload `03 03 00 75 00` decodes to Replace(117) with every optional field `None`. `movie_clip.rs:4530-4536` then runs Replace ONLY under `if let Some(child) = self.child_by_depth(depth)`, i.e. a Replace at an empty depth instantiates nothing, calls `replace_with(id)` on that same `DisplayObject` and `apply_place_object` (`display_object.rs:2554-2573`) assigns matrix/color transform/ratio only when the tag carried them while never touching name, clip depth or clip actions (`display_object.rs:2598-2601` "Purposely omitted properties"). So the standing child keeps its own
  `Cell<Matrix>`/`Cell<ColorTransform>` and its authored Name across a character swap, and a `Replace` spends no fresh `instanceN` slot. NSR's authored decode started from a fresh `Placement{}` for any tag that carried a character id, so SnakeMania's pause overlay — `PlaceObject2 (chid: 117, dpt: 3) len=5 bytes 03 03 00 75 00` right after the `FrameLabel "pause"` of its per-player clips, whose depth 3 has held a matrix-bearing placement since the clip's first frame and was never `RemoveObject2`'d — drew the glyph at the clip origin instead of the score panel below the playfield. Verified on the reference FIRST: `avm1-placeobject2-replace-inherits-matrix-swf3-demo.swf` (frame 1 places the named `overlay` at depth 3 with `matrix(5000,2000)`, frame 2 re-places character id 2 at depth 3 with the game's verbatim flags-`0x03` payload and adds a second flags-`0x03` place at the never-occupied depth 9) answers `overlay#3.characterId = 2` at x=250 y=100 on the reference's frame-2 dump and emits
  nothing for depth 9, which the fixture's `no*` pins hold; those same pins failed 4 checks on the pre-fix NSR gate. The renamed `placeobject2-replace-keeps-name-demo.swf` pins the Name half, the reference answering `a#1.characterId = 2` at x=5 for a Replace that carries a matrix but no Name. `src/movie_tags.cpp` now tracks the frame's display list across frame boundaries (`standing`), inherits the standing child's matrix/color transform/ratio and name for `Replace`, drops the tag at an empty depth, and keeps the standing child's authored slot; `tests/runtime_tests.cpp` pins both fixtures. SnakeMania duel `sp11` then agrees: the paused-screen `framecmp` drops to changed=6711 (3.8%, the body residual), and the region framecmps (`debug-tmp/snakemania/regioncmp.py`, probe_runner's own `compare_frames` on crops) plus the red-glyph bboxes (`debug-tmp/snakemania/redbbox.py`) now land in the same place — reference red 90 px at (53..106, 301..307), NSR 88 px at the same box, against the
  pre-fix `sp6` red 55 px at (2..38, 57..63).
- Earlier probe notes attributed pixel-center vector coverage to a “headless
  Ruffle software renderer.” The local RuffleTrace `SwBackend` is custom
  diagnostic code, not a production backend, so that attribution is not a
  parity guarantee. NSR can force point coverage with
  `NSR_DISABLE_ANTIALIASING=1`, independently of script-visible StageQuality. In
  `avm1-define-text-glyph-ink-demo.swf`, an edge at 19.53125 px covers column
  19 and leaves column 20 black in this mode. Qt's antialiased path gives
  the edge fractional coverage during normal High-quality playback.
- High-or-better StageQuality keeps its 4/8/16 coverage samples even when the
  requested output is already at high physical resolution. The renderer falls
  back to direct Qt vector coverage only when the supersampled scratch surface
  would exceed 33,554,432 pixels. SWF text glyphs keep Qt text antialiasing
  disabled; the software resolver handles 8x8/16x16 Linear variants in linear
  sRGB. Desktop presentation separately uses filtered image scaling, so the
  display transform no longer magnifies each native stage pixel as a hard
  nearest-neighbor block. StageQuality has eight choices, and its coverage
  resolve still happens before that presentation transform.
  These choices model the controls but are not yet validated against Ruffle's
  production GPU backends. The View-menu Force toggle is persisted, but
  AVM2 Stage.scaleMode requests are not yet implemented.

## Loaded-level navigation: goto flags, pool continuation and fixture well-formedness

Behaviour pinned by the navigation gates (reference-only values live in `tests/emit_assertions.py`): the
`0x81` record is the long immediate form of `ActionGotoFrame` and carries NO play flag - `RuffleTrace core/s
rc/avm1/activation.rs:1480-1493` builds `StopOrPlay::Stop` for it, while `:1499 action_goto_frame_2` is the v4
+ gotoAndPlay/gotoAndStop variant - so a level navigation STOPS the level and only the following `Play` record
(`0x06`, `docs/swf-spec-19.txt:1813-1817`) resumes it; and `activation.rs:1496 Ok(FrameControl::Continue)` mea
ns the navigation must NOT end the current action-record sequence, which is why the gate keeps `_level3.pla
ying` 1 and `_root.frameEntries` 5 with its `Play`, `Stop`, second `SetTarget _root.schild` and `Play` still i
nside the same DoAction block. The block's bytes are verified by hexdump of the 213-byte fixture: getURL `83
 20 00`, `SetTarget _level3` `8b 08 00`, goto `81 02 00 00 00`, play `06 00`, stop `07 00`, `SetTarget _root.s
child` `8b 0d 00`, goto `81 02 00 02 00`, play `06 00`, then three `40 00` list terminators.

Rejected variants, each measured and reverted. (a) Requiring an authored `Game` Stop before the loaded-level p
ark branch (`src/avm_session_playhead.cpp:873`, `7a84859`) left the sweep unchanged at `55 fixtures x 2 engines, 7
failures` with the gate untouched, so that park is not what clears the level's flag; reverted. (b) Treating `0
x81` as gotoAndPlay and passing play=true to the two navigation calls in `case 0x81` moved the sweep to `55 fi
xtures x 2 engines, 10 failures`, with three new failures all `want False` on `playing`: `avm1-child-goto-fra
me-demo` `avm1.clip._root.instance1#1.playing`, `avm1-equivalent-frame-goto-demo` `avm1.clip._root.p.playing`,
`avm1-seek-fresh-placement-next-frame-entry-lose-demo` `avm1.clip._root.m.c.playing`. Those are genuinely the 
reference's answers, re-probed as `0.0` in `debug-tmp/pin-check/ruffle-*-state.c1.json` for fixtures that emit
`avm1_long_action(0x81, ...)` (`tests/make_fixtures.py:2039`, `:3688`, `:3693`, `:3697`); reverted. (c) Skippin
g a loaded level's credit or its display-list rebuild was measured earlier as a render regression on the three
loaded-level fixtures rather than a clock fix.

Fixture well-formedness rule these gates rest on: a DoAction is only comparable when the fixture's header fram
e count matches its tag stream, since NSR flags a mismatch (`[WARN] [movie] root frame count N decoded from th
e tag stream, header declares M`) and then walks a different record sequence than the file contains. `host-e
xtra-stop-after-nav-demo.swf` and `level-nav-continues.swf` declared 4 and 2 frames against tag streams of 3 a
nd 1 until `72b6f58` corrected both, and the reference's answers were identical before and after that correcti
on (`debug-tmp/extra-stop-audit/ruffle-e3-state.c4.json` and `ruffle-e4-state.c4.json` agree), so no pin depen
ded on a malformed read. No real title in the archive declares more frames than its tag stream supplies, so a
header mismatch is a fixture bug to fix in `tests/make_fixtures.py`, not an engine rule to copy.

## Action-record framing and the navigation-driven entry

Two rules the loaded-level gates now pin, both measured against the reference dump:

1. Short ACTIONRECORDs are ONE byte. `docs/swf-spec-19.txt` (ACTIONRECORD, around the `ActionGoto
   Frame` section) says the ActionCode's high bit selects the U16 length and "many actions have no
   data payload and only consist of a single byte value", and the DoAction table ends with `ActionE
   ndFlag | UI8 = 0`. So `Play` is one byte `0x06` and `Stop` is one byte `0x07` (`docs/avm1-actio
   n-catalog.json` `recordEnvelope`: short `when: opcode < 0x80`, `encodedSize: 1`, `payloadBytes:
    0`); writing them as `bytes([0x06, 0])` puts an end flag INSIDE the block and truncates it. Ra
   bbitkiller's own streams agree, read with `debug-tmp/PythonTools/SWFWalker/swf_tag_walker.py`:
   `code=0x06 flags=0x0` 15 times and `code=0x07 flags=0x0` 12 times, while goto/SetTarget/GetURL a
   re the long form (`0x81`, `0x8b`, `0x83`). The fixture builder now has `addPlay()` and `addStop(
   )` in `tests/swf_builder.py` and `tests/make_fixtures.py` says to prefer these helpers, so a pa
   rser was never asked to tolerate a malformed block (`src/movie_avm1_lower.cpp:240 if (!opcode) 
   break;` is doing its job). Measured effect: the gate fixture's host block went from three recor
   ds (`0x83`, `0x8b`, `0x81`, then `offset=52 opcode=0x0`) to the full nine in `debug-tmp/extra-n
   av-audit4/nsr-n4.worker.log` (`0x83`, `0x8b`, `0x81 target=_level3`, `0x6`, `0x7`, `0x8b`, `0x8
   1 target=_root.schild`, `0x6`, `0x0`).

2. A navigation-driven run records its entry even if the clip's `playing` flag is cleared. `Ruffl
   eTrace core/src/display_object/movie_clip.rs:1427 gotoAndPlay` and `:1413 gotoAndStop` call `ru
   n_goto(context, frame + 1, ...)`, which runs the destination frame through `next_frame_avm1`, an
   d the entry counter is inside the clip's own `next_frame_avm1`/`run_frame_avm1` where `movieCli
   p.rs:1384 if self.is_playing()` gates the automatic walk. So the goto records the entry itself. 
   In NSR this is `bool AvmSession::avm1ForcedFrameEntry` (`src/avm_session.h:378`), set only around the
   `Kind::Level` drain (`src/session_avm1_actions.cpp:52-63`) and read by the entry guard (`src/se
   ssion.cpp:4367`). Measured on `host-extra-stop-after-nav-demo.swf`: `avm1.clip._level3.frameEnt
   ries` moves 0 to 2 over four host commands (one per navigated pass) against the reference's 3 (`
   debug-tmp/sweep-forcedentry.txt`), and `avm1.clip._level3.currentFrame` now matches at every co
   mmand; the sweep stays `fixture_tests: 55 fixtures x 2 engines, 8 failures` and `ctest -E audio` 
   is `100% tests passed, 0 tests failed out of 3`.

Rejected variant: resolving `Stop (0x07)` against the clip whose action stream is running instead o
f the `SetTarget` target (citing `RuffleTrace core/src/avm1/activation.rs:336-341 target_clip(): se
lf.container.movie_clip()`) paused the stream owner on every Stop and drove the sweep to `fixture_t
ests: 55 fixtures x 2 engines, 40 failures` with `ctest -E audio` at `67% tests passed, 1 tests fai
led out of 3`; reverted. The reference's per-command values for the gate fixture stay `_level3.playi
ng` 1,0,1,1, `_level3.frameEntries` 1,2,2,3, `_root.frameEntries` 2,3,4,5 and `_root.schild#1.curren
tFrame` 2,3,1,2 (`debug-tmp/extra-stop-audit/ruffle-e4-state.c1..c4.json` and `ruffle-e5-state.c4.j
son`), which is what the next entry/clock rule has to produce.

### Inert attempt (reverted): the root drain's forced entry

Wrapping the `Kind::Root` drain (`src/session_avm1_actions.cpp:71 const bool entered = runFrameScript
  (entry.rootFrame, false)`) with `avm1ForcedFrameEntry = true` changed nothing: the sweep stayed `fixt
  ure_tests: 55 fixtures x 2 engines, 8 failures` with the same `_root.frameEntries` 4 vs 5, so no gate
  fixture queues a root frame script. The drains that matter here are `Kind::Level` (`src/session_avm1_
  actions.cpp:52-63`, already forced) and `Kind::Child` (`:80-118`), which runs the child's frame scrip
  ts directly and records the entry through the `__lastAvm1FrameScript` and `__timelineEntryMarkerSeque
  nce` markers at `:100-103` rather than through the `playerFrameEntry` guard, so the child's short cloc
  k (`avm1.clip._root.schild.currentFrame` 1 vs 2) is a refresh/advance path, not that guard. The file
  was restored with `git checkout HEAD -- src/session_avm1_actions.cpp` (the edit also moved `++avm1Nav
  igationDepth` outside the run); build 0 errors, sweep 8 failures, `ctest -E audio` 3/3.

### Landed: the priming credit, the per-host level entry, and the level bounds pair

- The reference worker primes one player frame before it prints READY (`core/examples/avm1_debug_worker.rs:501-514` drives
  `player.rs:559-579` `tick` into `player.rs:1999-2025` `run_frame`), and each pass credits the visited clip inside
  `if self.playing()` BEFORE its frame tags run (`core/src/display_object/movie_clip.rs:454-472`, counter on the clip's owned
  data at `:210-212`). So a stage whose own frame advance later stops still answers TWO `avm1.clip._root.frameEntries`
  over the priming pass plus the first probe tick - `host-regeturl-level-demo.swf` and
  `host-regeturl-level-playing-demo.swf` pin 2. NSR credits its startup visit (`AvmSession::runFrameScript` when
  `avm1FrameEntries == 0` for a genuine `playerFrameEntry`) for the same reason.
- A loaded level accrues ONE entry per HOST player frame while its own clip plays: the clip execution list visits it once
  per host frame (`core/src/avm1/runtime.rs:501-527`) and credits only when playing (`movie_clip.rs:454-472`). `menu-loop-level-reload-demo.swf`
  pins `avm1.clip._level3.frameEntries` 8 over eight host ticks with `_level3.playing` 1; NSR used to credit once per
  level-session credit (9, and 4 against the pinned 1 on `host-regeturl-level-demo.swf`).
- `avm1.clip._levelN.width`/`height` publish the level's own content bounds once its playhead reports frame 1;
  stage-CHILD keys under `_levelN.<name>.*` still wait until frame 2, because the frame that instantiated a stage child
  did not run its display list (`loader.rs:1791` with `runtime.rs:512`). `host-regeturl-level-playing-demo.swf` answers
  40/40 at the first host tick (440 at the second, 840/540 at the third); rabbitkiller answers `_level2.width`/`height`
  559.1/122.75 once its mask level presents, where NSR answers 0.
- OPEN: NSR still does not PRESENT the level's display list in the host frame that both loaded and navigated it, so the
  bounds pair above stays 0 there. Presenting on every load regresses the parked keepers (`menu-loop-level-reload-demo.swf`,
  `host-walk-order-level-stop-demo.swf` pin `_level3.currentFrame` 0); the gate must key on the host block's own 0x81 `GotoFrame`
  plus 0x06 `Play` records. Measured artifacts: debug-tmp/sweep-bounds-full.txt (4 new reds), debug-tmp/sweep-boundsonly.txt (inert),
  debug-tmp/sweep-gated.txt (still 0).

### Inert attempt (reverted): the levelSession allowance in the entry guard

Adding `levelSession` (the marker set at `src/avm_session.cpp:1298 loaded->levelSession = true`) to the
entry guard's paused and playing terms left the measurements unchanged: the sweep stayed `fixture_tests:
 55 fixtures x 2 engines, 8 failures` with `host-extra-stop-after-nav-demo.swf` `avm1.clip._level3.fra
meEntries` 2 vs 3 (`debug-tmp/sweep-levelcredit.txt`). The reason is that the missing entry is not pro
duced by the credit walk at all: for a one-frame level parked at its last frame `it->session->advanceF
rames(credit)` (`src/avm_session_playhead.cpp:891`) cannot advance, so no `runFrameScript` runs and the gu
ard is never reached. The reference counts that visit inside the player's own refresh, so the fix bel
ongs in the refresh path (`src/avm_session_playhead.cpp:384 refreshBoundTimeline` -> the pushed `FrameScr
iptEntry` -> the drain) rather than in the counter guard. `src/avm_session.cpp` is back at HEAD; build 0 e
rrors, sweep 8 failures, `ctest -E audio` 3/3.

### Measured and reverted: the child goto's frame argument

NSR already reaches the child navigation for the `SetTarget _root.schild` + `GotoFrame 2` + `Play` blo
ck (`debug-tmp/child-nav/nsr-n1.worker.log` prints `sprite target=_root.schild id=91 from=1 to=3 play=0
` for that fixture, and `NSR_TRACE_AVM1_NAVIGATION_PROFILE` is the hook at `src/session_avm1_actions.cp
p:682-688`), and `childNavigation` converts the 1-based action number to a timeline index at `:663-668`
(`destination = frame - 1`) then writes `currentFrame = *destination + 1` at `:701`. Dropping the call 
site's `+ 1` (`case 0x81 :1466`) made THIS fixture's child match the reference (`debug-tmp/child-nav2/n
sr-n2.worker.log` `from=1 to=2`, the reference's `avm1.clip._root.schild.currentFrame` 2) but regressed 
twelve other fixtures' child gotos to `fixture_tests: 55 fixtures x 2 engines, 21 failures` and `ctest -
E audio` to `67% tests passed, 1 tests failed out of 3` (`avm1-set-target-child-goto-frame-demo`, `avm1-
set-target-place-order-demo`, `avm1-seek-fresh-placement-entry-lose-demo`, `avm1-seek-replacement-after-
remove-entry-demo`, `avm1-equivalent-frame-goto-demo`, ...), so the authored-number convention is not un
iform. The `ctest -E audio` regression (`67% tests passed, 1 tests failed out of 3`) is not a crash: ru
n the way CMake runs it (`CMakeLists.txt:30 add_test(NAME runtime COMMAND runtime-tests <fixtures dir>)`,
QT_QPA_PLATFORM=offscreen), the failing batch check names its case, `Requested AVM1 levels did not stac
k above _level0 in ascending level order`, at rc=1, while HEAD gives rc=0 with `2166 assertions passed`.
Running `runtime-tests` with no arguments exits 2 and prints `0 assertions passed`, which is the normal
no-argument exit, not a failure (see the memory note projects/NativeSwfRunner/runtime-tests-exit-codes).
iform across goto sites and the fix belongs in the per-site conversion (or in `timelineGotoBindEquivalen
t`, `src/session_avm1_actions.cpp:699`) rather than in this call. `src/session_avm1_actions.cpp` is bac
k at HEAD, build 0 errors, sweep 8 failures, ctest 3/3.

### Pin provenance for the child-goto fixtures (not reference-pinned)

The twelve fixtures whose child clocks the goto change moved (`avm1-seek-fresh-placement-entry-lose-de
mo`, `avm1-set-target-child-goto-frame-demo`, `avm1-set-target-place-order-demo`, `avm1-seek-replacem
ent-after-remove-entry-demo`, `avm1-equivalent-frame-goto-demo`, ...) are pinned in `tests/emit_asser
tions.py:134-170` with keys like `avm1.clip._root.seek.currentFrame` 3, and that table's header says t
he values were extracted from `runtime_tests.cpp` batch-1 pins, not measured. They are not reference p
ins, and the reference cannot even answer those keys: the fixture places the child with `tag(26, 0x26 
+ u16(1) + u16(96) + matrix(0,0) + b'seek\0')` (`make_fixtures.py:2068-2074`, character id 96), yet the
 reference worker's dump for the same movie (`debug-tmp/child-conv/ruffle-set-target-child-goto-frame-
d-state.c1.json`) contains exactly one `currentFrame` key (`avm1.clip._root.currentFrame`) and rows `@1
`, `@2` with `characterId` 1 and 2 (`grep -o '"avm1[.]clip[.][^"]*characterId"'`), with no `characterId
 96` row and no `seek` row. So the child clocks for these fixtures must be compared through the `[avm1
.step]` opcode trace (the channel `probe_runner.py` already diffs) or by a debug key the reference exp
oses, not through the harness alias. `grep -c 'seek.currentFrame' tests/runtime_tests.cpp` is also 0, s
o the key is not in the C++ pins either.

### The divergence at rabbitkiller index 27 is a record ORDER, not a decode

The two normalized traces (`debug-tmp/duel-audit/rabbitkiller/nsr-unpinned-t1.normalized.log` 403 lines
and `ruffle-unpinned-t1.normalized.log` 68 lines, compared from line 18) agree on every event but pla
ce one differently: NSR emits `offset=0 opcode=0x07 target=_root` first and then the child's stream (`0
x96 @0`, `0x34 @8`, `0x96 @9`, `0x1c @21`, `0x0b @22`, `0x0f @23`, `0x12 @24`, `0x9d @25`), while the r
eference emits that same child stream first and the Stop after it. The Stop's target is `_root` in both
(`stack=0`), so this is not the Stop-target rule (`RuffleTrace core/src/avm1/activation.rs:2131-2142 ac
tion_stop` calls `clip.stop(self.context)` on `self.target_clip()` and returns `FrameControl::Continue`
at `:2141`, so the record never truncates the pool); it is that the queued child activation must run to
completion before the record after it is executed. The next change is therefore to defer the Stop: keep 
a per-session pending flag set by `case 0x07`, and apply it when the queued child/level entries finish r
ather than at the record itself.

### Inert attempt (reverted): deferring the Stop's pause

Turning the root branch of `case 0x07` into `avm1PendingStop` (`src/avm_session.h:384`, applied at the end of
`AvmSession::runFrameScript` after the `drainDeferredFrameScripts()` call at `src/avm_session.cpp:4404`) left ever
ything unchanged: the sweep stayed `fixture_tests: 44 fixtures x 2 engines, 8 failures` with the same gate 
values (`avm1.clip._root.schild.currentFrame` back to 1), `QT_QPA_PLATFORM=offscreen build-container/runti
me-tests tests/fixtures` stayed `2166 assertions passed` with `PASS: ABC parsing, native execution, ...`, a
nd the rabbitkiller duel probe was byte-identical: `[tracecmp t1] verdict=DIFF raw_nsr=604 raw_ruffle=93 n
orm_nsr=408 norm_ruffle=68 first_div=27`, `avm1.clip._level2.frameEntries: nsr=88 ruffle=4.0`. Deferring th
e pause cannot move the trace because the Stop RECORD still executes at that point in the host's action poo
l. To move first_div the pool must be suspended when a child activation is queued, so the child's stream fi
nishes before the host's next record runs (the reference has `opcode=0x96 target=_root.schild` through `0x9
d` before `opcode=0x07 target=_root`, `debug-tmp/duel-audit/rabbitkiller/ruffle-unpinned-t1.normalized.log` 
lines 11-19 against `nsr-unpinned-t1.normalized.log` lines 11-19).

### The live Stop branch on a game title is not the one the fixtures exercise

rabbitkiller's Stop records are their own single-record DoAction tags: `debug-tmp/rabbit-walk.txt` (SWFWalker
listing of the title) shows root `tag #00245 ... code=12 name=DoAction length=2 payload 07 00` and `tag #0026
3`, plus sprite-level ones (`sprite:35 tag #00425`, `sprite:48 tag #00001`, `sprite:56 tag #00001`, ...), whil
e the level-hopping host blocks are `81 02 00 04 00 | 06 00` (root `tag #00044`, length 13), `81 02 00 02 00 |
 06 00` (root `tag #00046`, length 7) and `06 00` (root `tag #00049`) - a GotoFrame short form, a Play, and a
separate Stop tag, on consecutive frames. `src/vm_instruction.h:378-381` lowers raw `0x04`, `0x05`, `0x06` an
d `0x07` all to `VmOpcode::TimelineOperation`, so a compiled program's Stop is handled by the inner switch at
`src/session_avm1_actions.cpp:2017 case 0x07`, while the records-level handler at `:1610` is what the fixture
movies exercise. That is why the deferred-Stop edit at `:1610` left the rabbitkiller duel byte-identical; the
halt rules belong at `:2017`, and `src/avm_session.cpp:875` is where a `PauseReason::Game` gets rewritten to `Run
ner`/`Unsupported` once the tick budget is exhausted, which is the sticky-halt question for the host.

### The host halt is a whole-advance halt

`AvmSession::updateLoadedLevelSession` (`src/avm_session_playhead.cpp:856-860`) stops crediting the loaded levels
while the session running the loop is paused with `PauseReason::Game` - that is, a Stop in the running
stream's own AVM1 records halts the whole host advance, not just the parked stream. This is what rabbitkill
er needed: before the change its level clocks climbed with the host budget (`avm1.clip._level2.frameEntries
: nsr=88 ruffle=4.0` and `nsr=90 ruffle=8.0`); with the halt they read `nsr=2 ruffle=4.0`, `nsr=3 ruffle=8.
0` and the host's own `avm1.clip._root.frameEntries` `nsr=5 ruffle=6.0` (`debug-tmp/duel-audit/rabbitkill
er/duel-credithalt3.probe.txt`), and `debug-tmp/sweep-credithalt3.txt` still reports `fixture_tests: 44 fi
xtures x 2 engines, 8 failures` with `runtime-tests tests/fixtures` at `2166 assertions passed` and `100%
tests passed, 0 tests failed out of 3`. The duel is shorter than the reference (`raw_nsr=59 raw_ruffle=93
norm_nsr=43 norm_ruffle=68 first_div=27`): the halt is still too long, because the reference keeps hopping
to the next level after halting one - so the next rung keeps the host hopping while the halted stream's own
clock holds.

### Frame action blocks are queued, not run inline (Codex research, round 1)

`debug-tmp/stop-order-notes.md.round1.out` (Codex, prompted by `debug-tmp/codex-prompt-child-order.txt`) traced
the reference ordering: `MovieClip::run_frame_internal` reads a clip's frame tags in order, and each `DoAction
` tag APPENDS its block to the player's action queue rather than running it, stopping the scan at `ShowFrame
` (`../RuffleTrace core/src/context.rs:506-562`, `core/src/display_object/movie_clip.rs:1413-1456` and `:4309
-4332`); a child placed during that scan is instantiated immediately and its first frame runs before the sc
an resumes (`movie_clip.rs:1511-1529 instantiate_child`, `:1574-1584`); `Player::run_actions` then drains the
queue with a `while let` loop (`core/src/player.rs:2160-2175`), each block a separate stack frame that `Acti
vation::run_actions` (`core/src/avm1/activation.rs:513-524`) runs to completion. So the host's later records
run AFTER the child's activation, and the Stop's `_root` target does not decide the order. Adobe agrees the
frame's `DoAction` records are performed when `ShowFrame` is reached regardless of tag position (`docs/swf-sp
ec-19.txt:1769-1784`, blocks end with an action end flag; `docs/swf-spec-19.txt:1403-1405` ShowFrame). NSR ex
ecutes a frame's DoAction blocks inline while reading its tags, so the fix is an action-block queue drained
after the tag scan. Attempts at draining the deferred frame-script entries earlier were measured and revert
ed: the `Kind::Level` guard and the placement-born guard both left rabbitkiller at `first_div=27` or shorter,
and the placement-born guard regressed `runtime-tests tests/fixtures` to `913 assertions passed` failing on
`A frame-script goto ran a newly placed child's entry before the script's Play` with `ctest` reporting `1 test
s failed out of 3`.

### Placement-born drain at the frame scan (measured, reverted)

Adding `drainDeferredFrameScripts(bool placementOnly)` and calling it with `true` after each DoAction block in
`AvmSession::runFrameScript` (`src/avm_session.cpp:4399`) made rabbitkiller's host `Stop` run too early elsewhere:
the duel fell to `first_div=3` (`raw_nsr=55 raw_ruffle=97 norm_nsr=40 norm_ruffle=72`) and the reference-tru
e pin regressed again (`runtime-tests tests/fixtures` at `913 assertions passed` on `A frame-script goto ran
a newly placed child's entry before the script's Play`, ctest `1 tests failed out of 3`). The trace diff tha
t drove it (`debug-tmp/duel-audit/rabbitkiller/nsr-align10-t1.normalized.log` against `ruffle-align10-t1.nor
malized.log`) is one line only: NSR has `offset=0 opcode=0x07 stack=0 target=_root` right after the `_level3
` and `_level2` goto/Play pairs, the reference has it after the whole `_root.schild` stream (`0x96@0` to `0x1d
@46`). The discriminator question for the next round is why that child's first frame is immediate in the tag
scan yet stays queued when a frame-script goto binds it.

### Tag-scan placement drain (measured inert, reverted)

Marking entries with a new `DeferredFrameScript::tagScanPlacement` at the `source=regular` push site and draini
ng only those after each DoAction block in `AvmSession::runFrameScript` left every measurement identical: duel
`raw_nsr=55 raw_ruffle=97 norm_nsr=40 norm_ruffle=72 first_div=27` (`nsr-tagscan-t1.normalized.log` still has
the host `offset=0 opcode=0x07 target=_root` at line 28 before `_root.schild` at line 29), sweep `44 fixtures
x 2 engines, 8 failures`, `runtime-tests tests/fixtures` `2166 assertions passed`, ctest `100% tests passed,
0 tests failed out of 3`. So that entry is not queued by the regular placement path at all; the child's firs
t frame reaches NSR through the goto bind. Codex's rule says the reference does not queue it either: a `Place
` action calls `instantiate_child`, which runs the child's first frame right away (`../RuffleTrace core/src
display_object/movie_clip.rs:1511-1530` and `:1574-1580`), while `Modify` acts on the child already at that
depth (`:4516-4539`). The next rule therefore runs a freshly placed child's frame inline at the bind, keyed b
y the bind's own `childEntry` flag, instead of queueing it.

### Per-block fresh-bind drain (measured regressive, reverted)

Marking the goto-bind push with `DeferredFrameScript::freshChildFromBind` (`!existingClip ||` playhead start
tick, `src/avm_session.cpp:3752`) and draining only those after every DoAction block in `AvmSession::runFrameScript
` (`src/avm_session.cpp:4402`) did put rabbitkiller's `_root.schild` frame-1 stream in front of the host's next
block, but it broke the reference-true frame-script and button pins (`runtime-tests tests/fixtures` back to
`913 assertions passed` on `A frame-script goto ran a newly placed child's entry before the script's Play`,
ctest `1 tests failed out of 3`) and introduced an earlier divergence in the duel (`first_div=3` with the
same `raw_nsr=55 raw_ruffle=97 norm_nsr=40 norm_ruffle=72`), so it was reverted.

The shape the reference needs is tag-ordered: the host clip's frame is one scan that encounters placement ta
gs and DoAction tags in the frame's own tag order, enqueueing each DoAction block when the scan reaches it an
d enqueuing a freshly placed child's frame-1 block at the placement tag (`../RuffleTrace core/src/display_obj
ect/movie_clip.rs:1384-1415` scan, `:4310-4332` do_action appends, `:1511-1536` and `:1574-1584` instantiat
e_child, `core/src/player.rs:2160-2175` and `core/src/context.rs:538-554` FIFO drain); NSR runs the frame's
DoAction blocks inline in `AvmSession::runFrameScript` and queues child entries from the bind separately, so ne
ither a mid-block drain nor a placement-flag drain reproduces that order. The next rung is the tag-ordered s
can for host frames: keep the frame's tag list order, enqueue the blocks and fresh-child entries in that ord
er, then drain once after the scan.

### The decoder cannot express the tag order a host frame needs

The rule from the Codex rounds needs the host clip's frame scanned in authored tag order: a placement tag in
stantiates and scans its child, and a `DoAction` tag appends its block to the shared FIFO at that point (`..
/RuffleTrace core/src/display_object/movie_clip.rs:1384-1415` scan, `:4310-4332` append, `:1511-1536`/`:1574
-1584` instantiate plus `core/src/player.rs:2160-2175`, `core/src/context.rs:538-554` FIFO drain). NSR store
s a frame as `using Frame = QMap<uint16_t, Placement>` (`src/movie.h:312`), depth-keyed, with `Placement::au
thoredOrder` (`src/movie.h:258-259`) for the placement tags; a frame's `DoAction` blocks are `Timeline::frame
Scripts`, a `QMap<frame index, QVector<QByteArray>>` read by `Movie::frameScriptsAt` (`src/movie.h:644`, `src
/movie_draw.cpp:1145-1156`), which carries no tag order at all. So no runtime flag can reproduce the observ
ed order, which is why each per-block drain attempt measured inert or regressive. The action is to give the
decoded blocks their tag order next to `Placement::authoredOrder` (the tag builder already walks tags in ord
er), return ordered pairs from `frameScriptsAt`, and in the host-frame path scan that order: instantiate a
fresh child and enqueue its frame-1 block at the placement tag, enqueue each `DoAction` block at its tag, the
n drain the FIFO once after the scan. Verify the frame-script, button and nested-placement pins in `runtime_t
ests.cpp:6905-6960` stay green and rabbitkiller's `first_div` moves past 27.

### Born-on-frame drain (measured regressive, reverted) with the push facts

Queue traces with `NSR_TRACE_AVM1_ENTRY_QUEUE=1` put the two cases side by side. rabbitkiller pushes, in one
host command, `push order=1 source=root-goto frame=5`, `push order=2 source=runParentFrameScript key=root/2:
108:6:schild frame=1 birth=4`, then the `Hilfe`/`instance8` children and the three `source=level` entries, a
ll drained as level-first; the regular placement push for that child only appears later, `push order=11 sou
rce=regular key=root/2:108:6:schild frame=4` (`debug-tmp/duel-audit/rabbitkiller/nsr-q1.worker.log`). The pi
nned fixture pushes just `push order=1 source=root-goto frame=2` and `push order=2 source=runParentFrameScr
ipt key=root/0:170:1:c frame=1 birth=1` (`debug-tmp/framegoto-audit/nsr-q1.worker.log`), with the host on frame
 2, so the pin's entry is born on an EARLIER frame and the reference keeps it queued, while rabbitkiller's c
hild entry is born ON the scanned frame. A `drainDeferredFrameScripts(uint64_t bornOnFrame)` gate matching
`hasPlacementBirth && placementBirth == bornOnFrame && placementOwner == avm1Root`, called as `drainDeferredF
rameScripts(frame + 1)` after every block in `AvmSession::runFrameScript` (`src/avm_session.cpp:4401`), still regre
ssed the pins (`runtime-tests tests/fixtures` at `913 assertions passed` failing `A frame-script goto ran a ne
wly placed child's entry before the script's Play`, ctest `1 tests failed out of 3`) and left the duel at `fi
rst_div=27` (`raw_nsr=55 raw_ruffle=97 norm_nsr=40 norm_ruffle=72`) with the Stop line before the `_root.schil
d` stream, so it was reverted. Other fixtures have fresh children on their scanned frame, so any block-bound
ary drain for those entries has to be narrowed further, most plausibly to the host root's own display-list c
hildren whose entry came from a goto bind during a level seek.

### The remaining rabbitkiller record at first_div=27 is a placement-frame issue, not a queue race

With the load-frame credits landed, the duel diff is now one record: NSR emits `offset=0 opcode=0x07 stack=0`
` target=_root` at line 28 of `debug-tmp/duel-audit/rabbitkiller/nsr-cr2-t1.normalized.log` one line before the
`_root.schild` stream, while the reference starts that stream at line 28 and never emits that Stop there; fro
m there on the two logs agree line by line (`lens 40 48`, single-record shift). Tag facts pin the frames: roo
t `DoAction` tags sit on distinct frames (`#44` frame 2 payload `8a 03 00 04 00 02 81 02 00 04 00 06 00`, `#46
` frame 3 payload `81 02 00 02 00 06 00`, `#48 RemoveObject2` + `#49 DoAction` payload `06 00` frame 4, `#242`
 frame 5 loads the `_levelN.swf`s, `#245 DoAction` payload `07 00` frame 7, `#247 DoAction` payload `8b 08 00
 2f 73 63 68 69 6c 64 00` = `SetTarget /schild` frame 8), declared `frames=16 fps=25`. So the Stop is the aut
hored frame-7 Stop and the reference had already drained `_root.schild`’s frame-1 work at its PLACEMENT (frame
s 4-5, the `push order=11 source=regular key=root/2:108:6:schild frame=4 birth=4` queue line), whereas NSR ra
n it after the frame-8 `SetTarget /schild` block. The fix therefore belongs at the fresh placement, not in a
block-boundary drain: a child whose placement birth equals the host frame must have its frame-1 entry drained
at that refresh, which is what the `source=regular` push exists for; the earlier `tagScanPlacement` drain was
inert because that entry’s `hasPlacementBirth`/`placementOwner` fields and the `avm1DrainingDeferredFrameScripts
` guard did not match at the refresh tail (`src/avm_session.cpp:4020`). Next action: print the queue state at tha
il (env `NSR_TRACE_AVM1_ENTRY_QUEUE`) and make the fresh-placement entry drain there, then re-measure the duel
expecting no `_root` Stop before the `_root.schild` stream and level clocks near the reference’s 4-8.

### rabbitkiller’s missing child is a clip-masked placement inside the sprite timeline

Scalar comparison at host frame 5 (`debug-tmp/duel-audit/rabbitkiller/duel-cp.probe.txt`) shows the clocks of the
sprite itself agree (`avm1.clip._root.schild.playing` 1/1, `currentFrame` 1/1) but its display list does not:
`avm1.clip._root.schild.childCount` answers 6 where the reference answers 7, `childAt5` answers 58 where the refe
rence answers 57, and the nested `avm1.clip._root.schild.instance2.instance3.childCount` answers 0 where the refe
rence answers 1. `avm1.clip._root.schild.frameEntries` is missing from NSR's surface while the reference answers
1. The instance key in the queue log is `root/2:108:6:schild`, so the clip is DefineSprite 108, whose frame 0 pl
acements (`debug-tmp/duel-audit/rabbitkiller/tags-walk.txt`) are depth/char pairs `01/38`, `02/39`, `03/48`, `0c/49
`, `0d/56`, `31/57`, `32/58`: char 57 sits at depth 0x31 = tag #7 with payload `46 31 00 39 00 00 33 00`, flags 0x
46 = HasClipMask + HasMatrix + Rationals. So NSR drops the clip-flagged placement from the display list while t
he reference counts it. The rule in this checkout treats the flag bit alone (`docs/SWF_TAG_AUDIT.md` cites `sr
c/swf_tag_reader.cpp:607-613` and `src/swf_demote.cpp:224-233`, pinned by `tests/host-clip-depth-flag-demo` and `
d209078` in `tests/avm1_vm.cpp`), so the discriminator to verify next is the clipDepth VALUE: this tag carries a c
lipDepth of 0 after the matrix, i.e. it masks nothing, which is consistent with the reference keeping the place
ment while `host-clip-depth-flag-demo` keeps an excluded placement only because its value is nonzero. Verify by
reading both fixtures' tag bytes and gating `clipDepthFlag` on `clipDepth != 0` in the reader, then re-measure t
he sweep (`6 failures` at this baseline), `runtime-tests tests/fixtures` (`2166 assertions passed`), `ctest -E au
dio` (3/3) and the duel (expect `_root.schild.childCount` 7, `childAt5` 57, the `_root.schild` stream before the 
authored frame-7 Stop at root tag #245, and `first_div` past 27).

### Clip-depth placements: the two concerns are separate, rabbitkiller separates them

Validated with the repository's own builders: `validateSWF` on `SWF GAMES/RabbitKiller/rabbitkiller.swf` returns
True, and decoding the two 0x40-flagged placements through `tests/swf_builder.py`'s reader (`_PayloadReader(26, p
ayload)` plus `_read_matrix_field`) gives depth 49 char 57 with `ClipDepth = 51` and depth 18 char 83 with `ClipD
epth = 47` (both nonzero, so both are real clip definitions; the bit-packed matrix is why a hand decode of those
bytes looked short). The pinning fixture is `tests/fixtures/avm1-clipdepth-not-a-child-demo.swf`, authored at `
tests/make_fixtures.py:2676` as `tag(26, bytes([70]) + u16(1) + u16(1) + matrix(0, 0) + u16(2))`, so it too has a
nonzero clipDepth, and what it pins is the NAMING half: the unnamed sprite behind the clip definition answers `i
nstance1` as the owner's only child, i.e. the clip definition consumes no `instanceN` number. rabbitkiller measu
res the other half against us: `avm1.clip._root.schild.childCount` is 7 in the reference and 6 in NSR, and `chi
ldAt5` is 57 there and 58 here, so the reference DOES keep the clip-defining placement in the container's child 
list while NSR drops it at `src/avm_session.cpp:745` (`skip-clip-depth`) and `src/avm_session.cpp:763` (`continue`). Ne
xt action: separate the two concerns - keep clip-flagged placements in the display-list child list (childCount/c
hildAt and clipping ranges) while still giving them no `instanceN` handle, no debug scalars and no add-order nu
mber - then re-measure the sweep (baseline `44 fixtures x 2 engines, 6 failures`), `runtime-tests tests/fixtures`
(`2166 assertions passed`, the clip pins in `tests/runtime_tests.cpp`), `ctest -E audio` (3/3) and the duel (exp
ecting `childCount` 7, `childAt5` 57, and the `_root.schild` stream ahead of the authored frame-7 Stop at root t
ag #245); revert if a clip fixture regresses.

### rabbitkiller’s asset counts are right - the missing children are button-timeline children

The loader’s own view (`build-container/native-swf-runner --inspect '<abs swf>'`, argv[1] == `--inspect` at `sr
c/main.cpp:1365`) prints `SWF 4 · 800 × 535 · 25 FPS` and `114 shapes · 2 bitmaps · 15 sprites · 12 sounds` plus
`[swf.buttons] button assets=7 action sets=7`, identical with `QT_QPA_PLATFORM=offscreen`. `debug-tmp/PythonToo
ls/SWFWalker/swf_tag_walker.py` (usage in `debug-tmp/PythonTools/SWFWalker/SWFWalker.md`, the file path is its
only argument) confirms rabbitkiller writes its sprites as `code= 39 name=DefineSprite` (`tag #00031`, `#00033`
, `#00125 length=12032`, …), exactly 15 of them, so NSR's `if (code == 39)` branch at `src/movie_tags.cpp:912` is
the right handler and nothing is dropped: the container keys that still answer `childCount` 0 where the reference
answers 1 (`_root.Hilfe#54.tafel#1.instance6#8`, `_root.instance9#115`, `_root.schild#2.instance2#3.instance3#1`)
must be among the 7 button assets, not sprites. The button-record bind I tried (synthesising a one-frame Timeli
ne from `ButtonRecord{stateFlags, characterId, depth, matrix, colorMul, colorAdd}` at `src/movie_tags.cpp`'s bin
d walk) measured no behaviour change, so either those ids are not keyed in `movie->buttonRecords` (`src/movie.h:
536 QMap<uint16_t, QVector<ButtonRecord>> buttonRecords`) or the bind walk never reaches those placements. Next:
print the button id map (the loader already logs `[swf.buttons]`) and match it against chars 48, 140, 115 before
touching the recursion again.

## The authored Stop and the selected clip

An authored `Stop` (SWF 4 action `0x37`, record byte `0x07 0`) resolves its target the way every other
action does and clears the playing flag of THAT clip only (`docs/swf-spec-19.txt` ActionStop, `../RuffleTrace
core/src/avm1/execution.rs` action_stop resolving the target then `core/src/display_object/movie_clip.rs:3375-3416
stop()`), and `Play` (`0x06`) clears it only for its SELECTED clip (`../RuffleTrace core/src/avm1/activation.rs:1873-1884`).
So a host whose next frames navigate a NAMED placed child (`SetTarget _root.schild`, `GotoFrame 1`, `Play`) with no
navigation aimed at the stage keeps the stage stopped while the child runs its own playhead, and the loaded levels
keep their per-processed-frame visits: `tests/fixtures/stop-after-placed-child-demo.swf` (frames 2 and 3 carry
`stop_child_nav` in `tests/make_fixtures.py`) answers `avm1.clip._root.currentFrame` 1, `avm1.clip._root.playing`
true, `avm1.clip._root.schild.currentFrame` 2, `avm1.clip._root.schild.frameEntries` 10 and `avm1.clip._level3.frameEntries`
6 at six ticks (`tests/emit_assertions.py`, `python3 tests/fixture_tests.py --runner ruffle` -> `0 failures`), while NSR
under-credits the level at 4 and held the child's playhead at 1 on the probe schedule (debug-tmp/duel-stopchild.txt).

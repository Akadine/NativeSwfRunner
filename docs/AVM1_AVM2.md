# AVM1 and AVM2 Runtime Notes

This document records bytecode framing and operand widths that matter when reading or changing NativeSwfRunner. It separates standard bytecode contracts from this runner's compatibility behavior. The source and generated regression fixtures remain authoritative for what the current build executes; this reference is not a claim of full Flash Player compatibility.

## Reference sources

- Adobe, [ActionScript Virtual Machine 2 (AVM2) Overview](https://burgerlib.readthedocs.io/en/latest/avm2overview.pdf), especially sections 2.5, 3.3, and 5. It defines AVM2 instructions and ABC operand encodings.
- Adobe, [SWF File Format Specification v19 mirror and references](https://open-flash.github.io/documentation/), for SWF tags, AVM1 action records, and ABC embedding.
- Open Flash, [AVM1 representation notes](https://open-flash.github.io/documentation/avm1/), for the limitations of treating AVM1 as a simple linear list of actions.
- Jindra Petrik, [AVM2 instruction list](https://jindrapetrik.github.io/as3_pcode_instructions.en.html), a useful secondary index that labels undocumented and non-Flash-Player opcodes. Treat it as a lead, not a normative source.

## AVM1 action records

AVM1 is the ActionScript 1/2 virtual machine. Its bytecode appears in SWF action blocks and is not AVM2 ABC bytecode. A SWF action stream consists of action records:

| Record kind | Encoding | Meaning |
| --- | --- | --- |
| Short action (`opcode < 0x80`) | `opcode:U8` | No length field; the action has no encoded payload. |
| Long action (`opcode >= 0x80`) | `opcode:U8`, `length:U16LE`, then `length` payload bytes | The payload's internal encoding depends on that action. |

The `0x00 End` action ends the current action block. `0x99 Jump` and `0x9D If` have a signed 16-bit displacement in their payload; the displacement is relative to the end of the action record (including the header and payload). `0x96 Push` is a sequence of typed values, not a single scalar operand: each value begins with a type byte, then has a type-specific payload (for example, a null-terminated string or a fixed-width number). `0x88 ConstantPool` starts with a U16LE count followed by that many null-terminated strings. `0x81 GotoFrame` carries a U16LE frame index; `0x8C GotoLabel` carries a null-terminated string; `0x87 StoreRegister` carries one U8 register index. Other actions have their own payload structures, so always honor the outer record length before decoding a payload.

Action blocks can contain nested function, `with`, and try/catch/finally bodies, and valid control flow may jump over bytes or into non-linear regions. A scanner that assumes every record runs in file order can misdecode valid programs. Bounds-check nested blocks and branch destinations; do not use an unknown opcode's presumed payload width to continue decoding.

### AVM1 subset implemented here

The bounded session interpreter in `src/session.cpp` currently handles a subset including `nextFrame` (0x04), `prevFrame` (0x05), `play` (0x06), `stop` (0x07), `pop` (0x17), `getVariable` (0x1C), `setVariable` (0x1D), `push` (0x96), `if` (0x9D), `storeRegister` (0x87), `constantPool` (0x88), `strictMode` (0x89), `getURL` (0x83, handled offline), `setTarget` (0x8B), `gotoLabel` (0x8C), `waitForFrame` (0x8A), `waitForFrame2` (0x8D), and `jump` (0x99). This list describes code in this runner, not the full AVM1 instruction set. Unsupported actions must remain visible in diagnostics and must not desynchronize the enclosing block.

## AVM2 and ABC bytecode

AVM2 is the ActionScript 3 virtual machine. `DoABC` / `DoABCDefine` tags carry ABC data. In each method body, bytecode is a sequence of one-byte opcodes and opcode-specific operands. ABC variable-length integers are little-endian base-128 groups: each byte contributes seven low bits; its high bit says another byte follows. Standard `u30` uses one to five bytes and may not set bits above bit 30. `s32` is signed variable-length; branch offsets are different: they are fixed-width, little-endian signed `s24` values.

AVM2 operand widths are not interchangeable. `u30` is not a fixed four-byte integer; a `u8` must not be read with the varint reader. For ordinary branches (`jump` and conditional branches), the S24 offset is added to the address immediately after the three-byte operand. `lookupswitch` is the special case: its default and case S24 offsets are relative to the address of the opcode itself. The switch encodes default S24, `case_count` as U30, then `case_count + 1` S24 case offsets.

### Standard AVM2 operand reference

The table lists the encoded operand sequence after the opcode. `none` means the instruction consumes no instruction-stream bytes. Runtime-stack operands are not encoded instruction operands. For example, `callproperty` has two encoded U30 values (multiname index and argument count), regardless of how many arguments the runtime call consumes.

| Encoded operand form | Standard opcodes |
| --- | --- |
| `none` | 0x01 bkpt, 0x02 nop, 0x03 throw, 0x07 dxnslate, 0x09 label, 0x1C pushwith, 0x1D popscope, 0x1E nextname, 0x1F hasnext, 0x20 pushnull, 0x21 pushundefined, 0x23 nextvalue, 0x26 pushtrue, 0x27 pushfalse, 0x28 pushnan, 0x29 pop, 0x2A dup, 0x2B swap, 0x30 pushscope, 0x35–0x3E domain-memory operations, 0x47 returnvoid, 0x48 returnvalue, 0x50–0x52 sign-extension operations, 0x57 newactivation, 0x64 getglobalscope, 0x70–0x77 conversions/XML escapes, 0x78 checkfilter, 0x81–0x85 and 0x88–0x89 coercions, 0x87 astypelate, 0x90 negate, 0x91 increment, 0x95 typeof, 0x96 not, 0x97 bitnot, 0xA0–0xAF arithmetic/comparison/bitwise operations, 0xB1 instanceof, 0xB3 istypelate, 0xB4 in, 0xC0–0xC1 integer increment/decrement, 0xC4 negate_i, 0xC5–0xC7 integer arithmetic, 0xD0–0xD3 getlocal0–getlocal3, 0xD4–0xD7 setlocal0–setlocal3. |
| `U8` | 0x24 pushbyte (unsigned byte, promoted to int); 0x65 getscopeobject (scope index). |
| `U30` | 0x04 getsuper; 0x05 setsuper; 0x06 dxns; 0x08 kill; 0x25 pushshort; 0x2C pushstring; 0x2D pushint; 0x2E pushuint; 0x2F pushdouble; 0x31 pushnamespace; 0x40 newfunction; 0x41 call (argument count); 0x42 construct (argument count); 0x49 constructsuper (argument count); 0x53 applytype (type-argument count); 0x55 newobject (property count); 0x56 newarray (element count); 0x58 newclass; 0x59 getdescendants; 0x5A newcatch; 0x5D findpropstrict; 0x5E findproperty; 0x5F finddef; 0x60 getlex; 0x61 setproperty; 0x62 getlocal; 0x63 setlocal; 0x66 getproperty; 0x67 getouterscope; 0x68 initproperty; 0x6A deleteproperty; 0x6C getslot; 0x6D setslot; 0x6E getglobalslot; 0x6F setglobalslot; 0x80 coerce; 0x86 astype; 0x92 inclocal; 0x94 declocal; 0xB2 istype; 0xC2 inclocal_i; 0xC3 declocal_i; 0xF0 debugline; 0xF1 debugfile; 0xF2 bkptline. |
| `S24` | 0x10 jump; 0x0C–0x0F and 0x11–0x1A conditional branches. Signed, fixed three-byte displacement. |
| `S24 + U30 + S24[n]` | 0x1B lookupswitch: default offset, `case_count`, then `case_count + 1` offsets. All offsets base at the opcode address. |
| `U30 + U30` | 0x32 hasnext2 (two local-register indices); 0x43 callmethod (dispatch id, argument count); 0x44 callstatic (method index, argument count); 0x45 callsuper (multiname index, argument count); 0x46 callproperty (multiname index, argument count); 0x4A constructprop (multiname index, argument count); 0x4C callproplex (multiname index, argument count); 0x4E callsupervoid (multiname index, argument count); 0x4F callpropvoid (multiname index, argument count). |
| Mixed | 0xEF debug: `debug_type:U8`, `name_index:U30`, `register:U8`, `extra:U30`. |

Reserved values have no standard operand contract. Do not assign a byte length unless a concrete ABC dialect/producer documents it. Later or experimental ABC versions introduce additional instructions and pools absent from Adobe's original AVM2 overview.

### Audited standard forms and project-specific findings

These are high-risk widths, confirmed against the Adobe AVM2 overview and the interpreter/native readers in `src/avm2.cpp` and `src/native.cpp`:

| Opcode | Standard operand bytes | Notes |
| --- | --- | --- |
| `pushbyte` (0x24) | one U8 | Adobe says unsigned byte promoted to int. Do not sign-extend. |
| `pushshort` (0x25) | one U30 | Adobe's original format says U30. This runtime accepts U32 for ASC-4181 producer output, then converts to int32. Keep that producer accommodation explicit. |
| `kill` (0x08), local/pool/slot/multiname index instructions | one U30 | Variable width, not fixed U8/U16. |
| `getscopeobject` (0x65) | U8 in Adobe's overview and Ruffle; U30 in Lightspark and JPEXS | JPEXS FFDec source snapshot `cde1cc2` selects `DAT_SCOPE_INDEX`, defined as `OPT_U30`, and its parser consumes U30; its published p-code list agrees. Ruffle's current `swf/src/avm2/read.rs` consumes `read_u8()` for this opcode and `read_u30()` for adjacent `getouterscope`. Adobe's published form and deployed implementations disagree; shared lineage between Lightspark and JPEXS and an error or omission in Adobe's documentation remain possible. NativeSwfRunner currently reads U8, but does not treat that as empirically settled. BTTD's four observed operands are all index 1, followed by opcode bytes, so they do not distinguish the readers. A discriminating known-good ABC is still needed. |
| `hasnext2` (0x32) | two U30 local indices | Both operands are independently variable-length. |
| `jump`, conditional branches | one S24 | Three bytes, signed little-endian. Base address is the first byte after the operand. |
| `lookupswitch` (0x1B) | S24, U30, then `case_count + 1` S24 | No alignment padding. Offsets are relative to the opcode byte, unlike ordinary branches. |
| `callmethod`, `callstatic`, `callsuper`, `callproperty`, `callproplex`, `callsupervoid`, `callpropvoid`, `constructprop` | two U30 values | Method/name index followed by argument count. Runtime multinames may also consume stack values, but not more bytecode bytes. |
| `newobject`, `newarray`, `construct`, `constructsuper`, `applytype` | one U30 count | Number of stack items / type arguments. |
| `debug` (0xEF) | U8, U30, U8, U30 | Four encoded fields; it is not a single varint. |
| `debugline` (0xF0), `debugfile` (0xF1) | one U30 | Source line or string-pool index. |
| `decrement` (0x93), `increment` (0x91), `negate` (0x90) | none | Do not confuse `decrement` with `declocal` (0x94, one U30). |

JPEXS independently confirms the current branch bases: `AVM2Instruction.getOffsets()` computes ordinary branch targets from the end of the encoded instruction, while `lookupswitch` uses the opcode address. Its parser reads ordinary branch offsets as fixed S24, and reads the switch's default and case offsets as S24 around a U30 case count. The source has bounded compatibility handling for producer aliases such as 0x8A and 0x9A–0x9F. These byte values are not a license to assign standard operand contracts: identify the producer and fixture first. Likewise, opcodes for float/decimal/dynamic-number extensions depend on ABC dialect/version. Some execute as bounded fallback values here; this is recovery behavior rather than full semantics.

### Method decoding rules

1. Read the opcode byte, then read exactly the operands specified for that opcode and ABC dialect.
2. Use a bounded U30/U32/S32 reader that reports truncation and overflow. Do not increment the program counter by a guessed constant for a varint.
3. For multinames with runtime name or namespace components, consume those values from the AVM2 value stack according to the multiname kind. They are not extra instruction-stream operands.
4. Decode a whole method into instruction boundaries before validating branch targets. A branch target must land on an instruction boundary and inside the code vector; a relative offset that looks plausible from the wrong base is still wrong.
5. When an opcode/dialect is unsupported, preserve an explicit diagnostic and bounded fallback or reject the method. Never resume linear decoding at an assumed byte offset.
6. Keep interpreter and native compiler operand readers in sync. Native compilation supports a narrower set and must reject unsupported shapes for interpreter fallback rather than silently consuming different widths.

## NativeSwfRunner implementation notes

- AVM1 execution is in `src/session.cpp`; bytecode/action metadata and SWF parsing live in `src/movie.cpp` and `src/abc.cpp`.
- The AVM2 interpreter is in `src/avm2.cpp`; its native subset/decoder is in `src/native.cpp`.
- The project follows “decode the format first, implement behavior second”: unsupported AVM1/AVM2 operations and SWF tags should remain distinguishable from malformed encodings.
- AVM2 values currently use a numeric representation that does not fully preserve the `int`, `uint`, and `Number` distinctions. Conversion opcodes are implemented, but complete integer overflow and type-check semantics remain open work.
- `constructprop` reads multiname index and argument count as U30, resolves the named property on its receiver, then extracts `__construct`; global fallback applies only when appropriate. This was a lookup bug, not an operand-width bug.
- Save-state input is capped at 20 MiB by project policy; retaining snapshots and offline service behavior is intentional.

## Open audit work

- Expand generated positive/negative fixtures whenever an opcode or unsupported-tag recovery changes. Assert both the decoded endpoint and observable stack/runtime effect.
- Maintain separate lists for standard AVM2, producer-specific aliases, and later/experimental dialect extensions.
- Validate every operand contract against the ABC version and concrete SWF that uses it. Keep direct byte fixtures for variable-length boundaries, signed negative branches, truncation, and malformed tables.
- AVM1 payload descriptions should continue to be filled out from SWF v19 as individual actions become supported; the action-record envelope is not a substitute for each action's payload schema.


Here is the complete technical design specification for the shared core IR and multi-system runtime architecture, covering all six hardware CPU families alongside the Adobe Flash AVM1/AVM2 bytecode frontends.

Multi-System Lowered Virtual Machine (MVM) Architecture & Core IR Specification


1. Architectural Overview

The runtime splits execution into two strict layers: a system-agnostic Core Execution Engine (core) and pluggable System Sessions (*_session). Guest machine code or bytecode is translated ahead-of-time or just-in-time by a frontend Lowerer into a flat, uniform register-based Core IR, which is then executed by an interpreter or compiled to host native machine code (x86-64 / ARM64) and cached as binary artifacts.

+-------------------------------------------------------------------+

|                        Host Runner Shell                          |
|  (Windowing, Audio Output, Input Polling, Differential Harness)   |
+---------------------------------+---------------------------------+
                                  |
        +-------------------------+-------------------------+

        |                         |                         |
+-------v-------+         +-------v-------+         +-------v-------+

|  avm_session  |         |  nes_session  |         |  mac_session  | ...
| (SWF Display, |         |  (PPU, APU,   |         | (Toolbox ROM, |
|  AVM1/2 Heap) |         |  Bus Mapper)  |         |  VIA, Video)  |
+-------+-------+         +-------+-------+         +-------+-------+

        |                         |                         |
+-------v-------+         +-------v-------+         +-------v-------+

| AVM1/2 Lowerer|         | 6502 Lowerer  |         |  68k Lowerer  | ...
+-------+-------+         +-------+-------+         +-------+-------+

        |                         |                         |
        +-------------------------+-------------------------+
                                  |
                                  v
+-------------------------------------------------------------------+

|                   Shared Core Execution Engine                    |
|  - Uniform 64-bit Virtual Register File (R0..R63) + Flags (NZCV)  |
|  - Linear Memory Bus / Fast-Page Table & MMIO Trap Dispatcher     |
|  - Native Code Artifact Cache & Block Invalidation Table          |
+-------------------------------------------------------------------+

Core Design Rules

• Zero Domain Leakage: The Core knows nothing about SWF tags, MovieClips, PPU scanlines, or specific hardware registers.
• Stateless Core Context: All mutable execution state resides in a CoreContext struct passed by pointer, allowing multiple sessions to run concurrently in the same process for differential testing.
• Explicit Control Flow: Basic blocks have single entry points and explicit terminators (JMP, BR_COND, CALL_TRAP, EXIT). Self-modifying code is handled by invalidating cached blocks per guest page/address.


2. Supported Frontend Lowerer Families

Family ID	|	Lowerer Module				|	Target Systems Covered						|	Key Lowering Strategy

FAM_AVM		|	lower_avm1 / lower_avm2		|	Adobe Flash (SWF v1–v10+, AS1, AS2, AS3)	|	Converts stack-based bytecode into virtual registers; resolves constant pools and SWF version coercion rules at lower time; delegates dynamic object lookups and display list mutations to VM_CALL.

FAM_6502	|	lower_6502 / lower_65816	|	Apple I, Apple II/II+/IIe/IIc/IIGS, SNES	|	Maps A, X, Y, SP, P to fixed core registers; parameterizes BCD decimal toggle (disabled on NES 2A03), 13-bit address masking (2600), and dynamic 8/16-bit M/X modes (65C816).
			|								|	Apple III, NES, Atari 2600, C64, PC Engine	|	
			
FAM_68K		|	lower_68k					|	Apple Lisa/XL, Macintosh 128K–Quadra, 		|	Maps D0–D7 and A0–A7 directly to 32-bit core registers; exposes Line-A ($Axxx) and Line-F ($Fxxx) opcodes as VM_CALL traps for Mac Toolbox ROM calls.
			|								|	Sega Genesis, Neo Geo, Saturn (Sound)		|	
			
FAM_Z80		|	lower_z80 / lower_lr35902	|	Game Boy / GBC, Master System, Game Gear, 	|	Maps primary and shadow register pairs (AF/BC/DE/HL and AF'/BC'/DE'/HL') to dedicated core registers; parameterizes IN/OUT port traps vs. Game Boy LDH memory-mapped I/O.
			|								|	Genesis/Neo Geo(Sound), AppleII Z80 SoftCard|	
			
FAM_ARM		|	lower_arm7					|	Game Boy Advance, Dreamcast (AICA Sound)	|	Decodes 32-bit ARM (with 4-bit condition predicates lowered to local branches) and 16-bit Thumb modes into identical IR; handles mode switching on BX.

FAM_MIPS	|	lower_mips					|	PlayStation (R3000A), Nintendo 64 (VR4300)	|	Maps 32 GPRs (R0 hardwired to 0) and explicitly reorders branch delay slots during block construction; lowers COP1 (FPU) and COP2 (GTE) to VM_CALL or native FP ops.

FAM_SH		|	lower_sh					|	Sega Saturn (Dual SH-2), Dreamcast (SH-4)	|	Lowers fixed 16-bit instructions, T-bit condition flags, delayed branches, and MAC loops; maps SH-4 dual-bank FP registers and FIPR vector ops to core FP registers.


3. Core Virtual Machine State (CoreContext)

• General-Purpose Registers (R0–R63): 64-bit wide slots. R0 is hardwired to zero (writes are discarded, reads always return 0, directly accelerating MIPS and simplifying zero-flag/clear patterns). R1–R31 serve as architectural guest registers; R32–R63 serve as compiler temporaries and AVM1/AVM2 virtual stack/local slots.
• Floating-Point / Vector Registers (F0–F31): 64-bit IEEE-754 double-precision slots (usable as 32-bit single-precision floats for MIPS/SH-4 or 64-bit ActionScript Number values).
• Architectural Condition Flags (FLAGS): Dedicated 4-bit condition state (N = Negative, Z = Zero, C = Carry/Borrow, V = Signed Overflow) updated only by explicit *_F ALU instructions so dead flag computations can be eliminated across basic blocks.
• Special Control Registers: PC (Guest Program Counter), CYCLES (Remaining cycle/instruction budget before yielding to session scheduler), and USER_PTR (void* pointing to the active *_session instance).


4. Full Shared Core IR Instruction Set

Every IR instruction is encoded as a fixed 64-bit word (opcode:8, dst:8, src1:8, src2:8, imm32:32) or paired with a 64-bit immediate extension word (MOV_I64), keeping decoding cache-friendly and deterministic.


4.1 Data Movement & Constant Loading

Opcode								|	Operands		|	Semantics								|	Target Use Case
MOV									|	dst, src1		|	dst = src1								|	Register-to-register transfer
MOV_I32								|	dst, imm32		|	dst = sext64(imm32)						|	Sign-extended 32-bit constant load
MOV_U32								|	dst, imm32		|	dst = zext64(imm32)						|	Zero-extended 32-bit constant / address load
MOV_I64								|	dst, [ext64]	|	dst = next_word64						|	64-bit pointer, NaN-boxed AVM value, or double bits
CMOV								|	dst, src1, cond	|	if (eval(cond)) dst = src1				|	Branchless conditional move (ARM predicates, CS ops)
SEXT8 / SEXT16 / SEXT32				|	dst, src1		|	Sign-extend low 8/16/32 bits to 64 bits	|	8-bit (6502/Z80) and 16-bit (68k/65816) signed math
ZEXT8 / ZEXT16 / ZEXT32				|	dst, src1		|	Zero-extend low 8/16/32 bits to 64 bits	|	Register width masking (A & 0xFF, AX & 0xFFFF)
BSWAP16 / BSWAP32 / BSWAP64			|	dst, src1		|	Byte-swap endianness					|	Big-endian (68k, SWF tags) on little-endian hosts


4.2 Integer Arithmetic & Flag Generation

Note: Standard ops (ADD, SUB, etc.) do not touch FLAGS. Variants suffixed with _F update N, Z, C, V for a specified bit-width (w = 8, 16, 32, or 64 encoded in imm32).

Opcode			|	Operands													|	Semantics	Target Use Case
ADD / ADD_F		|	dst, src1, src2, [w]										|	dst = src1 + src2 (updates NZCV at width w)	General addition, address indexing
ADC / ADC_F		|	dst, src1, src2, [w]										|	dst = src1 + src2 + FLAGS.C	Multi-byte arithmetic (6502 ADC, Z80 ADC, 68k ADDX)
SUB / SUB_F		|	dst, src1, src2, [w]										|	dst = src1 - src2 (updates NZCV at width w)	Subtraction, comparisons (CMP = SUB_F R0, a, b)
SBC / SBC_F		|	dst, src1, src2, [w]										|	dst = src1 - src2 - !FLAGS.C	Multi-byte subtraction (6502 SBC, Z80 SBC, 68k SUBX)
MUL				|	dst, src1, src2	dst = src1 * src2 (low 64 bits)				|	Integer multiplication (68k MULU/MULS, ARM MUL, AVM)
MULH_S / MULH_U	|	dst, src1, src2	dst = (src1 * src2) >> 64 (signed/unsigned)	|	High-word multiply (MIPS MULT/MULTU, SH DMULS)
DIV_S / DIV_U	|	dst, src1, src2	dst = src1 / src2 (signed/unsigned)			|	Hardware division (68k DIVS/DIVU, MIPS DIV)
REM_S / REM_U	|	dst, src1, src2	dst = src1 % src2 (signed/unsigned)			|	Remainder / modulo (MIPS HI, AVM ActionModulo)
NEG / NEG_F		|	dst, src1, [w]	dst = -src1									|	Two's complement negation


4.3 Bitwise, Shift & Flag Manipulation

Opcode		|	Operands			|	Semantics										|	Target Use Case
AND / AND_F	|	dst, src1, src2, [w]|	dst = src1 & src2 (updates NZ at width w)		|	Bit masking, TST/BIT (AND_F R0, a, b)
OR / OR_F	|	dst, src1, src2, [w]|	dst = src1 | src2 (updates NZ at width w)		|	Bit setting, flag packing
XOR / XOR_F	|	dst, src1, src2, [w]|	dst = src1 ^ src2 (updates NZ at width w)		|	Bit toggling (6502 EOR, AVM ActionBitXor)
SHL / SHL_F	|	dst, src1, src2, [w]|	dst = src1 << src2 (C = last bit shifted out)	|	Logical shift left (ASL/LSL)
SHR / SHR_F	|	dst, src1, src2, [w]|	dst = (uint)src1 >> src2 (C = last bit out)		|	Logical shift right (LSR)
SAR / SAR_F	|	dst, src1, src2, [w]|	dst = (int)src1 >> src2 (C = last bit out)		|	Arithmetic shift right (ASR)
ROL / ROL_F	|	dst, src1, src2, [w]|	Rotate left at width w							|	68k ROL, Z80 RLC, AVM
ROR / ROR_F	|	dst, src1, src2, [w]|	Rotate right at width w							|	68k ROR, ARM ROR, Z80 RRC
RCL / RCR	|	dst, src1, [w]		|	9/17/33-bit rotate through FLAGS.C				|	6502 ROL/ROR, Z80 RL/RR, 68k ROXL/ROXR
CLZ / CTZ	|	dst, src1			|	Count leading / trailing zeros					|	Bit scanning, fast normalization
GET_FLAGS	|	dst					|	dst = pack(N, Z, C, V)							|	Pushing status register (6502 PHP, 68k MOVE SR)
SET_FLAGS	|	src1, mask			|	Update masked bits of FLAGS from src1			|	Pulling status register (6502 PLP, CLC/SEC/CLV)


4.4 Floating-Point Operations (F0–F31)

Opcode						|	Operands			|	Semantics	Target Use Case
FMOV_TO_GPR / FMOV_FROM_GPR	|	dst, src1			|	Bitwise transfer between R* and F*	NaN-boxing in AVM1/2, MIPS MFC1/MTC1
FADD / FSUB / FMUL / FDIV	|	fdst, fsrc1, fsrc2	|	IEEE-754 64-bit arithmetic	AVM1/2 Number math, N64/SH-4 FPU
FNEG / FABS / FSQRT			|	fdst, fsrc1			|	IEEE-754 unary math	Math.sqrt, Math.abs, SH-4 FSQRT
FCMP						|	fsrc1, fsrc2		|	Compare floats and set FLAGS (Z=eq, N=lt, V=NaN)	AVM1/2 </==, MIPS C.cond.D, SH-4 FCMP
F2I_S / F2I_U				|	dst, fsrc1			|	Truncate double to 64-bit signed/unsigned int	AVM ToInt32, MIPS TRUNC.W
I2F_S / I2F_U				|	fdst, src1			|	Convert 64-bit signed/unsigned int to double	Int-to-Number promotion
F32_TO_F64 / F64_TO_F32		|	fdst, fsrc1			|	Convert single-precision <-> double-precision	MIPS .S/.D, SH-4 single-precision FPU


4.5 Memory Access & Bus Operations

Memory instructions route through a two-tier lookup: a Fast Page Table (direct host pointer array for flat RAM/ROM pages) and a Slow Bus Fallback (invoking the session's read_mmio / write_mmio handler when a page is flagged as I/O, banked, or self-modifying).

Opcode			|	Operands				|	Semantics										|	Target Use Case
LD8_U / LD8_S	|	dst, addr_reg, imm32	|	dst = mem8[addr_reg + imm32] (zero/sign-ext)	|	Byte loads (6502 LDA, Z80 LD, MIPS LB/LBU)
LD16_U / LD16_S	|	dst, addr_reg, imm32	|	dst = mem16[addr_reg + imm32] (zero/sign-ext)	|	16-bit loads (68k MOVE.W, MIPS LH/LHU)
LD32_U / LD32_S	|	dst, addr_reg, imm32	|	dst = mem32[addr_reg + imm32] (zero/sign-ext)	|	32-bit loads (68k MOVE.L, ARM LDR, MIPS LW)
LD64			|	dst, addr_reg, imm32	|	dst = mem64[addr_reg + imm32]					|	64-bit loads (MIPS LD, AVM slot loads)
ST8				|	addr_reg, src1, imm32	|	mem8[addr_reg + imm32] = (uint8)src1			|	Byte stores (6502 STA, Z80 LD (HL), A)
ST16			|	addr_reg, src1, imm32	|	mem16[addr_reg + imm32] = (uint16)src1			|	16-bit stores (68k MOVE.W, SNES 16-bit STA)
ST32			|	addr_reg, src1, imm32	|	mem32[addr_reg + imm32] = (uint32)src1			|	32-bit stores (68k MOVE.L, ARM STR, MIPS SW)
ST64			|	addr_reg, src1, imm32	|	mem64[addr_reg + imm32] = src1					|	64-bit stores (MIPS SD, AVM slot stores)


4.6 Control Flow, Traps & Scheduler Yielding

Opcode		|	Operands				|	Semantics																								|	Target Use Case
JMP			|	target_ir_idx			|	Unconditional intra-block / intra-function jump															|	Loops, BRA, JMP
BR_COND		|	cond, target_ir_idx		|	Branch to target_ir_idx if FLAGS satisfies cond (EQ, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE)|	All conditional branches across 6502, 68k, Z80, ARM, MIPS, SH
JMP_GUEST	|	addr_reg				|	Exit current block and dispatch to guest PC = addr_reg													|	Indirect jumps (6502 JMP ($FFFC), 68k RTS, ARM BX, MIPS JR)
VM_CALL		|	dst, trap_id, arg_reg	|	Invoke session->on_vm_call(USER_PTR, trap_id, arg_reg) and store return in dst							|	AVM1/2: GetVariable, CallMethod, ToNumber, NewObject, display list updates. Hardware: Mac Line-A Toolbox traps, PS1 GTE COP2, Z80 IN/OUT ports, BIOS HLE.
SYNC_CYCLES	|	cost_imm32				|	CYCLES -= cost_imm32; if CYCLES <= 0, save PC and yield to session										|	Cycle-accurate PPU/APU interleaving (NES, SNES, GB) and Flash infinite-loop script timeouts
EXIT		|	reason_imm32			|	Immediately exit core execution loop with status code													|	End of DoAction frame script, CPU HALT/STOP, breakpoint hit


5. Lowering Examples Across Contrasting Targets

Example A: MOS 6502 (ADC #$10 on NES — Decimal Mode Disabled)

text
; Guest 6502: ADC #$10  (R1 = A, R2 = X, R3 = Y, R4 = SP)
ADD_F   R1, R1, #0x10, width=8   ; Wait: ADC includes carry!
; Actual lowered sequence:
ADC_F   R1, R1, #0x10, width=8   ; R1 = (R1 + 0x10 + C) & 0xFF, sets N, Z, C, V
SYNC_CYCLES 2                    ; 2 CPU cycles
Use code with caution.

Example B: Adobe Flash AVM1 (ActionAdd2 — SWF 5+ Dynamic Addition)

text
; Guest AVM1: Pop b (R33), Pop a (R32), Push (a + b) (R32)
; Fast-path check: both operands are NaN-boxed 32-bit integers
AND     R34, R32, #0xFFFF000000000000
CMP_EQ  R34, #0xFFF1000000000000     ; Check integer tag
BR_COND NE, slow_path_vm_call
AND     R35, R33, #0xFFFF000000000000
CMP_EQ  R35, #0xFFF1000000000000
BR_COND NE, slow_path_vm_call

; Fast path: native 32-bit signed integer add with overflow check
ADD_F   R36, R32, R33, width=32
BR_COND VS, slow_path_vm_call        ; Fallback to double/string on 32-bit overflow
OR      R32, R36, #0xFFF1000000000000 ; Re-box integer result
JMP     done

slow_path_vm_call:
; Pack R32 and R33 into arg frame R37 and delegate ECMA-262 coercion to avm_session
VM_CALL R32, TRAP_AVM1_ADD2, R37
done:
Use code with caution.

Example C: Classic Macintosh 68000 (_NewPtr Toolbox Trap $A11E)

text
; Guest 68k: DC.W $A11E  (D0 = byteCount, returns pointer in A0)
MOV_U32 R32, #0xA11E
VM_CALL R8, TRAP_MAC_ALINE, R32      ; R8 = A0; session reads D0 from CoreContext and executes ROM/HLE
Use code with caution.

6. Artifact Cache & Invalidation Design

• Deterministic Cache Key: (SessionTypeID, GuestBaseAddress, GuestCodeHash64, LowererConfigFlags).
• Page-Level Write Protection: Each 4 KB guest memory page tracks a has_cached_code bit. When a guest ST8/ST16/ST32/ST64 hits a page with has_cached_code == 1, the core invalidates cached blocks overlapping that page—handling self-modifying 6502/68k code and dynamically loaded SWF clips without runtime overhead on normal RAM writes.
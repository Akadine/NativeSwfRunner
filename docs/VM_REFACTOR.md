# Shared VM Refactor

## Target structure

Each bytecode front end owns file-format and dialect rules. The SWF front end
decodes AVM1 records and ABC instructions, applies the source version's operand
and coercion rules, and lowers supported operations into a canonical VM
instruction plus explicit operands. A future NES front end can use its own
schema and lower CPU instructions into the same portable operations where the
semantics match.

The shared VM should own stack storage, instruction sequencing, branch
plumbing, and operations whose behavior is genuinely common. A host interface
should own system behavior such as AVM timelines, display objects, input,
sound, and NES hardware. Source provenance remains attached to each lowered
instruction for diagnostics and deterministic compatibility decisions; it must
not become a per-opcode version check in the common dispatch loop.

Dialect differences stay explicit. For example, AVM1's version-dependent
numeric coercion and AVM2's value conversion are policies supplied by their
front ends or hosts. They should not be erased to make an operation appear
portable. Branch offsets also need normalization only after the front end has
validated each dialect's branch base and target boundaries.

## Current migration state

The current Flash runtime host is `AvmSession` (`src/avm_session.*`), keeping
AVM-specific ownership explicit. Future AVM3 or NES hosts can use separate
`avm3_session*` and `nes_session*` units rather than growing a generic session
class across unrelated systems.

`Avm1Program` currently caches decoded action records, including loaded child
movie frame scripts. Its key combines SWF version and a compact content hash;
cache hits compare retained source bytes as well, so collisions cannot return a
different program and lookups avoid copying the whole action block. A bounded
16-slot direct-mapped hot cache first checks shared `QByteArray` storage and
SWF version, bypassing the full-block hash for repeated frame-script lookups;
the content-hash lookup remains the fallback. Each
`ActionRecord` now carries a `VmInstruction` with source family, SWF version,
source opcode, and byte offset. JSON operand shapes are consumed during decoding
and no longer retained on each runtime action record. AVM1 Pop, PushDuplicate,
StackSwap, Push, Jump, and If lower to canonical operations. Push literals are
decoded once; register and constant pool operands remain dynamic references.
AVM1 branch targets are resolved to
instruction indices once when the action block is decoded, removing the
repeated linear boundary search and relative-offset decode from the common
resolved-branch path. Both main and nested executors jump directly by the
compiled instruction index through a shared VM branch helper, while the
front ends retain unresolved-target diagnostics; the helper also normalizes
branches beyond the block to its end for both main and nested AVM1 execution.
AVM1 `ActionIf` string coercion is shared as a version policy, so nested and
main scripts apply the same SWF 4–6 numeric rule and SWF 7+ nonempty-string rule.
The shared VM owns branch dispatch and conditional polarity for AVM1 `If`, ABC
`IfTrue`, `IfFalse`, and comparison branches. Each front end supplies its
condition and a callback that applies its own validated target.
Version-gated ActionPush forms in SWF 1–7 are validated by their profile before
dispatch, so those decoded movies no longer repeat the SWF version check or
operand parsing inside each Push execution. Both the main and nested AVM1
executors use the shared decoded Push executor, which asks the source runtime
to load dynamic register and constant-pool operands; nested scripts also reuse
their Movie's bounded program cache. AVM1 opcode and call tracing flags are
sampled once at action-block entry so CallFunction and CallMethod do not query
the environment on every dispatch. AVM2 trace flags and property filters are
sampled once at method entry instead of at individual opcode sites.
Version checks still present in AVM1 execution are semantic policies such as
legacy numeric coercion and boolean result type. The residual ActionPush
availability/type checks are fallback validation for synthetic records without
resolved schema metadata; decoded SWFs take the profile validation path.
Main and nested AVM1 executors send canonical instructions to one templated
shared-VM dispatcher for Pop, Duplicate, Swap, PushValues, Jump, BranchIf, and
unary/binary value operations; the latter use a front-end policy callback.
Ordinary source-specific actions bypass it and go straight to their dialect
switch. Register and constant-pool reads, condition coercion, branch target
updates, and error reporting remain explicit callbacks.
The decoder also stores a compact action-validation result. Valid schema-backed
records take one hot-path check; synthetic records retain the old field-based
fallback validation.
ABC null, undefined, Boolean, NaN, byte, short, string, integer, unsigned
integer, and double pushes lower to an inline canonical PushLiteral operation;
the ABC front end still decodes operands and resolves constant-pool values.
Existing float, decimal, float4, and namespace fallback pushes use the same path.
These cases are grouped in the main opcode switch, avoiding a separate literal
predicate on every ABC instruction.
ABC operand readers retain the original method byte array plus a cursor offset
instead of constructing a `QByteArray::mid()` slice at each operand decode.
`VarintReader` now reads U30/U32 operands through a non-owning reference to
that method array, avoiding an implicitly shared `QByteArray` copy and its
refcount updates for each of the 50 operand-reader sites. Its cursor stays
relative to the operand start, preserving existing PC advancement. Both it and
the general-purpose `Reader` use the same bounded varint decoder, keeping
truncation and oversized-operand behavior aligned.
ABC methods now build an immutable instruction-span stream with each source
opcode, canonical operation kind, operand start, and next instruction offset.
A byte-offset index distinguishes instruction starts from bytes inside
operands. The interpreter fetches opcode metadata from that stream, and
ordinary dispatch advances to the stream's predecoded next offset. Sequential
execution advances an instruction cursor without re-indexing the byte-offset
map; resolved branches set the cursor from their cached target index, while
unresolved and non-boundary targets resynchronize through that map. Up to four
scalar operands (U30/U32, U8, or S24) are retained on the instruction; pool
pushes, property/local/scope operations, and calls read these values rather
than reparsing their varints during execution. AVM1 keeps its pre-resolved
instruction-index branches. ABC ordinary branch destinations and
`lookupswitch` table destinations are resolved during stream construction to
instruction indices. Ordinary branches also retain a byte offset because the
current dispatch loop advances by byte offset. Targets inside operands retain
the established bytecode fallback; invalid ordinary branches and switch
destinations retain their front-end recovery behavior. Non-traced ordinary
branches skip runtime S24 decoding, and switch selection uses the cached target
index. Trace mode still reads ordinary branch offsets for diagnostics. Known
operand formats are bounded during stream construction; if an operand layout
cannot be decoded, the method stays on the established bytecode path. Producer wide
slot/local/scope forms and the float4 pool push are included. The retained
cache is bounded to 4,096 methods and 16 MiB of instruction metadata per
interpreter. Methods that cannot fit the per-program metadata budget or arrive
after the cache is full use the existing bytecode path; a stream that fits its
per-program budget but not the remaining cache space can run uncached. The
shared VM still handles canonical stack, branch, local, and value operations
through existing helpers. Common canonical dispatch reads its instruction by
reference from the immutable stream instead of copying the operand-bearing
record on each execution; source operand reads reuse the active record rather
than re-indexing the byte-offset table. Bytecode fallback reuses a
method-invocation-local record.
ABC `kill`, `getlocal`/`setlocal`, compact local forms, scope loads, and global
scope loads now lower to canonical `ClearLocal`, `LoadLocal`, `StoreLocal`,
`LoadScope`, and `LoadGlobalScope` operations. The shared dispatcher routes
them through frame/scope helpers; the AVM2 front end retains lazy local
materialization, encoded-index bounds, scope-stack lookup, and `kill`'s
out-of-range no-op. `pushscope`, `pushwith`, and `popscope` also lower to
canonical frame operations and enter the same dispatcher; AVM2 retains scope
object boxing and its scope-underflow error.
ABC `inclocal`, `declocal`, and integer producer spellings lower to a
canonical `UpdateLocal` operation. Their register index comes from the cached
instruction operand. The shared helper applies the update, while AVM2 retains
local allocation and index bounds and supplies its number conversion and
signed integer result policy.
ABC `getslot`/`setslot`, including the wide producer spellings, now lower to
canonical `ReadSlot`/`WriteSlot` operations. Shared execution owns their
receiver/value pop order and result placement; AVM2 retains object validation
and its slot-property representation. `getglobalslot`/`setglobalslot` use the
same helper with global-object callbacks and their distinct stack effects. All
slot indexes are read from the cached U30 instruction operand.
ABC `pop`, `dup`, and `swap` now use the shared instruction dispatcher. The
shared stack executor preserves AVM2's empty-`dup` behavior while AVM1 retains
its own underflow behavior. ABC inline and pool-backed literal pushes also use
the dispatcher; operand and pool validation remains in the AVM2 literal policy.
ABC `newarray` lowers its decoded element count into `ConstructArray`; the VM
pops each operand directly into the AVM2-created array, which retains index
ordering and object semantics without a temporary element buffer. `newobject`
uses `ConstructObject` to pop counted name/value pairs in source order while
AVM2 retains name coercion and property assignment. Counted AVM2 call arguments
use one shared reverse-pop helper to restore source argument order. AVM1
`CallFunction`, `NewObject`, and `CallMethod` use a companion shared helper that
preserves their top-of-stack-first argument order after source-level count
validation.
AVM1 `GetURL2` also uses a shared two-operand pop helper; AvmSession retains the
payload flags and the offline-request diagnostic policy.
AVM1 Add/Subtract/Multiply/Divide, Modulo, Add2, BitAnd/BitXor,
Equals/Less/And/Or, StringEquals, StringAdd/StringLess,
Less2/Equals2/StrictEquals/Greater/StringGreater, Not, StringLength,
MBStringLength, ToNumber/ToString, ToInteger, TypeOf, Increment, and Decrement
now lower to canonical unary/binary operations in both the main and nested
action executors. TypeOf keeps MovieClip classification in a runtime callback.
AVM1 `GetVariable`/`SetVariable` now lower to `LoadVariable`/`StoreVariable`;
the shared VM applies their pop/push order while main and nested runtimes keep
their distinct scope lookup and storage policies in host callbacks.
`GetMember`/`SetMember` similarly use canonical property operations and preserve
the main runtime's MovieClip/display-property policy behind callbacks.
AVM1 `GetProperty`/`SetProperty` also lower to canonical display-property
operations. Shared execution owns the target/index/value pop order and read
result placement; the AvmSession callback retains target resolution, index
validation, writable-property mapping, and optional display tracing.
`DefineLocal` and `DefineLocal2` now share canonical local-definition stack
handling; AVM1 retains name coercion, active-function-scope insertion,
existing-global checks, and variable storage policy.
AVM1 `Enumerate` and `Enumerate2` share canonical operand selection; variable
name resolution, the undefined end sentinel, and MovieClip property filtering
remain in the AvmSession policy.
AVM1 `GetTime` also enters the VM as a host-clock read; the AvmSession supplies
monotonic elapsed milliseconds and the VM places the result on the stack.
AVM1 `WaitForFrame` and `WaitForFrame2` share frame-wait stack handling; the
AvmSession retains operand-shape checks and its fully-loaded offline readiness
policy.
The shared member helpers now own dynamic get/set/delete name conversion and
stack ordering for AVM1 members plus ABC `setpropertylate` and
`deletepropertylate`; each front end retains its object lookup, validation,
write, and removal policies.
ABC `deleteproperty` also uses a canonical `DeleteProperty` operation: the VM
pops the receiver and places the Boolean result, while AVM2 validates the
multiname index/object and removes the resolved property.
ABC `getsuper`/`setsuper` use canonical indexed named-property operations; the
shared helper owns receiver/value pop order and result placement, and AVM2
retains multiname bounds and object validation.
ABC `setproperty`/`initproperty` also lower to `WriteProperty`; shared
execution owns their value/receiver order and preserves the existing
empty-stack defaults through AVM2 callbacks. AVM2 keeps property resolution,
tracing, and text-field updates in the host policy.
ABC `getproperty` now lowers to `ReadProperty`; shared execution owns receiver
pop and result placement, while AVM2 retains namespace stripping, built-in
string/XML/JSON lookup behavior, display-object properties, and diagnostic
tracing. Special-object reads return their value to the evaluation stack like
ordinary `getproperty` reads.
AVM1 `ActionReturn` and ABC `returnvalue`/`returnvoid` now use shared VM frame
termination. The VM extracts or clears the operand stack; AVM1 stores the
value in its active function return slot, and AVM2 returns it from the method.
Nested AVM1 frame scripts still reject `ActionReturn` because they have no
function-return frame.
The ABC opcode map keeps `pushwith`/`popscope` in their frame-operation slots
and leaves `callsupervoid`/`callpropvoid` source-specific; AVM1 variable action
numbers are not reused as ABC classifications.
SWF 5+ `StoreRegister` lowers its validated U8 register index into the cached
instruction and stores the stack top without consuming it through the shared
runtime callback.
`ActionConstantPool` strings are decoded into immutable instruction operands
when the action program is built. Repeated frame and function execution now
replaces the active pool from cached strings instead of rescanning and decoding
the source payload on each pass; constant-pool scope remains owned by the AVM1
runtime.
AVM1 `NextFrame`, `PreviousFrame`, `Play`, and `Stop` actions now lower to a
canonical timeline host operation. Main execution keeps root navigation and
child timeline state in its callback; nested child scripts retain their local
frame advancement and parent-driven Play/Stop policy there.
`GotoFrame` caches its decoded U16 target, while `GotoLabel` and `SetTarget`
cache their decoded strings in the action program. `SetTarget2` enters the same
canonical navigation host operation with its target supplied dynamically from
the operand stack. `GotoFrame2` also lowers to navigation; shared execution
owns its dynamic frame-operand pop while AvmSession validates flags and retains
scene-offset and root-target policy. The main runtime keeps root/child
navigation and target resolution policy, and nested execution resolves labels
against its owning child movie and updates its local target path.
The main and nested AVM1 runtime callbacks switch directly on the canonical
opcode to select register, pool, member, variable, or initializer behavior,
avoiding the previous sequence of unrelated helper probes for each operation.
This dispatch cleanup is static only and has not been benchmarked.
The AVM2 canonical runtime callback now selects its local, scope, construction,
member, and slot host policies in one `VmOpcode` switch instead of sequential
opcode predicates. The expected dispatch benefit has not been benchmarked.
The shared local, scope, value, member, and slot helpers also select their
operation kind with direct switches rather than ordered predicate chains.
Their combined performance effect remains unmeasured.
AVM1 `Trace` now enters the same runtime-operation callback and consumes its
value through the main or nested runtime's trace logger.
AVM1 `RandomNumber` also uses a canonical host operation; the main runtime
uses the shared AVM1 helper to pop the bound and push its result, with its
session-seeded PRNG in a host callback. Nested execution retains its existing
unsupported-action result until that interpreter has its own random-state owner.
`StopSounds` now enters a canonical audio host operation that queues the
existing stop-all event in both the main AvmSession and nested interpreter sound
queues, which the AvmSession drains to the audio host.
StringExtract and MBStringExtract use a shared ternary stack helper
with the AVM1 evaluator retaining their ToInt32, one-based start, clamping, and
negative-count-to-end rules. The shared VM handles operand extraction
and result placement; an AVM1 policy helper preserves legacy numeric coercion,
SWF 1–4 Boolean results, unordered Less2/Greater results, and the legacy
divide-by-zero string. Add2 retains AVM1 primitive conversion, while modulo and
bitwise operations retain their source coercion rules. AVM1 arithmetic policy
dispatch selects Add/Subtract/Multiply/Divide directly in the opcode switch to
avoid repeated per-operation comparisons; it is unbenchmarked. AVM1 `InitArray`
and `InitObject` now lower to canonical operations. The shared
initializer helper owns count popping, bounds checks, and element/name-value
pop order, while both main and nested runtimes keep number coercion, object
creation, array index semantics, property-name conversion, and diagnostics in
their AVM1 callbacks.
ABC arithmetic, bitwise, equality, relational, membership, binary type-test, `concat`,
`nextname`, and `nextvalue` handlers also share binary operand pop order while
retaining AVM2 semantics. AVM2 `hasnext` uses canonical `BinaryExpansion`
dispatch with a 2-in/3-out stack shape; its index and collection-length rules
remain in the AVM2 evaluator.
Property and dictionary lookup for `in`, plus type inheritance checks for
`instanceof`, `istypelate`, and `istype`, remain in the AVM2 policy callback.
Wide producer spellings (`0xe9` and `0xea`) lower to the same canonical binary
operations as their standard forms.
ABC arithmetic/value operations and supported no-operand conversion/coercion
opcodes now lower to canonical `UnaryOperation`/`BinaryOperation`
instructions. Standard and wide integer, unsigned, number, Boolean, and string
conversions share unary stack handling, as does `typeof`; `astypelate` shares
binary operand handling. Operand-bearing `negate_p`
and `add_p` through `modulo_p` also use the shared operation path after the
AVM2 front end consumes their number-context operand. `istype` and its wide
producer spelling similarly carry the decoded type-name index as a canonical
immediate. The shared VM core extracts value operands and pushes the result,
while the AVM2 front end evaluates ABC coercion and operator policy. The binary
policy dispatch now selects by a single opcode switch rather than a sequential
predicate chain; integer, bitwise, relational, and number-context opcode groups
also use direct switches within their families. This is unbenchmarked. Other
operand-bearing operations remain in the AVM2 switch. Integer
add/subtract/multiply variants (`add_i`,
`subtract_i`, and `multiply_i`) also use canonical binary dispatch. The AVM2
integer add/subtract/multiply/increment/decrement/negate operations explicitly
wrap their result bits to signed 32-bit values before returning to the numeric
AVM value representation. AVM2 ToInt32/ToUint32 coercion now maps non-finite
values to zero and wraps finite operands modulo 2^32, with direct conversions
for the common in-range values. Integer conversions and bitwise operations use
these helpers as well. `sxi1` now sign extends its low bit to `-1` or `0`,
matching the documented sign-extension behavior. The conversion follows
[ECMA-262 7.1.6/7.1.7](https://tc39.es/ecma262/2026/multipage/abstract-operations.html), referenced
by Adobe's AVM2 instruction descriptions. The AVM1 migrated operations use the
same core with their own source-version policy callback.
The AVM2 evaluation stack uses a capped reserve hint from the method's declared
`maxStack`, and invalid jump/conditional targets recover by ending the method
before the next dispatch can read outside its bytecode.

Methods with a valid immutable instruction stream now dispatch canonical unary
and binary value operations before entering the source-opcode switch, advancing
to the cached `nextOffset` for operand-bearing forms. Methods without a valid
stream retain the bytecode fallback. This removes a source-opcode switch from
the indexed value-operation path; the performance effect and behavior remain
unmeasured pending focused runtime validation and a controlled benchmark.

This is an initial migration slice, not a completed shared VM. Most AVM1
actions and many ABC operations still execute in their dialect-specific
switches. The ABC stream decodes up to four bounded scalar source operands per
instruction, but most operand values are not yet represented by typed
canonical arguments. Ordinary branch and `lookupswitch` destinations now cache
instruction indices when they land on instruction boundaries; the raw source
offset path remains for non-boundary targets. Canonical local operations route
through the shared dispatcher while AVM2 keeps local-frame policy in its
callback. The current Fedora Ninja build compiled all 10 targets, including the
runner and `runtime-tests` executable, after these changes. The stack/provenance,
unary/binary operand-order, local-operation, branch-polarity, ABC
comparison/table-branch, branch-resolution/shared-dispatch, ABC
out-of-range/truncated-branch, focused reader-offset/program-cache, and SWF
4–7 schema assertions are present but have not been run. This is compile
evidence only, not behavioral validation.
The branch lookup, bytecode reader, AVM1 cache-key, ABC instruction-stream,
local-operation, slot-operation, and property-operation changes have not been
benchmarked. The ABC stream, slot-operation, property-operation, AVM1
display-property, and shared return-flow changes compile but remain unverified
at runtime. The indexed ABC property read/write paths still need stack,
namespace, and special-object checks.

`--benchmark` now reports elapsed `advance()` and `renderFrame()` time
separately, plus simulation ticks, validated AVM1 action-record dispatches, and
interpreted ABC opcode dispatches (including nested SWF runtimes). The counters
are opt-in and only enabled by benchmark mode. They add a small per-instruction
conditional to measured interpreters, so compare runs made with the same
instrumentation; ordinary playback leaves the counters disabled. Native
compiled method instructions are not counted. Loading and initial nested
timeline setup happen before the benchmark enables counters.

## Migration order

1. Run focused tests for the schema/program cache, offset Readers, shared AVM1
   dispatcher and stack operations, and canonical branch changes. The current
   source compiles in Fedora; runtime checks are still pending.
2. Validate canonical ABC control flow with out-of-range and malformed target
   tests. Keep operand decoding and branch-base validation in each front end.
3. Move common stack, arithmetic, comparison, and control-flow execution into
   the shared VM while giving dialect-specific conversions and host calls
   explicit callbacks.
4. Decode the remaining ABC operand values into explicit canonical arguments
   and verify the cached instruction-index branch destinations. Compare runtime
   behavior against the bytecode interpreter before removing duplicate paths.
5. Measure simulation ticks, executed instructions, and render frames
   separately at 1× against Ruffle. Do not treat render FPS as game-tick rate
   or claim a speedup without the controlled comparison.


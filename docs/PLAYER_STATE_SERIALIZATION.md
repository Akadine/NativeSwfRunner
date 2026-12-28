# Engine-local runtime state snapshots

**Status: partial Ruffle AVM1 integration; full runtime serialization is not implemented.**

## Goal

Saving and loading a state must preserve the current runtime state, not replay
the inputs that produced it. NSR and Ruffle may use different on-disk formats.
The requirement is that loading an engine's own state file restores the game
and its continuation; files do not need to be interchangeable or byte-identical.
Probe route recording and replay remain separate features.

## Runner control-plane contract

Each engine worker exposes the same operations while retaining its own opaque
state format. Save/load are control-plane operations that freeze execution:

```text
saveState(path)
loadState(swf_path, state_path)
```

On `saveState`, the runner pauses the engine first, then snapshots at the
boundary before the next SWF frame runs. After the file is committed, it
automatically returns to the prior live control state: a running game continues
without a user resume command, while a game that was already paused remains
paused. The saved file records the frozen boundary.
On `loadState`, the engine loads the original SWF while paused, restores mutable
runtime state from its own file without executing a frame, resets derived render
surfaces, forces a fresh render, then transitions the runner to running at the
saved next-frame cursor. For checkpoint N, save happens before frame N is
executed; `start_tick: N` means the first frame to execute after load, not a
count of frames to replay.

The route workflow is two-pass. A generation pass runs the full route through
the boundary before N and asks each worker to save its own file, for example
`checkpoint_1200.nsr.state` and `checkpoint_1200.ruffle.state`. It emits a
`checkpoint_1200.route` containing the SWF path/hash, `start_tick: 1200`, both
opaque state paths, and only input events whose tick is at least 1200. A fast
probe pass loads the route and SWF, passes each engine its own state file, and
starts at N without replaying earlier ticks; it executes the tail and captures
opcode traces/screenshots as usual.

In the GUI, `Ctrl+S` saves the selected slot and `Ctrl+L` loads it. `Ctrl+R`
starts input recording through the same Run-menu action (including its SWF
restart and file selection), `Ctrl+O` invokes File → Open SWF, and `Ctrl+U`
invokes File → Unload. The separate Replay Inputs menu action, when
implemented, will have no hotkey.

## Ruffle `Player` boundary

Ruffle's `Player` owns host backends (render, audio, navigation, storage, UI,
video, locale, and logging) and a `gc-arena` root. The root contains the SWF
library and stage/display tree, AVM1 and AVM2 heaps, action queues, timers,
input and mouse state, loaders, shared objects, audio/stream managers, sockets,
connections, orphan state, dynamic GC roots, and post-frame callbacks. A
`Serialize` derive on `Player` is neither sufficient nor safe: GC references
must be represented as stable IDs and rebuilt in a new arena, while host
backends and self-references must be reattached rather than serialized.

The public API should be versioned and engine-owned, for example a
`PlayerState` value plus `Player::save_state` / `Player::load_state`. The state
must identify the source SWF by hash and reject mismatches. Capture and restore
are restricted to an execution boundary between frames, with no active bytecode
activation. This avoids having to persist an AVM evaluation stack, scope chain,
and live call frames.

For Ruffle's GC graph, the file representation needs stable `NodeId`s for
`Gc`/`GcWeak` references. Save walks every semantic root (stage, AVM globals and
activations, timers, input, audio/streams, loaders, external-interface queues,
and dynamic roots), emits node records, then emits references by ID. Restore
validates the records, allocates typed nodes through the arena's supported
constructors, populates fields and cross-references in a second pass, and
rebinds weak references. This is a logical two-pass graph reconstruction, not
raw pointer copying or uninitialized-memory shells.

The snapshot must preserve deterministic roots: the AVM1 RNG's original seed and
draw count (restored by replaying the shared LFSR transition), a virtual elapsed
clock for `getTimer`, wall-clock milliseconds elapsed since movie start, frame
scheduler/accumulator state, pending timers and remaining deltas, shared-object
flush state, loader completion state, queued input/actions, and sound-instance
offsets/transforms. Wall-clock elapsed time is stored as an offset and rebased
on load; it must not reset merely because a new process-local monotonic clock
started. GPU resources, tessellation,
glyph atlases, and audio-device buffers are derived/host state and should be
rebuilt from movie assets and semantic state. Any pending operation that cannot
be safely rebound must produce an explicit save error; dropping it would not be
a full snapshot.

NSR and Ruffle should first ship independent engine-native state formats. A
canonical semantic export for cross-engine diffing can be a later layer; it is
not required for an engine to reload its own file. Directly injecting one
engine's internal snapshot into the other is a separate compatibility project.
NSR does not need a whole-runtime conversion to flat slot-map handles first:
stable IDs can be a serialization-layer mapping over its existing graph. A
handle-based runtime refactor would be much broader than this feature.

## Current implementation status

The GUI has six persistent NSR state slots and the requested shortcuts. NSR
`saveState` pauses, writes the native state, then restores the live runner's
prior pause state; loading opens the original SWF without a warm-up frame,
restores the native state paused, primes rendering, and resumes. Runtime tests
cover continuation after save and the restored worker's first frame.

Ruffle core provides a versioned scalar header, a stable NodeId interner, a
validated cycle-safe archive builder, and a generic two-pass restore path.
The header stores the AVM1 RNG's original seed and draw count, and restore fast
forwards the shared LFSR transition rather than serializing an engine-internal
state value.
Ruffle's archive schema is version 5 and scalar-header schema is version 3;
older checkpoint schemas are rejected. Version 5 carries AVM2 domain registry
IDs, liveness and parent IDs, plus weak TranslationUnit IDs and owning domains.
TranslationUnit IDs are assigned in load order; restore checks that the target
Player has matching registries before restoring the supported AVM2 object
graph. A target method resolver now accepts `(unit_id, method_index,
is_function)` and is used to restore FunctionObject executables from target
TranslationUnits before graph edges are filled.
Production codecs cover AVM1 `MovieClipReference`, AVM1 values,
plain script objects/Array markers, MovieClip/Button/EditText wrapper properties,
bytecode-backed AVM1 function objects, and captured closure scopes. A core-level
AVM2 prototype now encodes values and cold-restores plain Object/Array subgraphs
with dynamic properties, sparse array holes, cycles, and typed shells built from
target Object/Array classes. Each AVM2 Player also assigns weak IDs to its
player-global and stage domains, then registers created ApplicationDomains in
creation order; a cold test pins ID lookup and parent links. Domain IDs are
serialized as metadata, but absent domains are not reconstructed yet. A
two-phase FunctionObject codec embeds the scope helper and restores captured
scope values, `with` flags, target domain identity, optional bound receiver,
ABC-backed bound-superclass identity, dynamic properties, and attached
prototypes. Superclass references use target TranslationUnit/class indexes, not
process pointers. A cold cross-Player test pins scope/receiver identity, the
playerglobal superclass, custom base-prototype overrides, and the function-prototype `constructor` cycle.
ABC-backed custom ScriptObject instances restore from target TranslationUnit
and class indexes, including inherited vtable slots, dynamic properties, and
supported prototype edges. Classes using non-ScriptObject allocators and
mutations to `ClassObject.prototype` remain unsupported. Prototype edges on
plain Object/Array/FunctionObject and custom ScriptObject nodes restore when
the referenced prototype object is supported. Loaded application Script globals are now additional roots keyed by target
TranslationUnit/script index; slot/property state and the initialized guard are
restored without invoking initializers. ClassObject references alias target
classes and preserve supported static slots/properties. Script globals whose
reachable values are unsupported are omitted by preflight, so full application
global coverage remains incomplete. Player-global scripts are reconstructed
from the target Player bootstrap. This AVM2 coverage is still exposed through
the rooted-object archive seam, not yet integrated into one full Player archive
or the worker checkpoint protocol. Domain topology is validated but absent
domains are not recreated. Native built-in callables reachable
through global/prototype paths are rebound from the target Player; distinct
runtime-created wrappers with matching executable identity point to those
canonical nodes. Native implementations absent from the target alias graph and
other native wrappers remain unsupported. `Player`
exposes AVM1 object-subgraph and
`snapshot_avm1_runtime_archive`/`restore_avm1_runtime_archive` APIs. The
archive stores AVM1 interpreter values/scalars and added, changed, and deleted
bindings in both AVM1 global environments. Its display-list manifest includes
child-index paths, character ID, depth, name, visibility, matrix, MovieClip
playhead state, and supported per-instance AVM1 wrapper objects. Restore can
allocate missing library-backed display children after SWF preloading, remove
live children absent from the saved tree, reapply saved render-index order,
scalar display properties, MovieClip timeline cursors, and AVM1 pending-removal
flags/depths; the container pending-removal cache is derived after restore. The
cold subprocess probe verifies a delayed child survives restore and is retired
at the next frame. Full unload-handler side effects and some lifecycle conflicts
remain unsupported.

The Ruffle headless worker supports `stateSlot`, `saveState`, `restore`, and
startup `--stateFile`; replies mark these states `partial: true`. Startup
preloads SWF definitions and restores before executing a frame. It can allocate
missing display objects from the saved SWF, rebind supported wrapper properties,
restore bytecode-backed AVM1 function objects/captured scopes, and resolve native
callables through global/prototype paths. Other native wrappers, unmatched native
implementations, AVM2 roots in the worker archive, and other runtime roots remain
unsupported; some
unhandled display-tree lifecycle mismatches are rejected. Pending AVM1 unload
flags and negative depths are restored without dispatching unload again; a cold
second-Player probe checks that the node retires at the next frame. This is
no-frame restore for the supported subset, not full-runtime serialization. A
cold second-Player fixture verifies AVM1 function/scope restoration
and invocation; the worker's debug-only `callFunction` command is available for
subprocess probes. `tests/ruffle_state_subprocess_tests.py` mutates and verifies MovieClip, Button, and nested EditText wrapper properties, then invokes root-scoped functions in cold second Players. Before saving, a debug command creates a distinct native `FunctionObject` from `Math.sin`'s executable, adds mutable own state, and stores it on the root; restore rebinds the wrapper through a canonical target-player alias without archiving a Rust code pointer. The same tests cover removal of `winLabel`, a frame-2 EditText replacing the startup Button at occupied depth 1, reordering duplicate-character siblings, and a pending AVM1 unload that retires at the next frame. A SWF v5 probe covers a cyclic Object/Array graph, custom constructor prototype, a stored local function scope with its `SuperObject` edge, and non-closure target lookup. Full unload-handler side effects, native implementations absent from the target alias graph, AVM2, and broader runtime roots remain unsupported.
## Acceptance tests

For each engine independently: run a fixture to a chosen frame boundary, save,
capture its observable state and continuation, restart the movie, load that
engine's file, then verify the same state and continuation (including
frame/timer data, RNG-dependent behavior, input handling, and stage rendering).
Cross-engine serialization bytes are not compared. Probe input recording/replay
tests must remain separate from these snapshot tests.

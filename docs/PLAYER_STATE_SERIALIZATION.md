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
Ruffle's archive schema is version 7 (schema 5 and 6 reads remain supported) and scalar-header schema is version 3;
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
from the target Player bootstrap. DateObject and RegExpObject values reached from supported Script globals
preserve their intrinsic state (timestamp or pattern/flags/last-index), own
properties, slots, and custom prototype edges. DictionaryObject preserves strong
object-key identity, cycles, values, slots, and prototype edges; weak-key mode
remains unsupported and archives with `weak_keys:true` are rejected because Ruffle currently stubs `Dictionary(weakKeys=true)`. ByteArrayObject preserves byte contents, position, endian, object encoding, slots, and supported prototype edges; unsupported subclasses fail closed. NamespaceObject preserves supported namespace kind, API version, URI, and prefix; private namespace identities fail closed. VectorObject preserves supported element types, fixed state, values, slots, prototypes, and graph aliases. This AVM2 coverage is still exposed through
`snapshot_runtime_archive`/`restore_runtime_archive` and the debug-worker
save/restore protocol. Full coverage remains open: unsupported Script globals are skipped by preflight; schema-8 saves now carry detached AVM1 clip subtrees and wrapper graphs, resolved by structural identity rather than execution-list position. Schema-5 through schema-7 archives remain readable. AVM1 queued actions preserve priority/FIFO order, rebind on-tree targets, and map detached AVM1 clips through the restored clip-execution list; untracked detached targets fail closed. Frame-script cleanup is transient and drained before Idle; post-frame callbacks now use serde-stable Loader callback kinds, including the two-frame image delay, AVM2 LoaderInfo roots, manager records, and callback display paths are now captured; AVM1 manager entries and unsupported Loader/callback shapes still fail closed. The live `Loader.loadBytes` fixture pins both a completed parent Loader and a pending loadBytes child. Schema 9 adds a deduplicated `SwfMovieDataSnapshot` table to `PlayerStateArchive`, with stable IDs and cold reconstruction of canonical FWS bytes plus URL/parameters/compressed length/loadBytes/sandbox metadata. Schema-8 archives remain readable. Schema 9 captures stable `MovieLoader` handles/status/VM kind, LoaderInfo stream/content/event/error flags, and callback discriminator/handle metadata; records point at dynamic movie IDs. Schema 10 adds the actual AVM2 domain ID assigned to each parsed movie, distinct from the caller/default parent domain. Typed AVM2 EventDispatcher and LoaderInfo node codecs preserve shared/uncaught-event graph edges, LoaderInfo dynamic properties, intrinsic flags, and its movie-table ID for rootless NotYetLoaded streams. LoaderInfo nodes now retain the owning LoaderHandle when discoverable, and LoaderInfo/callback records carry structural depth/name/class paths for display roots. A structural resolver now verifies stage or detached-root paths by depth/name/class. For a loaded `Swf` stream whose path is not present in the cold tree, the LoaderInfo codec retains a `NotYetLoaded` placeholder; `restore_runtime_archive` now consumes it for the narrow empty-child completed-root case after attaching the rebuilt root. `reconstruct_load_bytes_target` rebuilds/preloads a detached MovieClip from archived SWF data, and `attach_load_bytes_target` attaches it to a LoaderDisplay; normal completion now shares that attach helper. A two-phase Loader StageObject codec cold-restores LoaderDisplay shells and their LoaderInfo/contentLoaderInfo edge. Capture permits an empty LoaderDisplay or exactly the root already named by its LoaderInfo; unsupported child trees fail closed. MovieLoader records also retain the AVM2 caller-domain ID needed to rebuild a load's domain chain. `snapshot_runtime_archive` now captures AVM2 LoadManager entries and queued callback paths. `restore_runtime_archive` supports AVM2 parsed `loadBytes` entries paired with detached-root MovieComplete callbacks, plus completed `Succeeded` entries whose saved current root tree is empty. Non-empty completed roots remain fail-closed. When the archive's TranslationUnit registry differs, `restore_runtime_archive` now attempts a registry-only bootstrap from the cold root MovieClip's current-frame DoABC/DoABC2 tags before exact registry validation. The helper does not process SymbolClass tags or run eager script initializers; it retains eager Script handles for normal first-frame execution. A focused regression proves the helper leaves the frame, LoadManager, and callback queue unchanged, then runs the deferred LoadBytes initializer on the next normal frame. A narrow full-restore path now bootstraps each parsed LoadBytes movie's current-frame ABC in its archived domain before graph codecs, then creates fresh manager keys and rebinds LoaderInfo/callbacks to the reconstructed root. The real fixture also contains a completed parent Loader with a loaded stage-root tree, so that mixed archive still fails preflight. Late-failure rollback and non-empty completed Loader root restoration remain open. LoaderDisplay trees other than a single exact content root remain unsupported. PlayerEvent input is synchronous rather than a Player queue; schema-5 legacy ordinal entries remain readable. Domain topology restoration now recreates missing live parent-linked ApplicationDomains in archived ID order; dead domain tombstones that are absent on the target still fail closed. A dynamic LoadBytes bootstrap helper applies the archived movie domain and registers current-frame ABC without running initializers. A companion LoadManager primitive creates the entry with a fresh runtime key, and the focused test rebinds LoaderInfo and the callback to that handle while retaining the same root. These primitives are now wired into the narrow LoadBytes restore path after graph shells restore; end-to-end cold Player restore coverage and transactional late-failure handling remain open. Native built-in callables reachable
through global/prototype paths are rebound from the target Player; distinct
runtime-created wrappers with matching executable identity point to those
canonical nodes. Native implementations absent from the target alias graph and
other native wrappers remain unsupported. `Player` also exposes AVM1-specific and rooted-object archive seams.

The Ruffle headless worker supports `stateSlot`, `saveState`, `restore`, and startup `--stateFile`; replies remain `partial: true` while those gaps exist. Save is two-phase: pause only long enough to build an owned graph archive, resume the previous play state, then JSON-encode and write the payload outside the GC snapshot operation. Startup preloads SWF definitions and restores before executing a frame. It can allocate missing library-backed display children, restore supported wrapper properties, AVM1 functions/scopes, and application Script-global state without rerunning initializers. Pending AVM1 unload flags and negative depths are restored without dispatching unload again. `tests/ruffle_state_subprocess_tests.py` exercises these paths across cold worker processes, including wrapper properties, native callable aliases, display mutations, and a SWF v5 cyclic Object/Array graph. Timer callbacks/deadlines are archived and restored, including supported AVM1 and AVM2 callback graph edges. Detached clip restore is cold-tested against a preloaded Player before frame execution; dynamically generated clips with no resolvable SWF definition, unsupported AVM2 globals, non-timer queues, and lifecycle effects remain open.
## Acceptance tests

For each engine independently: run a fixture to a chosen frame boundary, save,
capture its observable state and continuation, restart the movie, load that
engine's file, then verify the same state and continuation (including
frame/timer data, RNG-dependent behavior, input handling, and stage rendering).
Cross-engine serialization bytes are not compared. Probe input recording/replay
tests must remain separate from these snapshot tests.


Schema 11 adds LoaderInfo `Swf` stream restoration using the saved structural path to its loaded root. Capture accepts an empty LoaderDisplay or the exact single root named by its LoaderInfo, and captures AVM2 manager/callback records. A helper-built pending-only Player regression now cold-restores one parsed LoadBytes entry with its detached-root MovieComplete callback, verifies LoaderInfo/callback key rebinding without advancing a frame, and immediately snapshots again. SWF-authored pending capture is not yet covered. Malformed LoaderInfo scalar/movie-data payloads and mismatched LoaderDisplay embedded edges/movie-data indices are rejected before domain/ABC bootstrap; regressions verify no registry, manager/callback, or frame-cursor changes. Target-dependent graph/bootstrap failures after preflight are not yet transactional. Completed LoadBytes roots with an empty current child tree now cold-restore with frame/play/cursor state and Succeeded manager rebinding; non-empty completed parent Loader roots and other child-tree shapes remain unsupported. LoaderStageObject snapshots include optional typed MovieClip content-root current-frame, playing, timeline tag-stream cursor, and child-count metadata. For an empty current root tree, full restore applies those frame/cursor values, attaches the root, binds LoaderInfo to the loaded Swf stream, restores a fresh Succeeded manager key, and does not enqueue a completion callback. An end-to-end cold test uses a minimal one-frame empty LoadBytes SWF. Roots with current children remain unsupported because their display tree is not captured/reconstructed; the real mixed fixture with a completed parent and pending child remains fail-closed. Validation for this increment: Ruffle core 159/159, common 12/12, no-default-features check, format check, worker subprocess restore test, and the completed-root cold test. Native Debug CTest 5/5 and 170 fixtures × 2 engines with zero failures; Release fixtures were not run. After the empty-root integration, the scalars-off Release runner/runtime targets were force-clean rebuilt in `build/` (`CMAKE_BUILD_TYPE=Release`, `NSR_ENABLE_DIAGNOSTICS=OFF`); Release fixtures were not run.

# Engine-local runtime state snapshots

**Status: NSR and Ruffle each provide engine-local cold-save/restore for a supported subset. Ruffle's `PlayerStateArchive` is schema 84; unsupported graph roots remain fail-closed.**

## Goal

Saving and loading a state must preserve the current runtime state, not replay
the inputs that produced it. NSR and Ruffle may use different on-disk formats.
The requirement is that loading an engine's own state file restores the game
and its continuation; files do not need to be interchangeable or byte-identical.
Probe route recording and replay remain separate features.

Ruffle-only save-state schema/core changes do not require an NSR rebuild. Rebuild NSR only when NativeSwfRunner source or its build configuration changes.
Ruffle Desktop disables Save State while active unsupported connection or stream roots are present. A failed, completed one-off high-score/URL request and a completed external child SWF do not permanently disable saving; eligibility follows current runtime state rather than a sticky request-attempt flag. Schema 54 adds detached drag-target graph roots; schema 55 also preserves their detached-root transforms and visibility. Schema 56 adds detached mouse hover/press targets and preflights detached AVM2 MovieClip child and AVM1 Button/EditText paths, plus context-menu callback node families, before Player mutation. Rollback for other failures after graph reconstruction remains open.
Schema 79 preserves Stage3D wrapper placement/visibility, pending Context3D
requests, and untouched Context3D identity/profile. Context3D instances that
have issued renderer commands and their resources remain fail-closed.
Schema 80 adds Texture3D graph nodes with typed creation descriptors and
ordered successful upload snapshots; cold restore recreates these resources
and replays supported uploads. Other renderer resources and Context3D renderer
state remain fail-closed. Schema 81 preserves completed, non-streaming AVM1
`Sound.loadSound()` wrapper state and registered source bytes. In-flight and
streaming external sounds remain fail-closed.
Schema 82 preserves AVM1 StyleSheet selector-to-TextFormat rules in stable
order. Schema 83 preserves AVM1 BlurFilter blur-axis bits and quality; non-finite
axes or quality outside 0..15 remain fail-closed.
Schema 84 preserves all 20 AVM1 ColorMatrixFilter float bit patterns, including
NaNs, infinities, and signed zero.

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

Ruffle exposes versioned `PlayerStateArchive` snapshot/restore APIs. The archive
identifies the source SWF by hash and rejects mismatches. Capture and restore
are restricted to an idle frame boundary, with no active bytecode activation.
The archive carries AVM1 interpreter state and supported AVM1/AVM2 runtime graph
roots; unsupported values and nodes fail closed rather than being silently
dropped.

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

Ruffle Desktop now exposes six per-SWF archive slots under File, with
Ctrl/Cmd+S and Ctrl/Cmd+L operating on the selected slot. Capture resumes the
live Player before JSON encoding or disk I/O; loading reads and validates in
the background, reopens a fresh paused Player, preloads and hash-checks its
root SWF, then restores before the first frame. The archive is stored under
the configured save directory at
`player-states/<canonical-swf-sha256>/slot-N.json`.

Ruffle core's schema-28 archive combines a version-3 scalar header, a stable
NodeId interner, typed node records, and a validated cycle-safe graph builder.
Capture is a fast two-phase save: while paused at the frame boundary, it builds
owned archive data inside the GC arena, then restores the prior playback state
before JSON encoding and disk I/O. Cold load validates and bootstraps target
movie/domain metadata, allocates typed shells, fills graph edges in a second
pass, restores supported scheduler/timer/callback state, and renders without
executing a frame. The scalar header preserves frame scheduling and AVM1 RNG
seed/draw count; timer snapshots preserve deadlines, callback arguments, and
the elapsed `getTimer` clock. Detailed current coverage and focused commands
are in `../RuffleTrace/docs/PLAYER_STATE_SERIALIZATION.md`.
Schema 24 added identity-preserving FTE FontDescription/ElementFormat nodes, ContentElement formatting and TextBlock baseline-font links, and generated TextLine fallback format spans.
Schema 25 added typed TabStop nodes, typed Vector.<TabStop> TextBlock.tabStops state, and built-in SpaceJustifier/EastAsianJustifier slot graphs with TextBlock links.
Schema 26 adds GraphicElement dimensions, supported graph-backed DisplayObject links, and ContentElement slot values.
Schema 27 adds unconnected AVM2 `flash.media.Video` StageObjects with dimensions, identity, dynamic properties, and slots; embedded SWF and NetStream sources remain fail-closed.
Schema 28 adds built-in AVM2 `SimpleButton` StageObjects with current state, tracking/enabled/cursor flags, four state-child identities, and child transforms; custom subclasses and unsupported child graphs remain fail-closed.
A full Player regression roots a live button through an application Script global and cold-restores it in a fresh Player.
Known target-library MovieClip, Graphic, MorphShape, Text, EditText, Bitmap, and SimpleButton character mismatches are rejected before bootstrap mutation; LoadBytes-only definitions are checked against their archived SWF tags first.
Regressions verify that failed restores leave target state unchanged.
Schema 29 records per-unit class counts; schema 30 adds canonical ABC SHA-256 and checks class descriptors against the target or predicted root-then-LoadBytes registration order. Schema 31 preserves ContentElement event-mirror identity, EventDispatcher fixed slots, and ordered dispatch-list listener/callback state. Schema 32 preserves boxed AVM1 Boolean, Number, and String native payloads losslessly. Schema 33 preserves exact AVM1 Date timestamp bits. Schema 34 preserves all eight AVM1 ColorTransform multiplier/offset bit patterns. Schema 35 preserves AVM1 Button Up/Over/Down state in display-tree snapshots. Schemas 36–51 extend detached display roots, FTE state, input/mouse/drag, SharedObjects/orphans, audio configuration and event sounds; schema 52 resumes active timeline sound streams from their owner path, stream-start frame/tag cursor, and decoder position; schema 53 preserves open context-menu items and graph-backed callback identities. Full details and limits are maintained in `../RuffleTrace/docs/PLAYER_STATE_SERIALIZATION.md`.
Schema-29 count-only archives remain accepted; older archives use a conservative SWF fallback.
All live ABC bindings and method/script/class table references are preflighted against target or predicted bootstrap ABCs. Loader default/movie domains are checked for liveness, parent linkage, and target-prefix compatibility. Out-of-range content-root tag cursors, attempts to restore over existing Loader/callback state, invalid timer callback edge types, and malformed pending callback paths fail before mutation. AVM1 root node kinds are also checked before bootstrap. Clip-exec/action-queue display paths must also resolve within the archived display manifest. The manifest also requires unique contiguous child indices, unique sibling depths, valid depth/name encodings, and a bounded path depth before restore. Target preflight checks saved display parents against existing containers or archived LoaderDisplay paths, ID-0 MovieClips against existing target instances or archived StageObject/Loader child records, and AVM1 wrapper character templates against their exact target parent movie or matching archived MovieClip/LoadBytes source. AVM2 StageObject child records also reject duplicate depths and display-kind/node-type mismatches before graph restoration. Target stage-root identity and external callable global/accessor paths are checked against the target before graph/bootstrap; malformed root/callable paths have unchanged-target regressions.
AVM1 target root identity, callable paths, manifest child structure, container parents, and AVM1 wrapper character definitions are preflighted. Detached clip-exec roots check for a unique target match or root-SWF MovieClip template; function/external/native-alias node tags, action-queue ClipExecIndex bounds, and detached subtree path/depth structure are validated before restore. Nested detached nonzero character IDs are checked against their owning target movie. A detached root absent from the target may resolve to a unique completed LoadBytes movie referenced by a strongly reachable Loader graph node, and its subtree is checked against that exact archived SWF. Nested zero-ID LoaderDisplay nodes switch owners only when their saved detached-root path matches one strongly reachable LoadBytes Loader. Ambiguous, orphaned, or unmatched Loader paths and ambiguous roots fail closed; other graph/bootstrap failure paths remain open.
Custom TextJustifier subclasses, unsupported EventDispatcher callback/node shapes, unsupported GraphicElement targets, other unsupported display nodes, and late-failure rollback remain open. ContentElement event mirrors preserve EventDispatcher slots and dispatch-list callback identity, priority, and capture flags.
The debug-scalar probe API is not used by the archive and is opt-in at compile
time; ordinary Ruffle library/desktop release builds do not enable it.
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
save/restore protocol. Full coverage remains open: unsupported Script globals are skipped by preflight; schema-8 saves now carry detached AVM1 clip subtrees and wrapper graphs, resolved by structural identity rather than execution-list position. Schema-5 through schema-7 archives remain readable. AVM1 queued actions preserve priority/FIFO order, rebind on-tree targets, and map detached AVM1 clips through the restored clip-execution list; untracked detached targets fail closed. Frame-script cleanup is transient and drained before Idle; post-frame callbacks now use serde-stable Loader callback kinds, including the two-frame image delay, AVM2 LoaderInfo roots, manager records, and callback display paths are now captured; AVM1 manager entries and unsupported Loader/callback shapes still fail closed. The live `Loader.loadBytes` fixture pins both a completed parent Loader and a pending loadBytes child. Schema 9 adds a deduplicated `SwfMovieDataSnapshot` table to `PlayerStateArchive`, with stable IDs and cold reconstruction of canonical FWS bytes plus URL/parameters/compressed length/loadBytes/sandbox metadata. Schema-8 archives remain readable. Schema 9 captures stable `MovieLoader` handles/status/VM kind, LoaderInfo stream/content/event/error flags, and callback discriminator/handle metadata; records point at dynamic movie IDs. Schema 10 adds the actual AVM2 domain ID assigned to each parsed movie, distinct from the caller/default parent domain. Typed AVM2 EventDispatcher and LoaderInfo node codecs preserve shared/uncaught-event graph edges, LoaderInfo dynamic properties, intrinsic flags, and its movie-table ID for rootless NotYetLoaded streams. LoaderInfo nodes now retain the owning LoaderHandle when discoverable, and LoaderInfo/callback records carry structural
depth/name/class paths for display roots. A structural resolver now verifies stage or detached-root paths by depth/name/class. For a loaded `Swf` stream whose path is not present in the cold tree, the LoaderInfo codec retains a `NotYetLoaded` placeholder; `restore_runtime_archive` consumes it for completed roots with either an empty current child tree or direct graph-backed LoaderDisplay children after attaching the rebuilt root. `reconstruct_load_bytes_target` rebuilds/preloads a detached MovieClip from archived SWF data, and `attach_load_bytes_target` attaches it to a LoaderDisplay; normal completion now shares that attach helper. A two-phase Loader StageObject codec cold-restores LoaderDisplay shells and their LoaderInfo/contentLoaderInfo edge. Capture permits an empty LoaderDisplay or exactly the root already named by its LoaderInfo; unsupported child trees fail closed. MovieLoader records also retain the AVM2 caller-domain ID needed to rebuild a load's domain chain. `snapshot_runtime_archive` now captures AVM2 LoadManager entries and queued callback paths. `restore_runtime_archive` supports AVM2 parsed `loadBytes` entries paired with detached-root MovieComplete callbacks, plus completed `Succeeded` entries whose saved current root tree is empty or has only graph-backed direct LoaderDisplay children. Other non-empty completed root child types remain fail-closed. When the archive's TranslationUnit registry differs, `restore_runtime_archive` now attempts a registry-only bootstrap from the cold root MovieClip's current-frame DoABC/DoABC2 tags before exact registry validation. The helper does not process SymbolClass tags or run eager script initializers; it retains eager Script handles for normal first-frame execution. A focused regression proves the helper leaves the
frame, LoadManager, and callback queue unchanged, then runs the deferred LoadBytes initializer on the next normal frame. A narrow full-restore path now bootstraps each parsed LoadBytes movie's current-frame ABC in its archived domain before graph codecs, then creates fresh manager keys and rebinds LoaderInfo/callbacks to the reconstructed root. The real mixed completed-parent/pending-child fixture now cold-restores through the graph-backed LoaderDisplay child path. Late-failure rollback and non-empty completed Loader root restoration remain open. LoaderDisplay trees other than a single exact content root remain unsupported. PlayerEvent input is synchronous rather than a Player queue; schema-5 legacy ordinal entries remain readable. Domain topology restoration now recreates missing live parent-linked ApplicationDomains in archived ID order; dead domain tombstones that are absent on the target still fail closed. A dynamic LoadBytes bootstrap helper applies the archived movie domain and registers current-frame ABC without running initializers. A companion LoadManager primitive creates the entry with a fresh runtime key, and the focused test rebinds LoaderInfo and the callback to that handle while retaining the same root. These primitives are now wired into the narrow LoadBytes restore path after graph shells restore; other child-type cold restore and transactional late-failure handling remain open. Native built-in callables reachable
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


Schema 12 extends LoaderInfo `Swf` root restoration with graph-backed direct LoaderDisplay children and structural LoaderDisplay paths. Child records preserve the StageObject node edge, depth/name, visibility, matrix, and color transform; cold restore rebuilds the completed root and child Loader graph, reattaches stage-anchored LoaderDisplay objects, then restores AVM1 display-tree state without running frame scripts or callbacks. Missing AVM2 script ClassObjects are reconstructed with traits/prototypes but without class initializers; archive properties restore their saved static state. The live `large_preload_from_bytes/test.swf` mixed completed-parent/pending-child regression verifies both fresh manager entries, exactly one pending completion callback, the completed root frame/play/cursor, and its nested LoaderDisplay child. Empty-root LoadBytes has a separate minimal-SWF cold test. Direct non-LoaderDisplay children remain fail-closed; per-instance state on such root children and target-dependent rollback are not yet covered. Loader preflight still rejects malformed scalar/movie-data payloads and mismatched graph edges before domain/ABC bootstrap. Validation for this increment: Ruffle core 159/159, common 12/12, no-default-features check, formatting, and both focused cold tests pass. Native Debug runtime-tests pass 2,819 assertions, CTest passes 5/5, and 170 fixtures pass on both engines with zero failures. The scalars-off Release runner/runtime targets were force-clean rebuilt in `build/` after validation; no Release fixtures were run.

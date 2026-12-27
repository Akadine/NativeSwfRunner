# Engine-local runtime state snapshots

**Status: design required; full runtime serialization is not implemented.**

## Goal

Saving and loading a state must preserve the current runtime state, not replay
the inputs that produced it. NSR and Ruffle may use different on-disk formats.
The requirement is that loading an engine's own state file restores the game
and its continuation; files do not need to be interchangeable or byte-identical.
Probe route recording and replay remain separate features.

## Runner control-plane contract

Each engine worker exposes the same operations while retaining its own opaque
state format:

```text
saveState(path)
loadState(swf_path, state_path)
```

Both operations occur at the frame boundary before the next SWF frame runs.
`loadState` loads the original SWF for immutable tags/assets, restores mutable
runtime state from that engine's file, resets derived render surfaces, forces
a fresh render, and resumes at the saved next-frame cursor. For checkpoint N, the runner saves
before frame N is executed; `start_tick: N` means the first frame to execute
after load, not a count of frames to replay.

The route workflow is two-pass. A generation pass runs the full route through
the boundary before N and asks each worker to save its own file, for example
`checkpoint_1200.nsr.state` and `checkpoint_1200.ruffle.state`. It emits a
`checkpoint_1200.route` containing the SWF path/hash, `start_tick: 1200`, both
opaque state paths, and only input events whose tick is at least 1200. A fast
probe pass loads the route and SWF, passes each engine its own state file, and
starts at N without replaying earlier ticks; it executes the tail and captures
opcode traces/screenshots as usual.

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

The snapshot must preserve deterministic roots: PRNG state, a virtual elapsed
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

## Acceptance tests

For each engine independently: run a fixture to a chosen frame boundary, save,
capture its observable state and continuation, restart the movie, load that
engine's file, then verify the same state and continuation (including
frame/timer data, RNG-dependent behavior, input handling, and stage rendering).
Cross-engine serialization bytes are not compared. Probe input recording/replay
tests must remain separate from these snapshot tests.

# Compatibility development

The acceptance target is the user's Bubble Tanks SWF, followed by a varied SWF corpus. Do not claim that most SWFs work based only on synthetic fixtures or asset parsing.

## Extraction boundary

Keep FlashLite independent from the application. Extract upstream components with their dependencies understood, adapting runtime-facing operations to small explicit interfaces. Avoid linking the full upstream player as a hidden fallback. Keep source provenance, notices, and tests beside every extraction.

## Future VM boundary

This project targets AVM1 and AVM2 compatibility for SWF preservation. AVM3
work is intentionally outside this runner and is reserved for the separate
CCVM project, meaning **Crawford/Codex Virtual Machine**.

The current extracted boundary covers compressed input and lossless bitmaps. ABC and display-runtime extraction still needs investigation. Upstream `parsing/tags` depends on `RootMovieClip`, `ApplicationDomain`, `ASObject`, and display classes, so copying it wholesale would import substantial runtime behavior. Reusing upstream class/event semantics may ultimately be necessary for broad compatibility; reducing those components must be measured against regression tests rather than source-file count.

## Next compatibility milestones

1. Expand the dependency inventory around the ABC verifier, numeric/value types, namespace/property lookup, class initialization, and display-object bindings. Preserve Flash coercion, integer wrapping, NaN, and exception behavior.
2. Compile control flow and method calls with validated stack/scope merges. Add execution limits before allowing loops or untrusted callbacks. Extend native compilation without a persistent code cache.
3. Implement object lifetime, MovieClip/Sprite/Shape/TextField, stage/input/events, timers, and required built-in classes. Test the Bubble Tanks title screen and menu interactions before claiming gameplay.
4. Extend text, masks, color transforms, filters, morph shapes, sound channels, and display lifecycle. Compare rendered frames and observable script behavior against known expected results.
5. Design a versioned game-state format for the object graph, timelines, event/timer queues, PRNG, and audio positions. Restore only after reloading and freshly compiling the source SWF. The current timeline-state schema must not be mislabeled as this future game-state format.
6. Build a legally sourced compatibility corpus including AS1/2 and AS3, multiple SWF versions, old JPEG tables, lossless formats, invalid/truncated files, nested animation, text, buttons, and games. Track pass/fail per feature and game; benchmark identical scenes/resolutions against Ruffle only once behavior is correct.

## Current fail behavior

Container corruption rejects the open operation while preserving the existing session. Unsupported rendering/runtime features mark the movie incomplete and disable normal playback and state saving; the user may explicitly inspect assets or preview the static/timeline content. Unsupported ActionScript methods produce diagnostics, not silently wrong results. Decoder input, expanded data, image dimensions, timeline snapshots, recursion, and rendering traversal have limits.

The parser/runtime has not undergone a security audit and is not yet a general-purpose replacement for established Flash runtimes.

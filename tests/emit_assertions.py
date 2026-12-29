# Emit every assertion JSON consumed by the generated-fixture and imported-trace workflows.
# Native fixture shape: {"stages": [{"ticks": N, "checks": [[kind,key,expected], ...]}]}.
import json
import pathlib
import hashlib
import sys
from fixture_outputs import retire_fixtures

root = pathlib.Path(__file__).resolve().parents[1]
fixtures = root / 'tests/fixtures'

EXPECT = {
    'avm1-loadmovienum-xml-callback-swf5-demo.swf': [
        (4, []),
    ],
    'avm1-loadmovie-target-clip-swf5-demo.swf': [
        (2, [('=', 'avm1.clip._root.clip.childCount', 1)]),
    ],
    'avm1-wide-script-translation-swf4-demo.swf': [
        (0, [('=', 'avm1.root.wideX', -1852), ('=', 'avm1.root.wideY', -1900)]),
    ],
    'avm1-function2-suppress-arguments-demo.swf': [
        (0, [('=', 'avm1.root.afterFlagProbe', 1)]),
    ],
    'avm1-bitwise-demo.swf': [
        (0, [('=', 'avm1.root.bitOrResult', 7), ('=', 'avm1.root.leftShift', 2),
             ('=', 'avm1.root.signedShift', -2), ('=', 'avm1.root.unsignedShift', 1073741822)]),
    ],
    **{f'avm1-global-values-swf{version}-demo.swf': [
        (0, [('=', 'avm1.root.lessUndefined', 0)]),
    ] for version in (4, 5)},
    'avm1-scaled-parent-metrics-swf4-demo.swf': [
        (0, [('=', 'avm1.root.childWidth', 40), ('=', 'avm1.root.childHeight', 40),
             ('=', 'avm1.root.sx', 100), ('=', 'avm1.root.sy', 100),
             ('=', 'avm1.root.copyStart', 20), ('=', 'avm1.root.copyScale', 100),
             ('=', 'avm1.root.copyX', -40.9), ('=', 'avm1.root.copyY', 43.5),
             ('=', 'avm1.clip._root.holder.copy.x', 79.55),
             ('=', 'avm1.clip._root.holder.copy.y', 207)]),
    ],
    'avm1-button-action-queue-frame-order-demo.swf': [
        (1, [('=', 'avm1.root.x', 0), ('=', 'avm1.clip._root.playing', 0)]),
        ([['mousemove', 20, 20, False], ['mouse', 20, 20, True], ['mouse', 20, 20, False]], 0,
         [('=', 'avm1.root.x', 123), ('=', 'avm1.clip._root.x', 0),
          ('=', 'avm1.clip._root.currentFrame', 2), ('=', 'avm1.clip._root.playing', 0)]),
    ],
    'avm1-button-state-child-frame-script-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 1), ('=', 'avm1.clip._root.y', 7)]),
        (2, [('=', 'avm1.clip._root.x', 123), ('=', 'avm1.clip._root.y', 7)]),
    ],
    'avm1-button-state-child-stop-demo.swf': [
        (2, [('=', 'avm1.clip._root.x', 1)]),
    ],
    **{name: [
        (0, [('=', 'avm1.clip._root.currentFrame', 1), ('=', 'avm1.clip._root.playing', 0)]),
        ([['mousemove', 10, 10, False], ['mouse', 10, 10, True], ['mouse', 10, 10, False]], 0,
         [('=', 'avm1.clip._root.currentFrame', frame), ('=', 'avm1.clip._root.playing', frame - 1)]),
    ] for name, frame in [('avm1-button-label-demo.swf', 2), ('avm1-button-label-swf3-demo.swf', 1)]},
    'avm1-keypress-toggle-gui-release-swf4-demo.swf': [
        (2, [('no', 'avm1.root.toggleCount', None)]),
        ([['key:SPACE', 0, 0, True], ['key:SPACE', 0, 0, False]], 0,
         [('=', 'avm1.root.toggleCount', 2)]),
        ([['key:SPACE', 0, 0, True], ['key:SPACE', 0, 0, False]], 0,
         [('=', 'avm1.root.toggleCount', 4)]),
    ],
    'avm1-button2-nested-target-keypress-swf4-demo.swf': [
        (10, [('no', 'avm1.root.fired', None),
              ('=', 'avm1.clip._root.gentil.x0y1.rotat.move.perso.marche.childCount', 4)]),
        ([['key:SPACE', 0, 0, True]], 1,
         [('=', 'avm1.root.fired', 1)]),
    ],
    'avm1-fresh-parent-rebinds-nested-subtree-demo.swf': [
        (1, [('=', 'avm1.root.mark', 1)]),
    ],
    'avm1-clone-nested-keypress-swf4-demo.swf': [
        (2, [('=', 'avm1.root.keyCount', 0),
             ('has', 'avm1.clip._root.clone.currentFrame', None),
             ('=', 'avm1.clip._root.clone.childCount', 1)]),
        ([['key:LEFT', 0, 0, True]], 0,
         [('=', 'avm1.root.keyCount', 1)]),
    ],
    'avm1-numeric-coercion-swf4-demo.swf': [
        (0, [('=', 'avm1.root.numericPrefix', -203), ('=', 'avm1.root.nanEqualsZero', 0)]),
    ],
    'avm1-boolean-results-swf4-demo.swf': [
        (0, [('bool', 'avm1.root.equalsTrue', True), ('bool', 'avm1.root.equalsFalse', False),
             ('bool', 'avm1.root.lessTrue', True), ('bool', 'avm1.root.notTrue', True)]),
    ],
    'avm1-clone-parent-position-swf4-demo.swf': [
        (0, [('=', 'avm1.root.parentX', 100), ('=', 'avm1.root.parentY', 120),
             ('=', 'avm1.root.scriptX', 360), ('=', 'avm1.root.scriptY', 300),
             ('=', 'avm1.clip._root.field.childDepthAt1', 16384),
             ('=', 'avm1.clip._root.field.copy.x', 140),
             ('=', 'avm1.clip._root.field.copy.y', 180),
             ('=', 'avm1.clip._root.field.copy.scaleX', .5)]),
        ([['mousemove', 145, 185, False], ['mouse', 145, 185, True]], 0,
         [('=', 'avm1.root.hit', 40)]),
        ([['mouse', 145, 185, False]], 1,
         [('=', 'avm1.root.parentX', 200), ('=', 'avm1.root.scriptX', 360),
          ('=', 'avm1.clip._root.field.copy.x', 240),
          ('=', 'avm1.clip._root.field.copy.y', 180)]),
    ],
    'avm1-button-toggle-quality-demo.swf': [
        (0, [('=', 'avm1.player.quality_samples', 4)]),
        ([['mousemove', 110, 110, False], ['mouse', 110, 110, True]], 0,
         [('=', 'avm1.player.quality_samples', 1)]),
        ([['mouse', 110, 110, False]], 0, [('=', 'avm1.player.quality_samples', 1)]),
        ([['mouse', 110, 110, True]], 0, [('=', 'avm1.player.quality_samples', 4)]),
    ],
    'avm1-quality-toggle-circle-demo.swf': [
        (0, [('=', 'avm1.player.quality_samples', 1)]),
        ([['mousemove', 455, 7, False], ['mouse', 455, 7, True]], 0,
         [('=', 'avm1.player.quality_samples', 4)]),
        ([['mouse', 455, 7, False]], 0, [('=', 'avm1.player.quality_samples', 4)]),
    ],
    'avm1-stage-quality-properties-demo.swf': [
        (int(i != 0), [('=', 'avm1.player.quality_samples', samples),
                       ('=', 'avm1.root.namedQuality', 1),
                       ('=', 'avm1.root.readQuality', 1),
                       ('=', 'avm1.root.memberHigh', high),
                       ('=', 'avm1.root.numericQuality', high)])
        for i, (samples, high) in enumerate([
            (4, 1), (4, 2), (1, 0), (4, 2), (2, 0),
            (4, 1), (1, 0), (1, 0), (4, 2)])
    ],
    'embedded-font-moveto-junction-demo.swf': [
        (0, []),
    ],
    'embedded-font-fill0-glyph-demo.swf': [
        (0, []),
    ],
    'embedded-font-edittext-outline-demo.swf': [
        (0, []),
    ],
    # Rendering is pinned in runtime_tests.cpp; this empty cross-engine stage
    # additionally ensures the deliberately mismatched morph parses and loads.
    'morph-contour-count-mismatch-swf3-demo.swf': [
        (0, []),
    ],
    'morph-contour-long-start-swf3-demo.swf': [
        (0, []),
    ],
    'morph-record-count-mismatch-swf3-demo.swf': [
        (0, []),
    ],
    # The renderer pin covers the reversed FillStyle0 path's mismatched
    # EndEdges MoveTo boundary; this stage verifies the SWF loads in both.
    'morph-fill0-outline-move-demo.swf': [
        (0, []),
    ],
    # Counter pixels are pinned in runtime_tests.cpp; this stage checks that
    # the compound-fill morph also loads in the shared fixture suite.
    'morph-compound-fill-counters-demo.swf': [
        (0, []),
    ],
    # Pixel and curve-record pairing is checked in runtime_tests.cpp.
    'morph-edge-kind-pair-demo.swf': [
        (0, []),
    ],
    # Each stage drains the authored cue requests. RuffleTrace bdbb5882 logs
    # both tags on the hit frame, including an entry left before ShowFrame.
    'avm1-sprite-sound-goto-demo.swf': [
        (0, [('=', 'avm1.clip._root.fx.currentFrame', 1),
             ('=', 'sound.requests', ['start asset=7 syncNoMultiple=0'] * 2)]),
        (1, [('=', 'avm1.clip._root.fx.currentFrame', 2),
             ('=', 'sound.requests', ['start asset=7 syncNoMultiple=0'] * 2)]),
        (1, [('=', 'avm1.clip._root.fx.currentFrame', 3),
             ('=', 'sound.requests', ['stop asset=7 syncNoMultiple=0'])]),
        (1, [('=', 'avm1.clip._root.fx.currentFrame', 1),
             ('=', 'sound.requests', ['start asset=8 syncNoMultiple=1',
                                      'start asset=7 syncNoMultiple=0',
                                      'start asset=7 syncNoMultiple=0'])]),
        (1, [('=', 'avm1.clip._root.fx.currentFrame', 4),
             ('=', 'sound.requests', [])]),
        (1, [('=', 'sound.requests', [])]),
    ],
    'sound-stream-stop-sounds-resume-demo.swf': [
        (2, [('=', 'avm1.clip._root.currentFrame', 3)]),
    ],
    # Placed-clip clock under a one-frame-per-tick host: rabbitkiller's halted root answers
    # `avm1.clip._root.schild.currentFrame` with its own timeline continuing, and this gate
    # pins the small SWF analogue. Values are the reference worker's own answers on the
    # well-formed fixture (make_fixtures.py emits `addDefineSprite(108, 2, ...)` with two
    # ShowFrames, three root frames and a three-byte WaitForFrame record 0x37 0 0; a 1-byte
    # payload is malformed and NSR flags it `unsupported`, freezing the playhead at load).
    'root-sprite-stop-halt-demo.swf': [
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 2),
            ('=', 'avm1.clip._root.schild#2.currentFrame', 2),
            ('bool', 'avm1.clip._root.schild#2.playing', True),
            ('=', 'avm1.clip._root.schild#2.width', 40),
            ('=', 'avm1.clip._root.width', 40),
        ]),
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 3),
            ('=', 'avm1.clip._root.schild#2.currentFrame', 1),
            ('bool', 'avm1.clip._root.schild#2.playing', True),
            ('=', 'avm1.clip._root.schild#2.width', 40),
            ('=', 'avm1.clip._root.width', 40),
        ]),
    ],
    # Loaded-level cycle: a level clip loaded by `getURL(file, "_level2")` is a clip in the host's
    # clip_exec_list and CYCLES with the looping host (`../RuffleTrace/core/src/avm1/runtime.rs:510
    # walks the list per processed player frame), so it answers its own last frame once the host
    # has only run that many frames and wraps afterwards - the values below are the reference
    # worker's own answers on the extended host (five host frames against a three-frame level).
    # Stop-order probe: one ActionEnd follows the complete action sequence, making the trailing
    # empty SetTarget and root Stop reachable after both loaded levels are navigated.
    'stop-after-placed-child-demo.swf': [
        (3, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 2),
        ]),
        # The root Stop parks the stage while its player continues processing the clip list. The
        # later root-frame child navigation is not reached; these values are Ruffle's answer after
        # six more ticks (nine cumulative).
        (6, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('bool', 'avm1.clip._root.playing', False),
            ('=', 'avm1.clip._root.schild.currentFrame', 2),
            ('=', 'avm1.clip._root.schild.frameEntries', 10),
            ('bool', 'avm1.clip._root.schild.playing', True),
            ('=', 'avm1.clip._level3.frameEntries', 2),
        ]),
    ],
    'avm1-stopped-root-child-clock-demo.swf': [
        (3, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('bool', 'avm1.clip._root.playing', False),
            ('=', 'avm1.clip._root.runner.currentFrame', 2),
        ]),
    ],
    'avm1-static-display-list-refresh-work-demo.swf': [
        (3, [
            ('=', 'avm1.clip._root.currentFrame', 4),
            ('=', 'avm1.clip._root.childCount', 65),
            ('=', 'avm1.clip._root.runner.currentFrame', 2),
        ]),
    ],
    'avm1-stopped-nested-display-list-refresh-work-demo.swf': [
        (3, [
            ('=', 'avm1.clip._root.currentFrame', 4),
            ('=', 'avm1.clip._root.childCount', 200),
            ('=', 'avm1.clip._root.tile001.currentFrame', 1),
            ('bool', 'avm1.clip._root.tile001.playing', False),
        ]),
    ],
    'avm1-worker-playback-cadence-demo.swf': [
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 2),
        ]),
    ],
    'level-empty-first-frame-demo.swf': [
        (3, [
            ('=', 'avm1.clip._root.currentFrame', 4),
            ('=', 'avm1.clip._level2.currentFrame', 3),
            ('bool', 'avm1.clip._level2.playing', True),
            ('=', 'avm1.clip._level2.width', 0),
            ('=', 'avm1.clip._level3.currentFrame', 7),
            ('=', 'avm1.clip._level3.width', 290),
            ('=', 'avm1.clip._level3.x', 77),
            ('=', 'avm1.clip._level2.frameEntries', 3),
            ('=', 'avm1.clip._level3.frameEntries', 3),
        ]),
        (20, [
            ('=', 'avm1.clip._level2.frameEntries', 17),
            ('=', 'avm1.clip._level3.frameEntries', 23),
            ('=', 'avm1.clip._root.currentFrame', 3),
            ('=', 'avm1.clip._level2.currentFrame', 2),
            ('bool', 'avm1.clip._level2.playing', True),
            ('=', 'avm1.clip._level2.width', 0),
        ]),
        # The Stop-parked level stays put at its authored Stop frame while the host keeps looping,
        # so this stage keeps the park rule exercised rather than merely untested.
        (24, [
            ('=', 'avm1.clip._level2.frameEntries', 35),
            ('=', 'avm1.clip._level3.frameEntries', 47),
            ('=', 'avm1.clip._root.currentFrame', 6),
            ('=', 'avm1.clip._level2.currentFrame', 5),
            ('bool', 'avm1.clip._level2.playing', False),
            ('=', 'avm1.clip._level2.width', 40),
        ]),
    ],
    'avm1-gradient-fill-color-transform-swf4-demo.swf': [
        (0, [
            ('=', 'avm1.shape.1.fillCount', 1),
            ('=', 'avm1.shape.1.fill0.type', 2),
            ('=', 'avm1.shape.1.fill0.matrix.a', 1),
            ('=', 'avm1.shape.1.fill0.matrix.b', 0),
            ('=', 'avm1.shape.1.fill0.matrix.c', 0),
            ('=', 'avm1.shape.1.fill0.matrix.d', 1),
            ('=', 'avm1.shape.1.fill0.matrix.tx', 0),
            ('=', 'avm1.shape.1.fill0.matrix.ty', 0),
            ('=', 'avm1.shape.1.fill0.spread', 0),
            ('=', 'avm1.shape.1.fill0.interpolation', 0),
            ('=', 'avm1.shape.1.fill0.stopCount', 2),
            ('=', 'avm1.shape.1.fill0.stop0.ratio', 0),
            ('=', 'avm1.shape.1.fill0.stop0.r', 255),
            ('=', 'avm1.shape.1.fill0.stop0.g', 255),
            ('=', 'avm1.shape.1.fill0.stop0.b', 255),
            ('=', 'avm1.shape.1.fill0.stop0.a', 255),
            ('=', 'avm1.shape.1.fill0.stop1.ratio', 255),
            ('=', 'avm1.shape.1.fill0.stop1.r', 0),
            ('=', 'avm1.shape.1.fill0.stop1.g', 0),
            ('=', 'avm1.shape.1.fill0.stop1.b', 0),
            ('=', 'avm1.shape.1.fill0.stop1.a', 255),
            ('=', 'avm1.clip._root.plain#1.colorMul.r', 1),
            ('=', 'avm1.clip._root.plain#1.colorMul.g', 1),
            ('=', 'avm1.clip._root.plain#1.colorMul.b', 1),
            ('=', 'avm1.clip._root.plain#1.colorAdd.r', 0),
            ('=', 'avm1.clip._root.plain#1.colorAdd.g', 0),
            ('=', 'avm1.clip._root.plain#1.colorAdd.b', 0),
            ('=', 'avm1.clip._root.tinted#2.colorMul.r', 0.6015625),
            ('=', 'avm1.clip._root.tinted#2.colorMul.g', 0.6015625),
            ('=', 'avm1.clip._root.tinted#2.colorMul.b', 0.6015625),
            ('=', 'avm1.clip._root.tinted#2.colorAdd.r', 102),
            ('=', 'avm1.clip._root.tinted#2.colorAdd.g', 0),
            ('=', 'avm1.clip._root.tinted#2.colorAdd.b', 0),
        ]),
    ],
    'alpha-add-transform-demo.swf': [
        (0, [
            ('=', 'avm1.clip._root.@1.alpha', 1),
            ('=', 'avm1.clip._root.@1.alphaAdd', -226),
            ('=', 'avm1.clip._root.@1.colorAdd.r', 148),
            ('=', 'avm1.clip._root.@1.colorAdd.g', -118),
            ('=', 'avm1.clip._root.@1.colorAdd.b', 30),
        ]),
    ],
    'avm1-clone-playhead-swf4-demo.swf': [
        (0, [
            ('=', 'avm1.clip._root.source#1.alphaAdd', -64),
            ('=', 'avm1.clip._root.clone#2.alphaAdd', -64),
        ]),
    ],
    'avm1-relative-parent-target-demo.swf': [
        (0, [('=', 'avm1.clip._root.parent.currentFrame', 2)]),
    ],
    'avm1-sibling-target-before-refresh-demo.swf': [
        (1, [('bool', 'avm1.clip._root.sibling.playing', True)]),
    ],
    'avm1-frame-step-boundaries-demo.swf': [
        (0, [('=', 'avm1.clip._root.skip.currentFrame', 2),
             ('bool', 'avm1.clip._root.skip.playing', False),
             ('=', 'avm1.clip._root.prev.currentFrame', 1),
             ('bool', 'avm1.clip._root.prev.playing', True)]),
        (2, [('=', 'avm1.clip._root.skip.currentFrame', 2),
             ('bool', 'avm1.clip._root.skip.playing', False)]),
    ],
    'avm1-child-goto-frame-demo.swf': [
        (2, [('=', 'avm1.clip._root.instance1#1.currentFrame', 2),
             ('bool', 'avm1.clip._root.instance1#1.playing', False)]),
    ],
    'avm1-set-target-child-goto-frame-demo.swf': [
        (0, [('=', 'avm1.clip._root.seek.currentFrame', 3),
             ('=', 'avm1.clip._root.currentFrame', 1)]),
    ],
    'avm1-set-target-place-order-demo.swf': [
        (0, [('=', 'avm1.clip._root.seek.currentFrame', 3),
             ('=', 'avm1.clip._root.currentFrame', 1)]),
    ],
    # MovieClip._name is a live display-list name. A SetTarget later in the
    # same action block must resolve the renamed clip and seek its playhead.
    'avm1-setproperty-rename-target-demo.swf': [
        (0, [('=', 'avm1.clip._root.renamed.currentFrame', 2),
             ('bool', 'avm1.clip._root.renamed.playing', False),
             ('no', 'avm1.clip._root.oldName.currentFrame', None)]),
    ],
    'avm1-setproperty-parent-visible-string-swf4-demo.swf': [
        (1, [('bool', 'avm1.clip._root.no_click.visible', True),
             ('=', 'avm1.clip._root.no_click.x', 0)]),
    ],
    'avm1-ancestor-seek-stop-reentry-demo.swf': [
        (3, [('=', 'avm1.clip._root.seek.currentFrame', 5),
             ('bool', 'avm1.clip._root.seek.playing', True)]),
    ],
    'avm1-placed-child-entry-defer-demo.swf': [
        (2, [('=', 'avm1.clip._root.seek.currentFrame', 6),
             ('bool', 'avm1.clip._root.seek.playing', True),
             ('=', 'avm1.clip._root.currentFrame', 3),
             ('bool', 'avm1.clip._root.playing', True)]),
    ],
    'avm1-reentry-order-after-seek-demo.swf': [
        (2, [('=', 'avm1.clip._root.box.a.currentFrame', 1),
             ('bool', 'avm1.clip._root.box.a.playing', True),
             ('=', 'avm1.clip._root.box.a.c.currentFrame', 3),
             ('=', 'avm1.clip._root.width', 0),
             ('=', 'avm1.clip._root.height', 0)]),
    ],
    'avm1-seek-back-reentry-demo.swf': [
        (9, [('=', 'avm1.clip._root.k.m.currentFrame', 4),
             ('bool', 'avm1.clip._root.k.m.playing', False),
             ('=', 'avm1.clip._root.c.currentFrame', 4)]),
    ],
    'avm1-seek-fresh-grandchild-entry-demo.swf': [
        (5, [('=', 'avm1.clip._root.k.m.c.currentFrame', 3),
             ('bool', 'avm1.clip._root.k.m.c.playing', False)]),
    ],
    # A seek re-places a grandchild removed on the preceding frame. The reference
    # runs its fresh frame-1 Stop at the end of the seeking sequence, after the
    # container has navigated it to frame 2.
    'avm1-seek-replacement-after-remove-entry-demo.swf': [
        (2, [('=', 'avm1.clip._root.k.c.currentFrame', 2),
             ('bool', 'avm1.clip._root.k.c.playing', False)]),
    ],
    # A root GotoFrame skips the intermediate RemoveObject2 and reaches a
    # same-depth placement with a new birth; that replacement's frame-1 entry
    # must run exactly once.
    'avm1-root-goto-skips-remove-replacement-entry-demo.swf': [
        (2, [('=', 'avm1.clip._root.currentFrame', 4),
             ('=', 'avm1.clip._root.instance2.currentFrame', 1)]),
    ],
    # A child placed on the clip's second frame runs its frame-1 Stop there;
    # the next frame's GotoFrame2-style action seeks it to frame 3 and plays it.
    # When the containing timeline loops, the removed child is instantiated again
    # and its frame-1 Stop runs before the same seek/play sequence.
    'avm1-fresh-replacement-entry-restart-demo.swf': [
        (1, [('=', 'avm1.clip._root.currentFrame', 2),
             ('=', 'avm1.clip._root.k.c.currentFrame', 1),
             ('bool', 'avm1.clip._root.k.c.playing', False)]),
        (1, [('=', 'avm1.clip._root.currentFrame', 3),
             ('=', 'avm1.clip._root.k.c.currentFrame', 3),
             ('bool', 'avm1.clip._root.k.c.playing', True)]),
        (1, [('=', 'avm1.clip._root.currentFrame', 1),
             ('no', 'avm1.clip._root.k.c.currentFrame', None)]),
        (1, [('=', 'avm1.clip._root.currentFrame', 2),
             ('=', 'avm1.clip._root.k.c.currentFrame', 1),
             ('bool', 'avm1.clip._root.k.c.playing', False)]),
    ],
    # A fresh placement at the same depth must not inherit the old object's
    # script-written offstage transform.
    'avm1-fresh-placement-resets-transform-demo.swf': [
        (0, [('=', 'avm1.clip._root.p.x', 320),
             ('=', 'avm1.clip._root.p.y', -700)]),
        (1, [('no', 'avm1.clip._root.p.characterId', None)]),
        (1, [('=', 'avm1.clip._root.currentFrame', 3),
             ('=', 'avm1.clip._root.p.x', 160),
             ('=', 'avm1.clip._root.p.y', 240)]),
    ],
    # An authored RemoveObject ends the unnamed instance's lifetime, so looping
    # back to the placement spends a new player-wide default-name handle.
    'avm1-parent-loop-remove-child-frame1-entry-demo.swf': [
        (5, [('=', 'avm1.clip._root.p#1.instance2#2.characterId', 98),
             ('no', 'avm1.clip._root.p#1.instance1#2.characterId', None)]),
    ],
    'avm1-seek-fresh-placement-entry-lose-demo.swf': [
        (5, [('=', 'avm1.clip._root.k.m.c.currentFrame', 3),
             ('bool', 'avm1.clip._root.k.m.c.playing', True)]),
    ],
    'avm1-placement-matrix-order-demo.swf': [
        (4, [('~', 'avm1.clip._root.m.q.x', 13.0)]),
    ],
    'avm1-removeobject2-subtree-lifetime-demo.swf': [
        (2, [('has*', 'avm1.clip._root.b', None),
             ('has*', 'avm1.clip._root.b.c', None),
             ('no*', 'avm1.clip._root.b.c.d', None)]),
    ],
    'avm1-duplicate-name-depth-keys-demo.swf': [
        (2, [('=', 'avm1.clip._root.twin#1.characterId', 91),
             ('=', 'avm1.clip._root.twin#5.characterId', 92),
             ('=', 'avm1.clip._root.twin.characterId', 91),
             ('=', 'avm1.clip._root.twin#1.@1.characterId', 1),
             ('has', 'avm1.clip._root.twin#1.depth', None),
             ('has', 'avm1.clip._root.twin#5.depth', None),
             ('no', 'avm1.clip._root.twin#1.@1.currentFrame', None),
             ('no', 'avm1.clip._root.twin#1.@1.playing', None),
             ('no', 'avm1.clip._root.twin#1.name', None),
             ('>', 'avm1.clip._root.twin#1.width', 0),
             ('>', 'avm1.clip._root.twin#1.height', 0),
             ('has', 'avm1.clip._root.twin#1.currentFrame', None)]),
    ],
    'avm1-unnamed-button-instance-naming-demo.swf': [
        (2, [('=', 'avm1.clip._root.instance1#1.characterId', 95),
             ('=', 'avm1.clip._root.instance1#1.instance2#1.characterId', 94),
             ('has', 'avm1.clip._root.instance1#1.currentFrame', None),
             ('no', 'avm1.clip._root.instance1#1.instance2#1.currentFrame', None),
             ('no', 'avm1.clip._root.instance1#1.instance2#1.playing', None),
             ('=', 'avm1.clip._root.instance3#2.width', 0),
             ('=', 'avm1.clip._root.instance3#2.height', 0),
             ('has', 'avm1.clip._root.currentFrame', None),
             ('has', 'avm1.clip._root.playing', None),
             ('has', 'avm1.clip._root.x', None),
             ('=', 'avm1.clip._root.depth', 0)]),
    ],
    'button2-exact-transition-match-demo.swf': [
        ([['mousemove', 110, 110, False], ['mouse', 110, 110, True]], 0,
         [('=', 'avm1.root.hitCount', 1)]),
    ],
    'button2-per-instance-hover-state-demo.swf': [
        (0, [('=', 'avm1.clip._root.childCount', 2)]),
    ],
    'button2-removed-hover-navigation-demo.swf': [
        (0, [('=', 'avm1.clip._root.currentFrame', 1)]),
        ([['mousemove', 110, 110, False]], 0,
         [('=', 'avm1.clip._root.currentFrame', 1)]),
        ([['mouse', 110, 110, True]], 0,
         [('=', 'avm1.clip._root.currentFrame', 2)]),
        ([['mouse', 110, 110, False]], 0,
         [('=', 'avm1.clip._root.currentFrame', 2)]),
        ([['mousemove', 10, 10, False]], 0,
         [('=', 'avm1.clip._root.currentFrame', 2)]),
    ],
    'avm1-button2-late-hover-swf6-demo.swf': [
        (0, [('=', 'avm1.root.lateButtonHoverCount', 0)]),
        ([['mousemove', 10, 10, False]], 0,
         [('=', 'avm1.root.lateButtonHoverCount', 0)]),
        (1, [('=', 'avm1.root.lateButtonHoverCount', 1)]),
    ],
    'avm1-button-keypress-pointer-visual-demo.swf': [
        (0, [('no', 'avm1.root.keyCount', None)]),
        ([['key:LEFT', 0, 0, True], ['key:LEFT', 0, 0, True]], 0,
         [('=', 'avm1.root.keyCount', 1)]),
    ],
    # Connect434er relies on a numeric string resolving to a frame when no matching
    # label exists. Adobe SWF 19 says strings select labels. The fixture also has a
    # numeric-label collision case for duel inspection, but leaves that result out
    # of shared assertions because the spec wording and Ruffle currently disagree.
    'goto-frame2-numeric-string-demo.swf': [
        (0, [('=', 'avm1.clip._root.numericString.currentFrame', 3),
             ('=', 'avm1.clip._root.numericNumber.currentFrame', 3),
             ('=', 'avm1.clip._root.frameLabel.currentFrame', 2)]),
    ],
    'avm1-goto-zero-noop-demo.swf': [
        (0, [('=', 'avm1.clip._root.clip.currentFrame', 3),
             ('bool', 'avm1.clip._root.clip.playing', False)]),
    ],
    'goto-frame2-root-label-demo.swf': [
        (0, [('=', 'avm1.clip._root.currentFrame', 3),
             ('bool', 'avm1.clip._root.playing', False),
             ('=', 'avm1.root.gotoFrame2LabelEntered', 42)]),
    ],
    'avm1-nested-duplicate-target-variable-write-demo.swf': [
        (0, [('=', 'avm1.clip._root.brick#1.face#1.currentFrame', 5),
             ('=', 'avm1.clip._root.brick#5.face#1.currentFrame', 1)]),
    ],
    'avm1-nested-target-variable-navigation-order-demo.swf': [
        ([['mousemove', 10, 10, False], ['mouse', 10, 10, True],
          ['mouse', 10, 10, False]], 0,
         [('=', 'avm1.clip._root.brick#1.face#1.currentFrame', 5),
          ('=', 'avm1.clip._root.brick#5.face#1.currentFrame', 1),
          ('=', 'avm1.root.pathRead', 5)]),
    ],
    # Adobe Player 32 traces `2` for the explicit parent path read and `undefined`
    # for the unqualified child read. A target-path write to the root does not
    # make that root property a variable in the child's local scope.
    'avm1-root-path-write-global-read-swf4-demo.swf': [
        (2, [('=', 'avm1.root.score', 2),
             ('=', 'avm1.root.pathObserved', 2),
             ('=', 'avm1.root.bareObserved', 0)]),
    ],
    'avm1-root-path-write-global-read-swf5-demo.swf': [
        (2, [('=', 'avm1.root.score', 2),
             ('=', 'avm1.root.pathObserved', 2),
             ('=', 'avm1.root.bareObserved', 0)]),
    ],
    'avm1-named-parent-subtree-instance-order-swf4-demo.swf': [
        (1, [('=', 'avm1.clip._root.box#1.characterId', 95),
             ('=', 'avm1.clip._root.box#1.instance1#1.characterId', 96),
             ('=', 'avm1.clip._root.instance2#2.characterId', 96),
             ('no', 'avm1.clip._root.instance1#2.characterId', None),
             ('no', 'avm1.clip._root.box#1.instance2#1.characterId', None)]),
    ],
    'avm1-latin1-name-decode-swf4-demo.swf': [
        (1, [('=', 'avm1.clip._root.Sch\xe4del.currentFrame', 1),
             ('=', 'avm1.clip._root.Sch\xe4del#1.characterId', 98),
             ('=', 'avm1.root.v\xe4lue', 42),
             ('no', 'avm1.clip._root.Sch\ufffdel.currentFrame', None)]),
    ],
    'avm1-authored-order-instance-naming-demo.swf': [
        (1, [('=', 'avm1.clip._root.instance1#4.characterId', 95),
             ('=', 'avm1.clip._root.instance1#4.depth', 4),
             ('=', 'avm1.clip._root.instance1#4.x', 150),
             ('=', 'avm1.clip._root.instance2#1.characterId', 94),
             ('=', 'avm1.clip._root.instance2#1.depth', 1),
             ('=', 'avm1.clip._root.instance2#1.x', 50),
             ('no', 'avm1.clip._root.instance1#4.currentFrame', None),
             ('no', 'avm1.clip._root.instance2#1.currentFrame', None)]),
    ],
    'avm1-clipdepth-not-a-child-demo.swf': [
        (0, [('has', 'avm1.clip._root.instance1.currentFrame', None),
             ('no', 'avm1.clip._root.instance2.x', None)]),
    ],
    'avm1-fresh-playhead-entry-order-demo.swf': [
        (2, [('=', 'avm1.clip._root.x', 21.0),
             ('=', 'avm1.clip._root.a.currentFrame', 3.0),
             ('bool', 'avm1.clip._root.a.playing', False),
             ('=', 'avm1.clip._root.a.z.currentFrame', 1.0),
             ('bool', 'avm1.clip._root.a.z.playing', False)]),
    ],
    'avm1-initial-frame-entry-order-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 12.0),
             ('=', 'avm1.clip._root.p.currentFrame', 1.0),
             ('bool', 'avm1.clip._root.p.playing', False),
             ('=', 'avm1.clip._root.p.k.currentFrame', 1.0),
             ('bool', 'avm1.clip._root.p.k.playing', False)]),
    ],
    'avm1-root-action-before-placement-demo.swf': [
        (2, [('=', 'avm1.clip._root.x', 12.0)]),
    ],
    'avm1-placement-before-root-action-demo.swf': [
        (2, [('=', 'avm1.clip._root.x', 21.0)]),
    ],
    'avm1-root-fresh-nested-entry-order-demo.swf': [
        (2, [('=', 'avm1.root.order', 12.0)]),
    ],
    'avm1-nested-player-sibling-pass-order-demo.swf': [
        (1, [('=', 'avm1.root.order', 132.0)]),
    ],
    'avm1-first-div-entry-order-demo.swf': [
        (1, [('=', 'avm1.root.order', 412356.0)]),
    ],
    'avm1-goto-preassigned-nested-sibling-order-demo.swf': [
        (8, []),
        (1, [('=', 'avm1.root.order', 12.0)]),
    ],
    'avm1-clip-goto-player-pass-order-demo.swf': [
        (1, [('=', 'avm1.root.order', 21.0)]),
        (1, [('=', 'avm1.root.order', 1.0)]),
    ],
    'avm1-goto-destination-stop-player-pass-order-demo.swf': [
        (1, [('=', 'avm1.root.order', 23.0)]),
    ],
    'avm1-goto-preassigned-child-player-pass-order-demo.swf': [
        (1, [('=', 'avm1.root.order', 32.0)]),
    ],
    'avm1-goto-child-call-parent-gotolabel-order-demo.swf': [
        (17, [('=', 'avm1.root.order', 34.0)]),
    ],
    'avm1-goto-parent-before-fresh-child-entry-demo.swf': [
        (1, [('=', 'avm1.root.order', 34.0)]),
    ],
    'avm1-live-gotolabel-parent-before-fresh-child-demo.swf': [
        (17, [('=', 'avm1.root.order', 34.0)]),
    ],
    'avm1-keypress-goto-regular-player-pass-demo.swf': [
        ([['key:SPACE', 0, 0, True]], 1,
         [('=', 'avm1.root.order', 32.0)]),
    ],
    'avm1-removed-clip-goto-stop-order-demo.swf': [
        (1, [('=', 'avm1.root.order', 2.0)]),
    ],
    'avm1-removed-clip-goto-stop-order-swf5-demo.swf': [
        (1, [('=', 'avm1.root.order', 2.0)]),
    ],
    'avm1-goto-bound-child-player-pass-order-demo.swf': [
        (2, [('=', 'avm1.root.order', 243.0)]),
    ],
    'avm1-startup-mixed-tag-order-demo.swf': [
        (0, [('=', 'avm1.clip._root.after.currentFrame', 2.0)]),
    ],
    'avm1-case-insensitive-variable-swf4-demo.swf': [
        (0, [('=', 'avm1.clip._root.probe.x', 8.0)]),
    ],
    'avm1-case-insensitive-variable-swf6-demo.swf': [
        (0, [('=', 'avm1.clip._root.probe.x', 8.0)]),
    ],
    'avm1-case-sensitive-variable-swf7-demo.swf': [
        (0, [('=', 'avm1.clip._root.probe.x', 0.0)]),
    ],
    'avm1-existing-parent-fresh-nested-entry-order-demo.swf': [
        (4, [('=', 'avm1.clip._root.x', 123.0),
             ('=', 'avm1.clip._root.p.currentFrame', 2.0),
             ('bool', 'avm1.clip._root.p.playing', False),
             ('=', 'avm1.clip._root.p.c.currentFrame', 1.0),
             ('bool', 'avm1.clip._root.p.c.playing', False),
             ('=', 'avm1.clip._root.p.c.g.currentFrame', 1.0),
             ('bool', 'avm1.clip._root.p.c.g.playing', False)]),
    ],
    'avm1-equivalent-frame-goto-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 1232.0),
             ('=', 'avm1.clip._root.y', 1.0),
             ('=', 'avm1.clip._root.p.currentFrame', 2.0),
             ('bool', 'avm1.clip._root.p.playing', False),
             ('=', 'avm1.clip._root.p.d.currentFrame', 1.0),
             ('bool', 'avm1.clip._root.p.d.playing', False)]),
    ],
    'avm1-root-delayed-sibling-entry-order-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 1234567)]),
    ],
    'avm1-string-coercion-swf4-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 1.),
             ('=', 'avm1.clip._root.y', 0.),
             ('~', 'avm1.clip._root.rotation', 1.),
             ('=', 'avm1.clip._root.scaleX', 1.)]),
    ],
    'avm1-undefined-less-not-branch-swf4-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 10.),
             ('=', 'avm1.root.branchWasTaken', 0.)]),
    ],
    'avm1-string-coercion-swf5-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 1.),
             ('=', 'avm1.clip._root.y', 0.),
             ('=', 'avm1.clip._root.rotation', 4.),
             ('=', 'avm1.clip._root.scaleX', 1.)]),
    ],
    'avm1-string-coercion-swf7-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 0.),
             ('=', 'avm1.clip._root.y', 9.),
             ('=', 'avm1.clip._root.rotation', 4.),
             ('=', 'avm1.clip._root.scaleX', 10.)]),
    ],
    'edit-text-initial-variable-demo.swf': [
        (0, [('=', 'avm1.clip._root.x', 10.0),
             ('=', 'avm1.clip._root.y', 0.0)]),
        (1, [('=', 'avm1.clip._root.x', 10.0),
             ('=', 'avm1.clip._root.y', 0.0)]),
    ],
    'avm1-button-state-edittext-variable-demo.swf': [
        (0, [('=', 'avm1.root.checkpointRoot', 5.0)]),
    ],
    'avm1-mirrored-parent-script-scale-demo.swf': [
        (0, [('=', 'avm1.clip._root.mir#1.probe#1.x', -25.0),
             ('=', 'avm1.clip._root.mir#1.probe#1.y', 25.0),
             ('=', 'avm1.clip._root.mir#1.scaleX', 0.5),
             ('=', 'avm1.clip._root.mir#1.scaleY', 0.5),
             ('=', 'avm1.clip._root.mir#1.rotation', 180.0)]),
    ],
    'avm1-colon-variable-relative-demo.swf': [
        (2, [('=', 'avm1.root.observedColon', 1.0),
             ('=', 'avm1.clip._root.currentFrame', 2.0)]),
    ],
    'avm1-connect434-sibling-variable-refresh-demo.swf': [
        (1, [('=', 'avm1.root.observed', 4.0),
             ('=', 'avm1.clip._root.brain2.currentFrame', 2.0)]),
    ],
    'avm1-action-call-demo.swf': [
        (1, [('=', 'avm1.clip._root.currentFrame', 2.0),
             ('=', 'avm1.clip._root.helper.currentFrame', 1.0),
             ('=', 'avm1.clip._root.helper.x', 11.0),
             ('=', 'avm1.clip._root.helper.y', 22.0),
             ('~', 'avm1.clip._root.helper.rotation', 33.0),
             ('bool', 'avm1.clip._root.helper.visible', False)]),
    ],
    'avm1-action-call-root-label-case-swf4-demo.swf': [
        (1, [('=', 'avm1.root.rootCallCount', 1)]),
    ],
    # AVM1 visibility removes a clip from drawing and hit testing only. Its
    # player-list frame entries and DoAction tags continue while the clip plays.
    'avm1-hidden-clip-frame-actions-demo.swf': [
        (0, [('bool', 'avm1.clip._root.hidden.visible', False),
             ('=', 'avm1.clip._root.x', 11),
             ('=', 'avm1.clip._root.hidden.frameEntries', 1)]),
        (1, [('bool', 'avm1.clip._root.hidden.visible', False),
             ('=', 'avm1.clip._root.x', 22),
             ('=', 'avm1.clip._root.hidden.currentFrame', 2),
             ('=', 'avm1.clip._root.hidden.frameEntries', 2)]),
        (1, [('bool', 'avm1.clip._root.hidden.visible', False),
             ('=', 'avm1.clip._root.x', 33),
             ('=', 'avm1.clip._root.hidden.currentFrame', 3),
             ('=', 'avm1.clip._root.hidden.frameEntries', 3)]),
        (1, [('=', 'avm1.clip._root.x', 11),
             ('=', 'avm1.clip._root.hidden.currentFrame', 1),
             ('=', 'avm1.clip._root.hidden.frameEntries', 4)]),
    ],
    # The dragged clip overlaps a named target behind it. `_droptarget` must
    # identify that target rather than the moving clip when the release handler
    # copies the property into `dropPath`.
    'avm1-drag-drop-target-swf6-demo.swf': [
        (0, [('no', 'avm1.root.dropMatched', None),
             ('=', 'avm1.clip._root.currentFrame', 2),
             ('bool', 'avm1.clip._root.playing', False)]),
        (20, [('=', 'avm1.clip._root.currentFrame', 2)]),
        ([['mousemove', 110., 110., False], ['mouse', 110., 110., True],
          ['mousemove', 210., 110., False], ['mouse', 210., 110., False]], 0,
         [('bool', 'avm1.root.dropMatched', True),
          ('bool', 'avm1.root.dragStarted', True),
          ('~', 'avm1.clip._root.dragger.x', 200.),
          ('~', 'avm1.clip._root.dragger.y', 100.)]),
    ],
    # SWF 6 ClipAction PRESS 0x400 starts a startDrag on the placement and RELEASE 0x800
    # runs EndDrag. The route hovers inside the box (the reference fires PRESS only from
    # the hit-test hover, core/src/player.rs:1749 `mouse_data.hovered`), presses, drags
    # and releases INSIDE, then moves the pointer far away: the reference stops the drag
    # at the inside release, so the instance stays parked at 150,100 and a later mousemove
    # cannot move it. `dragStarted` is the script variable the PRESS handler writes, so it
    # stays true and only proves the handler ran.
    'avm1-drag-press-release-swf6-demo.swf': [
        ([('mousemove', 110., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 100.),
            ('~', 'avm1.clip._root.dragger.y', 100.),
            ('no', 'avm1.root.dragStarted', None)]),
        ([('mouse', 110., 110., True)], 0, [
            ('bool', 'avm1.root.dragStarted', True),
            ('~', 'avm1.clip._root.dragger.x', 100.),
            ('no', 'avm1.root.v6PressCount', None)]),
        ([('mousemove', 150., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 140.),
            ('~', 'avm1.clip._root.dragger.y', 100.),
            ('bool', 'avm1.root.dragStarted', True)]),
        ([('mouse', 160., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 150.),
            ('bool', 'avm1.root.dragStarted', True)]),
        ([('mousemove', 350., 350., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 150.),
            ('~', 'avm1.clip._root.dragger.y', 100.),
            ('bool', 'avm1.root.dragStarted', True)]),
    ],
    # ActionStartDrag starts in a release handler. Ruffle synchronizes a locked-center
    # drag after the release action runs; the pointer does not move again, so the target
    # position at this boundary pins the post-action drag update. At the worker's 2.25x
    # physical viewport, rounded stage dimensions map the logical center to 109.95.
    'avm1-drag-lock-center-release-demo.swf': [
        (0, [
            ('~', 'avm1.clip._root.dragger.x', 100.),
            ('~', 'avm1.clip._root.dragger.y', 100.),
            ('no', 'avm1.root.dragStarted', None)]),
        ([('mousemove', 110., 110., False),
          ('mouse', 110., 110., True),
          ('mouse', 110., 110., False)], 0, [
            ('~', 'avm1.clip._root.dragger.x', 109.95),
            ('~', 'avm1.clip._root.dragger.y', 109.95),
            ('bool', 'avm1.root.dragStarted', True)]),
    ],
    # startDrag runs during frame execution after the pointer has moved. The
    # frame update must apply the locked-center position before the next snapshot.
    'avm1-drag-lock-center-frame-action-demo.swf': [
        (0, [
            ('~', 'avm1.clip._root.dragger.x', 100.),
            ('~', 'avm1.clip._root.dragger.y', 100.)]),
        ([('mousemove', 110., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 109.95),
            ('~', 'avm1.clip._root.dragger.y', 109.95)]),
    ],
    # The stage root is stopped while its placed clip advances and starts a
    # drag. Ruffle updates the drag after that stopped-root frame pass too.
    'avm1-drag-lock-center-stopped-root-demo.swf': [
        (0, [
            ('~', 'avm1.clip._root.dragger.x', 100.),
            ('~', 'avm1.clip._root.dragger.y', 100.)]),
        ([('mousemove', 110., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 109.95),
            ('~', 'avm1.clip._root.dragger.y', 109.95)]),
    ],
    # Same fixture shape with a CONSTRAINED startDrag (pixel bounds 0..200 px): the
    # pointer drags past the clamp, so the instance is held at x=200 while the pointer
    # leaves the box, and the release lands OUTSIDE the pressed placement. The reference
    # answers ClipEventReleaseOutside 0x1000 and not ClipEventRelease 0x800
    # (core/src/player.rs:1764 `mouse_data.pressed` versus :1770 `released_inside`), which
    # still runs EndDrag: the instance stays frozen at 200 for the rest of the route.
    'avm1-drag-press-release-outside-swf6-demo.swf': [
        ([('mousemove', 110., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 100.),
            ('~', 'avm1.clip._root.dragger.y', 100.),
            ('no', 'avm1.root.dragStarted', None),
            ('no', 'avm1.root.v6PressCount', None)]),
        ([('mouse', 110., 110., True)], 0, [
            ('bool', 'avm1.root.dragStarted', True),
            ('=', 'avm1.root.v6PressCount', 1),
            ('~', 'avm1.clip._root.dragger.x', 100.)]),
        ([('mousemove', 150., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 140.),
            ('bool', 'avm1.root.dragStarted', True)]),
        ([('mousemove', 300., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 200.),
            ('bool', 'avm1.root.dragStarted', True)]),
        ([('mouse', 300., 110., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 200.),
            ('bool', 'avm1.root.dragStarted', False),
            ('=', 'avm1.root.v6ReleaseOutsideCount', 1),
            ('no', 'avm1.root.v6ReleaseCount', None),
            ('=', 'avm1.root.v6PressCount', 1)]),
        ([('mousemove', 350., 350., False)], 1, [
            ('~', 'avm1.clip._root.dragger.x', 200.),
            ('bool', 'avm1.root.dragStarted', False)]),
    ],
    # Gates for the loaded-level clock family, values from the reference worker's own answers on the
    # fixtures make_fixtures.py emits (never from NSR). `host-regeturl-level-demo.swf` is the RabbitKi
    # ller shape: the host re-`getURL`s the same level file and re-navigates it on every one of its five
    # frames, and the reference enters the level once so `_level3.frameEntries` stays 1 while the stage
    # stops at its own Stop. `host-extra-stop-after-nav-demo.swf` navigates the level and then keeps ac
    # ting in the SAME DoAction block, where the reference continues (NSR inserts an extra Stop, `duel-
    # levpath.probe.txt` index 27) so the stage and its named child keep playing and the level stays pl
    # aying.
    'host-regeturl-level-demo.swf': [
        (5, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._root.frameEntries', 2),
            ('=', 'avm1.clip._root.playing', 0),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('=', 'avm1.clip._level3.playing', 0),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
    ],
    # `host-regeturl-level-playing-demo.swf` is the same host navigation with the loaded level
    # carrying NO Stop of its own, so the level clip stays playing and the reference's execution
    # list enters it once per host player frame (`../RuffleTrace core/src/display_object/movie_clip
    # .rs:510-527` walks the list every frame, `:465-470` accrues `avm1_frame_entries` only inside
    # `if self.playing()`): over four host ticks the level answers 1,2,3,4 entries while its clock
    # walks 1,2,3 and WRAPS back to 1 inside the level's three frames (values from the reference
    # worker, debug-tmp/duel-audit/regetplaying/ruffle-ref2-state.f5.json through debug-tmp/regetp.probe).
    # NSR matches the entry count but parks the level clock at 3 instead of wrapping and answers the
    # stopped stage's `_root.frameEntries` 0 against 2 (debug-tmp/duel-rk-regetnsr1.txt), which is
    # rabbitkiller's `_level2.currentFrame` 1 against 5 with `_level2.frameEntries` 89-91 against 4-8.
    # `host-regeturl-wait-frame-level-demo.swf` is RabbitKiller's level-frame shape: the host re-`getURL`s and re-navigates the SAME level
    # (`SetTarget _level3` + `GotoFrame 0` + `Play`) on every one of its four frames, and the level's frame-1 block STARTS with WaitForFrame
    # (`wait-frame-level.swf`, the `0x8a` + Push + `Play` preamble rabbitkiller shows as `>> 48 ruf: offset=0 opcode=0x8a target=_level3`). The
    # reference advances that level by its OWN stream, so its entries climb faster than the host's (7 against 8 host entries) and its clock
    # wraps, while NSR re-runs the level's frame-1 block once per host nav (NSR answers 25 entries with 2 children drawn). Values are the
    # reference worker's own answers on this fixture (probe_runner --file debug-tmp/waitframe-ref.probe --runner ruffle --tag wfsched,
    # debug-tmp/duel-audit/waitframe/duel-wfsched.probe.txt); NSR's own answers are in debug-tmp/duel-audit/waitframe/duel-wfschednsr.probe.txt.
    'host-regeturl-wait-frame-level-demo.swf': [
        (4, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._root.frameEntries', 5),
            ('=', 'avm1.clip._root.playing', 1),
            ('=', 'avm1.clip._level3.currentFrame', 0),
            ('=', 'avm1.clip._level3.frameEntries', 4),
            ('=', 'avm1.clip._level3.playing', 1),
            ('=', 'avm1.clip._level3.childCount', 0),
            ('=', 'avm1.clip._level3.width', 0),
            ('=', 'avm1.clip._level3.height', 0),
        ]),
    ],
    # Progressive readiness: the first pass exposes fewer than 150 root frames, so frame 1
    # skips Stop. Later preloads satisfy the same wait. Both NSR and Ruffle are pinned at the
    # initial and eight-tick boundaries; Adobe Player 32 logged only 2 frames at frame 1.
    'progressive-frame-readiness-demo.swf': [
        (0, [
            ('=', 'avm1.clip._root.waitRan', 1),
            ('=', 'avm1.clip._root.waitFrameArg', 150),
            ('=', 'avm1.clip._root.waitSatisfied', 0),
            ('=', 'avm1.clip._root.waitSkipped', 1),
            ('bool', 'avm1.clip._root.playing', True),
        ]),
        (8, [
            ('=', 'avm1.clip._root.waitRan', 1),
            ('=', 'avm1.clip._root.waitFrameArg', 150),
            ('=', 'avm1.clip._root.waitSatisfied', 1),
            ('=', 'avm1.clip._root.waitSkipped', 0),
            ('>', 'avm1.clip._root.waitFramesLoaded', 149),
            ('>', 'avm1.clip._root.framesLoaded', 149),
            ('bool', 'avm1.clip._root.playing', False),
        ]),
    ],
    # A local SWF with its high-numbered root frames after a large unused symbol.
    # Adobe Player 32's instrumented Beermat run recorded `_framesloaded=24` at
    # root frame 2 before `WaitForFrame(18)`; its frame-2 GotoFrame(13) therefore
    # runs and parks the root at frame 14. Ruffle reports the same state after
    # its first player preload pass. The large opaque payload should not count
    # like thousands of parsed timeline tags; this pins that local-file case
    # separately from the many-shape progressive readiness fixture.
    'local-file-frame-readiness-demo.swf': [
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 14),
            ('bool', 'avm1.clip._root.playing', False),
            ('=', 'avm1.clip._root.framesLoaded', 24),
            ('=', 'avm1.clip._root.waitFrameArg', 18),
            ('=', 'avm1.clip._root.waitFramesLoaded', 24),
            ('=', 'avm1.clip._root.waitSatisfied', 1),
            ('=', 'avm1.clip._root.waitSkipped', 0),
        ]),
    ],
    'host-regeturl-level-playing-demo.swf': [
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._root.frameEntries', 2),
            ('=', 'avm1.clip._root.playing', 0),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('=', 'avm1.clip._level3.playing', 1),
            ('=', 'avm1.clip._level3.childCount', 1),
            ('=', 'avm1.clip._level3.width', 40),
            ('=', 'avm1.clip._level3.height', 40),
        ]),
        (4, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._root.frameEntries', 2),
            ('=', 'avm1.clip._root.playing', 0),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 5),
            ('=', 'avm1.clip._level3.playing', 1),
        ]),
    ],
    # `host-walk-order-level-stop-demo.swf` places a named child that carries its OWN Stop and then
    # navigates a loaded level in the same host block. Reference answers below are the reference worker's
    # own scalars on this fixture (probe_runner --file debug-tmp/walkorderq.txt --runner ruffle, three
    # ticks, debug-tmp/duel-audit/walkorder/ruffle-ref-state.w1.json): the stage keeps playing (4 entries,
    # its child `schild` reaches currentFrame 2) while the level enters exactly ONCE (frameEntries 1, clock
    # still 0) - NSR entered it twice (debug-tmp/sweep-pins.txt).
    'host-walk-order-level-stop-demo.swf': [
        (3, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._root.frameEntries', 4),
            ('=', 'avm1.clip._root.playing', 1),
            ('=', 'avm1.clip._level3.currentFrame', 0),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('=', 'avm1.clip._level3.playing', 1),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
    ],
    'host-extra-stop-after-nav-demo.swf': [
        (4, [
            ('=', 'avm1.clip._root.currentFrame', 2),
            ('=', 'avm1.clip._root.frameEntries', 5),
            ('=', 'avm1.clip._root.playing', 1),
            ('=', 'avm1.clip._root.schild.currentFrame', 2),
            ('=', 'avm1.clip._root.schild.playing', 1),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            # The level now carries rabbitkiller's `maske.swf` frame-1 WaitForFrame block and frame-2
            # self loop (`tests/make_fixtures.py`, verified against `debug-tmp/maske-walk.txt`), so the
            # reference sweep enters it four times over these four host frames, not three.
            ('=', 'avm1.clip._level3.frameEntries', 4),
            ('=', 'avm1.clip._level3.playing', 1),
            # The extended level places NAMED children at its own frames 2 and 3 (rabbitkiller's `maske.swf`
            # and `Huhn.swf` shape), so a level parked at frame 1 must show NOTHING: a movie clip binds
            # exactly the frame its playhead names (docs/swf-spec-19.txt:1157-1163, ../RuffleTrace
            # core/src/display_object/movie_clip.rs:453 indexes frames[current_frame - 1]), so the
            # reference answers childCount 0 with width/height 0 at the park (debug-tmp/duel-levelbox-
            # named.txt ruffle lines) while NSR had folded frame 2's named `huhn` into the parked frame
            # (childCount 1, a 40x40 box).
            ('=', 'avm1.clip._level3.childCount', 0),
            ('=', 'avm1.clip._level3.width', 0),
            ('=', 'avm1.clip._level3.height', 0),
        ]),
    ],
    # RabbitKiller's menu loop: three host frames each carry `getURL(stack-level3-demo.swf,_level3)`,
    # `SetTarget _level3`, `GotoFrame 0` and `Play`, and the last frame ends with a Stop aimed at the
    # root (`tests/make_fixtures.py`, `debug-tmp/hostwalk.txt`). The reference re-instantiates the level
    # every host frame, so its frame block enters 9 times over eight host ticks while the level parks at
    # its own frame 0 with `playing` 1 and no children bound; the trailing host Stop resolves to the
    # pool's base clip (`../RuffleTrace core/src/avm1/activation.rs:395-406 target_clip()`), not the level.
    # Re-derived under the sweep's own schedule (8 one-frame `tick = 1 dt=0.034` commands, like fixture_tests.py's
    # stage ticks), debug-tmp/duel-audit/menu-loop/duel-sched.probe.txt: the reference answers `_root.frameEntries` 9
    'menu-loop-level-reload-demo.swf': [
        (8, [
            ('=', 'avm1.clip._root.frameEntries', 9),
            ('=', 'avm1.clip._root.currentFrame', 3),
            ('=', 'avm1.clip._level3.frameEntries', 8),
            ('=', 'avm1.clip._level3.currentFrame', 0),
            ('=', 'avm1.clip._level3.playing', 1),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
    ],
    'menu-loop-level-reload-swf5-demo.swf': [
        (8, [
            ('=', 'avm1.clip._root.frameEntries', 9),
            ('=', 'avm1.clip._root.currentFrame', 3),
            ('=', 'avm1.clip._level3.frameEntries', 8),
            ('=', 'avm1.clip._level3.currentFrame', 0),
            ('=', 'avm1.clip._level3.playing', 1),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
    ],
    # Restored sweep pins for the four fixtures that have no runtime_tests.cpp block. Values are the
    # reference worker's own answer: the SWF4 string store publishes `avm1.root.answer` 42 (the type-0
    # CSTRING coerces on publish) and `avm1.root.movieInfo` 0 - the multi-word literal stores but
    # publishes 0 in the reference too, which is the coercion this fixture exists to pin - and the
    # `framesLoaded`/`totalFrames` pair only answers for movie clips, so the placed DefineSprite's
    # `body` pair answers 2 while a shape placement answers nothing.
    'avm1-root-string-store-sw4-demo.swf': [
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._root.frameEntries', 2),
            ('bool', 'avm1.clip._root.playing', False),
            ('=', 'avm1.root.answer', 42),
            ('=', 'avm1.root.movieInfo', 0),
        ]),
    ],
    'shape-new-styles-table-demo.swf': [
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('=', 'avm1.clip._root.frameEntries', 2),
            ('bool', 'avm1.clip._root.playing', False),
        ]),
    ],
    'sprite-frames-loaded-pair-demo.swf': [
        (1, [
            ('=', 'avm1.clip._root.body.framesLoaded', 2),
            ('=', 'avm1.clip._root.body.totalFrames', 2),
            ('=', 'avm1.clip._root.framesLoaded', 1),
            ('=', 'avm1.clip._root.totalFrames', 3),
        ]),
    ],
    # The advancing level pair: the level is loaded ONCE on the host's frame 1 and has no goto of its own, so
    # Frame 2 loads the level while the player's current clip-execution snapshot is being walked. The new
    # level must wait until the next player pass to enter frame 1; frame 2 then places `huhn` on the third
    # explicit tick. Values are the reference worker's answers from the delayed-load probe.
    'host-plays-level-children.swf': [
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 0),
            ('=', 'avm1.clip._level3.frameEntries', 0),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 2),
            ('=', 'avm1.clip._level3.frameEntries', 2),
            ('=', 'avm1.clip._level3.childCount', 1),
        ]),
    ],
    # A stopped one-frame host loads a one-frame level whose placed six-frame
    # cloner consumes RandomNumber on frame 1 and returns there from frame 6.
    # The player keeps advancing the child clip after the level root stops, and
    # each self-goto re-enters the frame-1 action. Ruffle's RNG count after 20
    # explicit player ticks is 4 (initial entry plus three loop entries).
    'loaded-level-rng-loop-demo.swf': [
        (20, [
            ('=', 'avm1.player.rng_draw_count', 4),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
        ]),
    ],
    # With the host still playing, the stopped loaded-level root is visited
    # once while its placed child advances on every subsequent player frame.
    # The child's frame-6 goto re-enters frame 1 on the sixth tick.
    'loaded-level-rng-loop-running-host-demo.swf': [
        (6, [
            ('=', 'avm1.player.rng_draw_count', 2),
            ('=', 'avm1.clip._root.currentFrame', 7),
            ('=', 'avm1.clip._level3.frameEntries', 1),
        ]),
    ],
    # ActionScript 2 ClipEventMouseMove is raised for each on-stage MovieClip.
    # Both the host and Level-3 marker cover the pointer; a handler in the top
    # loaded level must not consume the host marker's event.
    'loaded-level-mousemove-demo.swf': [
        (2, [
            ('=', 'avm1.clip._root.hostMarker.currentFrame', 1),
            ('=', 'avm1.clip._level3.levelMarker.currentFrame', 1),
        ]),
        ([['mousemove', 10, 10, False]], 0, [
            ('=', 'avm1.clip._root.hostMarker.currentFrame', 2),
            ('=', 'avm1.clip._level3.levelMarker.currentFrame', 2),
        ]),
    ],
    'avm1-sibling-mousemove-order-demo.swf': [
        (1, [
            ('=', 'avm1.root.mouseOrder', 0),
        ]),
        ([['mousemove', 10, 10, False]], 0, [
            ('=', 'avm1.root.mouseOrder', 1),
        ]),
    ],
    # The loaded level's root stops on its first frame, but its placed three-frame
    # child remains on Ruffle's global AVM1 clip execution list. The child adds a
    # second 40px square on its next player pass, widening the level's live bounds
    # from 40 to 80 while the level root remains parked at one frame entry. It then
    # removes that square on its following pass. Values are from the Ruffle worker
    # run of stopped-loaded-level-child-clock-demo.swf.
    'stopped-loaded-level-child-clock-demo.swf': [
        (2, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('bool', 'avm1.clip._level3.playing', False),
            ('=', 'avm1.clip._level3.childCount', 1),
            ('=', 'avm1.clip._level3.width', 80),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('bool', 'avm1.clip._level3.playing', False),
            ('=', 'avm1.clip._level3.childCount', 1),
            ('=', 'avm1.clip._level3.width', 40),
        ]),
    ],
    # A level already present in the player's clip list can be navigated by the
    # host and place a child during that same player frame. Ruffle applies the
    # child's frame-1 Stop before the frame returns.
    'host-reenter-level-child-entry-demo.swf': [
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 2),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('=', 'avm1.clip._level3.childCount', 1),
            ('=', 'avm1.clip._level3.newChild.characterId', 180),
            ('=', 'avm1.clip._level3.newChild.frameEntries', 1),
            ('bool', 'avm1.clip._level3.newChild.playing', False),
        ]),
    ],
    # After an already-instantiated level is explicitly sent back to frame 1,
    # its next player pass advances to frame 2 as one operation: the frame-2
    # placement is present when its Stop runs. Values are from the Ruffle side
    # of debug-tmp/duel-audit/level-goto-binding/duel-baseline2.probe.txt.
    'host-level-goto-frame-binding-demo.swf': [
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 2),
            ('=', 'avm1.clip._level3.childCount', 0),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 2),
            ('=', 'avm1.clip._level3.frameEntries', 3),
            ('bool', 'avm1.clip._level3.playing', False),
            ('=', 'avm1.clip._level3.childCount', 1),
            ('=', 'avm1.clip._level3.width', 40),
        ]),
    ],
    'host-level-goto-action-reentry-demo.swf': [
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.x', 77),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 2),
            ('=', 'avm1.clip._level3.x', 77),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 3),
            ('=', 'avm1.clip._level3.x', 77),
        ]),
    ],
    # A parked host continues running its player's AVM1 clip list. The loaded
    # level's frame-2 self-goto must still drain the destination frame-1 action.
    'host-stopped-level-self-goto-demo.swf': [
        (6, [
            ('=', 'avm1.clip._root.currentFrame', 2),
            ('=', 'avm1.clip._root.frameEntries', 2),
            ('bool', 'avm1.clip._root.playing', False),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 6),
            ('bool', 'avm1.clip._level3.playing', True),
            ('=', 'avm1.clip._level3.x', 77),
            ('=', 'avm1.clip._level3.waitFrameArg', 2),
            ('=', 'avm1.clip._level3.waitSatisfied', 1),
        ]),
    ],
    # Existing clips enter before the loaded root's frame action. A child
    # placed after that DoAction enters afterward, so its first-frame write
    # wins with x=40.
    'host-loaded-level-entry-order-demo.swf': [
        (2, [
            ('=', 'avm1.clip._level3.x', 40),
            ('=', 'avm1.clip._root.hostChild.frameEntries', 2),
            ('=', 'avm1.clip._level3.levelChild.frameEntries', 2),
            ('=', 'avm1.clip._level3.newChild.frameEntries', 1),
        ]),
    ],
    # A fresh level child runs at placement before the player-list walk resumes
    # at the older level. The older level's frame action must therefore win.
    'fresh-level-child-order-demo.swf': [
        (2, [('=', 'avm1.clip._level3.x', 10)]),
    ],
    'loaded-level-clone-entry-order-demo.swf': [
        (2, [('=', 'avm1.clip._level3.x', 99)]),
    ],
    # The level-2 CloneSprite is created before its DoAction loads level 3.
    # Ruffle's player execution list visits the newer level-3 child first,
    # followed by the older source and clone; the older clone's write wins.
    'loaded-level-clone-player-order-demo.swf': [
        (4, [
            ('=', 'avm1.clip._level2.x', 99),
        ]),
    ],
    # The level-2 cloner creates a clone during a player pass. Its frame-1
    # action runs before level 3's next child frame action, whose x=30 write wins.
    'loaded-level-inline-clone-order-demo.swf': [
        (4, [
            ('=', 'avm1.clip._level2.x', 30),
        ]),
    ],
    # Ruffle runs the new clone entry after the sibling already in the FIFO.
    # The clone's repeating one-frame action also exposes queue timing: by the
    # sixth level tick Ruffle has entered it twice, while baseline NSR enters it
    # three times. This is separate from the 77/30 first-div marker ordering.
    'loaded-level-queued-clone-order-demo.swf': [
        (4, [
            ('=', 'avm1.clip._level2.x', 99),
            ('=', 'avm1.clip._level2.lateClone.frameEntries', 1),
        ]),
        (2, [
            ('=', 'avm1.clip._level2.lateClone.frameEntries', 2),
        ]),
    ],
    # Hase's cloned frame-11 seek/resume overlaps Wanze's queued frame-2 and
    # destination frame-1 actions while the older Level-3 timer is pending.
    # The host now parks the level-2 ROOT with SetTarget + GotoFrame + Stop
    # (rabbitkiller's tellTarget("_level2/"){gotoAndStop("stop")} shape, maske
    # frame 15). Values are the Ruffle worker's own answers on the new shape
    # (debug-tmp/duel-audit/rabbitkiller/duel-park-ref.probe.txt plus the
    # fixture_tests.py stage-schedule run, 2026-12-16): the parked root keeps
    # currentFrame 2 / frameEntries 1 / playing false, while the placed
    # children keep advancing (cloner 10, lateHase entered twice, nested hase
    # cycling to 3/11 entries, currentFrame 1 at tick 20) and the marker stays
    # 31. Baseline NSR over-drains: lateHase.frameEntries 3/11 against 2.
    'loaded-level-late-hase-drain-demo.swf': [
        (12, [
            ('=', 'avm1.clip._level2.x', 31),
            ('=', 'avm1.clip._level2.currentFrame', 2),
            ('=', 'avm1.clip._level2.frameEntries', 1),
            ('bool', 'avm1.clip._level2.playing', False),
            ('=', 'avm1.clip._level2.cloner.currentFrame', 10),
            ('=', 'avm1.clip._level2.lateHase.currentFrame', 1),
            ('=', 'avm1.clip._level2.lateHase.frameEntries', 2),
            ('=', 'avm1.clip._level2.lateHase.hase.frameEntries', 3),
        ]),
        (8, [
            ('=', 'avm1.clip._level2.x', 31),
            ('=', 'avm1.clip._level2.currentFrame', 2),
            ('=', 'avm1.clip._level2.frameEntries', 1),
            ('bool', 'avm1.clip._level2.playing', False),
            ('=', 'avm1.clip._level2.lateHase.frameEntries', 2),
            ('=', 'avm1.clip._level2.lateHase.hase.frameEntries', 11),
            ('=', 'avm1.clip._level2.lateHase.hase.currentFrame', 1),
        ]),
    ],
    # After the parked Level-2 clone/Hase path is established, the host button
    # seeks Wanze to frame 1 while the Level-3 timer has its regular frame-2
    # action queued. Wanze's destination action seeks back to frame 1 and must
    # drain ahead of the timer, canceling the timer's pending action.
    'loaded-level-wanze-timer-clone-order-demo.swf': [
        (20, [
            ('=', 'avm1.clip._level2.x', 77),
            ('=', 'avm1.clip._level3.wanze.currentFrame', 1),
            ('=', 'avm1.clip._level3.timer.currentFrame', 2),
        ]),
        ([
            ('mousemove', 110, 110, False),
            ('mouse', 110, 110, True),
        ], 1, []),
        ([
            ('mouse', 110, 110, False),
        ], 1, [
            ('=', 'avm1.clip._level2.x', 77),
            ('=', 'avm1.clip._level3.wanze.currentFrame', 1),
            ('=', 'avm1.clip._level3.timer.currentFrame', 2),
        ]),
    ],
    # Both regular entries run on the loaded level's player pass; the older
    # sibling's x=30 write is last.
    'loaded-level-regular-frame-entry-order-demo.swf': [
        (4, [('=', 'avm1.clip._level2.x', 30)]),
    ],
    'loaded-level-goto-play-regular-entry-order-demo.swf': [
        (5, [('=', 'avm1.clip._level2.x', 99)]),
    ],
    # Capture the first loaded-level player pass while Hase's nested first-frame
    # entry and GotoFrame/Play overlap Wanze's frame-specific action entries.
    'loaded-level-goto-play-sibling-frame-demo.swf': [
        (1, [('=', 'avm1.clip._level2.x', 30)]),
    ],
    # Revisit the overlapping Wanze frame-action and Hase GotoFrame/Play entry
    # across several host ticks; the per-frame markers identify which queued
    # action ran, while frameEntries records how many Wanze entries drained.
    'loaded-level-goto-play-recurring-frame-entry-demo.swf': [
        (1, [
            ('=', 'avm1.clip._level2.x', 30),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 1),
        ]),
        (1, [
            ('=', 'avm1.clip._level2.x', 55),
            ('=', 'avm1.clip._level3.currentFrame', 2),
            ('=', 'avm1.clip._level3.frameEntries', 2),
        ]),
        (2, [
            ('=', 'avm1.clip._level2.x', 30),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 4),
        ]),
        (6, [
            ('=', 'avm1.clip._level2.x', 30),
            ('=', 'avm1.clip._level3.currentFrame', 1),
            ('=', 'avm1.clip._level3.frameEntries', 10),
        ]),
    ],
    # Hase enters level 2 before Wanze enters level 3. Their frame-2 actions
    # each seek to frame 1 and resume while both regular entries are queued;
    # Ruffle drains Hase before Wanze, so Wanze's shared marker is the final write.
    'loaded-level-first-div-order-demo.swf': [
        (1, [
            ('=', 'avm1.clip._level2.x', 77),
        ]),
        (1, [
            ('=', 'avm1.clip._level2.x', 30),
            ('=', 'avm1.clip._level2.hase_3.currentFrame', 1),
            ('=', 'avm1.clip._level2.hase_3.frameEntries', 2),
            ('=', 'avm1.clip._level3.wanze.currentFrame', 1),
            ('=', 'avm1.clip._level3.wanze.frameEntries', 2),
        ]),
    ],
    # During the overlap, Level 3's Eierwurf clones a host source while Hase,
    # Wanze, and the later host eier_snd have regular entries. Ruffle queues the
    # clone's nested frame action after the active entry queue. NSR currently
    # leaves the cross-session clone without its authored child.
    'loaded-level-first-div-refresh-drain-demo.swf': [
        (1, [('=', 'avm1.clip._level2.x', 77)]),
        (1, [('=', 'avm1.clip._level2.x', 77)]),
    ],
    # The stage root is stopped, but Level 3 explicitly resumes its root
    # eier_snd child while Hase and Wanze enter. The player-wide clip order is
    # Hase, eier_snd, Wanze; the final shared marker must therefore be Wanze's.
    'loaded-level-first-div-stopped-host-child-demo.swf': [
        (4, [('=', 'avm1.clip._level2.x', 30)]),
    ],
    # `hase_1` is a root child with a nested Hase; the root-level cloner is
    # instantiated later. Their frame 11 and frame 6 actions are queued
    # together; Ruffle executes the cloner before the nested Hase.
    'loaded-level-nested-hase-cloner-order-demo.swf': [
        (11, [
            ('=', 'avm1.clip._level2.x', 77),
        ]),
    ],
    # Wanze frame 2 self-seeks to frame 1 and resumes play while Hase performs
    # the same navigation in another loaded level. Its nested child exposes
    # duplicate first-frame entry handling.
    'loaded-level-wanze-self-goto-play-entry-demo.swf': [
        (6, [
            ('=', 'avm1.clip._level2.hase_3.nestedEntry.frameEntries', 2),
        ]),
    ],
    'loaded-level-nested-child-entry-control-demo.swf': [
        (6, [
            ('=', 'avm1.clip._level2.hase_3.nestedEntry.frameEntries', 2),
        ]),
    ],
    'loaded-clone-nested-entry-demo.swf': [
        (2, [('=', 'avm1.clip._level3.clone.y', 1)]),
    ],
    'loaded-clone-parent-goto-child-clock-demo.swf': [
        (2, [
            ('=', 'avm1.clip._level3.clone.nested.currentFrame', 4),
            ('=', 'avm1.clip._level3.clone.nested.childCount', 8),
            ('=', 'avm1.clip._level3.clone.nested.childAt0', 222),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.clone.nested.currentFrame', 4),
            ('=', 'avm1.clip._level3.clone.nested.childCount', 8),
        ]),
        (1, [
            ('=', 'avm1.clip._level3.clone.nested.currentFrame', 4),
            ('=', 'avm1.clip._level3.clone.nested.childCount', 8),
        ]),
    ],
    # Binding a CloneSprite subtree must not reset its asynchronously loaded
    # level root's playhead while that root's frame-2 action is running.
    'avm1-clone-preserves-parent-frame-demo.swf': [
        (2, [
            ('=', 'avm1.clip._level2.currentFrame', 2),
            ('=', 'avm1.clip._level2.lateClone.currentFrame', 1),
        ]),
    ],
    'avm1-clone-nested-first-entry-swf4-demo.swf': [
        (0, [
            ('=', 'avm1.clip._root.x', 1),
            ('=', 'avm1.clip._root.clone.y', 1),
        ]),
    ],
    'avm1-clone-nested-clock-swf4-demo.swf': [
        (0, [
            ('no', 'avm1.clip._root.clone.currentFrame', None),
        ]),
        (1, [
            ('=', 'avm1.clip._root.clone.nested.currentFrame', 1),
            ('=', 'avm1.clip._root.clone.nested.frameEntries', 1),
            ('=', 'avm1.clip._root.clone.nested.childCount', 1),
            ('=', 'avm1.clip._root.clone.nested.x', 11),
        ]),
        (1, [
            ('=', 'avm1.clip._root.clone.nested.currentFrame', 2),
            ('=', 'avm1.clip._root.clone.nested.frameEntries', 2),
            ('=', 'avm1.clip._root.clone.nested.childCount', 2),
            ('=', 'avm1.clip._root.clone.nested.x', 22),
        ]),
        (1, [
            ('=', 'avm1.clip._root.clone.nested.currentFrame', 3),
            ('=', 'avm1.clip._root.clone.nested.frameEntries', 3),
            ('=', 'avm1.clip._root.clone.nested.childCount', 2),
            ('=', 'avm1.clip._root.clone.nested.x', 33),
        ]),
    ],
    'avm1-clone-parent-goto-child-clock-swf4-demo.swf': [
        (0, [
            ('no', 'avm1.clip._root.clone.currentFrame', None),
        ]),
        (1, [
            ('=', 'avm1.clip._root.clone.nested.currentFrame', 1),
            ('=', 'avm1.clip._root.clone.nested.frameEntries', 1),
            ('=', 'avm1.clip._root.clone.nested.x', 11),
        ]),
        (1, [
            ('=', 'avm1.clip._root.clone.nested.currentFrame', 2),
            ('=', 'avm1.clip._root.clone.nested.frameEntries', 2),
            ('=', 'avm1.clip._root.clone.nested.x', 22),
        ]),
        (1, [
            ('=', 'avm1.clip._root.clone.nested.currentFrame', 3),
            ('=', 'avm1.clip._root.clone.nested.frameEntries', 3),
            ('=', 'avm1.clip._root.clone.nested.x', 33),
        ]),
    ],
    'avm1-clone-nested-queue-swf4-demo.swf': [
        (6, [('=', 'avm1.clip._level3.clone.y', 1)]),
    ],
    # The host child was instantiated before _level3, so Ruffle's player-wide
    # AVM1 execution list visits the newer loaded level first and the host child
    # last. Both write _level3.x; the host child's value must win on each pass.
    'host-global-level-exec-order-demo.swf': [
        (2, [
            ('=', 'avm1.clip._level3.x', 20),
            ('=', 'avm1.clip._root.hostChild.frameEntries', 3),
            ('=', 'avm1.clip._level3.frameEntries', 2),
        ]),
    ],
    'loaded-level-sibling-exec-order-demo.swf': [
        (2, [
            ('=', 'avm1.clip._level3.x', 11),
            ('=', 'avm1.clip._level3.siblingA.frameEntries', 2),
            ('=', 'avm1.clip._level3.siblingB.frameEntries', 2),
        ]),
    ],
    # A stopped root's elapsed player clock must not make a child placed when
    # Play resumes appear older than its first frame. The first-frame Stop is
    # checked immediately after the press's enter-frame.
    'avm1-stopped-root-resume-child-entry-demo.swf': [
        (10, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('bool', 'avm1.clip._root.playing', False),
        ]),
        ([['mousemove', 10, 10, False], ['mouse', 10, 10, True]], 1, [
            ('=', 'avm1.clip._root.currentFrame', 2),
            ('=', 'avm1.clip._root.late.currentFrame', 1),
            ('bool', 'avm1.clip._root.late.playing', False),
        ]),
    ],
    'avm1-stopped-root-play-resume-placement-demo.swf': [
        (6, [('=', 'avm1.clip._root.currentFrame', 1),
             ('bool', 'avm1.clip._root.playing', False)]),
        ([['mousemove', 20, 20, False], ['mouse', 20, 20, True],
          ['mouse', 20, 20, False]], 0, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('bool', 'avm1.clip._root.playing', True),
            ('no', 'avm1.root.resumeButton', None),
            ('no', 'avm1.clip._root.newGame#33.characterId', None),
        ]),
        (1, [
            ('=', 'avm1.clip._root.currentFrame', 2),
            ('bool', 'avm1.clip._root.playing', True),
            ('=', 'avm1.root.resumeButton', 55),
        ]),
    ],
    # A root NextFrame enters frame 2, whose fresh nested placement drains the
    # queued Play. The reference then advances into frame 3 and stops there.
    # Keeping the child entry nested is what distinguishes this from an ordinary
    # destination action drained after NextFrame has returned.
    'avm1-nextframe-nested-destination-play-demo.swf': [
        (0, [
            ('=', 'avm1.clip._root.currentFrame', 1),
            ('bool', 'avm1.clip._root.playing', False),
        ]),
        ([['mousemove', 10, 10, False], ['mouse', 10, 10, True]], 1, [
            ('=', 'avm1.clip._root.currentFrame', 3),
            ('=', 'avm1.clip._root.frameEntries', 2),
            ('bool', 'avm1.clip._root.playing', False),
            ('=', 'avm1.clip._root.x', 1),
            ('=', 'avm1.clip._root.y', 1),
        ]),
    ],
    'stop-parks-placed-clip-demo.swf': [
        (4, [
            ('=', 'avm1.clip._root.currentFrame', 3),
            ('bool', 'avm1.clip._root.playing', False),
            ('=', 'avm1.clip._root.body.currentFrame', 1),
        ]),
    ],
    'avm1-clone-frame-entry-swf4-demo.swf': [
        (1, [('=', 'avm1.clip._root.clone.frameEntries', 2),
             ('=', 'avm1.clip._root.clone.x', 29)]),
        (1, [('=', 'avm1.clip._root.clone.frameEntries', 3),
             ('=', 'avm1.clip._root.clone.x', 17)]),
    ],
}

AVM1_TRACE_EXPECT = {
    'avm1-root-goto-skips-remove-replacement-entry-demo.swf':
        'child frame 1\nchild frame 1',
    'avm1-loadmovie-target-clip-swf5-demo.swf': 'target clip loaded',
    'avm1-loadmovienum-xml-callback-swf5-demo.swf':
        'xmlDoc.onLoad(success: true)\ncallback called from child',
}

# A stage is (ticks, checks) or ([inputs], ticks, checks), where each input is
# [event, x, y, pressed] and runs before the stage's frame advances (fixture_tests.py
# sends the same `input` command as the duel runner). Values are the REFERENCE worker's
# answers, recorded from debug-tmp/drag/release-outside.out for the press/release routes.
def stagePayload(entry):
    if isinstance(entry[0], list):
        inputs, ticks, checks = entry
    else:
        inputs, ticks, checks = [], entry[0], entry[1]
    payload = {'ticks': ticks,
               'checks': [[k, key, exp] for (k, key, exp) in checks]}
    if inputs:
        payload['inputs'] = [[event, x, y, pressed] for (event, x, y, pressed) in inputs]
    return payload

args = sys.argv[1:]
only_version = None
for index, value in enumerate(args):
    if value == '--only-ver':
        only_version = int(args[index + 1])
    elif value == '--fixture-dir':
        fixtures = pathlib.Path(args[index + 1]).resolve()

def header_version(path):
    head = path.read_bytes()[:4]
    return head[3] if head[:3] in (b'FWS', b'CWS', b'ZWS') else 99

def source_version_names(version):
    table = root / 'tests/fixture_version.txt'
    if not table.is_file():
        return None
    names = set()
    for line in table.read_text().splitlines():
        if not line.startswith(f'[Ver{version}]') or ']' not in line:
            continue
        name = line.split(']', 1)[1].split('[Ver', 1)[0]
        if name.endswith('.swf'):
            names.add(name)
    return names

if only_version is None:
    missing = sorted(name for name in EXPECT if not (fixtures / name).is_file())
    if missing:
        raise SystemExit('Run tests/make_fixtures.py first. Missing SWFs: ' + ', '.join(missing))
version_names = source_version_names(only_version) if only_version is not None else None
selected = [name for name in EXPECT
            if (fixtures / name).is_file() and
            (only_version is None or
             (name in version_names if version_names is not None
              else header_version(fixtures / name) == only_version))]
for name in selected:
    stages = EXPECT[name]
    payload = {'stages': [stagePayload(entry) for entry in stages]}
    if name in AVM1_TRACE_EXPECT:
        payload['avm1_trace'] = AVM1_TRACE_EXPECT[name]
    stem = name[:-4]  # strip .swf
    path = fixtures / (stem + '.assertions.json')
    path.write_text(json.dumps(payload, indent=1) + '\n')
    print('wrote %s' % path.relative_to(root))

if only_version is None:
    retire_fixtures(fixtures, [
        path for path in fixtures.glob('*.assertions.json')
        if path.is_file() and path.name.removesuffix('.assertions.json') + '.swf' not in EXPECT])

# Ruffle's Flash-trace fixtures are imported as generated SWFs by make_fixtures.py.
# Their expected ActionScript output and execution metadata are emitted here too, so
# the three-engine adapter reads the same generated assertion artifact as the project.
ruffle_ready = []
if only_version is None:
    try:
        from import_ruffle_fixtures import RUFFLE_SWFS, discover
        ruffle_ready, _ruffle_deferred = discover(None)
    except (ImportError, OSError):
        ruffle_ready = []

if only_version is None:
    ruffle_output_root = fixtures / 'ruffle-import'
    if ruffle_output_root.exists():
        for stale in ruffle_output_root.rglob('*.assertions.json'):
            stale.unlink()
    for fixture in ruffle_ready:
        relative = fixture['path'].relative_to(RUFFLE_SWFS / 'avm1')
        generated_dir = ruffle_output_root / relative
        generated_dir.mkdir(parents=True, exist_ok=True)
        trace = fixture['expected'].read_text(errors='replace')
        source_swf = fixture['swf']
        payload = {
            'source': 'Ruffle AVM1 fixture with Flash expected output',
            'swf_version': fixture['swf_version'],
            'fixture': 'avm1/' + fixture['name'],
            'iterations': fixture['iterations'],
            'iteration_mode': fixture['iteration_mode'],
            'known_failure': fixture['known_failure'],
            'source_swf_sha256': hashlib.sha256(source_swf.read_bytes()).hexdigest(),
            'source_test_toml_sha256': hashlib.sha256(fixture['toml'].read_bytes()).hexdigest(),
            'expected_trace_sha256': hashlib.sha256(fixture['expected'].read_bytes()).hexdigest(),
            'expected_trace': trace,
        }
        path = generated_dir / 'trace.assertions.json'
        path.write_text(json.dumps(payload, indent=1) + '\n')
        print('wrote %s' % path.relative_to(root))

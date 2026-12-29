"""Exercise a Ruffle AVM1 checkpoint across separate worker processes.

Run after building `../RuffleTrace`'s `avm1_debug_worker` example:
    python3 tests/ruffle_state_subprocess_tests.py
"""

from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
WORKER = ROOT.parent / "RuffleTrace/target/debug/examples/avm1_debug_worker"
FIXTURE = ROOT / "tests/fixtures/avm1-button-state-edittext-variable-demo.swf"
FIXTURE_V5 = ROOT / "tests/fixtures/avm1-new-object-demo.swf"


def run_worker(config: pathlib.Path, commands: list[dict], *extra: str) -> list[dict]:
    """Run one cold worker and decode its JSON-line replies."""
    result = subprocess.run(
        [str(WORKER), str(ROOT), str(config), *extra],
        input="".join(json.dumps(command) + "\n" for command in commands),
        capture_output=True,
        text=True,
        timeout=45,
        check=False,
    )
    if result.returncode:
        raise RuntimeError(
            f"Ruffle worker exited {result.returncode}: {result.stderr}\n{result.stdout}"
        )
    replies = []
    for line in result.stdout.splitlines():
        if line.startswith("{"):
            replies.append(json.loads(line))
    errors = [reply for reply in replies if reply.get("type") == "error"]
    if errors:
        raise RuntimeError(f"Ruffle worker returned errors: {errors}\n{result.stderr}")
    return replies


def expect_property(replies: list[dict], target: str, property_name: str, expected: float) -> None:
    """Require one exact scalar property reply from the cold worker."""
    matches = [
        reply
        for reply in replies
        if reply.get("type") == "property-result"
        and reply.get("target") == target
        and reply.get("property") == property_name
    ]
    assert len(matches) == 1, f"expected one read for {target}.{property_name}: {matches}"
    result = matches[0].get("result", {})
    assert result == {"kind": "number", "value": expected}, (
        f"{target}.{property_name}: got {result}, expected {expected}"
    )


def main() -> int:
    if not WORKER.is_file():
        raise SystemExit(f"missing Ruffle worker: {WORKER}; build avm1_debug_worker first")
    if not FIXTURE.is_file():
        raise SystemExit(f"missing generated fixture: {FIXTURE}; run tests/make_fixtures.py")

    with tempfile.TemporaryDirectory(dir=ROOT / "debug-tmp", prefix="state-subprocess-") as folder:
        scratch = pathlib.Path(folder)
        config = scratch / "worker.json"
        state_file = scratch / "checkpoint.sav"
        config.write_text(json.dumps({"swf": str(FIXTURE.relative_to(ROOT))}))

        saved = run_worker(
            config,
            [
                {"command": "setOwnProperty", "target": "_root", "property": "checkpointRoot", "value": 101},
                {"command": "setOwnProperty", "target": "_root.winLabel", "property": "checkpointButton", "value": 202},
                {"command": "setOwnProperty", "target": "_root.winLabel.instance1", "property": "checkpointText", "value": 303},
                {"command": "cloneNativeCallable", "source": "Math.sin", "name": "nativeAlias", "property": "checkpointNative", "value": 404},
                {"command": "saveState", "path": str(state_file)},
                {"command": "quit"},
            ],
        )
        assert any(reply.get("type") == "state-saved" for reply in saved), saved
        assert {
            "type": "native-callable-result",
            "name": "nativeAlias",
            "result": {"kind": "cloned"},
        } in saved, saved
        archive = json.loads(state_file.read_text())
        assert archive["version"] == 11, archive.get("version")
        assert archive["header"]["version"] == 3, archive.get("header")

        restored = run_worker(
            config,
            [
                {"command": "getOwnProperty", "target": "_root", "property": "checkpointRoot"},
                {"command": "getOwnProperty", "target": "_root.winLabel", "property": "checkpointButton"},
                {"command": "getOwnProperty", "target": "_root.winLabel.instance1", "property": "checkpointText"},
                {"command": "callFunction", "name": "stateProbe"},
                {"command": "quit"},
            ],
            "--stateFile",
            str(state_file),
        )
        expect_property(restored, "_root", "checkpointRoot", 101)
        expect_property(restored, "_root.winLabel", "checkpointButton", 202)
        expect_property(restored, "_root.winLabel.instance1", "checkpointText", 303)
        calls = [reply for reply in restored if reply.get("type") == "function-result"]
        assert calls == [
            {"type": "function-result", "name": "stateProbe", "result": {"kind": "number", "value": 505.0}}
        ], calls

        removed_state_file = scratch / "removed-child.sav"
        removed = run_worker(
            config,
            [
                {"command": "removeDisplayChild", "target": "_root", "child": "winLabel"},
                {"command": "saveState", "path": str(removed_state_file)},
                {"command": "quit"},
            ],
        )
        assert {
            "type": "display-child-result",
            "target": "_root",
            "child": "winLabel",
            "result": {"kind": "removed"},
        } in removed, removed
        restored_removed = run_worker(
            config,
            [{"command": "debug-state"}, {"command": "quit"}],
            "--stateFile",
            str(removed_state_file),
        )
        states = [reply for reply in restored_removed if reply.get("type") == "debug-state"]
        assert len(states) == 1, states
        scalar_values = dict(states[0]["scalars"])
        assert scalar_values.get("avm1.clip._root.childCount") == 2.0, scalar_values
        assert scalar_values.get("avm1.clip._root.childAt0") == 151.0, scalar_values
        assert scalar_values.get("avm1.clip._root.childAt1") == 152.0, scalar_values

        reordered_state_file = scratch / "reordered-siblings.sav"
        reordered = run_worker(
            config,
            [
                {"command": "swapDisplayChildren", "target": "_root", "firstIndex": 0, "secondIndex": 1},
                {"command": "saveState", "path": str(reordered_state_file)},
                {"command": "quit"},
            ],
        )
        assert any(reply.get("type") == "display-order-result" for reply in reordered), reordered
        restored_reordered = run_worker(
            config,
            [{"command": "debug-state"}, {"command": "quit"}],
            "--stateFile",
            str(reordered_state_file),
        )
        reordered_states = [reply for reply in restored_reordered if reply.get("type") == "debug-state"]
        assert len(reordered_states) == 1, reordered_states
        reordered_scalars = dict(reordered_states[0]["scalars"])
        assert reordered_scalars.get("avm1.clip._root.childCount") == 3.0, reordered_scalars
        assert reordered_scalars.get("avm1.clip._root.childAt0") == 151.0, reordered_scalars
        assert reordered_scalars.get("avm1.clip._root.childAt1") == 151.0, reordered_scalars
        assert reordered_scalars.get("avm1.clip._root.childAt2") == 152.0, reordered_scalars
        assert reordered_scalars.get("avm1.clip._root.childDepthAt0") == 2.0, reordered_scalars
        assert reordered_scalars.get("avm1.clip._root.childDepthAt1") == 1.0, reordered_scalars
        assert reordered_scalars.get("avm1.clip._root.childDepthAt2") == 3.0, reordered_scalars

        replaced_state_file = scratch / "replaced-child.sav"
        replaced = run_worker(
            config,
            [
                {"command": "frame"},
                {"command": "swapDisplayChildren", "target": "_root", "firstIndex": 0, "secondIndex": 1},
                {"command": "debug-state"},
                {"command": "saveState", "path": str(replaced_state_file)},
                {"command": "quit"},
            ],
        )
        replaced_states = [reply for reply in replaced if reply.get("type") == "debug-state"]
        assert len(replaced_states) == 1, replaced_states
        replaced_scalars = dict(replaced_states[0]["scalars"])
        assert replaced_scalars.get("avm1.clip._root.childCount") == 3.0, replaced_scalars
        assert replaced_scalars.get("avm1.clip._root.childAt0") == 151.0, replaced_scalars
        assert replaced_scalars.get("avm1.clip._root.childAt1") == 150.0, replaced_scalars
        assert replaced_scalars.get("avm1.clip._root.childAt2") == 152.0, replaced_scalars
        assert replaced_scalars.get("avm1.clip._root.childDepthAt0") == 2.0, replaced_scalars
        assert replaced_scalars.get("avm1.clip._root.childDepthAt1") == 1.0, replaced_scalars
        assert replaced_scalars.get("avm1.clip._root.childDepthAt2") == 3.0, replaced_scalars
        assert replaced_scalars.get("avm1.clip._root.replacementLabel#1.characterId") == 150.0, replaced_scalars

        restored_replaced = run_worker(
            config,
            [{"command": "debug-state"}, {"command": "quit"}],
            "--stateFile",
            str(replaced_state_file),
        )
        restored_replaced_states = [
            reply for reply in restored_replaced if reply.get("type") == "debug-state"
        ]
        assert len(restored_replaced_states) == 1, restored_replaced_states
        restored_replaced_scalars = dict(restored_replaced_states[0]["scalars"])
        assert restored_replaced_scalars.get("avm1.clip._root.childCount") == 3.0, restored_replaced_scalars
        assert restored_replaced_scalars.get("avm1.clip._root.childAt0") == 151.0, restored_replaced_scalars
        assert restored_replaced_scalars.get("avm1.clip._root.childAt1") == 150.0, restored_replaced_scalars
        assert restored_replaced_scalars.get("avm1.clip._root.childAt2") == 152.0, restored_replaced_scalars
        assert restored_replaced_scalars.get("avm1.clip._root.childDepthAt0") == 2.0, restored_replaced_scalars
        assert restored_replaced_scalars.get("avm1.clip._root.childDepthAt1") == 1.0, restored_replaced_scalars
        assert restored_replaced_scalars.get("avm1.clip._root.childDepthAt2") == 3.0, restored_replaced_scalars
        assert restored_replaced_scalars.get("avm1.clip._root.replacementLabel#1.characterId") == 150.0, restored_replaced_scalars

        pending_state_file = scratch / "pending-unload.sav"
        pending = run_worker(
            config,
            [
                {"command": "setOwnProperty", "target": "_root.unloadClip", "property": "onUnload", "value": 1},
                {"command": "removeDisplayChild", "target": "_root", "child": "unloadClip"},
                {"command": "debug-state"},
                {"command": "getDisplayChildren", "target": "_root"},
                {"command": "saveState", "path": str(pending_state_file)},
                {"command": "quit"},
            ],
        )
        pending_states = [reply for reply in pending if reply.get("type") == "debug-state"]
        assert len(pending_states) == 1, pending_states
        pending_scalars = dict(pending_states[0]["scalars"])
        assert pending_scalars.get("avm1.clip._root.childDepthAt2") == -4.0, pending_scalars
        pending_children = [reply for reply in pending if reply.get("type") == "display-children-result"]
        assert len(pending_children) == 1, pending_children
        pending_unload = pending_children[0]["children"][-1]
        assert pending_unload == {
            "characterId": 152,
            "depth": -4,
            "name": "unloadClip",
            "pendingRemoval": True,
        }, pending_unload

        restored_pending = run_worker(
            config,
            [
                {"command": "debug-state"},
                {"command": "getDisplayChildren", "target": "_root"},
                {"command": "getOwnProperty", "target": "_root.unloadClip", "property": "onUnload"},
                {"command": "quit"},
            ],
            "--stateFile",
            str(pending_state_file),
        )
        restored_pending_states = [
            reply for reply in restored_pending if reply.get("type") == "debug-state"
        ]
        assert len(restored_pending_states) == 1, restored_pending_states
        restored_pending_scalars = dict(restored_pending_states[0]["scalars"])
        assert restored_pending_scalars.get("avm1.clip._root.childDepthAt2") == -4.0, restored_pending_scalars
        restored_pending_children = [
            reply for reply in restored_pending if reply.get("type") == "display-children-result"
        ]
        assert len(restored_pending_children) == 1, restored_pending_children
        restored_pending_unload = restored_pending_children[0]["children"][-1]
        assert restored_pending_unload == pending_unload, restored_pending_unload
        expect_property(restored_pending, "_root.unloadClip", "onUnload", 1.0)

        resumed_pending = run_worker(
            config,
            [
                {"command": "frame"},
                {"command": "debug-state"},
                {"command": "getDisplayChildren", "target": "_root"},
                {"command": "quit"},
            ],
            "--stateFile",
            str(pending_state_file),
        )
        resumed_states = [reply for reply in resumed_pending if reply.get("type") == "debug-state"]
        assert len(resumed_states) == 1, resumed_states
        resumed_scalars = dict(resumed_states[0]["scalars"])
        assert resumed_scalars.get("avm1.clip._root.childCount") == 2.0, resumed_scalars
        assert resumed_scalars.get("avm1.clip._root.childAt0") == 150.0, resumed_scalars
        assert resumed_scalars.get("avm1.clip._root.childAt1") == 151.0, resumed_scalars
        assert resumed_scalars.get("avm1.clip._root.childDepthAt0") == 1.0, resumed_scalars
        assert resumed_scalars.get("avm1.clip._root.childDepthAt1") == 2.0, resumed_scalars
        assert not any("unloadClip" in key for key in resumed_scalars), resumed_scalars
        resumed_children = [
            reply for reply in resumed_pending if reply.get("type") == "display-children-result"
        ]
        assert len(resumed_children) == 1, resumed_children
        assert all(child["name"] != "unloadClip" for child in resumed_children[0]["children"])

        v5_config = scratch / "worker-v5.json"
        v5_state_file = scratch / "checkpoint-v5.sav"
        v5_config.write_text(json.dumps({"swf": str(FIXTURE_V5.relative_to(ROOT))}))
        v5_probe_commands = [
            {"command": "setOwnProperty", "target": "_root", "property": "value", "value": 99},
            {"command": "getOwnProperty", "target": "_root", "property": "createdObject"},
            {"command": "getOwnProperty", "target": "_root", "property": "createdArray"},
            {"command": "callFunction", "name": "v5Probe"},
            {"command": "callFunction", "name": "v5ArrayProbe"},
            {"command": "callFunction", "name": "v5PrototypeProbe"},
        ]
        v5_restore_commands = [
            {"command": "getOwnProperty", "target": "_root", "property": "value"},
            *v5_probe_commands[1:],
        ]
        v5_saved = run_worker(
            v5_config,
            [*v5_probe_commands, {"command": "saveState", "path": str(v5_state_file)}, {"command": "quit"}],
        )
        v5_functions = [reply for reply in v5_saved if reply.get("type") == "function-result"]
        expected_v5_functions = [
            {"type": "function-result", "name": "v5Probe", "result": {"kind": "number", "value": 99.0}},
            {"type": "function-result", "name": "v5ArrayProbe", "result": {"kind": "number", "value": 47.0}},
            {"type": "function-result", "name": "v5PrototypeProbe", "result": {"kind": "number", "value": 77.0}},
        ]
        assert v5_functions == expected_v5_functions, v5_functions
        v5_archive = json.loads(v5_state_file.read_text())
        v5_nodes = v5_archive["nodes"]

        def has_scope_class(scope: object, target: str) -> bool:
            return isinstance(scope, dict) and (
                scope.get("class") == target or has_scope_class(scope.get("parent"), target)
            )

        local_function_nodes = [
            node
            for node in v5_nodes
            if node.get("payload", {}).get("native") == "function_action"
            and has_scope_class(node["payload"].get("function", {}).get("scope"), "local")
        ]
        super_nodes = [node for node in v5_nodes if node.get("payload", {}).get("native") == "super"]
        assert local_function_nodes, "SWF v5 archive omitted the function definition's local scope"
        assert super_nodes and all(
            node["payload"]["super"]["this"] in node["strong_refs"] for node in super_nodes
        ), "SWF v5 archive omitted the SuperObject this edge"
        v5_restored = run_worker(
            v5_config,
            [*v5_restore_commands, {"command": "quit"}],
            "--stateFile",
            str(v5_state_file),
        )
        restored_v5_functions = [
            reply for reply in v5_restored if reply.get("type") == "function-result"
        ]
        assert restored_v5_functions == expected_v5_functions, restored_v5_functions
        v5_objects = [
            reply for reply in v5_restored
            if reply.get("type") == "property-result"
            and reply.get("property") in {"value", "createdObject", "createdArray"}
        ]
        assert v5_objects == [
            {"type": "property-result", "target": "_root", "property": "value", "result": {"kind": "number", "value": 99.0}},
            {"type": "property-result", "target": "_root", "property": "createdObject", "result": {"kind": "object"}},
            {"type": "property-result", "target": "_root", "property": "createdArray", "result": {"kind": "object"}},
        ], v5_objects

    print("ruffle_state_subprocess_tests: AVM1 lifecycle, reordered edges, callable state, and SWF v5 cycle/prototype/scope/SuperObject restored")
    return 0


if __name__ == "__main__":
    sys.exit(main())

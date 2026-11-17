#!/usr/bin/env python3
"""Generate inherited runtime AVM1 schemas from the reviewed opcode catalog."""

import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CATALOG = ROOT / "docs" / "avm1-action-catalog.json"
OUTPUT = ROOT / "schemas" / "avm1"
def validate_catalog(catalog):
    """Reject incomplete or contradictory opcode inventory before generating VM profiles."""
    actions = catalog.get("actions", [])
    codes = [action.get("code") for action in actions]
    if len(actions) != 256 or set(codes) != {f"0x{code:02X}" for code in range(256)}:
        raise ValueError("AVM1 catalog must contain each opcode byte exactly once")

    expected_dispositions = {
        "implemented": {"dispatch_runtime_action", "terminates_during_action_decoding"},
        "safely_bounded_ignored": {
            "stop_action_block_unsupported",
            "ignore_and_continue",
            "validate_then_ignore",
        },
        "unknown": {"stop_action_block_unknown_semantics"},
    }
    known_record_layouts = {
        "standard", "define-function", "define-function2", "with", "try"
    }
    for action in actions:
        code = action["code"]
        status = action.get("status")
        disposition = action.get("runtimeDisposition")
        if status not in expected_dispositions:
            raise ValueError(f"{code} has missing or invalid status {status!r}")
        if disposition not in expected_dispositions[status]:
            raise ValueError(
                f"{code} status {status!r} contradicts runtimeDisposition {disposition!r}"
            )
        numeric_code = int(code, 16)
        if status != "unknown" and numeric_code >= 0x80 and "payloadSchema" not in action:
            raise ValueError(f"{code} has no payload schema for its assigned long action")
        if status != "unknown":
            shape = action.get("operandShape")
            if not isinstance(shape, dict) or not isinstance(shape.get("kind"), str):
                raise ValueError(f"{code} lacks a machine-readable operandShape")
            if action.get("recordLayout", "standard") not in known_record_layouts:
                raise ValueError(f"{code} has an unknown extended record layout")
            introduced = action.get("introducedSwfVersion")
            provider = action.get("provider")
            if introduced is None:
                if not provider or action.get("minimumVersionStatus") not in (
                    "unknown",
                    "runner-local",
                ):
                    raise ValueError(f"{code} needs an explicit version or provider policy")
            elif not 1 <= introduced <= 7:
                raise ValueError(f"{code} has invalid SWF introduction version {introduced!r}")
            elif provider:
                raise ValueError(f"{code} cannot be both versioned and a provider extension")
        if status == "unknown":
            boundary = action.get("recordBoundary", "")
            if not action.get("unknownPolicy") or not boundary:
                raise ValueError(f"{code} lacks a boundary or bounded stop policy")
            if numeric_code < 0x80 and "single opcode byte" not in boundary:
                raise ValueError(f"{code} lacks the verified short-action boundary")
            if numeric_code >= 0x80 and "ActionLength" not in boundary:
                raise ValueError(f"{code} lacks the verified ActionLength boundary")


def main():
    catalog = json.loads(CATALOG.read_text(encoding="utf-8"))
    validate_catalog(catalog)
    by_version = {version: [] for version in range(1, 8)}
    provider_extensions = []
    for action in catalog["actions"]:
        if action["status"] == "unknown":
            continue
        version = action.get("introducedSwfVersion")
        if version is None:
            provider_extensions.append({
                "opcode": int(action["code"], 16),
                "name": action["name"],
                "provider": action["provider"],
                "minimumVersionStatus": action["minimumVersionStatus"],
                "operandSchema": action["payload"],
                "operandShape": action["operandShape"],
                "disposition": action["runtimeDisposition"],
                "recordLayout": action.get("recordLayout", "standard"),
            })
            continue
        definition = {
            "opcode": int(action["code"], 16),
            "name": action["name"],
            "introducedVersion": version,
            "operandSchema": action["payload"],
            "operandShape": action["operandShape"],
            "disposition": action["runtimeDisposition"],
            "recordLayout": action.get("recordLayout", "standard"),
            "available": True,
        }
        by_version[version].append(definition)

    OUTPUT.mkdir(parents=True, exist_ok=True)
    for version in range(1, 8):
        actions = sorted(by_version[version], key=lambda action: action["opcode"])
        document = {
            "format": "NativeSwfRunner.avm1-schema",
            "schemaVersion": 1,
            "swfVersion": version,
            "inherits": f"swf{version - 1}.json" if version > 1 else None,
            "actions": actions,
        }
        if version == 1:
            document["providerExtensions"] = sorted(
                provider_extensions, key=lambda action: action["opcode"]
            )
        path = OUTPUT / f"swf{version}.json"
        path.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
    print(f"Generated SWF 1-7 inherited AVM1 profiles in {OUTPUT}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Generate inherited runtime AVM1 schemas from the reviewed opcode catalog."""

import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CATALOG = ROOT / "docs" / "avm1-action-catalog.json"
OUTPUT = ROOT / "schemas" / "avm1"
LAYOUTS = {
    "0x8E": "define-function2",
    "0x8F": "try",
    "0x94": "with",
    "0x9B": "define-function",
}


def operand_shape(action):
    code = action["code"]
    fixed = {
        "0x81": [("frame", "u16le")],
        "0x83": [("url", "cstring"), ("target", "cstring")],
        "0x87": [("register", "u8")],
        "0x8A": [("frame", "u16le"), ("skipCount", "u8")],
        "0x8B": [("target", "cstring")],
        "0x8C": [("label", "cstring")],
        "0x8D": [("skipCount", "u8")],
        "0x89": [("strict", "u8")],
        "0x99": [("displacement", "s16le")],
        "0x9A": [("flags", "u8")],
        "0x9D": [("displacement", "s16le")],
    }
    if code in fixed:
        return {"kind": "fixed", "fields": [
            {"name": name, "encoding": encoding} for name, encoding in fixed[code]
        ]}
    if code == "0x88":
        return {"kind": "counted", "count": {"name": "constantCount", "encoding": "u16le"},
                "item": {"encoding": "cstring"}}
    if code in ("0x8E", "0x9B"):
        function2 = code == "0x8E"
        fields = [{"name": "functionName", "encoding": "cstring"},
                  {"name": "parameterCount", "encoding": "u16le"}]
        if function2:
            fields += [{"name": "registerCount", "encoding": "u8"},
                       {"name": "flags", "encoding": "u16le"},
                       {"name": "parameters", "encoding": "repeated",
                        "countFrom": "parameterCount",
                        "fields": [{"name": "register", "encoding": "u8"},
                                   {"name": "name", "encoding": "cstring"}]}]
        else:
            fields.append({"name": "parameters", "encoding": "repeated",
                           "countFrom": "parameterCount",
                           "item": {"encoding": "cstring"}})
        fields.append({"name": "codeSize", "encoding": "u16le"})
        return {"kind": "extended-body", "metadataFields": fields,
                "body": {"lengthFrom": "codeSize", "outsideActionLength": True}}
    if code == "0x8F":
        return {"kind": "extended-body",
                "metadataFields": [{"name": "flags", "encoding": "u8"},
                                   {"name": "trySize", "encoding": "u16le"},
                                   {"name": "catchSize", "encoding": "u16le"},
                                   {"name": "finallySize", "encoding": "u16le"},
                                   {"name": "catchDestination", "encoding": "conditional",
                                    "when": "flags & 0x04", "then": "u8",
                                    "otherwise": "cstring"}],
                "body": {"lengthFields": ["trySize", "catchSize", "finallySize"],
                         "outsideActionLength": True}}
    if code == "0x94":
        return {"kind": "extended-body",
                "metadataFields": [{"name": "codeSize", "encoding": "u16le"}],
                "body": {"lengthFrom": "codeSize", "outsideActionLength": True}}
    if code == "0x96":
        variants = [
            (0, 4, [{"name": "value", "encoding": "cstring"}]),
            (1, 4, [{"name": "value", "encoding": "float32le"}]),
            (2, 5, []), (3, 5, []),
            (4, 5, [{"name": "register", "encoding": "u8"}]),
            (5, 5, [{"name": "value", "encoding": "u8-boolean"}]),
            (6, 5, [{"name": "value", "encoding": "swf-double"}]),
            (7, 5, [{"name": "value", "encoding": "s32le"}]),
            (8, 5, [{"name": "constantIndex", "encoding": "u8"}]),
            (9, 5, [{"name": "constantIndex", "encoding": "u16le"}]),
        ]
        return {"kind": "tagged-sequence", "tagEncoding": "u8",
                "sequenceEndsAt": "ActionLength",
                "variants": [{"tag": tag, "introducedVersion": version, "fields": fields}
                             for tag, version, fields in variants]}
    if code == "0x9F":
        return {"kind": "conditional", "fields": [
            {"name": "flags", "encoding": "u8"},
            {"name": "sceneBias", "encoding": "u16le", "when": "flags & 0x02"},
        ]}
    return {"kind": "fixed", "fields": []}


def main():
    catalog = json.loads(CATALOG.read_text(encoding="utf-8"))
    by_version = {version: [] for version in range(1, 8)}
    for action in catalog["actions"]:
        if action["status"] == "unknown":
            continue
        version = action.get("introducedSwfVersion") or 3
        if version < 1 or version > 7:
            continue
        definition = {
            "opcode": int(action["code"], 16),
            "name": action["name"],
            "introducedVersion": version,
            "operandSchema": action["payload"],
            "operandShape": operand_shape(action),
            "disposition": action["runtimeDisposition"],
            "recordLayout": LAYOUTS.get(action["code"], "standard"),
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
        path = OUTPUT / f"swf{version}.json"
        path.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
    print(f"Generated SWF 1-7 inherited AVM1 profiles in {OUTPUT}")


if __name__ == "__main__":
    main()

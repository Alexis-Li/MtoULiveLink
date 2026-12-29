"""Validate the MtoU conformance corpus and generate Unreal test-only data."""

from __future__ import annotations

import argparse
import json
from copy import deepcopy
from pathlib import Path

HERE = Path(__file__).resolve().parent
CORPUS_PATH = HERE / "conformance.json"
OUTPUT_PATH = (
    HERE.parent
    / "unreal"
    / "MtoULiveLink"
    / "Source"
    / "MtoULiveLink"
    / "Private"
    / "Tests"
    / "MtoUConformanceCorpus.inl"
)
SHOT_OUTPUT_PATH = (
    OUTPUT_PATH.parents[3] / "MtoULiveLinkEditor"
    / "Private" / "Tests" / "MtoUShotPackageCorpus.inl"
)
# Control and framing cases. Binary cases and their session scenarios have
# separate inputs so the runners can feed the actual wire bytes.
OPERATIONS = {
    "framing", "init", "ready", "ready_set", "error",
    "cache_enter",
    "cache_begin", "cache_end",
    "cache_clear",
    "cache_ready", "cache_playing", "cache_progress", "cache_complete",
    "cache_paused", "cache_resumed", "cache_seeked", "cache_looped",
    "cache_loop_changed",
    "cache_stopped", "cache_cleared",
    "hello", "hello_ack", "realtime_metrics",
    "restart_request", "restart_prepared", "restart_cancel", "restart_state",
    "sequence_control", "sequence_prompt", "sequence_state", "sequence_scene",
    "camera_reference", "camera_request", "camera_package",
    "remove_object", "object_removed",
    "resource_limit",
    "unknown_type", "extension",
}
HOSTS = {"maya", "unreal"}
# The frozen budgets of protocol/README.md. A resource case names one of these keys and compares
# its measured size against the value the corpus publishes, so an oversized
# case never carries a multi-megabyte payload of its own.
LIMIT_KEYS = (
    "max_message_bytes",
    "max_control_queue",
    "max_cache_payload_bytes",
    "max_cache_frame_count",
    "max_set_objects",
    "max_cache_intake_frames",
    "max_cache_intake_bytes",
    "max_cache_memory_bytes",
)
# Stable rejection codes from protocol/README.md; the message text is diagnostic
# only, so a rejected corpus case must name one of these.
ERROR_CODES = {
    "CAPABILITY_NOT_NEGOTIATED", "PROTOCOL_VERSION_MISMATCH", "INVALID_MESSAGE", "INVALID_BINDING",
    "BIND_POSE_INVALID", "PAIRING_REQUIRED", "TARGET_UNKNOWN", "TARGET_ALREADY_PAIRED",
    "ANCHOR_MISMATCH", "OBJECT_SET_UNSUPPORTED",
    "MODE_CONFLICT", "CACHE_NOT_CLEARED",
    "SET_REVISION_STALE",
    "RESOURCE_LIMIT",
    "SUBJECT_CHANGED", "RESTART_TIMEOUT", "RESTART_CANCELLED",
    "CACHE_METADATA_INVALID", "CACHE_PAYLOAD_TOO_LARGE",
    "CACHE_FRAME_INDEX_INVALID", "CACHE_FRAME_CONTENTS_INVALID",
    "CACHE_NOT_READY", "CACHE_REVISION_MISMATCH", "CACHE_INVALID_STATE",
}
# Stable object ids of a set: the primary character and the second object.
OBJECT_IDS = {"character", "secondary"}
# ``expected.kind`` of a rejected case Unreal answers with an ``error``: the
# ``error.kind`` that reply carries.
ERROR_KINDS = {"failure"}
PROTOCOL_VERSION = 12
SHOT_ERRORS = {
    "SHOT_PACKAGE_SCHEMA_UNSUPPORTED", "SHOT_PACKAGE_MISSING_FIELD",
    "SHOT_PACKAGE_INVALID_FIELD", "SHOT_PACKAGE_DUPLICATE_SHOT",
    "SHOT_PACKAGE_NON_CONTIGUOUS_FRAMES", "SHOT_PACKAGE_ORTHOGRAPHIC_CAMERA",
}
_OVERFLOW_MARKER = "-mtou-corpus-number-overflow-"


def load_corpus(path: Path = CORPUS_PATH) -> dict:
    try:
        corpus = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as exc:
        raise ValueError("cannot read conformance corpus: {0}".format(exc)) from exc
    errors = validate_corpus(corpus)
    if errors:
        raise ValueError("invalid conformance corpus:\n" + "\n".join(errors))
    return corpus


def validate_corpus(corpus: object) -> list[str]:
    errors = []
    if not isinstance(corpus, dict):
        return ["corpus must be a JSON object"]
    if corpus.get("schema_version") != 1:
        errors.append("schema_version must equal 1")
    if corpus.get("protocol_version") != PROTOCOL_VERSION:
        errors.append("protocol_version must equal {0}".format(PROTOCOL_VERSION))
    cases = corpus.get("cases")
    if not isinstance(cases, list) or not cases:
        return errors + ["cases must be a non-empty array"]
    limits = corpus.get("limits")
    if not isinstance(limits, dict):
        errors.append("limits must be an object")
        limits = {}
    else:
        for key in LIMIT_KEYS:
            value = limits.get(key)
            if isinstance(value, bool) or not isinstance(value, int) or value < 1:
                errors.append("limits." + key + " must be a positive integer")
    identifiers = set()
    for index, case in enumerate(cases):
        prefix = "case {0}".format(index)
        if not isinstance(case, dict):
            errors.append(prefix + " must be an object")
            continue
        identifier = case.get("id")
        if not isinstance(identifier, str) or not identifier:
            errors.append(prefix + " id must be a non-empty string")
        elif identifier in identifiers:
            errors.append(prefix + " id is duplicated: " + identifier)
        else:
            identifiers.add(identifier)
            prefix = "case " + identifier
        operation = case.get("operation")
        if operation not in OPERATIONS:
            errors.append(prefix + " operation is unsupported")
        hosts = case.get("applies_to")
        if not isinstance(hosts, list) or not hosts or any(host not in HOSTS for host in hosts):
            errors.append(prefix + " applies_to must contain maya and/or unreal")
        sources = [name for name in ("payload", "payloads", "raw_utf8", "raw_hex") if name in case]
        if len(sources) != 1:
            errors.append(prefix + " must define exactly one input source")
        if "raw_hex" in case:
            try:
                bytes.fromhex(case["raw_hex"])
            except (TypeError, ValueError):
                errors.append(prefix + " raw_hex must contain complete hexadecimal bytes")
        if "raw_utf8" in case and not isinstance(case["raw_utf8"], str):
            errors.append(prefix + " raw_utf8 must be a string")
        expected = case.get("expected")
        if not isinstance(expected, dict):
            errors.append(prefix + " expected must be an object")
            continue
        if not isinstance(expected.get("accepted"), bool):
            errors.append(prefix + " expected.accepted must be boolean")
        if not isinstance(expected.get("close"), bool):
            errors.append(prefix + " expected.close must be boolean")
        if not expected.get("accepted") and expected.get("error_code") not in ERROR_CODES:
            errors.append(prefix + " rejected case needs a stable error_code")
        if "kind" in expected and expected["kind"] not in ERROR_KINDS:
            errors.append(prefix + " expected.kind must be 'failure'")
        keywords = expected.get("keywords", [])
        if not isinstance(keywords, list) or any(not isinstance(value, str) for value in keywords):
            errors.append(prefix + " expected.keywords must be a string array")
        if "peer_versions" in expected:
            errors.extend(validate_peer_versions(prefix, case))
        negotiated = case.get("negotiated_revision")
        if negotiated is not None and (
                isinstance(negotiated, bool) or not isinstance(negotiated, int)):
            errors.append(prefix + "negotiated_revision must be an integer")
        session = case.get("session")
        if session is not None and session not in {"fresh", "uploaded"}:
            errors.append(prefix + " session must be 'fresh' or 'uploaded'")
        if "negotiated_set" in case:
            errors.extend(validate_negotiated_set(prefix, case["negotiated_set"]))
        if operation == "remove_object":
            errors.extend(validate_removal_state(prefix, case))
        if operation == "resource_limit":
            errors.extend(validate_resource_case(prefix, case, limits))
    try:
        shot_case_inputs(corpus)
    except ValueError as exc:
        errors.append(str(exc))
    try:
        cases_by_id = {case["id"] for case in pose_wire_case_inputs(corpus)}
        validate_wire_scenarios(corpus, cases_by_id)
    except ValueError as exc:
        errors.append(str(exc))
    return errors


def shot_case_inputs(corpus: dict) -> list[dict]:
    """Expand manifest edits into identically encoded test inputs for both hosts."""
    cases = corpus.get("shot_package_cases")
    if not isinstance(cases, list) or not cases:
        raise ValueError("shot_package_cases must be a non-empty array")
    manifests = {}
    inputs = []
    for index, case in enumerate(cases):
        if not isinstance(case, dict):
            raise ValueError(f"shot package case {index} must be an object")
        case_id = case.get("id")
        if not isinstance(case_id, str) or not case_id or case_id in manifests:
            raise ValueError(f"shot package case {index} must have a unique non-empty id")
        error = case.get("error_code")
        if error is not None and (not isinstance(error, str) or error not in SHOT_ERRORS):
            raise ValueError(f"shot package case {case_id} has an unknown error_code")
        if "manifest" in case and "base" not in case and "edits" not in case:
            manifest = case["manifest"]
            if not isinstance(manifest, dict):
                raise ValueError(f"shot package case {case_id} manifest must be an object")
        else:
            base = case.get("base")
            edits = case.get("edits")
            if (not isinstance(base, str) or base not in manifests
                    or not isinstance(edits, list) or not edits or "manifest" in case):
                raise ValueError(f"shot package case {case_id} must name an earlier base and edits")
            manifest = deepcopy(manifests[base])
            for edit in edits:
                try:
                    _apply_manifest_edit(manifest, edit)
                except (KeyError, IndexError, TypeError, ValueError) as exc:
                    raise ValueError(
                        f"shot package case {case_id} has an invalid edit: {edit!r}") from exc
        manifests[case_id] = manifest
        raw = json.dumps(manifest, ensure_ascii=False, separators=(",", ":"), allow_nan=False)
        raw = raw.replace(json.dumps(_OVERFLOW_MARKER), "1e999")
        inputs.append({"id": case_id, "json": raw, "error_code": error})
    return inputs


def _apply_manifest_edit(manifest, edit):
    path = edit["path"]
    if (not isinstance(path, list) or not path
            or any(type(part) not in (str, int) or (type(part) is int and part < 0)
                   for part in path)):
        raise ValueError("invalid edit path")
    target = manifest
    for part in path[:-1]:
        target = target[part]
    field = path[-1]
    if set(edit) == {"path", "value"}:
        target[field] = edit["value"]
    elif set(edit) == {"path", "remove"} and edit["remove"] is True:
        del target[field]
    elif set(edit) == {"path", "overflow"} and edit["overflow"] is True:
        target[field] = _OVERFLOW_MARKER
    else:
        raise ValueError("edit must set, remove or overflow one value")


def pose_wire_case_inputs(corpus: dict) -> list[dict]:
    """Resolve literal bytes and edits without using either host's pose encoder."""
    cases = corpus.get("pose_wire_cases")
    if not isinstance(cases, list) or not cases:
        raise ValueError("pose_wire_cases must be a non-empty array")
    wire_by_id = {}
    inputs = []
    for index, case in enumerate(cases):
        if not isinstance(case, dict):
            raise ValueError(f"pose wire case {index} must be an object")
        case_id = case.get("id")
        if not isinstance(case_id, str) or not case_id or case_id in wire_by_id:
            raise ValueError(f"pose wire case {index} must have a unique non-empty id")
        try:
            wire = _pose_case_bytes(case, wire_by_id)
        except (IndexError, KeyError, TypeError, ValueError) as exc:
            raise ValueError(f"pose wire case {case_id} has invalid wire input") from exc
        wire_by_id[case_id] = wire
        state = case.get("state", {})
        if not isinstance(state, dict):
            raise ValueError(f"pose wire case {case_id} state must be an object")
        packet = wire_by_id[case["packets"][-1]] if "packets" in case else wire
        _validate_pose_outcome(case_id, case.get("expected"), state, packet)
        if "eof" in case and type(case["eof"]) is not bool:
            raise ValueError(f"pose wire case {case_id} eof must be boolean")
        chunks = case.get("chunk_sizes", [])
        if (not isinstance(chunks, list)
                or any(type(size) is not int or size < 1 for size in chunks)
                or sum(chunks) > len(wire)):
            raise ValueError(f"pose wire case {case_id} has invalid TCP chunk sizes")
        output = {key: value for key, value in case.items()
                  if key not in ("base", "edits", "packets", "wire_hex")}
        inputs.append(dict(output, wire_hex=wire.hex()))
    return inputs


def _validate_pose_outcome(case_id: str, expected: object, state: dict, packet: bytes) -> None:
    prefix = f"pose wire case {case_id}"
    if (not isinstance(expected, dict)
            or type(expected.get("accepted")) is not bool
            or type(expected.get("close")) is not bool
            or expected.get("display") not in ("applied", "held")
            or expected.get("upload") not in ("none", "receiving", "discarded")):
        raise ValueError(f"{prefix} needs connection, display and upload outcomes")
    accepted = expected["accepted"]
    code = expected.get("error_code")
    if code is not None and (not isinstance(code, str) or code not in ERROR_CODES):
        raise ValueError(f"{prefix} has an unknown error code")
    if "kind" in expected and (code is None or not isinstance(expected["kind"], str)
                               or expected["kind"] not in ERROR_KINDS):
        raise ValueError(f"{prefix} error kind 'failure' requires an error code")
    if accepted and (expected["close"] or code is not None):
        raise ValueError(f"{prefix} cannot accept a pose with an error or disconnection")
    if not accepted and code is None and (expected["close"] or "replies" not in expected):
        raise ValueError(f"{prefix} needs an error code or an explicit silent drop with replies=0")
    if "replies" in expected:
        replies = expected["replies"]
        if type(replies) is not int or replies != int(code is not None):
            raise ValueError(f"{prefix} reply count disagrees with its error code")

    # Cache packets are stored for later playback. A stale pose or a late
    # packet from a refused upload cannot change the display or cancel an upload.
    uploading = isinstance(state.get("cache"), dict)
    upload = expected["upload"]
    if (upload != "none") != uploading:
        raise ValueError(f"{prefix} upload outcome disagrees with state.cache")
    if upload == "discarded" and code in (None, "CACHE_INVALID_STATE"):
        raise ValueError(f"{prefix} cannot discard the active upload")
    if upload == "receiving" and expected["close"]:
        raise ValueError(f"{prefix} cannot keep receiving after disconnection")
    upload_id = expected.get("upload_id")
    if expected.get("play_id") is not None:
        raise ValueError(f"{prefix} binary pose replies cannot identify a playback attempt")
    if code and code.startswith("CACHE_"):
        if expected["close"] or (code != "CACHE_INVALID_STATE" and upload != "discarded"):
            raise ValueError(f"{prefix} cache rejection must keep the connection and drop only its upload")
        # Kind 2 stores its upload id after the 8-byte length and 40-byte header.
        if (type(upload_id) is not int or not 1 <= upload_id <= 2**31 - 1
                or packet[13:14] != b"\x02" or packet[48:52] != upload_id.to_bytes(4, "little")):
            raise ValueError(f"{prefix} cache rejection must identify the packet's upload")
        current = uploading and state["cache"].get("upload_id") == upload_id
        expects_current = code != "CACHE_INVALID_STATE"
        if current != expects_current or upload_id == state.get("rejected_cache_upload_id"):
            raise ValueError(f"{prefix} cache rejection disagrees with the active or refused upload")
    elif upload_id is not None:
        raise ValueError(f"{prefix} only a cache rejection can identify an upload")
    display = "applied" if accepted and not uploading else "held"
    if expected["display"] != display:
        raise ValueError(f"{prefix} expected.display must be {display}")


def _pose_case_bytes(case: dict, wire_by_id: dict[str, bytes]) -> bytes:
    source_fields = set(case) & {"wire_hex", "base", "packets"}
    if source_fields == {"wire_hex"} and "edits" not in case:
        wire = bytes.fromhex(case["wire_hex"])
        if wire:
            return wire
    if source_fields == {"packets"} and "edits" not in case:
        packets = case["packets"]
        if isinstance(packets, list) and len(packets) >= 2:
            return b"".join(wire_by_id[base] for base in packets)
    if source_fields == {"base"} and isinstance(case.get("edits"), list) and case["edits"]:
        wire = bytearray(wire_by_id[case["base"]])
        for edit in case["edits"]:
            if not isinstance(edit, dict):
                raise ValueError("wire edit must be an object")
            if set(edit) == {"offset", "replace"}:
                offset = edit["offset"]
                data = bytes.fromhex(edit["replace"])
                if type(offset) is not int or not data or not 0 <= offset <= len(wire) - len(data):
                    raise ValueError("wire replacement must fit its byte range")
                wire[offset:offset + len(data)] = data
            elif set(edit) == {"append"}:
                wire.extend(bytes.fromhex(edit["append"]))
            elif set(edit) == {"truncate"}:
                length = edit["truncate"]
                if type(length) is not int or not 0 <= length < len(wire):
                    raise ValueError("wire truncation must remove bytes")
                del wire[length:]
            else:
                raise ValueError("unknown wire edit")
        return bytes(wire)
    raise ValueError("expected one literal, list of packets, or edited base")


def validate_wire_scenarios(corpus: dict, pose_ids: set[str]) -> None:
    scenarios = corpus.get("wire_scenarios")
    if not isinstance(scenarios, list) or not scenarios:
        raise ValueError("wire_scenarios must be a non-empty array")
    ids = set()
    for index, scenario in enumerate(scenarios):
        if not isinstance(scenario, dict):
            raise ValueError(f"wire scenario {index} must be an object")
        identifier = scenario.get("id")
        if not isinstance(identifier, str) or not identifier or identifier in ids:
            raise ValueError(f"wire scenario {index} must have a unique non-empty id")
        ids.add(identifier)
        steps = scenario.get("steps")
        if not isinstance(steps, list) or not steps:
            raise ValueError(f"wire scenario {identifier} must contain steps")
        for step in steps:
            if not isinstance(step, dict) or not isinstance(step.get("action"), str):
                raise ValueError(f"wire scenario {identifier} needs an action for each step")
            if "pose_case" in step and step["pose_case"] not in pose_ids:
                raise ValueError(f"wire scenario {identifier} names an unknown pose case")


def validate_peer_versions(prefix: str, case: dict) -> list[str]:
    """``expected.peer_versions`` is what Maya shows of the peer's release.

    Only Maya judges it, and only on a message that carries or implies the
    peer's release: the ``error`` that refuses a protocol version, or the
    ``hello_ack`` Maya refuses for another protocol version. A case no runner
    judges is rejected instead of passing unchecked.
    """
    expected = case["expected"]
    versions = expected["peer_versions"]
    errors = []
    if case.get("operation") == "error":
        payload = case.get("payload")
        judged = (
            expected.get("accepted") is True
            and isinstance(payload, dict)
            and payload.get("code") == "PROTOCOL_VERSION_MISMATCH")
    elif case.get("operation") == "hello_ack":
        judged = (expected.get("accepted") is False
                  and expected.get("error_code") == "PROTOCOL_VERSION_MISMATCH")
    else:
        judged = False
    if not judged or case.get("applies_to") != ["maya"]:
        errors.append(
            prefix + " expected.peer_versions is judged only for a Maya case"
            " that names a refused protocol version (an accepted"
            " PROTOCOL_VERSION_MISMATCH error or a refused hello_ack)")
    if not isinstance(versions, dict) or set(versions) != {
            "plugin_version", "protocol_version"}:
        return errors + [
            prefix + " expected.peer_versions must hold plugin_version and"
            " protocol_version"]
    plugin_version = versions["plugin_version"]
    if plugin_version is not None and not isinstance(plugin_version, str):
        errors.append(prefix + " peer_versions.plugin_version must be a string or null")
    protocol_version = versions["protocol_version"]
    if protocol_version is not None and (
            isinstance(protocol_version, bool) or not isinstance(protocol_version, int)):
        errors.append(prefix + " peer_versions.protocol_version must be an integer or null")
    return errors


def validate_removal_state(prefix: str, case: dict) -> list[str]:
    """Removal is validated against the connection's current object set."""
    state = case.get("connection")
    if not isinstance(state, dict):
        return [prefix + " removal needs the current connection"]
    return [
        prefix + " connection." + name + " must be a positive int32"
        for name in ("session_id", "set_revision", "space_revision")
        if type(state.get(name)) is not int or not 1 <= state[name] <= 2**31 - 1
    ]


def validate_negotiated_set(prefix: str, value: object) -> list[str]:
    """The object set a case runs against: the primary first, no repeats."""
    if (not isinstance(value, list) or not value
            or any(item not in OBJECT_IDS for item in value)):
        return [prefix + " negotiated_set must list known object ids"]
    if value[0] != "character" or len(set(value)) != len(value):
        return [prefix + " negotiated_set must start with character and repeat no id"]
    return []


def validate_resource_case(prefix: str, case: dict, limits: dict) -> list[str]:
    """An oversized case names its budget and its measured size structurally;
    the published limit and the measured value must agree with each other."""
    errors = []
    payload = case.get("payload")
    if not isinstance(payload, dict):
        return [prefix + " resource case must carry its budget as a payload"]
    budget = payload.get("budget")
    if budget not in LIMIT_KEYS:
        return [prefix + " resource case names an unknown budget: {0!r}".format(budget)]
    if payload.get("limit") != limits.get(budget):
        errors.append(
            prefix + " resource limit must equal limits." + budget)
    measured = payload.get("measured")
    limit = payload.get("limit")
    if isinstance(measured, bool) or not isinstance(measured, int) or measured < 1:
        errors.append(prefix + " resource case must measure a positive integer")
    elif measured <= limit:
        errors.append(
            prefix + " oversized case must measure more than limits." + budget)
    return errors


def generated_text(corpus_path: Path = CORPUS_PATH) -> str:
    corpus = load_corpus(corpus_path)
    wire = {key: value for key, value in corpus.items() if key != "shot_package_cases"}
    wire["pose_wire_cases"] = pose_wire_case_inputs(corpus)
    return _generated_bytes(wire, "GMtoUConformanceCorpus")


def shot_generated_text(corpus_path: Path = CORPUS_PATH) -> str:
    rows = [
        "struct FMtoUShotPackageCorpusCase",
        "{",
        "    const ANSICHAR* Id;",
        "    const ANSICHAR* Json;",
        "    const ANSICHAR* ErrorCode;",
        "};",
        "",
        "static constexpr FMtoUShotPackageCorpusCase GMtoUShotPackageCorpus[] = {",
    ]
    for case in shot_case_inputs(load_corpus(corpus_path)):
        rows.append("    { " + _cpp_bytes(case["id"].encode("utf-8")) + ",")
        manifest = case["json"].encode("utf-8")
        for offset in range(0, len(manifest), 96):
            rows.append("        " + _cpp_bytes(manifest[offset:offset + 96]))
        error = case["error_code"]
        rows.append("    , " + (_cpp_bytes(error.encode("ascii")) if error else "nullptr") + " },")
    return _GENERATED_HEADER + "\n".join(rows) + "\n};\n"


def _cpp_bytes(raw: bytes) -> str:
    escapes = {ord('"'): '\\"', ord("\\"): "\\\\"}
    return '"' + "".join(
        escapes.get(value, chr(value) if 32 <= value < 127 else f"\\{value:03o}")
        for value in raw
    ) + '"'


_GENERATED_HEADER = (
    "// Copyright (C) 2026 Alexis-Li\n"
    "// SPDX-License-Identifier: GPL-3.0-only\n"
    "// Licensed under the GPL with additional terms; see NOTICE.\n"
    "// Generated by protocol/generate_unreal_corpus.py; do not edit.\n"
)


def _generated_bytes(data, array_name):
    canonical = json.dumps(data, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    rows = []
    for offset in range(0, len(canonical), 16):
        rows.append("    " + ", ".join(str(value) for value in canonical[offset:offset + 16]) + ",")
    return (
        _GENERATED_HEADER
        + f"static const uint8 {array_name}[] = {{\n"
        + "\n".join(rows)
        + "\n};\n"
    )


def check_generated(
    corpus_path: Path = CORPUS_PATH, output_path: Path = OUTPUT_PATH,
    shot_output_path: Path = SHOT_OUTPUT_PATH,
) -> list[str]:
    errors = []
    for path, generate in ((output_path, generated_text), (shot_output_path, shot_generated_text)):
        expected = generate(corpus_path)
        try:
            actual = path.read_text(encoding="utf-8")
        except OSError:
            errors.append(f"missing generated Unreal conformance data: {path}")
            continue
        if actual != expected:
            errors.append(f"stale generated Unreal conformance data: {path}")
    return errors


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="Fail instead of writing stale data.")
    args = parser.parse_args(argv)
    if args.check:
        errors = check_generated()
        for error in errors:
            print(error)
        return 1 if errors else 0
    for path, generate in ((OUTPUT_PATH, generated_text), (SHOT_OUTPUT_PATH, shot_generated_text)):
        path.write_text(generate(), encoding="utf-8", newline="\n")
        print(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

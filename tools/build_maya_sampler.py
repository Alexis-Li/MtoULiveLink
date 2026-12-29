# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Build the Maya 2024 Win64 sampler in a dedicated staging directory."""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path

BUILD_TOOL = Path(__file__).resolve()
SOURCE_ROOT = BUILD_TOOL.parent.parent
REPOSITORY_COMPONENT = SOURCE_ROOT / "maya" / "MtoULiveLink"
COMPONENT = (REPOSITORY_COMPONENT if (REPOSITORY_COMPONENT / "scripts").is_dir()
             else SOURCE_ROOT.parent)
NATIVE_SOURCE = SOURCE_ROOT / "maya" / "MtoULiveLink" / "native" / "maya_pose.cpp"


def load_installer(component: Path = COMPONENT):
    path = component / "scripts" / "mtou_livelink" / "install.py"
    spec = importlib.util.spec_from_file_location("_mtou_build_installer", path)
    installer = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(installer)
    return installer


def read_build_inputs() -> dict[str, bytes]:
    return {path.relative_to(SOURCE_ROOT).as_posix(): path.read_bytes()
            for path in (BUILD_TOOL, NATIVE_SOURCE)}


def build_inputs_sha256(inputs: dict[str, bytes] | None = None) -> str:
    inputs = read_build_inputs() if inputs is None else inputs
    digest = hashlib.sha256()
    for name, content in sorted(inputs.items()):
        digest.update(name.encode("utf-8") + b"\0" + content + b"\0")
    return digest.hexdigest()


_SMOKE = """
import importlib.util, json, sys
from concurrent.futures import ThreadPoolExecutor
from maya import cmds, standalone

def first_import_from_worker():
    spec = importlib.util.spec_from_file_location("_maya_pose", sys.argv[1])
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    try:
        module.bind_pose((), (), 1e-6)
    except RuntimeError as error:
        assert "Maya main thread" in str(error)
    else:
        raise AssertionError("sampler accepted a Maya call from its first importing worker")
    return module

standalone.initialize()
try:
    with ThreadPoolExecutor() as worker:
        module = worker.submit(first_import_from_worker).result(timeout=30)
    assert module.sample(module.bind_pose((), (), 1e-6)) == (b"", b"")
    assert module.visible_mask(module.bind_visibility(())) == b""
    print("MTOU_BUILD " + json.dumps({
        "host_api": cmds.about(apiVersion=True), "maya_api": module.MAYA_API_VERSION,
        "sampler_abi": module.ABI_VERSION, "compiler": module.COMPILER_VERSION,
        "python": list(sys.version_info[:2])
    }))
finally:
    standalone.uninitialize()
"""


def _git(*args: str) -> bytes | None:
    result = subprocess.run(["git", *args], cwd=SOURCE_ROOT, capture_output=True)
    return result.stdout if result.returncode == 0 else None


def revision_matches_inputs(revision: str, inputs: dict[str, bytes]) -> bool:
    return (_git("cat-file", "-t", revision) == b"commit\n"
            and all(_git("cat-file", "blob", revision + ":" + name) == content
                    for name, content in inputs.items()))


def _source_revision(explicit: str | None, installer, inputs: dict[str, bytes]) -> str | None:
    if explicit is not None and not re.fullmatch(r"[0-9a-f]{40}", explicit):
        raise ValueError("expected a full source commit SHA")
    if COMPONENT == REPOSITORY_COMPONENT:
        head = _git("rev-parse", "--verify", "HEAD")
        candidate = explicit if explicit is not None else (head or b"").decode().strip()
        verified = candidate if candidate and revision_matches_inputs(candidate, inputs) else None
    else:
        # An extracted archive can preserve its build's commit identity only
        # when its bundled source bytes still match that build's receipt.
        scripts = COMPONENT / "scripts"
        record, _, _ = installer.read_sampler_bundle(scripts / installer.PACKAGE_DIR,
                                                     installer.read_component_version(scripts))
        verified = (record["source_revision"]
                    if record["build_inputs_sha256"] == build_inputs_sha256(inputs) else None)
    if explicit is not None and explicit != verified:
        raise ValueError("source commit does not match the sampler build inputs")
    return verified


def build(maya: Path, sdk: Path, stage: Path, revision: str | None = None) -> dict:
    if os.name != "nt" or os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() != "x64":
        raise ValueError("run in the Visual Studio 2022 x64 Native Tools Command Prompt")
    compiler = shutil.which("cl.exe")
    if not compiler:
        raise ValueError("MSVC cl.exe was not found in the x64 Native Tools environment")
    maya, sdk, stage = (path.resolve() for path in (maya, sdk, stage))
    if stage == COMPONENT or COMPONENT in stage.parents:
        raise ValueError("stage the sampler outside the Maya source component")
    installer = load_installer()
    scripts = COMPONENT / "scripts"
    version = installer.read_component_version(scripts)
    inputs = read_build_inputs()
    inputs_digest = build_inputs_sha256(inputs)
    source_revision = _source_revision(revision, installer, inputs)
    mayapy = maya / "bin" / "mayapy.exe"
    if not mayapy.is_file():
        raise ValueError("Maya 2024 bin/mayapy.exe is missing")
    include = sdk / "include"
    python_include = maya / "include" / "Python310" / "Python"
    maya_lib = sdk / "lib"
    python_lib = maya / "lib" / "python310.lib"
    qt_headers = maya / "include" / "qt_5.15.2_vc14-include.zip"
    qt_lib = maya / "lib" / "Qt5Core.lib"
    for path in (include / "maya" / "MTypes.h", python_include / "Python.h",
                 maya_lib / "OpenMaya.lib", maya_lib / "Foundation.lib", python_lib,
                 qt_headers, qt_lib):
        if not path.is_file():
            raise ValueError("Maya 2024 SDK/Python development input is missing: " + path.name)

    stage.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="maya-sampler-", dir=stage) as temp:
        work = Path(temp)
        binary = work / installer.SAMPLER_FILE
        qt_include = work / "qt-include"
        with zipfile.ZipFile(qt_headers) as archive:
            archive.extractall(qt_include, (name for name in archive.namelist()
                                           if name.startswith("QtCore/")))
        # Keep the compiler input name identical for a checkout and an extracted release.
        (work / NATIVE_SOURCE.name).write_bytes(inputs[NATIVE_SOURCE.relative_to(
            SOURCE_ROOT).as_posix()])
        subprocess.run([
            compiler, "/nologo", "/LD", "/O2", "/MD", "/EHsc", "/std:c++17",
            "/Brepro", "/DNT_PLUGIN", "/DREQUIRE_IOSTREAM", "/I" + str(include),
            "/I" + str(python_include), "/I" + str(qt_include), NATIVE_SOURCE.name,
            "/link", "/Brepro", "/INCREMENTAL:NO", "/OPT:REF", "/OPT:ICF",
            str(maya_lib / "OpenMaya.lib"), str(maya_lib / "Foundation.lib"),
            str(python_lib), str(qt_lib), "/OUT:" + binary.name,
        ], cwd=work, check=True)
        app_dir = work / "maya"
        app_dir.mkdir()
        env = dict(os.environ, MAYA_APP_DIR=str(app_dir), MAYA_SKIP_USERSETUP_PY="1",
                   PYTHONDONTWRITEBYTECODE="1")
        del_names = {"MAYA_MODULE_PATH", "MAYA_PLUG_IN_PATH", "MAYA_SCRIPT_PATH",
                     "PYTHONHOME", "PYTHONPATH"}
        for name in del_names:
            env.pop(name, None)
        completed = subprocess.run([str(mayapy), "-c", _SMOKE, str(binary)],
                                   cwd=work, env=env, check=True,
                                   capture_output=True, text=True, encoding="utf-8",
                                   errors="replace")
        line = next((line for line in completed.stdout.splitlines()
                     if line.startswith("MTOU_BUILD ")), "")
        if not line:
            raise ValueError("Maya did not report a verified sampler build")
        observed = json.loads(line.removeprefix("MTOU_BUILD "))
        if (observed["host_api"] // 10000 != installer.MAYA_YEAR
                or observed["maya_api"] // 10000 != installer.MAYA_YEAR
                or observed["python"] != [3, 10]
                or observed["sampler_abi"] != installer.SAMPLER_ABI):
            raise ValueError("Maya, Python or sampler ABI did not match the release target")
        if build_inputs_sha256() != inputs_digest:
            raise ValueError("sampler sources changed during the build")
        record = {
            "component_version": version,
            "target": installer.SAMPLER_TARGET,
            "maya_api": observed["maya_api"],
            "verified_host_api": observed["host_api"],
            "sampler_abi": observed["sampler_abi"],
            "compiler": observed["compiler"],
            "source_revision": source_revision,
            "build_inputs_sha256": inputs_digest,
            "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        }
        receipt = work / installer.SAMPLER_BUILD_FILE
        receipt.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n",
                           encoding="utf-8", newline="\n")
        installer.read_sampler_bundle(work, version)
        os.replace(binary, stage / binary.name)
        os.replace(receipt, stage / receipt.name)
    return record


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--maya", required=True, type=Path, help="Maya 2024 installation")
    parser.add_argument("--sdk", type=Path, help="Maya 2024 SDK root, if separate from --maya")
    parser.add_argument("--stage", required=True, type=Path, help="Output staging directory")
    parser.add_argument("--source-revision",
                        help="Full SHA of a commit containing the exact sampler build inputs")
    args = parser.parse_args(argv)
    try:
        record = build(args.maya, args.sdk or args.maya, args.stage, args.source_revision)
    except subprocess.CalledProcessError as error:
        print(error.stderr or error.stdout or str(error))
        return 2
    except Exception as error:
        print(error)
        return 2
    print(json.dumps(record, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

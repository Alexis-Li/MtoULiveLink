"""Build a clean Win64 editor plugin from the exact sources going into the zip."""

from __future__ import annotations

import json
import subprocess
import tempfile
from pathlib import Path

from _project_tools import UNREAL_COMPONENT

VERSION = {
    "MajorVersion": 5, "MinorVersion": 7, "PatchVersion": 4,
    "Changelist": 51494982, "IsLicenseeVersion": 0, "BranchName": "++UE5+Release-5.7",
}
BUILD_ID = "47537391"
MODULES = {name: f"UnrealEditor-{name}.dll" for name in ("MtoULiveLink", "MtoULiveLinkEditor")}
MANIFEST = "UnrealEditor.modules"


def sources() -> dict[str, bytes]:
    # Keep locally generated files out even when they appear inside Source/.
    result = subprocess.run(["git", "ls-files", "-z", "--", "MtoULiveLink.uplugin", "Source"],
                            cwd=UNREAL_COMPONENT, capture_output=True)
    if result.returncode:
        raise ValueError("cannot list tracked Unreal plugin sources")
    files = {name: (UNREAL_COMPONENT / name).read_bytes()
             for name in result.stdout.decode().split("\0") if name}
    if "MtoULiveLink.uplugin" not in files or len(files) == 1:
        raise ValueError("missing tracked Unreal plugin descriptor or sources")
    return files


def _metadata(path: Path) -> dict:
    data = json.loads(path.read_text(encoding="utf-8-sig"))
    if not isinstance(data, dict):
        raise ValueError(f"invalid metadata in {path.name}")
    return data


def compile_editor(engine: Path, project: Path, descriptor: Path) -> None:
    binaries = engine / "Binaries"
    dotnet = binaries / "ThirdParty/DotNet/8.0.412/win-x64/dotnet.exe"
    ubt = binaries / "DotNET/UnrealBuildTool/UnrealBuildTool.dll"
    # UBT uses /FC. Trim __FILE__ in this build's MSVC processes only, keeping
    # relative paths for diagnostics without changing the installed editor target.
    trim = subprocess.list2cmdline([f"/d1trimfile:{root}\\"
                                   for root in (project.parent, engine.parent)])
    result = subprocess.run([
        dotnet, ubt, "UnrealEditor", "Win64", "Development", f"-Project={project}",
        f"-Plugin={descriptor}", "-WaitMutex", "-NoHotReloadFromIDE", "-UsePrecompiled",
        f"-CompilerArguments={trim}", f"-Log={project.parent / 'ubt.log'}",
    ], cwd=engine / "Source", stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        detail = result.stdout.decode(errors="replace").strip()
        raise ValueError(f"UnrealBuildTool failed ({result.returncode}): {detail[-3000:]}")


def _contains_build_path(data: bytes, *roots: Path) -> bool:
    # Fail closed if a compiler ignores the trim switches. Check narrow and wide strings.
    data = data.lower()
    return any(path.encode(encoding).lower() in data
               for root in roots for path in {str(root), root.as_posix()}
               for encoding in ("utf-8", "utf-16-le"))


def build(root: Path, inputs: dict[str, bytes]) -> dict[str, bytes]:
    engine = root.resolve() / "Engine"
    version = _metadata(engine / "Build/Build.version")
    if (not (engine / "Build/InstalledBuild.txt").is_file()
            or any(version.get(key) != value for key, value in VERSION.items())
            or _metadata(engine / "Binaries/Win64" / MANIFEST).get("BuildId") != BUILD_ID):
        raise ValueError("--ue-root must point to the official installed UE 5.7.4 Win64 editor")

    with tempfile.TemporaryDirectory(prefix="mtou-") as directory:
        project = Path(directory) / "Host.uproject"
        project.write_text('{"FileVersion":3,"Plugins":[{"Name":"MtoULiveLink","Enabled":true}]}',
                           encoding="utf-8")
        plugin = project.parent / "Plugins/MtoULiveLink"
        for name, data in inputs.items():
            path = plugin / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        compile_editor(engine, project, plugin / "MtoULiveLink.uplugin")
        binaries = plugin / "Binaries/Win64"
        manifest = _metadata(binaries / MANIFEST)
        if manifest.get("BuildId") != BUILD_ID or manifest.get("Modules") != MODULES:
            raise ValueError("unexpected plugin BuildId or module mapping in " + MANIFEST)
        outputs = {}
        for name in (MANIFEST, *MODULES.values()):
            data = (binaries / name).read_bytes()
            if not data:
                raise ValueError("empty plugin build output: " + name)
            if _contains_build_path(data, project.parent, engine.parent):
                raise ValueError("local build path in " + name)
            outputs["Binaries/Win64/" + name] = data
        return outputs

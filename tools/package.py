"""Build deterministic Maya and Unreal component archives; dry-run unless --apply is used."""

from __future__ import annotations

import argparse
import json
import shutil
import tempfile
import zipfile
from pathlib import Path

import build_unreal_plugin
from _project_tools import (
    MAYA_COMPONENT,
    ROOT,
    display_path,
    emit,
    maya_version,
    require_semver,
)
from build_maya_sampler import (
    NATIVE_SOURCE,
    build_inputs_sha256,
    load_installer,
    read_build_inputs,
    revision_matches_inputs,
)

PRODUCT = "MtoULiveLink"
MAYA_INCLUDED = ("scripts", "plug-ins", "icons", "presets", "install.mel")
LEGAL_FILES = ("LICENSE", "NOTICE")


def _write_archive(archive: Path, entries: list[tuple[str, Path | bytes]]) -> None:
    archive.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as output:
        for name, source in sorted(entries):
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o100644 << 16
            output.writestr(info, source if isinstance(source, bytes) else source.read_bytes())


def _legal_entries(prefix: str = "") -> list[tuple[str, Path]]:
    """The license files every archive must carry, from the repository root."""
    paths = [ROOT / name for name in LEGAL_FILES]
    missing = [path.name for path in paths if not path.is_file()]
    if missing:
        raise ValueError("missing legal files: {0}".format(", ".join(missing)))
    return [(prefix + path.name, path) for path in paths]


def _result(archive: Path, entries: list, apply: bool) -> dict:
    return {
        "ok": True,
        "mode": "apply" if apply else "dry-run",
        "archive": display_path(archive),
        "file_count": len(entries),
    }


def package_maya(output_dir: Path, apply: bool = False,
                 native_stage: Path | None = None, *, preview: bool = False) -> dict:
    legal_entries = _legal_entries()
    installer = load_installer(MAYA_COMPONENT)
    version = maya_version()
    if native_stage is None and apply:
        raise ValueError("Maya packaging requires --maya-native-stage from build_maya_sampler.py")
    files = []
    for name in MAYA_INCLUDED:
        item = MAYA_COMPONENT / name
        if item.is_file():
            files.append(item)
        elif item.is_dir():
            files.extend(
                path for path in item.rglob("*")
                if path.is_file() and "__pycache__" not in path.parts
                and path.suffix.lower() not in (".pyd", ".pyc", ".pyo")
                and path.name != installer.SAMPLER_BUILD_FILE
            )
    entries: list[tuple[str, Path | bytes]] = [
        (path.relative_to(MAYA_COMPONENT).as_posix(), path) for path in files
    ]
    entries += legal_entries
    inputs = read_build_inputs()
    entries += [("source/" + name, content) for name, content in inputs.items()]
    entries.append(("source/BUILD.md", NATIVE_SOURCE.with_name("README.md")))
    if native_stage is not None:
        try:
            record, image, receipt = installer.read_sampler_bundle(native_stage, version)
        except installer.InstallError as error:
            raise ValueError(str(error)) from error
        if record["build_inputs_sha256"] != build_inputs_sha256(inputs):
            raise ValueError("staged Maya sampler was built from different sources")
        revision = record["source_revision"]
        if revision is None:
            if not preview:
                raise ValueError("Maya release requires a sampler built from committed sources; "
                                 "use --maya-preview for local testing")
        elif not revision_matches_inputs(revision, inputs):
            raise ValueError("staged Maya sampler source commit does not match "
                             "the packaged sources")
        binary_folder = "scripts/" + installer.PACKAGE_DIR + "/"
        entries += [(binary_folder + installer.SAMPLER_FILE, image),
                    (binary_folder + installer.SAMPLER_BUILD_FILE, receipt)]
    archive = output_dir / "{0}-{1}.zip".format(PRODUCT, version)
    if apply:
        _write_archive(archive, entries)
    result = _result(archive, entries, apply)
    if native_stage is None:
        result["file_count"] += 2  # The verified sampler and build record required at --apply.
    return result


def package_unreal(engine: str, output_dir: Path, apply: bool = False,
                   ue_root: Path | None = None) -> dict:
    legal = _legal_entries(PRODUCT + "/")
    files = build_unreal_plugin.sources()
    if apply:
        if ue_root is None or engine != "5.7":
            raise ValueError("Unreal packaging requires --ue-root for official UE 5.7.4")
        files.update(build_unreal_plugin.build(ue_root, files))
    entries = [(PRODUCT + "/" + name, data) for name, data in files.items()] + legal
    descriptor = json.loads(files[PRODUCT + ".uplugin"])
    version = require_semver(str(descriptor.get("VersionName") or ""))
    archive = output_dir / f"{PRODUCT}-{version}-UE{engine}.zip"
    if apply:
        output_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=output_dir, delete=False) as temp:
            staged = Path(temp.name)
        try:
            _write_archive(staged, entries)
            staged.replace(archive)
        finally:
            staged.unlink(missing_ok=True)
    result = _result(archive, entries, apply)
    if not apply:
        result["file_count"] += 1 + len(build_unreal_plugin.MODULES)
    return result


def _package(args, output: Path) -> list[dict]:
    results = []
    if args.host in ("all", "maya"):
        results.append(package_maya(output, args.apply, args.maya_native_stage,
                                    preview=args.maya_preview))
    if args.host in ("all", "unreal"):
        results.append(package_unreal(args.engine, output, args.apply, args.ue_root))
    return results


def _package_pair(args, output: Path) -> list[dict]:
    # Finish both builds and archive writes before replacing either previous zip.
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as directory:
        stage = Path(directory)
        results = _package(args, stage)
        maya, unreal = (output / Path(result["archive"]).name for result in results)
        backup = stage / "previous-maya.zip"
        if maya.exists():
            shutil.copyfile(maya, backup)
        (stage / maya.name).replace(maya)
        try:
            (stage / unreal.name).replace(unreal)
        except OSError:
            if backup.exists():
                backup.replace(maya)
            else:
                maya.replace(stage / maya.name)
            raise
        for result, archive in zip(results, (maya, unreal)):
            result["archive"] = display_path(archive)
        return results


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", choices=("all", "maya", "unreal"), nargs="?", default="all")
    parser.add_argument("--engine", default="5.7", help="Engine version used in the archive name.")
    parser.add_argument("--ue-root", type=Path,
                        help="Official UE 5.7.4 installation root for the Win64 editor build.")
    parser.add_argument("--output-dir", type=Path, default=ROOT / "releases")
    parser.add_argument("--maya-native-stage", type=Path,
                        help="Verified sampler output from build_maya_sampler.py.")
    parser.add_argument("--maya-preview", action="store_true",
                        help="Allow locally built Maya sampler sources without a verified commit.")
    parser.add_argument(
        "--apply", action="store_true", help="Write the archives; otherwise preview only."
    )
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    output_dir = args.output_dir if args.output_dir.is_absolute() else ROOT / args.output_dir
    output_dir = output_dir.resolve()
    try:
        if args.apply and args.host == "all":
            results = _package_pair(args, output_dir)
        else:
            results = _package(args, output_dir)
    except (ValueError, OSError, json.JSONDecodeError) as exc:
        emit({"ok": False, "error": str(exc)}, args.json)
        return 2
    emit({
        "ok": True,
        "mode": results[0]["mode"],
        "archives": [result["archive"] for result in results],
        "file_count": sum(result["file_count"] for result in results),
    }, args.json)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

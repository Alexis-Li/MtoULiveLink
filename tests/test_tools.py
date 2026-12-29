# ruff: noqa: E402

import contextlib
import importlib.util
import io
import json
import pathlib
import re
import struct
import sys
import tempfile
import unittest
import zipfile
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "maya" / "MtoULiveLink" / "tests"))

import _project_tools
import build_maya_sampler as build
import package
import validate_project
import version
from native_bundle_fixture import sampler_bundle

CONFORMANCE_GENERATOR = ROOT / "protocol" / "generate_unreal_corpus.py"


def _load_generator(name):
    spec = importlib.util.spec_from_file_location(name, str(CONFORMANCE_GENERATOR))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ProjectToolTests(unittest.TestCase):
    def test_project_is_valid(self):
        self.assertEqual([], validate_project.validate()["errors"])

    def test_validate_rejects_machine_paths_and_invalid_json(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / "docs").mkdir(parents=True)
            (root / "docs" / "guide.md").write_text(
                "Leak: " + "Z" + ":/workspace/evidence\n", encoding="utf-8"
            )
            (root / "docs" / "broken.json").write_text("{not valid json", encoding="utf-8")
            errors = []
            validate_project._validate_files(root, errors)
        self.assertTrue(any(
            "machine-specific absolute path in docs/guide.md" in error for error in errors
        ))
        self.assertTrue(any("invalid JSON docs/broken.json" in error for error in errors))

    def test_validate_rejects_machine_paths_in_archived_comment_bodies(self):
        relative = "docs/history/issue-1-comment-archive.json"
        issue = "https://github.com/example/project/issues/1"
        archive = {
            "schema": "github-issue-comment-archive/1",
            "issue": issue,
            "archived_on": "2025-01-01",
            "purpose": "Test",
            "current_status_comment": issue + "#issuecomment-2",
            "comments": [{
                "id": 1,
                "author": "tester",
                "created_at": "2025-01-01T00:00:00Z",
                "updated_at": "2025-01-01T00:00:00Z",
                "original_url": issue + "#issuecomment-1",
                "body": "workspace/evidence",
            }],
        }
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            path = root / relative
            path.parent.mkdir(parents=True)
            path.write_text(json.dumps(archive), encoding="utf-8")
            errors = []
            validate_project._validate_files(root, errors)
            self.assertEqual([], errors)

            archive["comments"][0]["body"] = "Z" + ":/workspace/evidence"
            path.write_text(json.dumps(archive), encoding="utf-8")
            validate_project._validate_files(root, errors)
            self.assertIn(f"machine-specific absolute path in {relative}", errors)

    def test_file_scan_skips_nested_checkouts(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            worktree = root / ".claude" / "worktrees" / "review"
            (worktree / "docs").mkdir(parents=True)
            (worktree / ".git").write_text("gitdir: <repository>/.git/worktrees/review\n")
            (worktree / "docs" / "notes.md").write_text("checkout copy\n")
            (root / ".claude" / "notes.md").write_text("local note\n")
            scanned = {
                path.relative_to(root).as_posix()
                for path in validate_project._iter_files(root)
            }
        self.assertEqual({".claude/notes.md"}, scanned)

    def test_unreal_conformance_data_is_current(self):
        self.assertEqual([], _load_generator("generate_mtou_unreal_corpus").check_generated())

    def test_conformance_validation_errors_are_deterministic(self):
        module = _load_generator("generate_mtou_unreal_corpus_invalid")
        invalid = {
            "schema_version": 1,
            "protocol_version": 4,
            "cases": [
                {
                    "id": "duplicate",
                    "operation": "init",
                    "applies_to": ["unreal"],
                    "payload": {},
                    "expected": {"accepted": True, "close": False},
                },
                {
                    "id": "duplicate",
                    "operation": "unknown",
                    "applies_to": [],
                    "expected": {"accepted": False, "close": True},
                },
            ],
            "limits": {
                "max_message_bytes": 33554432,
                "max_cache_payload_bytes": 1073741824,
                "max_cache_frame_count": 20000,
            },
        }
        self.assertEqual(
            [
                "protocol_version must equal 12",
                "limits.max_control_queue must be a positive integer",
                "limits.max_set_objects must be a positive integer",
                "limits.max_cache_intake_frames must be a positive integer",
                "limits.max_cache_intake_bytes must be a positive integer",
                "limits.max_cache_memory_bytes must be a positive integer",
                "case 1 id is duplicated: duplicate",
                "case 1 operation is unsupported",
                "case 1 applies_to must contain maya and/or unreal",
                "case 1 must define exactly one input source",
                "case 1 rejected case needs a stable error_code",
                "shot_package_cases must be a non-empty array",
                "pose_wire_cases must be a non-empty array",
            ],
            module.validate_corpus(invalid),
        )

    def test_pose_wire_projection_keeps_the_literal_and_edited_bytes(self):
        module = _load_generator("generate_mtou_unreal_corpus_pose")
        corpus = module.load_corpus()
        expected = module.pose_wire_case_inputs(corpus)
        generated_array = module.generated_text().split("{", 1)[1]
        projected = json.loads(bytes(map(int, re.findall(r"[0-9]+", generated_array))))
        self.assertEqual(expected, projected["pose_wire_cases"])
        self.assertEqual(corpus["wire_scenarios"], projected["wire_scenarios"])

        cases = {case["id"]: case for case in expected}

        def data(case_id):
            return bytes.fromhex(cases[case_id]["wire_hex"])

        self.assertEqual(data("realtime-dual") + data("realtime-dual-changed-same-frame"),
                         data("framing-two-complete-binary-packets"))
        for case in expected:
            decoded = case["expected"].get("decoded")
            if decoded is None:
                continue
            with self.subTest(case=case["id"]):
                wire = data(case["id"])
                self.assertEqual(len(wire) - 8, int.from_bytes(wire[:8], "big"))
                header = struct.unpack_from("<4sBBHIIIIdd", wire, 8)
                metadata_bytes = header[7]
                self.assertEqual(
                    (b"M2UP", 1, decoded["kind"], len(decoded["objects"]),
                     decoded["session_id"], decoded["set_revision"], decoded["space_revision"],
                     decoded["maya_frame"], decoded["scene_fps"]),
                    header[:7] + header[8:],
                )
                if decoded["kind"] == 2:
                    self.assertEqual(8, metadata_bytes)
                    metadata = decoded["metadata"]
                    self.assertEqual((metadata["upload_id"], metadata["index"]),
                                     struct.unpack_from("<II", wire, 48))
                else:
                    self.assertEqual(1, decoded["kind"])
                    if "metadata" in decoded:
                        self.assertEqual(4, metadata_bytes)
                        revision, = struct.unpack_from("<I", wire, 48)
                        self.assertTrue(1 <= revision <= 2**31 - 1)
                        self.assertEqual({"mode_revision": revision}, decoded["metadata"])
                        self.assertEqual(case["state"]["mode_revision"], revision)
                    else:
                        self.assertEqual(0, metadata_bytes)
                offset = 48 + metadata_bytes
                for row in decoded["objects"]:
                    fields = ("slot", "snapshot_revision", "bone_count", "curve_count")
                    self.assertEqual(tuple(row[key] for key in fields),
                                     struct.unpack_from("<IIII", wire, offset))
                    offset += 16
                    for matrix in row["matrices"]:
                        self.assertEqual(tuple(matrix), struct.unpack_from("<16d", wire, offset))
                        offset += 128
                    self.assertEqual(tuple(row["curves"]),
                                     struct.unpack_from(f'<{row["curve_count"]}f', wire, offset))
                    offset += 4 * row["curve_count"]
                self.assertEqual(len(wire), offset)

    def test_replaced_cache_upload_samples_preserve_kind2_structure(self):
        module = _load_generator("generate_mtou_unreal_corpus_cache")
        cases = {case["id"]: bytes.fromhex(case["wire_hex"])
                 for case in module.pose_wire_case_inputs(module.load_corpus())}
        current = cases["cache-index-one"]
        for suffix, expected_row in (
            ("wrong-slot", (1, 7, 1, 0)),
            ("wrong-snapshot", (0, 8, 1, 0)),
        ):
            with self.subTest(sample=suffix):
                late = cases[f"cache-replaced-upload-frame-{suffix}"]
                self.assertEqual(192, int.from_bytes(late[:8], "big"))
                self.assertEqual(current[:48], late[:48])
                self.assertEqual((4, 1), struct.unpack_from("<II", late, 48))
                self.assertEqual(expected_row, struct.unpack_from("<IIII", late, 56))
                self.assertEqual(current[72:], late[72:])
        truncated = cases["cache-replaced-upload-frame-truncated"]
        self.assertEqual(len(truncated) - 8, int.from_bytes(truncated[:8], "big"))
        self.assertEqual(cases["cache-replaced-upload-frame-wrong-slot"][8:-1], truncated[8:])

    def test_pose_wire_outcomes_distinguish_rejection_silence_and_acceptance(self):
        module = _load_generator("generate_mtou_unreal_corpus_pose_outcomes")
        corpus = module.load_corpus()
        cases = {case["id"]: case for case in corpus["pose_wire_cases"]}
        for identifier, changes in (
            ("realtime-single-zero-curves", {"error_code": "INVALID_MESSAGE"}),
            ("realtime-single-zero-curves", {"close": True}),
            ("realtime-single-zero-curves", {"display": "held"}),
            ("outer-length-zero", {"error_code": None}),
            ("outer-length-zero", {"display": "applied"}),
            ("outer-length-zero", {"replies": 0}),
            ("sequence-old-mode", {"replies": None}),
            ("sequence-old-mode", {"replies": False}),
            ("sequence-old-mode", {"replies": 1}),
            ("sequence-old-mode", {"close": True}),
            ("sequence-old-mode", {"display": "applied"}),
            ("sequence-old-mode", {"upload_id": 12}),
            ("realtime-single-zero-curves", {"play_id": 1}),
            ("cache-replaced-upload-frame-truncated", {"upload_id": 4}),
            ("cache-index-zero", {"display": "applied"}),
            ("cache-index-zero", {"upload": "discarded"}),
            ("cache-frame-of-replaced-upload", {"upload": "none"}),
            ("cache-frame-of-replaced-upload", {"upload": "discarded"}),
            ("cache-frame-of-replaced-upload", {"upload_id": None}),
            ("cache-frame-of-replaced-upload", {"upload_id": 5}),
            ("cache-frame-of-replaced-upload", {"upload_id": 3}),
            ("cache-index-skipped", {"upload": "receiving"}),
            ("cache-index-skipped", {"close": True}),
            ("cache-index-skipped", {"upload_id": None}),
            ("cache-index-skipped", {"upload_id": 0}),
            ("cache-index-skipped", {"upload_id": 4}),
            ("cache-index-skipped", {"upload_id": 5.0}),
        ):
            with self.subTest(case=identifier, changes=changes):
                case = cases[identifier]
                modified = {**case["expected"], **changes}
                for key, value in changes.items():
                    if value is None:
                        del modified[key]
                with mock.patch.dict(case, expected=modified):
                    errors = module.validate_corpus(corpus)
                self.assertTrue(any(identifier in error for error in errors), errors)

        # A late packet for a refused upload leaves the current upload intact.
        late = cases["cache-frame-of-replaced-upload"]
        with mock.patch.dict(late["state"]["cache"], upload_id=late["expected"]["upload_id"]):
            self.assertTrue(module.validate_corpus(corpus))
        late["state"]["rejected_cache_upload_id"] = late["expected"]["upload_id"]
        self.assertTrue(module.validate_corpus(corpus))
        late["expected"] = dict(accepted=False, close=False, display="held", upload="receiving", replies=0)
        self.assertEqual([], module.validate_corpus(corpus))

    def test_pose_wire_edits_reject_unknown_base_and_out_of_bounds_changes(self):
        module = _load_generator("generate_mtou_unreal_corpus_pose_invalid")
        corpus = module.load_corpus()
        base = corpus["pose_wire_cases"][0]
        for case in (
            {"id": "unknown-base", "base": "missing", "edits": [{"truncate": 1}]},
            {"id": "bad-replacement", "base": base["id"],
             "edits": [{"offset": 200, "replace": "ff"}]},
        ):
            with self.subTest(case=case["id"]):
                with self.assertRaisesRegex(ValueError, "invalid wire input"):
                    module.pose_wire_case_inputs(dict(corpus, pose_wire_cases=[base, case]))
        with self.assertRaisesRegex(ValueError, "unknown pose case"):
            module.validate_wire_scenarios(
                {"wire_scenarios": [{"id": "bad-scenario", "steps": [
                    {"action": "send_pose", "pose_case": "missing"},
                ]}]},
                {base["id"]},
            )

    def test_shot_corpus_edits_use_a_known_case_path_and_error_category(self):
        module = _load_generator("generate_mtou_unreal_corpus_shots")
        corpus = module.load_corpus()
        cases = corpus["shot_package_cases"]
        self.assertTrue(any("1e999" in case["json"] for case in module.shot_case_inputs(corpus)))
        bad_case = dict(cases[1], edits=[{"path": ["frames", -1], "remove": True}])
        with self.assertRaisesRegex(ValueError, "invalid edit"):
            module.shot_case_inputs(dict(corpus, shot_package_cases=[cases[0], bad_case]))
        bad_case = dict(cases[1], error_code="INVALID_MESSAGE")
        with self.assertRaisesRegex(ValueError, "unknown error_code"):
            module.shot_case_inputs(dict(corpus, shot_package_cases=[cases[0], bad_case]))

    def test_peer_versions_are_accepted_only_where_a_runner_judges_them(self):
        module = _load_generator("generate_mtou_unreal_corpus_peer_versions")
        corpus = module.load_corpus()
        cases = {case["id"]: case for case in corpus["cases"]}
        self.assertEqual([], module.validate_corpus(corpus))

        def errors_with(case_id, **changes):
            case = json.loads(json.dumps(cases[case_id]))
            for key, value in changes.items():
                if key == "peer_versions":
                    case["expected"][key] = value
                else:
                    case[key] = value
            return module.validate_corpus(dict(corpus, cases=[case]))

        judged = "error-version-mismatch-names-refusing-release"
        # A host that has no runner for it, an operation it does not belong
        # to, and a malformed pair are all refused.
        self.assertTrue(any("judged only for a Maya case" in error
                            for error in errors_with(judged, applies_to=["maya", "unreal"])))
        self.assertTrue(any("judged only for a Maya case" in error
                            for error in errors_with("error-basic", peer_versions={
                                "plugin_version": None, "protocol_version": None})))
        self.assertTrue(any("judged only for a Maya case" in error
                            for error in errors_with(
                                "hello-ack-paired-target-is-accepted", peer_versions={
                                    "plugin_version": None, "protocol_version": None})))
        self.assertTrue(any("must hold plugin_version" in error
                            for error in errors_with(judged, peer_versions={
                                "plugin_version": "1.0.0"})))
        self.assertTrue(any("plugin_version must be a string or null" in error
                            for error in errors_with(judged, peer_versions={
                                "plugin_version": 1, "protocol_version": 2})))
        self.assertTrue(any("protocol_version must be an integer or null" in error
                            for error in errors_with(judged, peer_versions={
                                "plugin_version": "1.0.0", "protocol_version": True})))

    def test_both_components_share_the_product_version(self):
        self.assertEqual(_project_tools.maya_version(), _project_tools.unreal_version())

    def test_maya_version_requires_consistent_script_declarations(self):
        with tempfile.TemporaryDirectory() as directory:
            component = pathlib.Path(directory)
            scripts = component / "scripts"
            scripts.mkdir()
            plugins = component / "plug-ins"
            plugins.mkdir()
            (plugins / "unused.py").write_text('__version__ = "8.0.0"')
            (scripts / "legacy.py").write_text('PLUGIN_VERSION = "9.0.0"')
            with self.assertRaises(ValueError):
                _project_tools.maya_version(component)
            (scripts / "config.py").write_text('__version__ = "1.2.3"')
            self.assertEqual("1.2.3", _project_tools.maya_version(component))
            (scripts / "conflict.py").write_text('__version__ = "1.2.4"')
            with self.assertRaises(ValueError):
                _project_tools.maya_version(component)

    def test_version_update_defaults_to_preview(self):
        current = _project_tools.maya_version()
        result = version.update("9.9.9", apply=False)
        self.assertEqual("dry-run", result["mode"])
        self.assertIn("unreal/MtoULiveLink/MtoULiveLink.uplugin", result["files"])
        self.assertIn("maya/MtoULiveLink/scripts/mtou_livelink/config.py", result["files"])
        self.assertEqual(current, _project_tools.maya_version())
        with self.assertRaises(ValueError):
            version.update("next", apply=False)

    def test_version_update_keeps_the_uplugin_layout(self):
        descriptor = _project_tools.UPLUGIN.read_text(encoding="utf-8-sig")
        updated = dict(version._changes("9.9.9"))[_project_tools.UPLUGIN]
        before = json.loads(descriptor)
        after = json.loads(updated)
        self.assertEqual("9.9.9", after["VersionName"])
        self.assertEqual(before["Version"] + 1, after["Version"])
        self.assertEqual(
            {key: value for key, value in before.items() if key not in ("Version", "VersionName")},
            {key: value for key, value in after.items() if key not in ("Version", "VersionName")},
        )
        changed = [
            (old, new) for old, new in zip(descriptor.splitlines(), updated.splitlines())
            if old != new
        ]
        self.assertEqual(len(descriptor.splitlines()), len(updated.splitlines()))
        self.assertEqual(2, len(changed))
        with self.assertRaises(ValueError):
            version.uplugin_text('{"FileVersion": 3, "VersionName": "1.0.0"}', "9.9.9")

    def test_packages_can_be_previewed(self):
        current = _project_tools.maya_version()
        maya_result = package.package_maya(ROOT / "releases")
        unreal_result = package.package_unreal("5.7", ROOT / "releases")
        self.assertEqual("dry-run", maya_result["mode"])
        self.assertEqual("releases/MtoULiveLink-{0}.zip".format(current), maya_result["archive"])
        self.assertEqual(
            "releases/MtoULiveLink-{0}-UE5.7.zip".format(current), unreal_result["archive"]
        )
        self.assertGreater(maya_result["file_count"], 0)
        self.assertGreater(unreal_result["file_count"], 0)

    def test_maya_preview_ignores_unshipped_directories(self):
        with tempfile.TemporaryDirectory() as directory:
            component = pathlib.Path(directory)
            with mock.patch.object(package, "MAYA_COMPONENT", component), \
                    mock.patch.object(package, "load_installer", return_value=package.load_installer()):
                before = package.package_maya(component)
                for name in ("plug-ins", "icons", "presets"):
                    (component / name).mkdir()
                    (component / name / "unused.txt").touch()
                self.assertEqual(before, package.package_maya(component))

    def test_maya_package_contains_only_component_files(self):
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory)
            installer = package.load_installer()
            stage = output / "native"
            sampler_bundle(stage, installer, _project_tools.maya_version(),
                           sources=package.build_inputs_sha256())
            maya_result = package.package_maya(output, apply=True, native_stage=stage,
                                               preview=True)

            with zipfile.ZipFile(output / pathlib.Path(maya_result["archive"]).name) as archive:
                names = archive.namelist()
            self.assertIn("scripts/MtoULiveLink.py", names)
            self.assertIn("scripts/mtou_livelink/controller.py", names)
            self.assertIn("scripts/mtou_livelink/ui/style.py", names)
            self.assertIn("install.mel", names)
            self.assertIn("scripts/mtou_livelink/install.py", names)
            self.assertIn("scripts/mtou_livelink/" + installer.SAMPLER_FILE, names)
            self.assertIn("scripts/mtou_livelink/" + installer.SAMPLER_BUILD_FILE, names)
            self.assertIn("source/maya/MtoULiveLink/native/maya_pose.cpp", names)
            self.assertIn("source/tools/build_maya_sampler.py", names)
            self.assertIn("LICENSE", names)
            self.assertIn("NOTICE", names)
            self.assertFalse([name for name in names if name.startswith("tests/")])
            self.assertFalse(
                [name for name in names if "__pycache__" in name or name.endswith(".pyc")]
            )

    def test_maya_package_requires_a_sampler_built_from_the_current_sources(self):
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory)
            with self.assertRaisesRegex(ValueError, "--maya-native-stage"):
                package.package_maya(output, apply=True)
            stage = output / "native"
            installer = package.load_installer()
            sampler_bundle(stage, installer, _project_tools.maya_version())
            with self.assertRaisesRegex(ValueError, "different sources"):
                package.package_maya(output, apply=True, native_stage=stage)
            self.assertEqual([], list(output.glob("*.zip")))

    def test_maya_build_records_a_commit_only_when_its_inputs_match(self):
        revision = "a" * 40
        inputs = build.read_build_inputs()
        git_blobs = dict(inputs)
        name = next(iter(git_blobs))
        git_blobs.pop(name)

        def git(command, *args):
            if command == "rev-parse":
                return revision.encode() + b"\n"
            if args == ("-t", revision):
                return b"commit\n"
            self.assertEqual("blob", args[0])
            return git_blobs.get(args[1].removeprefix(revision + ":"))

        with mock.patch.object(build, "_git", side_effect=git):
            self.assertIsNone(build._source_revision(None, None, inputs))
            with self.assertRaisesRegex(ValueError, "source commit does not match"):
                build._source_revision(revision, None, inputs)
            git_blobs[name] = inputs[name] + b"changed"
            self.assertIsNone(build._source_revision(None, None, inputs))
            git_blobs[name] = inputs[name]
            self.assertEqual(revision, build._source_revision(None, None, inputs))
            self.assertEqual(revision, build._source_revision(revision, None, inputs))

    def test_maya_release_packaging_verifies_the_source_commit(self):
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory)
            stage = output / "native"
            installer = package.load_installer()
            digest = package.build_inputs_sha256()
            sampler_bundle(stage, installer, _project_tools.maya_version(), sources=digest)
            with self.assertRaisesRegex(ValueError, "requires a sampler built from committed"):
                package.package_maya(output, apply=True, native_stage=stage)
            self.assertEqual([], list(output.glob("*.zip")))

            revision = "b" * 40
            sampler_bundle(stage, installer, _project_tools.maya_version(), sources=digest,
                           revision=revision)
            with mock.patch.object(package, "revision_matches_inputs", return_value=False):
                with self.assertRaisesRegex(ValueError, "source commit does not match"):
                    package.package_maya(output, apply=True, native_stage=stage, preview=True)
            with mock.patch.object(package, "revision_matches_inputs", return_value=True) as verify:
                result = package.package_maya(output, apply=True, native_stage=stage)
                verify.assert_called_once_with(revision, build.read_build_inputs())
            with zipfile.ZipFile(output / pathlib.Path(result["archive"]).name) as archive:
                archived = {name: archive.read("source/" + name)
                            for name in build.read_build_inputs()}
                self.assertEqual(digest, build.build_inputs_sha256(archived))

    def test_packaging_fails_without_the_legal_files(self):
        with tempfile.TemporaryDirectory() as directory:
            with mock.patch.object(package, "ROOT", pathlib.Path(directory)):
                with self.assertRaisesRegex(ValueError, "LICENSE, NOTICE"):
                    package.package_maya(pathlib.Path(directory))
                with self.assertRaisesRegex(ValueError, "LICENSE, NOTICE"):
                    package.package_unreal("5.7", pathlib.Path(directory))


class UnrealPackageTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.output = pathlib.Path(temp.name)
        self.root = self.output / "UE_5.7"
        self.engine = self.root / "Engine"
        self.version = self.engine / "Build/Build.version"
        self.version.parent.mkdir(parents=True)
        self.version.write_text(json.dumps({
            "MajorVersion": 5, "MinorVersion": 7, "PatchVersion": 4,
            "Changelist": 51494982, "IsLicenseeVersion": 0, "BranchName": "++UE5+Release-5.7",
        }))
        self.version.with_name("InstalledBuild.txt").touch()
        editor = self.engine / "Binaries/Win64/UnrealEditor.modules"
        editor.parent.mkdir(parents=True)
        editor.write_text('{"BuildId":"47537391"}')
        self.modules = {
            "MtoULiveLink": "UnrealEditor-MtoULiveLink.dll",
            "MtoULiveLinkEditor": "UnrealEditor-MtoULiveLinkEditor.dll",
        }
        self.manifest = {"BuildId": "47537391", "Modules": self.modules.copy()}
        self.files = {name: b"compiled" for name in self.modules.values()}

    def compile_fixture(self, engine, project, descriptor):
        self.assertEqual(self.engine, engine)
        self.assertEqual(project.parent / "Plugins/MtoULiveLink", descriptor.parent)
        self.inputs = {p.relative_to(project.parent / "Plugins").as_posix(): p.read_bytes()
                       for p in descriptor.parent.rglob("*") if p.is_file()}
        binaries = descriptor.parent / "Binaries/Win64"
        binaries.mkdir(parents=True)
        (binaries / "UnrealEditor.modules").write_text(json.dumps(self.manifest))
        (binaries / "local.pdb").touch()
        (descriptor.parent / "Source/generated.cpp").touch()
        for name, content in self.files.items():
            (binaries / name).write_bytes(content)

    def run_package(self):
        return package.package_unreal("5.7", self.output, apply=True, ue_root=self.root)

    def test_archive_contains_exact_build_inputs_release_binaries_and_license(self):
        with mock.patch("build_unreal_plugin.compile_editor", self.compile_fixture):
            result = self.run_package()
        self.assertIn("MtoULiveLink/MtoULiveLink.uplugin", self.inputs)
        self.assertIn("MtoULiveLink/Source/MtoULiveLink/Private/Tests/MtoULiveLinkTests.cpp",
                      self.inputs)
        self.assertFalse([name for name in self.inputs if not (
            name == "MtoULiveLink/MtoULiveLink.uplugin" or name.startswith("MtoULiveLink/Source/")
        )])
        expected = dict(self.inputs)
        for name in ("LICENSE", "NOTICE"):
            expected["MtoULiveLink/" + name] = (ROOT / name).read_bytes()
        prefix = "MtoULiveLink/Binaries/Win64/"
        expected.update({prefix + name: data for name, data in self.files.items()})
        expected[prefix + "UnrealEditor.modules"] = json.dumps(self.manifest).encode()
        with zipfile.ZipFile(self.output / pathlib.Path(result["archive"]).name) as archive:
            self.assertCountEqual(expected, archive.namelist())
            for name, data in expected.items():
                self.assertEqual(data, archive.read(name), name)
        self.assertEqual(len(expected), result["file_count"])

    def test_engine_must_match_official_editor_before_compiling(self):
        version = json.loads(self.version.read_text())
        with mock.patch("build_unreal_plugin.compile_editor") as compile_editor:
            for key, value in (("Changelist", 1), ("BranchName", "custom"), ("PatchVersion", 3)):
                self.version.write_text(json.dumps({**version, key: value}))
                with self.subTest(key=key), self.assertRaises(ValueError):
                    self.run_package()
            self.version.write_text(json.dumps(version))
            (self.engine / "Binaries/Win64/UnrealEditor.modules").write_text('{"BuildId":"other"}')
            with self.assertRaises(ValueError):
                self.run_package()
            compile_editor.assert_not_called()

    def test_build_must_match_engine_and_both_modules(self):
        dll = next(iter(self.files))
        with mock.patch("build_unreal_plugin.compile_editor", self.compile_fixture):
            for change in ({"BuildId": "other"}, {"Modules": {}},
                           {"Modules": dict(self.modules, MtoULiveLink="other.dll")}):
                with self.subTest(change=change), mock.patch.dict(self.manifest, change), \
                        self.assertRaises(ValueError):
                    self.run_package()
            self.files[dll] = b""
            with self.assertRaises(ValueError):
                self.run_package()
            del self.files[dll]
            with self.assertRaises((ValueError, OSError)):
                self.run_package()
        self.assertFalse(list(self.output.glob("*.zip")))

    def test_build_rejects_local_paths_in_either_module_before_publishing(self):
        def contaminated(engine, project, descriptor):
            leak = leak_path(engine, project).upper().encode(encoding)
            with mock.patch.dict(self.files, {dll: b"MZ" + leak}):
                self.compile_fixture(engine, project, descriptor)

        cases = (
            ("MtoULiveLink", "utf-8", lambda engine, project: str(engine / "Source/Test.h")),
            ("MtoULiveLinkEditor", "utf-16-le", lambda engine, project: project.as_posix()),
        )
        with mock.patch("build_unreal_plugin.compile_editor", contaminated):
            for module, encoding, leak_path in cases:
                dll = self.modules[module]
                with self.subTest(dll=dll), \
                        self.assertRaisesRegex(ValueError, "local build path.*" + dll):
                    self.run_package()
        self.assertFalse(list(self.output.glob("*.zip")))

    def test_unreal_command_preserves_previous_zip_on_write_failure(self):
        preview = package.package_unreal("5.7", self.output)
        archive = self.output / pathlib.Path(preview["archive"]).name
        with zipfile.ZipFile(archive, "w") as previous:
            previous.writestr("old.txt", b"previous")
        original = archive.read_bytes()
        before = set(self.output.iterdir())
        write = zipfile.ZipFile.writestr

        def fail_second_entry(output, name, data):
            if len(output.filelist) == 1:
                raise OSError("disk full")
            write(output, name, data)

        out = io.StringIO()
        with mock.patch("build_unreal_plugin.compile_editor", self.compile_fixture), \
                mock.patch.object(zipfile.ZipFile, "writestr", fail_second_entry), \
                contextlib.redirect_stdout(out):
            self.assertEqual(2, package.main(["unreal", "--apply", "--json",
                                              "--ue-root", str(self.root),
                                              "--output-dir", str(self.output)]))
        self.assertEqual({"ok": False, "error": "disk full"}, json.loads(out.getvalue()))
        self.assertEqual(original, archive.read_bytes())
        self.assertEqual(before, set(self.output.iterdir()))

    def test_default_command_leaves_existing_pair_intact_on_failure(self):
        stage = self.output / "native"
        sampler_bundle(stage, package.load_installer(), _project_tools.maya_version(),
                       sources=package.build_inputs_sha256())
        archives = [self.output / pathlib.Path(result["archive"]).name for result in (
            package.package_maya(self.output), package.package_unreal("5.7", self.output))]
        for archive in archives:
            archive.write_bytes(b"previous")
        args = ["--apply", "--json", "--output-dir", str(self.output),
                "--maya-native-stage", str(stage), "--maya-preview"]
        for extra in ([], ["--ue-root", str(self.root)]):
            out = io.StringIO()
            with mock.patch("build_unreal_plugin.compile_editor", side_effect=OSError("failed")), \
                    contextlib.redirect_stdout(out):
                self.assertEqual(2, package.main(args + extra))
            self.assertFalse(json.loads(out.getvalue())["ok"])
            for archive in archives:
                self.assertEqual(b"previous", archive.read_bytes())

        # A locked destination must not leave the Maya half upgraded on its own.
        archives[1].rename(self.output / "previous.zip")
        archives[1].mkdir()
        with mock.patch("build_unreal_plugin.compile_editor", self.compile_fixture), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(2, package.main(args + ["--ue-root", str(self.root)]))
        self.assertEqual(b"previous", archives[0].read_bytes())


if __name__ == "__main__":
    unittest.main()

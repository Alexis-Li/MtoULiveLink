# ruff: noqa: E402
"""Drag-and-drop installer: the `.mod`, the copy, conflicts and activation."""

import json
import os
import pathlib
import shutil
import sys
import tempfile
import types
import unittest
from unittest import mock

COMPONENT = pathlib.Path(__file__).resolve().parents[1]
SCRIPTS = COMPONENT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from mtou_livelink import config as mtou_config
from mtou_livelink import install
from native_bundle_fixture import sampler_bundle


class InstallTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = pathlib.Path(self._tmp.name)
        self.app = self.base / "maya-app"
        self.modules = self.app / "modules"
        self.user_scripts = self.app / "scripts"
        self.user_scripts.mkdir(parents=True)

    def tearDown(self):
        self._tmp.cleanup()

    def component(self, relative):
        root = self.base / relative
        shutil.copytree(SCRIPTS, root / "scripts",
                        ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
        shutil.copy2(COMPONENT / "install.mel", root / "install.mel")
        sampler_bundle(root / "scripts" / install.PACKAGE_DIR, install, mtou_config.__version__)
        return root

    def plan(self, root):
        return install.plan_install(str(root), str(self.modules), [str(self.user_scripts)],
                                    [str(self.modules)])

    def test_ascii_path_registers_the_extracted_folder(self):
        root = self.component("Tools/MtoU 0.10")
        plan = self.plan(root)
        install.apply_install(plan)

        text = (self.modules / "MtoULiveLink.mod").read_text(encoding="ascii")
        self.assertEqual("+ MtoULiveLink {0} {1}\n".format(mtou_config.__version__,
                                                           root.as_posix()), text)
        self.assertIsNone(plan.copy_dir)
        self.assertEqual(os.path.normcase(str(root / "scripts")),
                         os.path.normcase(os.path.normpath(plan.scripts_dir)))
        self.assertFalse((self.modules / "MtoULiveLink").exists())

    def test_managed_copy_keeps_the_license_files(self):
        root = self.component("发布 目录/MtoULiveLink")
        (root / "LICENSE").write_text("license", encoding="utf-8")
        (root / "NOTICE").write_text("notice", encoding="utf-8")
        plan = self.plan(root)
        install.apply_install(plan)

        copy = pathlib.Path(plan.copy_dir)
        self.assertEqual("license", (copy / "LICENSE").read_text(encoding="utf-8"))
        self.assertEqual("notice", (copy / "NOTICE").read_text(encoding="utf-8"))

    def test_non_ascii_path_is_copied_into_modules_by_relative_path(self):
        root = self.component("发布 目录/MtoULiveLink")
        plan = self.plan(root)
        install.apply_install(plan)

        copy = self.modules / "MtoULiveLink"
        self.assertEqual("+ MtoULiveLink {0} MtoULiveLink\n".format(mtou_config.__version__),
                         (self.modules / "MtoULiveLink.mod").read_text(encoding="ascii"))
        self.assertTrue((copy / "scripts" / "MtoULiveLink.py").is_file())
        self.assertTrue((copy / "scripts" / "mtou_livelink" / "install.py").is_file())
        self.assertTrue((copy / install.COPY_MARKER).is_file())
        self.assertFalse((copy / "install.mel").exists())

        # Reinstalling replaces the copy instead of merging into it.
        (copy / "scripts" / "stale.py").write_text("", encoding="utf-8")
        plan = self.plan(root)
        self.assertEqual([], plan.conflicts)
        install.apply_install(plan)
        self.assertFalse((copy / "scripts" / "stale.py").exists())

    def test_ascii_install_removes_an_earlier_managed_copy(self):
        install.apply_install(self.plan(self.component("中文/MtoULiveLink")))
        root = self.component("plain/MtoULiveLink")
        plan = self.plan(root)
        self.assertTrue(plan.remove_copy)
        install.apply_install(plan)
        self.assertFalse((self.modules / "MtoULiveLink").exists())
        self.assertIn(root.as_posix(), (self.modules / "MtoULiveLink.mod").read_text())

    def test_failed_registration_restores_the_managed_copy_and_legacy_conflicts(self):
        original = self.plan(self.component("中文/first"))
        install.apply_install(original)
        legacy = self.user_scripts / install.ENTRY_FILE
        legacy.write_text("old entry", encoding="utf-8")
        other_mod = self.modules / "Old.mod"
        other_mod.write_text("+ MtoULiveLink 1.0.0 other\n", encoding="ascii")
        before = {path.relative_to(self.app): path.read_bytes()
                  for path in self.app.rglob("*") if path.is_file()}
        replace = os.replace

        def reject_registration(source, destination):
            if pathlib.Path(destination) == pathlib.Path(original.mod_path):
                raise PermissionError("registration blocked")
            replace(source, destination)

        for target in ("english/new", "中文/new"):
            with self.subTest(target=target):
                root = self.component(target)
                upgrade = self.plan(root)
                with mock.patch.object(install.os, "replace", side_effect=reject_registration):
                    with self.assertRaisesRegex(PermissionError, "registration blocked"):
                        install.apply_install(upgrade)
                after = {path.relative_to(self.app): path.read_bytes()
                         for path in self.app.rglob("*") if path.is_file()}
                self.assertEqual(before, after)
                self.assertEqual([], list(self.app.rglob(".mtou-previous-*")))

        install.apply_install(self.plan(root))
        self.assertFalse(legacy.exists())
        self.assertFalse(other_mod.exists())
        self.assertTrue((self.modules / install.MOD_FILE).is_file())

    def test_folder_extracted_into_modules_uses_its_relative_name(self):
        self.modules.mkdir()
        app = self.base / "用户" / "maya"
        modules = app / "modules"
        root = self.component("用户/maya/modules/MtoULiveLink")
        plan = install.plan_install(str(root), str(modules), [], [str(modules)])
        self.assertIsNone(plan.copy_dir)
        self.assertEqual("+ MtoULiveLink {0} MtoULiveLink\n".format(mtou_config.__version__),
                         plan.mod_text)
        self.assertEqual([], plan.conflicts)

    def test_incomplete_component_is_refused_before_any_write(self):
        root = self.component("broken/MtoULiveLink")
        shutil.rmtree(root / "scripts" / "mtou_livelink")
        with self.assertRaisesRegex(install.InstallError, "scripts/mtou_livelink/__init__.py"):
            self.plan(root)
        self.assertFalse(self.modules.exists())

    def test_earlier_installs_are_conflicts_deleted_without_a_backup(self):
        (self.user_scripts / "MtoULiveLink.py").write_text("old", encoding="utf-8")
        (self.user_scripts / "mtou_livelink").mkdir()
        other_modules = self.app / "2024" / "modules"
        other_modules.mkdir(parents=True)
        (other_modules / "Old.mod").write_text(
            "+ MAYAVERSION:2024 PLATFORM:win64 MtoULiveLink 0.9.0 old/MtoULiveLink\n",
            encoding="utf-8")
        (other_modules / "Other.mod").write_text("+ OtherTool 1.0 other\n",
                                                 encoding="utf-8")
        root = self.component("new/MtoULiveLink")
        plan = install.plan_install(str(root), str(self.modules), [str(self.user_scripts)],
                                    [str(self.modules), str(other_modules)])
        self.assertEqual(
            sorted([self.user_scripts / "MtoULiveLink.py", self.user_scripts / "mtou_livelink",
                    other_modules / "Old.mod"]),
            sorted(pathlib.Path(path) for path in plan.conflicts))

        removed = install.apply_install(plan)
        self.assertEqual(plan.conflicts, removed)
        self.assertFalse((self.user_scripts / "MtoULiveLink.py").exists())
        self.assertFalse((self.user_scripts / "mtou_livelink").exists())
        self.assertFalse((other_modules / "Old.mod").exists())
        self.assertTrue((other_modules / "Other.mod").exists())
        self.assertEqual(["MtoULiveLink.mod"], sorted(path.name for path in self.modules.iterdir()))
        self.assertEqual([], sorted(self.app.glob("*backup*")))

    def test_component_inside_the_copy_target_is_refused(self):
        root = self.component("maya-app/modules/MtoULiveLink/发布/MtoULiveLink")
        with self.assertRaisesRegex(install.InstallError, "Extract the Maya component outside"):
            self.plan(root)
        self.assertFalse((self.modules / "MtoULiveLink.mod").exists())

    def test_reinstall_has_no_conflict_with_its_own_mod(self):
        root = self.component("same/MtoULiveLink")
        install.apply_install(self.plan(root))
        self.assertEqual([], self.plan(root).conflicts)

    def test_an_unmanaged_modules_folder_is_a_conflict_for_a_copy(self):
        (self.modules / "MtoULiveLink" / "scripts").mkdir(parents=True)
        plan = self.plan(self.component("中文/MtoULiveLink"))
        self.assertEqual([str(self.modules / "MtoULiveLink")], plan.conflicts)

    def test_shared_or_uncertain_registrations_stop_before_any_changes(self):
        root = self.component("中文/new")
        self.modules.mkdir()
        legacy = self.user_scripts / install.ENTRY_FILE
        legacy.write_bytes(b"legacy")
        own = b"+ MtoULiveLink 1.0 old\n"
        other = b"+ PLATFORM:win64 OtherTool 1.0 keep\n"
        for name in (install.MOD_FILE, "Shared.mod"):
            path = self.modules / name
            for data in (own + other, other + own, own + b"- Disabled 1.0 keep\n",
                         own + b"unknown setting\n", own + b"# \xff\n",
                         b"+ MtoULiveLink\n"):
                with self.subTest(name=name, data=data):
                    path.write_bytes(data)
                    with self.assertRaises(install.InstallError) as raised:
                        self.plan(root)
                    message = str(raised.exception)
                    self.assertIn(str(path), message)
                    self.assertIn("install.mel", message)
                    if other in data:
                        self.assertIn("OtherTool", message)
                    self.assertEqual(data, path.read_bytes())
                    self.assertEqual(b"legacy", legacy.read_bytes())
                    self.assertEqual([path], list(self.modules.iterdir()))
            path.unlink()

        target = self.modules / install.MOD_FILE
        for data in (b"", b"# unknown\n", other, b"not a registration"):
            with self.subTest(data=data):
                target.write_bytes(data)
                with self.assertRaises(install.InstallError):
                    self.plan(root)
                self.assertEqual(data, target.read_bytes())

    def test_only_mtou_registrations_upgrade_and_leave_other_tools_alone(self):
        root = self.component("plain/new")
        self.modules.mkdir()
        target = self.modules / install.MOD_FILE
        target.write_text("# older versions\n+ MAYAVERSION:2024 MtoULiveLink 1.0 old\n"
                          "+ PLATFORM:win64 MtoULiveLink 1.1 old path\n", encoding="utf-8-sig")
        other = self.modules / "Tools.mod"
        data = b"# MtoULiveLink\n+ Other 1.0 keep\nscripts: s\n+ Another 1.0 MtoULiveLink\n"
        other.write_bytes(data)
        for _ in range(2):
            plan = self.plan(root)
            self.assertFalse(plan.conflicts)
            install.apply_install(plan)
            self.assertEqual(plan.mod_text, target.read_text(encoding="ascii"))
            self.assertEqual(data, other.read_bytes())

    def test_changes_after_planning_preserve_current_files_until_a_fresh_install(self):
        root = self.component("更新/new")
        self.modules.mkdir()
        legacy = self.user_scripts / install.ENTRY_FILE
        for name in (install.MOD_FILE, "Old.mod"):
            path = self.modules / name
            old = b"+ MtoULiveLink 1.0 old\n"
            for before, after in ((None, old), (old, None), (old, old.replace(b"old", b"new")),
                                  (old, old + b"+ Other 1.0 keep\n")):
                with self.subTest(name=name, before=before, after=after):
                    legacy.write_bytes(b"legacy")
                    if before:
                        path.write_bytes(before)
                    plan = self.plan(root)
                    if after:
                        path.write_bytes(after)
                    else:
                        path.unlink()
                    with self.assertRaises(install.InstallError) as raised:
                        install.apply_install(plan)
                    self.assertIn(str(path), str(raised.exception))
                    self.assertEqual(b"legacy", legacy.read_bytes())
                    self.assertEqual([path] if after else [], list(self.modules.iterdir()))
                    if after:
                        self.assertEqual(after, path.read_bytes())
                        path.unlink()
        install.apply_install(self.plan(root))
        self.assertTrue((self.modules / install.MOD_FILE).is_file())
        self.assertFalse(legacy.exists())

    def test_shelf_commands_that_open_the_tool(self):
        self.assertTrue(install.opens_tool(install.SHELF_COMMAND))
        self.assertTrue(install.opens_tool("import MtoULiveLink; MtoULiveLink.main()"))
        self.assertFalse(install.opens_tool("import MtoULiveLink"))
        self.assertFalse(install.opens_tool(None))
        shelves = self.app / "shelves"
        shelves.mkdir()
        (shelves / "shelf_Custom.mel").write_text("shelfButton -command \"print(1)\";",
                                                  encoding="utf-8")
        self.assertFalse(install.saved_shelf_has_button(str(shelves)))
        (shelves / "shelf_MtoU.mel").write_text(
            'shelfButton -command "import MtoULiveLink\\nMtoULiveLink.run()" '
            '-sourceType "python";', encoding="utf-8")
        self.assertTrue(install.saved_shelf_has_button(str(shelves)))
        self.assertFalse(install.saved_shelf_has_button(str(self.base / "missing")))

    def test_activation_adds_the_module_scripts_when_nothing_is_loaded(self):
        plan = self.plan(self.component("act/MtoULiveLink"))
        install.apply_install(plan)
        path = ["other"]
        self.assertIsNone(install.activate(plan, modules={}, path=path))
        self.assertEqual(plan.scripts_dir, path[0])
        install.activate(plan, modules={}, path=path)
        self.assertEqual(2, len(path))

    def test_restart_unless_the_loaded_code_matches_the_installed_content(self):
        plan = self.plan(self.component("中文/MtoULiveLink"))
        install.apply_install(plan)
        installed = install.content_digest(plan.scripts_dir)
        entry = os.path.join(plan.scripts_dir, "MtoULiveLink.py")

        def package(digest, folder=plan.scripts_dir):
            return types.SimpleNamespace(
                __file__=os.path.join(folder, "mtou_livelink", "__init__.py"),
                LOADED_DIGEST=digest)

        # The same content reinstalled into the same copy needs no restart.
        same = {"MtoULiveLink": types.SimpleNamespace(__file__=entry),
                "mtou_livelink": package(installed)}
        self.assertIsNone(install.activate(plan, modules=same, path=[]))
        # A new version written into the same copy is not what the session runs.
        older = {"MtoULiveLink": types.SimpleNamespace(__file__=entry),
                 "mtou_livelink": package("0" * 64)}
        self.assertEqual(entry, install.activate(plan, modules=older, path=[]))
        # A release without a recorded digest (0.9.0) is never trusted.
        legacy = {"MtoULiveLink": types.SimpleNamespace(__file__=entry)}
        self.assertEqual(entry, install.activate(plan, modules=legacy, path=[]))
        elsewhere = {"mtou_livelink": package(installed, str(self.user_scripts))}
        self.assertEqual(elsewhere["mtou_livelink"].__file__,
                         install.activate(plan, modules=elsewhere, path=[]))

    def test_the_package_records_the_digest_of_the_code_it_loaded(self):
        import mtou_livelink
        self.assertEqual(install.content_digest(str(SCRIPTS)), mtou_livelink.LOADED_DIGEST)

    def test_content_digest_covers_the_entry_and_package_only(self):
        root = self.component("digest/MtoULiveLink")
        scripts = root / "scripts"
        digest = install.content_digest(str(scripts))
        (scripts / "unrelated.py").write_text("x = 1\n", encoding="utf-8")
        (scripts / "mtou_livelink" / "__pycache__").mkdir()
        (scripts / "mtou_livelink" / "__pycache__" / "config.cpython-37.pyc").write_bytes(b"x")
        self.assertEqual(digest, install.content_digest(str(scripts)))
        with open(scripts / "mtou_livelink" / "sequence.py", "a", encoding="utf-8") as handle:
            handle.write("\n")
        self.assertNotEqual(digest, install.content_digest(str(scripts)))

    def test_sampler_copy_requires_matching_build_metadata_and_binary(self):
        for fault in ("missing", "malformed", "version", "abi", "image", "checksum"):
            with self.subTest(fault=fault):
                root = self.component("bad-" + fault)
                package = root / "scripts" / install.PACKAGE_DIR
                native = package / install.SAMPLER_FILE
                receipt = package / install.SAMPLER_BUILD_FILE
                if fault == "missing":
                    native.unlink()
                elif fault == "malformed":
                    receipt.write_text("[]", encoding="utf-8")
                elif fault == "checksum":
                    native.write_bytes(b"corrupted")
                else:
                    build = json.loads(receipt.read_text(encoding="utf-8"))
                    if fault == "version":
                        build["component_version"] = "99.0.0"
                    elif fault == "abi":
                        build["target"] = "cp311-win_amd64"
                    else:
                        import hashlib
                        image = b"not a PE image"
                        native.write_bytes(image)
                        build["binary_sha256"] = hashlib.sha256(image).hexdigest()
                    receipt.write_text(json.dumps(build), encoding="utf-8")
                with self.assertRaisesRegex(install.InstallError, "Maya sampler"):
                    self.plan(root)
                self.assertFalse(self.modules.exists())

    def test_a_loaded_managed_sampler_keeps_its_files_until_maya_restarts(self):
        first = self.component("中文/first")
        second = self.component("中文/second")
        candidate = second / "scripts" / install.PACKAGE_DIR
        sampler_bundle(candidate, install, mtou_config.__version__, marker=b"rebuild")
        plan = self.plan(first)
        install.apply_install(plan)
        native = pathlib.Path(plan.scripts_dir) / install.PACKAGE_DIR / install.SAMPLER_FILE
        installed = native.read_bytes()
        mod = pathlib.Path(plan.mod_path)
        mod_bytes = mod.read_bytes()
        retire = self.plan(second)
        self.addCleanup(native.parent.joinpath("still_here.txt").unlink, missing_ok=True)
        keep = native.parent / "still_here.txt"
        keep.write_text("unrelated content", encoding="utf-8")
        legacy = self.user_scripts / install.ENTRY_FILE
        legacy.write_text("legacy conflict", encoding="utf-8")
        with mock.patch.object(install, "_native_is_loaded",
                               side_effect=lambda p: pathlib.Path(p) == native):
            with self.assertRaises(install.NativeInUseError):
                self.plan(second)
            with self.assertRaises(install.NativeInUseError):
                install.apply_install(retire)
            self.assertEqual("unrelated content", keep.read_text(encoding="utf-8"))
            self.assertTrue(legacy.is_file())
            self.assertEqual(installed, native.read_bytes())
            self.assertEqual(mod_bytes, mod.read_bytes())
            unchanged = self.plan(first)
            install.apply_install(unchanged)
            self.assertTrue(keep.is_file())
        install.apply_install(self.plan(second))
        self.assertEqual((candidate / install.SAMPLER_FILE).read_bytes(), native.read_bytes())
        self.assertFalse(keep.exists())
        self.assertFalse(legacy.exists())

    def test_package_missing_an_imported_module_is_refused_before_any_write(self):
        (self.user_scripts / "MtoULiveLink.py").write_text("old", encoding="utf-8")
        for relative in ("mtou_livelink/sequence.py", "mtou_livelink/ui/style.py",
                         "mtou_livelink/ui/__init__.py"):
            root = self.component("partial-" + relative.replace("/", "-") + "/MtoULiveLink")
            (root / "scripts" / relative).unlink()
            with self.assertRaisesRegex(install.InstallError, "scripts/" + relative):
                self.plan(root)
        root = self.component("syntax/MtoULiveLink")
        (root / "scripts" / "mtou_livelink" / "camera.py").write_text("def broken(:\n",
                                                                      encoding="utf-8")
        with self.assertRaisesRegex(install.InstallError, "scripts/mtou_livelink/camera.py"):
            self.plan(root)
        self.assertEqual("old", (self.user_scripts / "MtoULiveLink.py").read_text())
        self.assertFalse(self.modules.exists())

    def test_complete_package_has_no_missing_runtime_file(self):
        self.assertEqual([], install.missing_runtime_files(str(SCRIPTS)))

    def test_source_inside_a_conflict_is_refused_before_confirmation(self):
        legacy = self.user_scripts / "mtou_livelink"
        legacy.mkdir()
        (legacy / "__init__.py").write_text("", encoding="utf-8")
        for relative in ("scripts/mtou_livelink/release", "scripts/mtou_livelink/发布/MtoU"):
            root = self.component("maya-app/" + relative)
            before = sorted(str(path) for path in self.app.rglob("*"))
            with self.assertRaisesRegex(install.InstallError, "Extract the Maya component"):
                self.plan(root)
            self.assertEqual(before, sorted(str(path) for path in self.app.rglob("*")))
        self.assertFalse(self.modules.exists())

    def test_moving_a_managed_copy_to_an_ascii_path_is_no_conflict(self):
        copied = self.plan(self.component("中文/MtoULiveLink"))
        install.apply_install(copied)
        root = self.component("plain/MtoULiveLink")
        plan = install.plan_install(str(root), str(self.modules),
                                    [str(self.user_scripts), copied.scripts_dir],
                                    [str(self.modules)])
        self.assertEqual([], plan.conflicts)
        self.assertTrue(plan.remove_copy)

    def test_installer_requires_consent_and_never_deletes_shared_files(self):
        legacy = self.user_scripts / "MtoULiveLink.py"
        legacy.write_text("old", encoding="utf-8")
        root = self.component("batch/MtoULiveLink")
        dialogs = []
        cmds = types.SimpleNamespace(
            about=lambda batch: True,
            confirmDialog=lambda **kwargs: dialogs.append(kwargs) or "OK",
            internalVar=lambda **kwargs: {
                "userAppDir": str(self.app) + "/",
                "userScriptDir": str(self.app / "2024" / "scripts") + "/"}[next(iter(kwargs))])
        maya = types.ModuleType("maya")
        maya.cmds = cmds
        maya.mel = types.SimpleNamespace(eval=lambda text: None)
        fake = {"maya": maya, "maya.cmds": cmds, "maya.mel": maya.mel}
        with mock.patch.dict(sys.modules, fake), \
                mock.patch.dict(os.environ, {"MAYA_MODULE_PATH": ""}), \
                mock.patch.object(install, "_supports_current_host", return_value=True), \
                mock.patch("builtins.print"):
            refused = install.install_from_maya(str(root))
            self.assertFalse(refused["installed"])
            self.assertEqual([str(legacy)], refused["conflicts"])
            self.assertEqual("old", legacy.read_text())
            self.assertFalse(self.modules.exists())

            self.modules.mkdir()
            old = self.modules / "Old.mod"
            shared = b"+ MtoULiveLink 1.0 old\n+ OtherTool 1.0 keep\n"
            old.write_bytes(shared)
            blocked = install.install_from_maya(str(root), delete_conflicts=True)
            self.assertFalse(blocked["installed"])
            self.assertIn("OtherTool", blocked["error"])
            self.assertEqual(shared, old.read_bytes())
            self.assertEqual([], dialogs)

            own = b"+ MtoULiveLink 1.0 old\n"
            old.write_bytes(own)
            cmds.about = lambda batch: False
            cmds.confirmDialog = lambda **kwargs: dialogs.append(kwargs) or "取消"
            cancelled = install.install_from_maya(str(root))
            self.assertTrue(cancelled["cancelled"])
            self.assertIn(str(old), dialogs[0]["message"])
            self.assertEqual(own, old.read_bytes())
            self.assertEqual("old", legacy.read_text())
            self.assertEqual([old], list(self.modules.iterdir()))

            cmds.about = lambda batch: True
            dialogs.clear()
            accepted = install.install_from_maya(str(root), delete_conflicts=True)
        self.assertTrue(accepted["installed"])
        self.assertEqual([str(legacy), str(old)], accepted["removed"])
        self.assertFalse(old.exists())
        self.assertFalse(legacy.exists())
        self.assertEqual([], dialogs)

    def test_install_mel_loads_the_packaged_installer(self):
        text = (COMPONENT / "install.mel").read_text(encoding="utf-8")
        self.assertIn("whatIs mtouInstallLocator", text)
        self.assertIn("global proc mtouInstallLocator", text)
        self.assertIn("'scripts', 'mtou_livelink', 'install.py'", text)
        self.assertIn("install_from_maya(root)", text)


class InstallCheckEvaluationTests(unittest.TestCase):
    """The GUI install check fails a step that misses its expectations."""

    VERSION = mtou_config.__version__
    OLD = "0.9.0"

    @classmethod
    def setUpClass(cls):
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            "mtou_gui_install_check", pathlib.Path(__file__).with_name(
                "maya_gui_install_check.py"))
        cls.check = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.check)

    def results(self):
        """One result per step that meets every documented expectation."""
        new = {"version": self.VERSION, "repository_on_path": [],
               "entry_file": os.path.join("app", "modules", "MtoULiveLink", "scripts", "e.py")}
        old = {"version": self.OLD, "repository_on_path": []}
        panel = {"MtoULiveLinkWindow": True}
        installed = {"installed": True, "version": self.VERSION, "restart_required": None}
        mod = "+ MtoULiveLink 1 MtoULiveLink\n"
        return {
            "install_old": {"loaded": old, "windows": panel},
            "drag_install": {
                "dialogs": [{"message": "conflict"}, {"message": "installed"}],
                "install": dict(installed, restart_required="e.py", shelf="kept"),
                "loaded_before": old, "loaded": old, "legacy_entry_left": False,
                "tool_buttons_after": [self.check.SHELF]},
            "upgrade": {
                "loaded": new,
                "module": {"MtoULiveLink": os.path.join("app", "modules", "MtoULiveLink")},
                "initial_window_from_shelf": True, "run_again_same_panel": True,
                "main_same_panel": True, "reopened_new_panel": True,
                "secondary_on_connection_page": True,
                "detail_windows_open": {self.check.MAIN: True, self.check.DIAGNOSTICS: True},
                "after_close": {self.check.MAIN: False, self.check.DIAGNOSTICS: False},
                "window_count": {self.check.MAIN: 1, self.check.DIAGNOSTICS: 0}},
            "reinstall": {
                "dialogs": [{"message": "installed"}],
                "install": dict(installed, removed=[]), "tool_buttons_after": ["s"],
                "modules_listing": ["MtoULiveLink", "MtoULiveLink.mod"], "loaded": new},
            "same_session": {
                "dialogs": [{"message": "installed"}, {"message": "restart"}],
                "same_package": {"installed": True, "restart_required": None},
                "changed_package": {"installed": True, "restart_required": "e.py"},
                "loaded": new, "imported_version_after": self.VERSION, "mod_text": mod},
            "broken_package": {
                "install": None, "copy_sequence_kept": True, "mod_text": mod,
                "tool_buttons_after": ["s"],
                "dialogs": [{"message": "scripts/mtou_livelink/install.py"}]},
            "partial_package": {
                "install": {"installed": False}, "copy_sequence_kept": True, "mod_text": mod,
                "dialogs": [{"message": "scripts/mtou_livelink/sequence.py"}]},
            "missing_module": {"opened": False, "error_type": "ImportError",
                               "error": "MtoU_LiveLink 安装不完整：找不到 "
                                        "mtou_livelink.sequence。"},
            "missing_package": {"opened": False, "error_type": "ImportError",
                                "error": "MtoU_LiveLink 安装不完整：找不到 mtou_livelink。"},
            "rollback": {"loaded": old, "windows": panel},
            "clean_install": {
                "dialogs": [{"message": "installed"}],
                "install": dict(installed, shelf="added"), "tool_buttons_after": ["s"],
                "current_shelf": "s", "loaded": new, "windows": panel},
            "shared_registration": {
                "install": {"installed": False}, "shared_unchanged": True,
                "dialogs": [{"message": "MtoULiveLink.mod OtherTool 重新拖入 install.mel"}]},
            "clean_restart": {
                "loaded": dict(new, entry_file=os.path.join("release ascii", "e.py"))},
        }

    def evaluate(self, step, results):
        steps = self.check.STEPS
        index = steps.index(step)
        previous = results[steps[index - 1]] if index else None
        return self.check.evaluate(step, results[step], self.VERSION, self.OLD, previous)

    def test_every_step_passes_on_its_expected_result(self):
        results = self.results()
        self.assertEqual(set(self.check.STEPS), set(results))
        for step in self.check.STEPS:
            self.assertEqual([], self.evaluate(step, results), step)

    def test_every_step_fails_on_a_counterexample(self):
        ignored_error = {"error_type": "IndexError", "error": "list index out of range"}
        cases = {
            "install_old": {"windows": {}},
            "drag_install": {"install": {"installed": True, "version": self.VERSION,
                                         "restart_required": "e.py", "shelf": "added"}},
            "upgrade": {"module": {"MtoULiveLink": "elsewhere"}},
            "reinstall": {"modules_listing": []},
            "same_session": {"imported_version_after": "changed"},
            "broken_package": {"mod_text": "rewritten"},
            "partial_package": {"dialogs": [{"message": "some other dialog"}]},
            "missing_module": ignored_error,
            "missing_package": ignored_error,
            "rollback": {"loaded": {"version": self.VERSION}},
            "clean_install": {"current_shelf": "another"},
            "shared_registration": {"shared_unchanged": False},
            "clean_restart": {"loaded": {"version": self.VERSION, "entry_file": "other"}},
        }
        self.assertEqual(set(self.check.STEPS), set(cases))
        for step, changes in cases.items():
            results = self.results()
            results[step].update(changes)
            self.assertTrue(self.evaluate(step, results), step)

    def test_a_missing_part_must_be_reported_as_an_import_error_naming_it(self):
        results = self.results()
        results["missing_module"]["error_type"] = "RuntimeError"
        self.assertEqual(["the report is a RuntimeError, not an ImportError"],
                         self.evaluate("missing_module", results))
        results = self.results()
        results["missing_module"]["error"] = "mtou_livelink is missing."
        self.assertEqual(["the report does not name mtou_livelink.sequence"],
                         self.evaluate("missing_module", results))
        results["missing_package"]["error"] = "找不到 mtou_livelink.sequence。"
        self.assertEqual(["the report does not name mtou_livelink"],
                         self.evaluate("missing_package", results))

    def test_a_step_error_or_missing_result_fails(self):
        results = self.results()
        results["rollback"]["errors"] = ["Traceback (most recent call last):\nKeyError: 'x'\n"]
        self.assertIn("step error: KeyError: 'x'", self.evaluate("rollback", results))
        self.assertTrue(self.check.evaluate(
            "clean_restart", {"errors": ["no result"]}, self.VERSION, self.OLD))

    def test_only_this_checkouts_scripts_directory_counts_as_on_the_path(self):
        scripts = os.path.join("repo", "maya", "MtoULiveLink", "scripts")
        module = os.path.join("Alexis_Script_Plugin_Package", "composite", ".tmp", "scripts")
        self.assertEqual(
            [scripts],
            self.check._repository_entries([module, scripts, "repo"], scripts))

    def main_with_steps(self, results):
        """Run the host driver with Maya replaced by the given step results."""
        def run_maya(maya, app_dir, evidence, step, *args, **kwargs):
            if step == "install_old":
                package = pathlib.Path(app_dir, "modules", "MtoULiveLink", "scripts",
                                       "mtou_livelink")
                package.mkdir(parents=True)
                (package / "sequence.py").write_text("", encoding="utf-8")
                pathlib.Path(app_dir, "modules", "MtoULiveLink.mod").write_text(
                    "", encoding="utf-8")
            (pathlib.Path(evidence) / (step + ".json")).write_text(
                json.dumps(results[step]), encoding="utf-8")
            return 1

        import importlib.util

        build_tool = COMPONENT.parents[1] / "tools" / "build_maya_sampler.py"
        spec = importlib.util.spec_from_file_location("_test_build_maya_sampler", build_tool)
        build = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(build)
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            stage = root / "stage"
            sampler_bundle(stage, install, self.VERSION, sources=build.build_inputs_sha256())
            old_entry = root / "old.py"
            old_entry.write_text('__version__ = "{0}"\n'.format(self.OLD), encoding="utf-8")
            evidence = root / "evidence"
            prefs = root / "prefs-template" / "2024" / "prefs"
            prefs.mkdir(parents=True)
            (prefs / "userPrefs.mel").write_text("", encoding="utf-8")
            with mock.patch.object(self.check, "_run_maya", run_maya), \
                    mock.patch("builtins.print"):
                code = self.check.main(["--maya", "maya", "--old-entry", str(old_entry),
                                        "--evidence", str(evidence),
                                        "--maya-native-stage", str(stage),
                                        "--app-dir-template", str(root / "prefs-template")])
            summary = json.loads((evidence / "summary.json").read_text(encoding="utf-8"))
        return code, summary

    def test_main_exits_zero_only_when_every_step_passes(self):
        code, summary = self.main_with_steps(self.results())
        self.assertEqual(0, code)
        self.assertTrue(summary["passed"])
        self.assertEqual({}, summary["failures"])

        results = self.results()
        results["rollback"]["windows"] = {}
        code, summary = self.main_with_steps(results)
        self.assertEqual(1, code)
        self.assertFalse(summary["passed"])
        self.assertEqual(["rollback"], list(summary["failures"]))

    def test_main_refuses_an_old_entry_without_a_version_before_starting_maya(self):
        with tempfile.TemporaryDirectory() as directory:
            old_entry = pathlib.Path(directory) / "old.py"
            old_entry.write_text("print('no version')\n", encoding="utf-8")
            with mock.patch.object(self.check, "_run_maya") as run_maya, \
                    mock.patch("sys.stderr"), self.assertRaises(SystemExit) as raised:
                self.check.main(["--maya", "maya", "--old-entry", str(old_entry),
                                 "--evidence", str(pathlib.Path(directory) / "evidence"),
                                 "--app-dir-template", directory])
        self.assertEqual(2, raised.exception.code)
        run_maya.assert_not_called()


if __name__ == "__main__":
    unittest.main()

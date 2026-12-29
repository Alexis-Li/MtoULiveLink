# ruff: noqa: E402
"""Opt-in drag-and-drop install check in real Maya GUI sessions.

Run with a host Python (not mayapy):

    python maya_gui_install_check.py --maya <Maya2024>/bin/maya.exe
        --old-entry <0.9.0 MtoULiveLink.py> --maya-native-stage <built sampler>
        --app-dir-template <Maya 2024 prefs>
        --evidence <scratch dir>

The check builds the Maya component archive with `tools/package.py`
and extracts it twice: under a path with a space and Chinese characters (which
the installer copies into the Maya modules folder) and under an ASCII path
with a space (which the `.mod` names directly). Each step starts its own Maya
GUI process with a disposable ``MAYA_APP_DIR`` under the evidence directory,
so the user's preferences, shelves and running Maya sessions are never
touched. ``install.mel`` is sourced as a viewport drop sources it, and its
dialogs are answered with their first button and recorded.

1. ``install_old``: the previous single-file release is installed; a saved
   shelf button runs ``import MtoULiveLink; MtoULiveLink.run()``.
2. ``drag_install``: the saved button opens the old release, then the
   Chinese-path package's ``install.mel`` is dropped. The old file is deleted
   without a backup, the copy and ``.mod`` are written, the existing button is
   kept and a restart is requested because the old release is loaded.
3. ``upgrade``: after the restart the saved button opens the new release from
   the module; ``run()`` and ``main()`` reuse one panel. Close the Qt panel
   with diagnostics open, then click that same shelf button to reopen. The
   Connection page offers the secondary object and just one panel opens.
4. ``reinstall``: dropping the same ``install.mel`` again changes nothing
   that matters: no conflict, no restart, one ``.mod``, one button.
5. ``same_session``: with the tool open, dropping the same package needs no
   restart; dropping a changed package of the same version into the same
   module copy requests a restart and the session keeps the old code.
6. ``broken_package`` and ``partial_package``: dropping ``install.mel`` from a
   package without its ``mtou_livelink`` folder, or without one module the
   entry imports, reports it and leaves the installed copy and ``.mod`` as
   they were.
7. ``missing_module`` and ``missing_package``: one module, then the whole
   package, is removed from the installed copy; the shelf button must report
   what is missing.
8. ``rollback``: the README rollback (remove ``MtoULiveLink.mod`` and the
   copy, restore the previous single file) opens the previous release again.
9. ``clean_install`` and ``clean_restart`` (fresh preferences, with no MtoU installed):
   the ASCII-path package's ``install.mel`` adds a button to the current shelf
   and opens the new release without a restart; after a restart the module
   loads from the extracted folder.
10. ``shared_registration``: a second tool shares the default module file.
    Reinstall must stop and preserve the file and shelf.

Inside Maya the same file runs one step, chosen by ``MTOU_INSTALL_STEP``, and
writes ``<step>.json`` and window images into the evidence directory. The host
compares every step with the expectations above, records them under
``failures`` in ``summary.json``, prints each as ``FAIL <step>: ...`` and exits
0 only when no step failed.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import time
import zipfile
from pathlib import Path

SHELF = "MtoU"
SHELF_COMMAND = "import MtoULiveLink\nMtoULiveLink.run()"
MAIN = "MtoULiveLinkWindow"
DIAGNOSTICS = "MtoULiveLinkDiagnosticWindow"
WINDOWS = (MAIN, DIAGNOSTICS)
STEPS = ("install_old", "drag_install", "upgrade", "reinstall", "same_session",
         "broken_package", "partial_package", "missing_module", "missing_package", "rollback",
         "clean_install", "clean_restart", "shared_registration")
CLEAN_STEPS = ("clean_install", "clean_restart", "shared_registration")
# Steps that start by pressing a button saved by an earlier step.
SAVED_BUTTON_STEPS = ("drag_install", "upgrade", "same_session", "missing_module",
                      "missing_package", "rollback", "clean_restart")


def _repository_entries(paths, scripts):
    """The search-path entries that are this checkout's own scripts directory."""
    def normal(path):
        return os.path.normcase(os.path.abspath(path))
    return [entry for entry in paths if normal(entry) == normal(scripts)]


# ------------------------------------------------------------------ in Maya
def _in_maya():
    import traceback

    import maya.cmds as cmds
    import maya.utils
    from PySide2 import QtCore, QtTest, QtWidgets
    from shiboken2 import wrapInstance

    from maya import OpenMayaUI as omui

    sys.path.insert(0, str(Path(__file__).resolve().parent))

    step = os.environ["MTOU_INSTALL_STEP"]
    evidence = Path(os.environ["MTOU_INSTALL_EVIDENCE"])
    release = os.environ.get("MTOU_INSTALL_RELEASE", "")
    result = {"step": step, "maya_version": cmds.about(version=True), "pid": os.getpid(),
              "errors": [], "dialogs": []}

    def live_windows(name):
        # Install/rollback also loads the historical single-file tool.
        return [widget for widget in QtWidgets.QApplication.topLevelWidgets()
                if widget.objectName() == name and widget.isVisible()]

    def grab(name):
        from maya_gui_controls import save_image

        shots = {}
        for window in WINDOWS:
            for widget in live_windows(window):
                path = evidence / "{0}-{1}-{2}.png".format(step, name, window)
                shots[window] = save_image(widget, path)["size"]
        result.setdefault("shots", {})[name] = shots

    def windows():
        return {window: bool(live_windows(window)) for window in WINDOWS}

    def shelf_top():
        return maya.mel.eval("$tmp = $gShelfTopLevel")

    def tool_buttons():
        """Every loaded shelf button whose command opens the tool."""
        buttons = []
        for shelf in cmds.tabLayout(shelf_top(), query=True, childArray=True) or []:
            for child in cmds.shelfLayout(shelf, query=True, childArray=True) or []:
                if not cmds.shelfButton(child, exists=True):
                    continue
                command = cmds.shelfButton(child, query=True, command=True) or ""
                if "MtoULiveLink.run()" in command or "MtoULiveLink.main()" in command:
                    buttons.append((shelf, child))
        return buttons

    def show_saved_shelves():
        """Maya fills a shelf tab only when it is shown, as a click does."""
        shelf_dir = Path(cmds.internalVar(userShelfDir=True))
        for path in shelf_dir.glob("shelf_*.mel"):
            if "MtoULiveLink.run()" in path.read_text(encoding="utf-8", errors="replace"):
                name = path.stem[len("shelf_"):]
                if cmds.shelfLayout(name, exists=True):
                    maya.mel.eval('shelfTabLayout -edit -selectTab "{0}" $gShelfTopLevel'
                                  .format(name))

    def press(button):
        """Run the button's own saved command, as a click does."""
        command = cmds.shelfButton(button, query=True, command=True)
        language = cmds.shelfButton(button, query=True, sourceType=True)
        namespace = {}
        if language == "python":
            exec(command, namespace)  # noqa: S102 - the shelf command under test
        else:
            maya.mel.eval(command)

    def press_saved(native=False):
        buttons = tool_buttons()
        result["tool_buttons"] = [shelf for shelf, _ in buttons]
        shelf, button = buttons[0]
        if not native:
            press(button)
            return
        maya.mel.eval('shelfTabLayout -edit -selectTab "{0}" $gShelfTopLevel'.format(shelf))
        pointer = omui.MQtUtil.findControl(button)
        if not pointer:
            raise RuntimeError("could not find the saved MtoU shelf button")
        widget = wrapInstance(int(pointer), QtWidgets.QWidget)
        if not widget.isVisible():
            raise RuntimeError("the saved MtoU shelf button is hidden")
        QtTest.QTest.mouseClick(widget, QtCore.Qt.LeftButton)
        QtWidgets.QApplication.processEvents()

    def loaded():
        module = sys.modules.get("MtoULiveLink")
        package = sys.modules.get("mtou_livelink")
        return {
            "entry_file": getattr(module, "__file__", None),
            "package_file": getattr(package, "__file__", None),
            "version": getattr(module, "__version__", None)
            or getattr(sys.modules.get("mtou_livelink.config"), "__version__", None),
            "protocol": getattr(module, "PROTOCOL_VERSION", None),
            "repository_on_path": _repository_entries(
                sys.path, os.environ["MTOU_INSTALL_REPO_SCRIPTS"]),
        }

    def drop_install_mel(source=None):
        """Source install.mel as a viewport drop does; answer dialogs with their first button."""
        original = cmds.confirmDialog

        def answer(*args, **kwargs):
            buttons = kwargs.get("button") or ["OK"]
            result["dialogs"].append({"message": kwargs.get("message"), "buttons": buttons})
            if buttons != ["OK"] and not (
                    step == "drag_install" and buttons == ["删除并继续", "取消"]
                    and "MtoULiveLink.py" in kwargs["message"]):
                raise RuntimeError("unexpected install dialog: " + str(kwargs))
            return buttons[0]

        cmds.confirmDialog = answer
        try:
            maya.mel.eval('source "{0}"'.format(
                (Path(source or release) / "install.mel").as_posix()))
        finally:
            cmds.confirmDialog = original
        import __main__
        install_result = getattr(__main__, "MTOU_INSTALL_RESULT", None)
        result["install"] = install_result
        result["modules_listing"] = sorted(
            path.name for path in (Path(cmds.internalVar(userAppDir=True)) / "modules").glob("*"))
        mod = Path(cmds.internalVar(userAppDir=True)) / "modules" / "MtoULiveLink.mod"
        result["mod_text"] = mod.read_text(encoding="ascii") if mod.exists() else None
        return install_result

    def module_info():
        return {name: cmds.moduleInfo(moduleName=name, path=True)
                for name in cmds.moduleInfo(listModules=True) or [] if name == "MtoULiveLink"}

    def check_upgrade(first):
        import maya_gui_controls as gui

        panel, = live_windows(MAIN)
        result["initial_window_from_shelf"] = True
        result["run_again_same_panel"] = panel is first.run()
        result["main_same_panel"] = first.main() is panel
        diagnostic = panel.show_diagnostics()
        assert panel.show_diagnostics() is diagnostic
        result["detail_windows_open"] = windows()
        grab("detail-windows")
        panel.close()
        QtCore.QCoreApplication.sendPostedEvents(None, QtCore.QEvent.DeferredDelete)
        result["after_close"] = windows()
        press_saved(native=True)
        reopened, = live_windows(MAIN)
        result["reopened_new_panel"] = reopened is not panel
        gui.page(reopened, gui.CONNECTION)
        result["secondary_on_connection_page"] = gui.control(
            reopened, "setSecondaryButton").isVisible()
        result["reopened"] = windows()
        result["window_count"] = {window: len(live_windows(window)) for window in WINDOWS}
        grab("reopened")

    def run_step():
        result["module"] = module_info()
        if step == "install_old":
            if cmds.shelfLayout(SHELF, exists=True):
                cmds.deleteUI(SHELF, layout=True)
            cmds.shelfLayout(SHELF, parent=shelf_top())
            cmds.shelfButton(parent=SHELF, label="MtoU", annotation="MtoU_LiveLink",
                             image="pythonFamily.png", sourceType="python",
                             command=SHELF_COMMAND)
            maya.mel.eval("saveAllShelves $gShelfTopLevel")
            cmds.savePrefs(general=True)
            press_saved()
            result["loaded"] = loaded()
            result["windows"] = windows()
            grab("open")
        elif step == "drag_install":
            press_saved()
            result["loaded_before"] = loaded()
            drop_install_mel()
            result["loaded"] = loaded()
            result["tool_buttons_after"] = [shelf for shelf, _ in tool_buttons()]
            app_dir = Path(cmds.internalVar(userAppDir=True))
            result["legacy_entry_left"] = (app_dir / "scripts" / "MtoULiveLink.py").exists()
            result["app_dir_listing"] = sorted(path.name for path in app_dir.iterdir())
        elif step in ("upgrade", "rollback", "clean_restart"):
            press_saved(native=step == "upgrade")
            result["loaded"] = loaded()
            result["windows"] = windows()
            grab("open")
            if step == "upgrade":
                check_upgrade(sys.modules["MtoULiveLink"])
        elif step == "same_session":
            press_saved()
            result["loaded_before"] = loaded()
            result["same_package"] = drop_install_mel()
            result["changed_package"] = drop_install_mel(os.environ["MTOU_INSTALL_RELEASE2"])
            result["loaded"] = loaded()
            result["imported_version_after"] = __import__("importlib").import_module(
                "mtou_livelink.config").__version__
        elif step == "shared_registration":
            modules = Path(cmds.internalVar(userAppDir=True)) / "modules"
            mod = modules / "MtoULiveLink.mod"
            shared = mod.read_bytes() + b"\n+ OtherTool 1.0 ./OtherTool\n"
            mod.write_bytes(shared)
            before = tool_buttons()
            drop_install_mel()
            result["shared_unchanged"] = mod.read_bytes() == shared and tool_buttons() == before
        elif step == "partial_package":
            drop_install_mel()
            copy = Path(cmds.internalVar(userAppDir=True)) / "modules" / "MtoULiveLink"
            result["copy_sequence_kept"] = (copy / "scripts" / "mtou_livelink"
                                           / "sequence.py").exists()
        elif step in ("reinstall", "broken_package", "clean_install"):
            drop_install_mel()
            show_saved_shelves()
            result["tool_buttons_after"] = [shelf for shelf, _ in tool_buttons()]
            result["current_shelf"] = cmds.tabLayout(shelf_top(), query=True, selectTab=True)
            if step == "broken_package":
                copy = Path(cmds.internalVar(userAppDir=True)) / "modules" / "MtoULiveLink"
                result["copy_sequence_kept"] = (copy / "scripts" / "mtou_livelink"
                                               / "sequence.py").exists()
            else:
                press_saved()
                result["loaded"] = loaded()
                result["windows"] = windows()
                grab("open")
        else:
            try:
                press_saved()
                result["opened"] = True
            except Exception as error:  # the missing-part report under test
                result["opened"] = False
                result["error_type"] = type(error).__name__
                result["error"] = str(error)
            result["windows"] = windows()

    def finish():
        try:
            run_step()
        except Exception:
            result["errors"].append(traceback.format_exc()[-1500:])
        (evidence / (step + ".json")).write_text(
            json.dumps(result, ensure_ascii=False, indent=1, default=str), encoding="utf-8")
        cmds.file(new=True, force=True)
        cmds.quit(force=True)

    import maya.mel  # noqa: F401 - used by the step through maya.mel.eval

    waited = [0]

    def when_ready():
        # Maya builds its shelves after the startup command; a saved button
        # only exists once they are loaded and its tab has been shown.
        if step in SAVED_BUTTON_STEPS and not tool_buttons() and waited[0] < 120:
            waited[0] += 1
            show_saved_shelves()
            QtCore.QTimer.singleShot(500, when_ready)
            return
        if step not in SAVED_BUTTON_STEPS and waited[0] < 6:
            waited[0] += 1  # let Maya finish building its shelves
            QtCore.QTimer.singleShot(500, when_ready)
            return
        result["shelf_wait_seconds"] = waited[0] * 0.5
        finish()

    maya.utils.executeDeferred(when_ready)


# ------------------------------------------------------------- host driver
def _build_package(evidence, native_stage):
    """Build the component archive with the repository packager; return its path."""
    tools = Path(__file__).resolve().parents[3] / "tools"
    sys.path.insert(0, str(tools))
    import package
    result = package.package_maya(evidence / "package", apply=True, native_stage=native_stage,
                                  preview=True)
    return evidence / "package" / Path(result["archive"]).name


def _extract(archive, folder):
    folder.mkdir(parents=True)
    with zipfile.ZipFile(archive) as source:
        source.extractall(folder)
    return folder


def _run_maya(maya, app_dir, evidence, step, release, timeout, release2=None):
    env = dict(os.environ)
    env.update({"MAYA_APP_DIR": str(app_dir), "MTOU_INSTALL_STEP": step,
                "MTOU_INSTALL_EVIDENCE": str(evidence), "MTOU_INSTALL_RELEASE": str(release),
                "MTOU_INSTALL_RELEASE2": str(release2 or ""),
                "MTOU_INSTALL_REPO_SCRIPTS": str(Path(__file__).resolve().parents[1] / "scripts")})
    env.pop("PYTHONPATH", None)
    command = ('python("import runpy; runpy.run_path(r\'{0}\', '
               'run_name=\'mtou_install_step\')")').format(Path(__file__).resolve().as_posix())
    # Maya starts in the evidence directory so neither this repository nor
    # the caller's directory is on its sys.path.
    process = subprocess.Popen([maya, "-command", command], env=env, cwd=str(evidence))
    try:
        process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()  # only the process this check started
        raise
    return process.pid


def _inside(path, folder):
    """Whether ``path`` lies under ``folder``, compared as normalised paths."""
    path, folder = (os.path.normcase(os.path.abspath(str(item))) for item in (path, folder))
    return path.startswith(folder + os.sep)


def _declared_version(path):
    """The ``__version__`` a Maya entry or config file declares, or None."""
    text = Path(path).read_text(encoding="utf-8", errors="replace")
    if '__version__ = "' not in text:
        return None
    return text.split('__version__ = "', 1)[1].split('"', 1)[0]


def evaluate(step, result, version, old_version, previous=None):
    """Return the expectations of the module docstring that ``result`` misses.

    ``previous`` is the result of the step before it, which an incomplete
    package must leave unchanged.
    """
    failures = ["step error: " + error.strip().splitlines()[-1]
                for error in result.get("errors") or []]
    install = result.get("install") or {}
    loaded = result.get("loaded") or {}
    windows = result.get("windows") or {}

    def expect(condition, label):
        if not condition:
            failures.append(label)

    def expect_installed(restart):
        expect(install.get("installed") is True, "install.mel did not install")
        expect(install.get("version") == version,
               "installed version {0!r}, expected {1!r}".format(install.get("version"), version))
        expect(bool(install.get("restart_required")) == restart,
               "restart {0}requested".format("not " if restart else ""))

    def expect_loaded(expected):
        expect(loaded.get("version") == expected,
               "loaded version {0!r}, expected {1!r}".format(loaded.get("version"), expected))
        expect(not loaded.get("repository_on_path"), "a repository checkout is on sys.path")

    dialogs = result.get("dialogs") or []
    expected_counts = {"drag_install": 2, "same_session": 2, "broken_package": 1,
                       "partial_package": 1, "reinstall": 1, "clean_install": 1,
                       "shared_registration": 1}
    expect(len(dialogs) == expected_counts.get(step, 0), "unexpected installer dialog count")
    if step == "shared_registration":
        expect(install.get("installed") is False, "shared registration was not blocked")
        expect(result.get("shared_unchanged"), "shared file or shelf changed")
        message = dialogs[0]["message"] if dialogs else ""
        expect(all(term in message for term in ("OtherTool", "MtoULiveLink.mod", "重新拖入")),
               "missing shared registration details or recovery")
    elif step in ("install_old", "rollback"):
        expect_loaded(old_version)
        expect(windows.get("MtoULiveLinkWindow"), "the panel did not open")
    elif step == "drag_install":
        expect_installed(restart=True)
        expect((result.get("loaded_before") or {}).get("version") == old_version,
               "the saved button did not open the old release")
        expect(loaded.get("version") == old_version, "the session switched code without restart")
        expect(result.get("legacy_entry_left") is False, "the old single file was not deleted")
        expect(result.get("tool_buttons_after") == [SHELF], "the shelf button was not kept once")
        expect(install.get("shelf") == "kept", "the installer did not keep the existing button")
    elif step == "upgrade":
        expect_loaded(version)
        module = (result.get("module") or {}).get("MtoULiveLink")
        expect(module and _inside(loaded.get("entry_file"), module),
               "the release did not load from the module")
        for key in ("initial_window_from_shelf", "run_again_same_panel", "main_same_panel",
                    "reopened_new_panel", "secondary_on_connection_page"):
            expect(result.get(key) is True, key + " is not true")
        expect(result.get("detail_windows_open") == {MAIN: True, DIAGNOSTICS: True},
               "the complete diagnostics did not open with the panel")
        expect(result.get("after_close") == {MAIN: False, DIAGNOSTICS: False},
               "a window survived closing")
        expect(result.get("window_count") == {MAIN: 1, DIAGNOSTICS: 0},
               "reopening from the existing shelf button did not show exactly one main panel")
    elif step == "reinstall":
        expect_installed(restart=False)
        expect(not install.get("conflicts") and not install.get("removed"),
               "a reinstall reported conflicts")
        expect(len(result.get("tool_buttons_after") or []) == 1, "reinstall changed the buttons")
        expect((result.get("modules_listing") or []).count("MtoULiveLink.mod") == 1,
               "not exactly one MtoULiveLink.mod")
        expect_loaded(version)
    elif step == "same_session":
        same = result.get("same_package") or {}
        changed = result.get("changed_package") or {}
        expect(same.get("installed") is True and not same.get("restart_required"),
               "the same package asked for a restart")
        expect(changed.get("installed") is True and bool(changed.get("restart_required")),
               "a changed package did not ask for a restart")
        expect_loaded(version)
        expect(result.get("imported_version_after") == version,
               "the session imported the changed package without a restart")
    elif step in ("broken_package", "partial_package"):
        expect(install.get("installed") is not True, "an incomplete package was installed")
        missing = ("scripts/mtou_livelink/install.py" if step == "broken_package"
                   else "scripts/mtou_livelink/sequence.py")
        expect(any(missing in str(dialog.get("message")) for dialog in result.get("dialogs") or []),
               "the dialog does not name " + missing)
        expect(result.get("copy_sequence_kept") is True, "the installed copy was changed")
        mod_text = result.get("mod_text")
        expect(mod_text and mod_text == (previous or {}).get("mod_text"), "the .mod was changed")
        if step == "broken_package":
            expect(len(result.get("tool_buttons_after") or []) == 1,
                   "an incomplete package changed the buttons")
    elif step in ("missing_module", "missing_package"):
        expect(result.get("opened") is False, "the tool opened with missing parts")
        expect(result.get("error_type") == "ImportError",
               "the report is a {0}, not an ImportError".format(result.get("error_type")))
        missing = "mtou_livelink.sequence" if step == "missing_module" else "mtou_livelink"
        name = r"(?<![\w.])" + re.escape(missing) + r"(?!\w|\.\w)"
        expect(re.search(name, str(result.get("error")), re.ASCII),
               "the report does not name " + missing)
    elif step == "clean_install":
        expect_installed(restart=False)
        expect(install.get("shelf") == "added", "the installer did not add a button")
        expect(result.get("current_shelf") in (result.get("tool_buttons_after") or []),
               "the button is not on the current shelf")
        expect_loaded(version)
        expect(windows.get("MtoULiveLinkWindow"), "the panel did not open")
    elif step == "clean_restart":
        expect_loaded(version)
        expect("release ascii" in str(loaded.get("entry_file") or ""),
               "the module did not load from the extracted folder")
    return failures


def main(argv):
    import argparse

    from maya_gui_window_check import check_template

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--maya", required=True)
    parser.add_argument("--old-entry", required=True)
    parser.add_argument("--maya-native-stage", required=True, type=Path)
    parser.add_argument("--app-dir-template", required=True)
    parser.add_argument("--evidence", required=True)
    parser.add_argument("--timeout", type=float, default=300.0)
    args = parser.parse_args(argv)
    old_version = _declared_version(args.old_entry)
    if not old_version:
        parser.error("--old-entry declares no __version__: " + args.old_entry)

    template = Path(args.app_dir_template).resolve()
    template_prefs = check_template(template)
    evidence = Path(args.evidence).resolve()
    if evidence.exists():
        parser.error("--evidence must be a new folder: " + str(evidence))
    evidence.mkdir(parents=True)
    archive = _build_package(evidence, args.maya_native_stage.resolve())
    chinese = _extract(archive, evidence / "发布 目录" / "MtoULiveLink")
    ascii_release = _extract(archive, evidence / "release ascii" / "MtoULiveLink")
    broken = _extract(archive, evidence / "broken" / "MtoULiveLink")
    shutil.rmtree(broken / "scripts" / "mtou_livelink")
    partial = _extract(archive, evidence / "partial" / "MtoULiveLink")
    (partial / "scripts" / "mtou_livelink" / "sequence.py").unlink()
    changed = _extract(archive, evidence / "发布 目录2" / "MtoULiveLink")
    config = changed / "scripts" / "mtou_livelink" / "config.py"
    text = config.read_text(encoding="utf-8")
    version = _declared_version(config)
    config.write_text(text + "\n# Same-version install check.\n", encoding="utf-8")
    app_dir = evidence / "maya-app"
    clean_app_dir = evidence / "maya-app-clean"
    shutil.copytree(template, app_dir)
    shutil.copytree(template, clean_app_dir)
    scripts = app_dir / "scripts"
    scripts.mkdir(parents=True, exist_ok=True)
    copy = app_dir / "modules" / "MtoULiveLink"
    summary = {"archive": archive.name, "template_prefs": template_prefs,
               "steps": {}, "pids": {}}

    for step in STEPS:
        release = chinese
        if step == "install_old":
            shutil.copy2(args.old_entry, scripts / "MtoULiveLink.py")
        elif step == "broken_package":
            release = broken
        elif step == "partial_package":
            release = partial
        elif step == "missing_module":
            (copy / "scripts" / "mtou_livelink" / "sequence.py").unlink()
        elif step == "missing_package":
            shutil.rmtree(copy / "scripts" / "mtou_livelink")
        elif step == "rollback":
            (app_dir / "modules" / "MtoULiveLink.mod").unlink()
            shutil.rmtree(copy)
            shutil.copy2(args.old_entry, scripts / "MtoULiveLink.py")
        elif step in CLEAN_STEPS:
            release = ascii_release
        started = time.time()
        summary["pids"][step] = _run_maya(
            args.maya, clean_app_dir if step in CLEAN_STEPS else app_dir, evidence, step,
            release, args.timeout, release2=changed if step == "same_session" else None)
        path = evidence / (step + ".json")
        summary["steps"][step] = json.loads(path.read_text(encoding="utf-8")) if path.exists() \
            else {"errors": ["no result"]}
        summary["steps"][step]["seconds"] = round(time.time() - started, 1)
    summary["failures"] = {}
    previous = None
    for step in STEPS:
        result = summary["steps"][step]
        failures = evaluate(step, result, version, old_version, previous)
        if failures:
            summary["failures"][step] = failures
        previous = result
    summary["passed"] = not summary["failures"]
    (evidence / "summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=1),
                                           encoding="utf-8")
    print(json.dumps({step: {key: value for key, value in result.items()
                             if key not in ("shots",)}
                      for step, result in summary["steps"].items()}, indent=1))
    for step, failures in summary["failures"].items():
        for failure in failures:
            print(ascii("FAIL {0}: {1}".format(step, failure))[1:-1], file=sys.stderr)
    print("install check {0}".format("passed" if summary["passed"] else "failed"))
    return 0 if summary["passed"] else 1


if __name__ == "mtou_install_step":
    _in_maya()
elif __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

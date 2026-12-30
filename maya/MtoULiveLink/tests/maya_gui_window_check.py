# ruff: noqa: E402
"""Opt-in window lifecycle, panel visuals and scene settings in real Maya 2024.

Run with host Python and pass an initialized Maya 2024 preference template
and the verified sampler stage from build_maya_sampler.py.
Each lifecycle scenario opens the packaged panel in a fresh preference copy.
The optional visual scenario records four pages and the complete diagnostics.
The optional scene settings scenario reuses one isolated preference copy in
two successive Maya processes. The template is never changed.
"""

import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

LIFECYCLE_STEPS = ("exit_after_all_closed", "exit_diagnostics_open",
                   "diagnostics_close_cycles", "owner_paths", "shot_package")
SETTINGS_STEPS = ("scene_settings_write", "scene_settings_restore")
STEPS = (*LIFECYCLE_STEPS, "panel_visuals", "scene_settings", "outfit_refresh")
CLOSE_CYCLES = 20
OWNED_ROUNDS = 3
WAIT_SECONDS = 20.0
WM_CLOSE = 0x0010


# ------------------------------------------------------------------ in Maya
def _in_maya():
    import traceback

    import maya.cmds as cmds
    import maya.utils

    step = os.environ["MTOU_WINDOW_STEP"]
    evidence = Path(os.environ["MTOU_WINDOW_EVIDENCE"])
    sys.path.insert(0, str(Path(os.environ["MTOU_WINDOW_RELEASE"]) / "scripts"))
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import maya_gui_controls as gui
    from maya_gui_panel_scenarios import outfit_refresh, panel_visuals, scene_settings

    # Its own socket and port, reserved before the packaged component reads PORT.
    listener = None
    if step == "panel_visuals":
        import socket
        listener = socket.socket()
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        os.environ["MTOU_LIVELINK_PORT"] = str(listener.getsockname()[1])

    callbacks = gui.CallbackCensus.install()
    import MtoULiveLink
    from mtou_livelink.qt_compat import QtCore, QtWidgets, isValid, maya_main_window

    result = {"step": step, "pid": os.getpid(), "maya_version": cmds.about(version=True),
              "app_dir": Path(os.environ["MAYA_APP_DIR"]).name,
              "api": cmds.about(apiVersion=True), "cut": cmds.about(cutIdentifier=True),
              "entry_file": MtoULiveLink.__file__, "stage": "start", "stages": [],
              "snapshots": [], "errors": [], "quit_requested": False}
    path = evidence / (step + ".json")
    owned_jobs = set()
    panel = None
    controller = None

    def write():
        path.write_text(json.dumps(result, ensure_ascii=False, indent=1, default=str),
                        encoding="utf-8")

    def stage(name):
        result["stage"] = name
        result["stages"].append(name)
        write()

    def snapshot(label):
        callback_ids = list(callbacks.live)
        entry = {
            "label": label,
            "windows": {name: len(gui.windows(name, visible_only=False))
                        for name in (gui.MAIN, gui.DIAGNOSTICS)},
            "script_jobs": sum(cmds.scriptJob(exists=job) for job in owned_jobs),
            "callback_ids": callback_ids,
            "scene_callbacks": list(controller._scene_replace_callbacks) if controller else [],
            "exit_callback": controller._maya_exit_callback if controller else None,
            "nodes": sorted(cmds.ls("MtoU_*", long=True) or []),
        }
        result["snapshots"].append(entry)
        write()
        return entry

    def wait(label, predicate):
        """Return to the Qt event loop until a visible or Maya-side change is ready."""
        return label, predicate

    def open_panel():
        nonlocal panel, controller
        stage("open panel")
        panel = MtoULiveLink.run()
        controller = panel.controller
        owned_jobs.update(controller._script_jobs)
        yield wait("panel open", lambda: gui.windows(gui.MAIN) == [panel])
        saved = snapshot("one running panel")
        assert MtoULiveLink.run() is panel and MtoULiveLink.main() is panel
        again = snapshot("repeated run and main")
        for field in ("windows", "script_jobs", "callback_ids"):
            assert again[field] == saved[field], (field, saved, again)
        assert saved["script_jobs"] == 3, saved
        assert len(saved["scene_callbacks"]) == 9, saved
        assert saved["exit_callback"] in saved["callback_ids"], saved
        assert set(saved["scene_callbacks"]).issubset(saved["callback_ids"]), saved

    def close_natively(widget, object_name):
        stage("title-bar close " + object_name)
        post_close(widget)
        yield wait(object_name + " destroyed", lambda:
                   not isValid(widget) and not gui.windows(object_name, visible_only=False))

    def until_idle(label):
        done = []
        cmds.evalDeferred(lambda: done.append(True), lowestPriority=True)
        yield wait(label + " settled", lambda: bool(done))

    def open_diagnostics():
        stage("open complete diagnostics")
        gui.page(panel, gui.DIAGNOSTIC_PAGE)
        gui.click(panel, "diagnosticsButton")
        yield wait("one diagnostic window", lambda: len(gui.windows(gui.DIAGNOSTICS)) == 1)
        details, = gui.windows(gui.DIAGNOSTICS)
        gui.click(panel, "diagnosticsButton")
        assert gui.windows(gui.DIAGNOSTICS, visible_only=False) == [details]
        return details

    def close_panel(persistent_nodes=()):
        details = gui.windows(gui.DIAGNOSTICS, visible_only=False)
        yield from close_natively(panel, gui.MAIN)
        yield wait("owned diagnostics destroyed", lambda:
                   not any(isValid(window) for window in details)
                   and not gui.windows(gui.DIAGNOSTICS, visible_only=False))
        entry = snapshot("all windows closed")
        assert controller.closed and not any(entry["windows"].values()), entry
        assert not entry["script_jobs"] and not entry["callback_ids"], entry
        assert entry["nodes"] == list(persistent_nodes), entry

    def exit_after_all_closed():
        yield from open_panel()
        yield from open_diagnostics()
        yield from close_panel()

    def exit_diagnostics_open():
        yield from open_panel()
        yield from open_diagnostics()

    def diagnostics_close_cycles():
        yield from open_panel()
        baseline = snapshot("diagnostics cycles baseline")
        for cycle in range(CLOSE_CYCLES):
            details = yield from open_diagnostics()
            yield from close_natively(details, gui.DIAGNOSTICS)
            entry = snapshot("diagnostics cycle " + str(cycle + 1))
            for field in ("windows", "script_jobs", "callback_ids", "nodes"):
                assert entry[field] == baseline[field], (field, entry, baseline)
        yield from close_panel()

    def owner_paths():
        scene = evidence / (step + "-scene.ma")
        cmds.file(rename=str(scene))
        cmds.file(save=True, type="mayaAscii", force=True)
        yield from open_panel()
        for cycle in range(OWNED_ROUNDS):
            yield from open_diagnostics()
            yield from close_panel()
            yield from open_panel()
            details = yield from open_diagnostics()
            gui.page(panel, gui.CONNECTION)
            assert gui.control(panel, "setSecondaryButton").isVisible()
            gui.click(panel, "workflowModel")
            gui.click(panel, "workflowAnimation")
            assert gui.windows(gui.DIAGNOSTICS) == [details]
            for label, replace in (("new scene", lambda: cmds.file(new=True, force=True)),
                                   ("open scene", lambda: cmds.file(str(scene), open=True,
                                                                    force=True))):
                stage(label)
                replace()
                yield from until_idle(label)
                assert gui.windows(gui.MAIN) == [panel]
                assert len(gui.windows(gui.DIAGNOSTICS, visible_only=False)) <= 1
                assert not panel.controller.objects_state()["secondary"]
                yield from open_diagnostics()
            entry = snapshot("scene replacement round " + str(cycle + 1))
            assert entry["script_jobs"] == 3 and len(entry["callback_ids"]) == 10, entry

    def shot_package():
        from maya.api import OpenMaya as om
        from test_mtou_shot_package import corpus_inputs

        package = evidence / "fixture-shot-package"
        package.mkdir()
        manifest = package / "shot_package.json"
        data = json.loads(corpus_inputs()["scene-included"]["json"])
        data["scene"].update(object_count=1, triangle_count=12)
        manifest.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
        cmds.currentUnit(linear="cm", time="film")
        cmds.currentTime(13)
        cmds.loadPlugin("fbxmaya", quiet=True)
        mesh = cmds.polyCube(name="GuiPackageFixtureMesh", constructionHistory=False)[0]
        cmds.select(mesh, replace=True)
        cmds.file(str(package / "scene.fbx"), exportSelected=True, force=True, type="FBX export")
        cmds.delete(mesh)
        cmds.setAttr("defaultResolution.width", 640)
        cmds.setAttr("defaultResolution.height", 480)

        def drive_dialog(name, run, act):
            observed = []

            def answer():
                widget = QtWidgets.QApplication.activeModalWidget()
                try:
                    assert widget is not None and widget.objectName() == name, name
                    act(widget)
                    observed.append(True)
                except Exception as error:
                    observed.append(error)
                    if widget is not None:
                        widget.reject()

            QtCore.QTimer.singleShot(0, answer)
            run()
            assert observed == [True], observed

        def pick(path, folder=False, choice=None):
            button = gui.control(panel, "importCameraButton")
            assert button.isVisible() and button.isEnabled()
            action_name = "choose_camera_folder" if folder else "choose_camera_manifest"
            menu = button.menu()
            action, = [item for item in menu.actions() if item.objectName() == action_name]

            def choose(dialog):
                mode = QtWidgets.QFileDialog.Directory if folder else QtWidgets.QFileDialog.ExistingFile
                assert dialog.fileMode() == mode
                dialog.setDirectory(str(path.parent))
                dialog.selectFile(path.name)
                preview = gui.control(dialog, "cameraPackagePreview")
                assert preview.isVisible() and "导入后" in preview.text(), preview.text()
                if not cmds.objExists("|MtoU_Cameras"):
                    assert "24 → 23.976" in preview.text()
                dialog.accept()
                assert not dialog.isVisible(), path
                if choice:
                    QtCore.QTimer.singleShot(0, answer_scene)

            observed = []

            def answer_scene():
                dialog = QtWidgets.QApplication.activeModalWidget()
                try:
                    assert dialog.objectName() == "importCameraSceneDialog"
                    assert "清空撤销和重做" in dialog.text()
                    assert dialog.buttonRole(dialog.defaultButton()) == QtWidgets.QMessageBox.AcceptRole
                    assert dialog.defaultButton().text() == "仅更新相机，保留现有布景"
                    if choice == "cancel":
                        gui.save_image(dialog, evidence / "camera-scene-choice.png")
                        cancel, = [item for item in dialog.buttons() if dialog.buttonRole(item)
                                   == QtWidgets.QMessageBox.RejectRole]
                        assert cancel.text() == "取消"
                        cancel.click()
                    elif choice == "close":
                        dialog.close()
                    elif choice == "default":
                        from PySide2.QtTest import QTest
                        QTest.keyClick(dialog, QtCore.Qt.Key_Return)
                    else:
                        role = QtWidgets.QMessageBox.DestructiveRole
                        apply, = [item for item in dialog.buttons() if dialog.buttonRole(item) == role]
                        apply.click()
                    observed.append(choice)
                except Exception as error:
                    observed.append(error)
                    if dialog:
                        dialog.reject()

            def select_package_action():
                try:
                    assert menu.isVisible()
                    menu.close()
                    drive_dialog("cameraPackagePicker", action.trigger, choose)
                    observed.append(True)
                except Exception as error:
                    menu.close()
                    observed.append(error)

            QtCore.QTimer.singleShot(0, select_package_action)
            gui.click(panel, "importCameraButton")
            assert observed == ([choice, True] if choice else [True]), observed

        def confirm_removal(accept):
            def choose(dialog):
                role = (QtWidgets.QMessageBox.DestructiveRole if accept
                        else QtWidgets.QMessageBox.RejectRole)
                chosen, = [button for button in dialog.buttons() if dialog.buttonRole(button) == role]
                assert (dialog.defaultButton() is chosen) == (not accept)
                chosen.click()

            drive_dialog("removeImportedSceneDialog",
                         lambda: gui.click(panel, "removeImportedSceneButton"), choose)

        group = "|MtoU_Cameras"
        layer = "MtoU_Scene_Layer"
        yield from open_panel()
        gui.page(panel, gui.CAMERA)
        baseline = snapshot("before offline import")
        assert not gui.control(panel, "removeImportedSceneButton").isVisible()

        stage("import scene package through manifest chooser")
        for name in ("GuiUndoProbe", "GuiRedoProbe"):
            cmds.undoInfo(openChunk=True, chunkName=name)
            try:
                cmds.createNode("transform", name=name)
            finally:
                cmds.undoInfo(closeChunk=True)
        cmds.undo()

        def history():
            return [cmds.undoInfo(query=True, **{key: True}) for key in ("undoName", "redoName")]

        initial = history()
        assert initial == ["GuiUndoProbe", "GuiRedoProbe"], initial
        for action in ("cancel", "close"):
            pick(manifest, choice=action)
            assert not cmds.objExists(group) and not cmds.objExists(layer)
            assert history() == initial, history()
            assert cmds.currentTime(query=True) == 13
        pick(manifest, choice="default")
        assert cmds.objExists(group) and not cmds.objExists(layer)
        assert "布景未更新" in gui.control(panel, "cameraImportResult").toPlainText()
        assert cmds.currentTime(query=True) == 13
        cmds.undo()
        yield from until_idle("undo default camera-only import")
        assert not cmds.objExists(group)
        result["after_undo"] = cmds.currentTime(query=True)
        pick(manifest, choice="scene")
        result["after_scene"] = cmds.currentTime(query=True)
        # Native undo can change the frame number when it restores the frame rate.
        # Compare the next import with the exact Maya time in the destination unit.
        assert result["after_scene"] == om.MTime(result["after_undo"], om.MTime.uiUnit()).value
        assert cmds.objExists(layer) and cmds.objExists("|" + mesh)
        assert cmds.undoInfo(query=True, undoQueueEmpty=True)
        assert cmds.undoInfo(query=True, redoQueueEmpty=True)

        stage("import the FBX from frame 13 in a fresh scene")
        cmds.file(new=True, force=True)
        yield from until_idle("new scene for direct FBX import")
        cmds.currentUnit(linear="cm", time="film")
        cmds.currentTime(13)
        cmds.setAttr("defaultResolution.width", 640)
        cmds.setAttr("defaultResolution.height", 480)
        assert snapshot("before direct FBX import")["callback_ids"] == baseline["callback_ids"]
        pick(manifest, choice="scene")
        imported = snapshot("after offline import")
        for field in ("callback_ids", "script_jobs"):
            assert imported[field] == baseline[field], imported
        camera = controller.snapshot()["camera_import"]
        assert controller.snapshot()["connection"] == "idle"
        assert camera["camera_count"] == len(data["shots"]) + 1, camera
        assert camera["has_imported_scene"] and camera["scene_visible"], camera
        assert cmds.objExists(group + "|MtoU_MasterCamera") and cmds.objExists("|" + mesh)
        assert cmds.getAttr(layer + ".visibility")
        assert cmds.currentTime(query=True) == 13
        report_field = gui.control(panel, "cameraImportResult")
        report = report_field.toPlainText()
        assert "24 → 23.976" in report and "640 × 480 → 1920 × 1080" in report, report
        yield wait("complete import report fits its text", lambda:
                        report_field.height() >= report_field.document().size().height())
        assert "最大画框偏差" in report and "画面近似项" in report, report
        result["camera_import"] = camera
        result["camera_image"] = gui.save_image(panel, evidence / "camera-import.png")

        stage("hide the imported scene from the camera page")
        gui.click(panel, "toggleImportedSceneButton")
        assert not cmds.getAttr(layer + ".visibility"), controller.snapshot()["diagnostic"]
        assert gui.control(panel, "toggleImportedSceneButton").text() == "显示导入场景"
        confirm_removal(False)
        assert cmds.objExists(layer) and cmds.objExists("|" + mesh)
        scene = evidence / "saved-package-scene.ma"
        cmds.file(rename=str(scene))
        cmds.file(save=True, type="mayaAscii", force=True)

        yield from close_panel(imported["nodes"])
        assert cmds.objExists(group) and cmds.objExists(layer) and cmds.objExists("|" + mesh)
        yield from open_panel()
        gui.page(panel, gui.CAMERA)
        report_field = gui.control(panel, "cameraImportResult")
        assert controller.snapshot()["camera_import"]["sequence_name"] == camera["sequence_name"]
        assert not controller.snapshot()["camera_import"]["scene_visible"]

        stage("replace scene and restore saved import")
        cmds.file(new=True, force=True)
        yield from until_idle("new scene")
        assert not controller.snapshot()["camera_import"]["has_imported_scene"]
        assert not gui.control(panel, "removeImportedSceneButton").isVisible()
        cmds.file(str(scene), open=True, force=True)
        yield from until_idle("open saved scene")
        assert controller.snapshot()["camera_import"]["sequence_name"] == camera["sequence_name"]
        assert not cmds.getAttr(layer + ".visibility")
        gui.click(panel, "toggleImportedSceneButton")
        assert cmds.getAttr(layer + ".visibility"), controller.snapshot()["diagnostic"]
        confirm_removal(True)
        assert not cmds.objExists(layer) and not cmds.objExists("|" + mesh), controller.snapshot()["diagnostic"]
        assert cmds.objExists(group)
        assert not gui.control(panel, "removeImportedSceneButton").isVisible()

        stage("undo and redo removal from the camera page")
        cmds.undo()
        yield from until_idle("undo removal")
        assert cmds.objExists(layer) and cmds.objExists("|" + mesh)
        assert controller.snapshot()["camera_import"] == camera
        for button in ("toggleImportedSceneButton", "removeImportedSceneButton"):
            assert gui.control(panel, button).isVisible() and gui.control(panel, button).isEnabled()
        assert gui.control(panel, "toggleImportedSceneButton").text() == "隐藏导入场景"
        assert "已移除" not in report_field.toPlainText()
        cmds.redo()
        yield from until_idle("redo removal")
        assert not cmds.objExists(layer) and not cmds.objExists("|" + mesh)
        assert controller.snapshot()["camera_import"]["camera_count"] == camera["camera_count"]
        for button in ("toggleImportedSceneButton", "removeImportedSceneButton"):
            assert not gui.control(panel, button).isVisible()

        stage("change restored scene visibility after undoing removal")
        cmds.undo()
        yield from until_idle("restore scene again")
        gui.click(panel, "toggleImportedSceneButton")
        assert not cmds.getAttr(layer + ".visibility")
        assert gui.control(panel, "toggleImportedSceneButton").text() == "显示导入场景"
        assert "已移除" not in report_field.toPlainText()
        cmds.undo()
        yield from until_idle("undo scene visibility")
        assert cmds.getAttr(layer + ".visibility")
        assert gui.control(panel, "toggleImportedSceneButton").text() == "隐藏导入场景"
        cmds.redo()
        yield from until_idle("redo scene visibility")
        assert not cmds.getAttr(layer + ".visibility")
        assert gui.control(panel, "toggleImportedSceneButton").text() == "显示导入场景"
        confirm_removal(True)

        stage("reimport scene package through folder chooser with a framing warning")
        point = data["frames"][0]["checkpoints"][0]["ndc"]
        point["x"] += 0.1 if point["x"] <= 0 else -0.1
        manifest.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
        pick(package, folder=True, choice="scene")
        assert cmds.objExists(layer) and cmds.objExists("|" + mesh)
        warning = controller.snapshot()["diagnostic"]
        assert warning["operation"] == "camera_import" and warning["outcome"] == "warning", warning
        report = gui.control(panel, "cameraImportResult")
        assert report.property("tone") == "amber" and "超过 2 px" in report.toPlainText()
        yield wait("warning report fits its text", lambda: report.height() >= report.document().size().height())
        result["camera_warning"] = warning
        result["camera_warning_image"] = gui.save_image(panel, evidence / "camera-import-warning.png")
        assert cmds.objExists(group) and cmds.objExists(layer) and cmds.objExists("|" + mesh)

        stage("undo and redo a camera-only import through native Maya history")
        cmds.file(new=True, force=True)
        yield from until_idle("new scene for the camera-only package")
        cmds.currentUnit(linear="cm", time="film")
        camera_manifest = corpus_inputs()["two-shots-with-a-returning-cut"]["json"]
        manifest.write_text(camera_manifest, encoding="utf-8")
        pick(manifest)
        cameras_only = controller.snapshot()["camera_import"]
        assert cameras_only["camera_count"] == 3 and not cameras_only["has_imported_scene"]
        camera_range = gui.control(panel, "cameraRange")
        assert camera_range.isVisible() and camera_range.text().startswith("3 台相机")
        cmds.undo()
        yield from until_idle("undo camera-only import")
        assert not cmds.objExists(group)
        assert not controller.snapshot()["camera_import"]["sequence_name"]
        assert controller.snapshot()["camera_import"]["camera_count"] == 0
        assert not camera_range.isVisible() and not report_field.isVisible()
        cmds.redo()
        yield from until_idle("redo camera-only import")
        assert cmds.objExists(group)
        assert controller.snapshot()["camera_import"] == cameras_only
        assert camera_range.isVisible() and camera_range.text().startswith("3 台相机")

        stage("refresh the camera count when Maya restores a deleted shot")
        shot = group + "|Shot_01"
        cmds.delete(shot)
        cmds.undo()
        yield from until_idle("undo shot deletion")
        assert cmds.objExists(shot) and controller.snapshot()["camera_import"]["camera_count"] == 3
        cmds.redo()
        yield from until_idle("redo shot deletion")
        assert not cmds.objExists(shot)
        assert controller.snapshot()["camera_import"]["camera_count"] == 2
        assert camera_range.text().startswith("2 台相机")
        yield from close_panel(snapshot("camera-only persistent nodes")["nodes"])

    def visual_scenario():
        # Let Maya finish its startup callbacks before measuring the undo queue.
        yield from until_idle("Maya startup")

        def capture_header(name, header):
            result["header_images"][name] = gui.save_image(header, evidence / ("header-" + name + ".png"))

        result.update(header_cycles=0, header_images={})
        for _ in range(2):
            yield from open_panel()
            stage("repeat header time authority transitions")
            for _ in range(10):
                gui.exercise_header(panel, capture_header if not result["header_images"] else None)
                result["header_cycles"] += 1
                yield wait("header repainted", panel.isVisible)
            yield from close_panel()
        yield from open_panel()
        yield from panel_visuals(panel, listener, evidence, result, stage, wait)
        yield from close_panel()

    def settings_scenario():
        yield from open_panel()
        yield from scene_settings(evidence, step, result, stage, wait, until_idle,
                                  open_panel, close_panel, lambda: panel)
        yield from close_panel()

    def outfit_scenario():
        yield from until_idle("Maya startup")
        yield from open_panel()
        yield from outfit_refresh(panel, evidence, result, until_idle)
        yield from close_panel()

    scenario = {
        "outfit_refresh": outfit_scenario,
        "exit_after_all_closed": exit_after_all_closed,
        "exit_diagnostics_open": exit_diagnostics_open,
        "diagnostics_close_cycles": diagnostics_close_cycles,
        "owner_paths": owner_paths,
        "shot_package": shot_package,
        "panel_visuals": visual_scenario,
        **dict.fromkeys(SETTINGS_STEPS, settings_scenario),
    }[step]()

    def quit_maya():
        snapshot("before quit")
        result["quit_requested"] = True
        stage("quit")
        cmds.file(modified=False)  # the disposable scenario never saves on exit
        if os.environ.get("MTOU_WINDOW_QUIT") == "title-bar":
            try:
                post_close(maya_main_window())
                return
            except RuntimeError as exc:
                result["errors"].append(str(exc))
                write()
        cmds.quit(force=True)

    def advance(pending=None, deadline=None):
        try:
            if pending is not None:
                label, predicate = pending
                if not predicate():
                    if time.monotonic() > deadline:
                        raise RuntimeError("timed out waiting for " + label)
                    QtCore.QTimer.singleShot(50, lambda: advance(pending, deadline))
                    return
            pending = next(scenario)
            QtCore.QTimer.singleShot(
                0, lambda: advance(pending, time.monotonic() + WAIT_SECONDS))
        except StopIteration:
            quit_maya()
        except Exception:
            result["errors"].append(traceback.format_exc())
            quit_maya()

    def when_ready():
        cmds.scriptEditorInfo(historyFilename=str(evidence / (step + "-script-editor.txt")),
                              writeHistory=True)
        stage("ready")
        advance()

    maya.utils.executeDeferred(when_ready)


def post_close(widget):
    import ctypes

    if not ctypes.windll.user32.PostMessageW(int(widget.winId()), WM_CLOSE, 0, 0):
        raise RuntimeError("WM_CLOSE was not posted to " + widget.objectName())


# ------------------------------------------------------------- host driver
def check_template(template):
    """The template's Maya 2024 preference files, or why it cannot be used."""
    template = Path(template)
    if not template.is_dir():
        raise SystemExit("--app-dir-template {0} is not a directory".format(template))
    prefs = sorted(template.glob("2024/**/prefs/userPrefs.mel"))
    if not prefs:
        raise SystemExit(
            "--app-dir-template has no 2024/<language>/prefs/userPrefs.mel: start Maya 2024 "
            "once with MAYA_APP_DIR set to it, answer its first-start dialogs and quit.")
    return [path.relative_to(template).as_posix() for path in prefs]


def script_errors(history):
    """Lines of a Script Editor history that report a Python error or the tool.

    A failing callback (close command, button, script job) leaves the window
    closed and the scenario running; only its traceback shows it. The markers
    are ASCII, so Maya's interface language does not matter.
    """
    if not history.exists():
        return ["no Script Editor history"]
    text = history.read_bytes().decode("utf-8", errors="replace")
    return [line.strip() for line in text.splitlines()
            if "Traceback" in line or "mtou_livelink" in line]


def crash_files(*folders):
    found = []
    for folder in folders:
        for path in Path(folder).rglob("*"):
            name = path.name.lower()
            if path.is_file() and ("crash" in name or name.endswith(".dmp")):
                found.append(path.relative_to(folder.parent).as_posix())
    return sorted(found)


def run_step(maya, template, evidence, release, step, timeout, quit_mode):
    app_name = "scene-settings" if step in SETTINGS_STEPS else step
    app_dir = evidence / ("mayaapp-" + app_name)
    temp = evidence / ("temp-" + step)
    if step == SETTINGS_STEPS[-1]:
        if not app_dir.is_dir():
            raise RuntimeError("the first scene settings process left no preference directory")
    else:
        shutil.copytree(template, app_dir)
    temp.mkdir()
    env = dict(os.environ)
    env.update({"MAYA_APP_DIR": str(app_dir), "TEMP": str(temp), "TMP": str(temp),
                "MTOU_WINDOW_STEP": step, "MTOU_WINDOW_EVIDENCE": str(evidence),
                "MTOU_WINDOW_RELEASE": str(release), "MTOU_WINDOW_QUIT": quit_mode})
    env.pop("PYTHONPATH", None)
    command = ('python("import runpy; runpy.run_path(r\'{0}\', '
               'run_name=\'mtou_window_step\')")').format(Path(__file__).resolve().as_posix())
    started = time.time()
    process = subprocess.Popen([maya, "-command", command], env=env, cwd=str(evidence))
    outcome = {"pid": process.pid, "timed_out": False}
    try:
        outcome["exit_code"] = process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()  # only the process this check started
        outcome["timed_out"] = True
        outcome["exit_code"] = process.wait()
    outcome["seconds"] = round(time.time() - started, 1)
    outcome["crash_files"] = crash_files(temp, app_dir)
    outcome["script_errors"] = script_errors(evidence / (step + "-script-editor.txt"))
    path = evidence / (step + ".json")
    outcome["maya"] = json.loads(path.read_text(encoding="utf-8")) if path.exists() \
        else {"errors": ["no result"]}
    maya_result = outcome["maya"]
    outcome["passed"] = bool(
        not outcome["timed_out"] and outcome["exit_code"] == 0
        and not outcome["crash_files"] and not outcome["script_errors"]
        and maya_result.get("quit_requested")
        and not maya_result.get("errors"))
    return outcome


def main(argv):
    import argparse

    from maya_gui_install_check import _build_package, _extract

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--maya", required=True)
    parser.add_argument("--maya-native-stage", required=True, type=Path)
    parser.add_argument("--app-dir-template", required=True)
    parser.add_argument("--evidence", required=True)
    parser.add_argument("--step", action="append", choices=STEPS,
                        help="run only these scenarios (repeatable)")
    parser.add_argument("--quit", choices=("command", "title-bar"), default="command",
                        help="quit with cmds.quit, or close Maya's main window")
    parser.add_argument("--timeout", type=float, default=300.0)
    args = parser.parse_args(argv)

    template = Path(args.app_dir_template).resolve()
    summary = {"template_prefs": check_template(template), "quit": args.quit, "steps": {}}
    evidence = Path(args.evidence).resolve()
    if evidence.exists():
        parser.error("--evidence must be a new folder: " + str(evidence))
    evidence.mkdir(parents=True)
    archive = _build_package(evidence, args.maya_native_stage.resolve())
    release = _extract(archive, evidence / "release" / "MtoULiveLink")
    summary["archive"] = archive.name
    for scenario in args.step or LIFECYCLE_STEPS:
        steps = SETTINGS_STEPS if scenario == "scene_settings" else (scenario,)
        for step in steps:
            summary["steps"][step] = run_step(
                args.maya, template, evidence, release, step, args.timeout, args.quit)
            if not summary["steps"][step]["passed"]:
                break
        if scenario == "scene_settings" and all(
                summary["steps"].get(step, {}).get("passed") for step in steps):
            write_process, restore_process = (summary["steps"][step]["maya"] for step in steps)
            if (write_process["pid"] == restore_process["pid"]
                    or write_process["app_dir"] != restore_process["app_dir"]):
                restore_process["errors"].append(
                    "scene settings must use two Maya processes with one shared preference copy")
                summary["steps"][steps[-1]]["passed"] = False
    summary["passed"] = all(outcome["passed"] for outcome in summary["steps"].values())
    (evidence / "summary.json").write_text(
        json.dumps(summary, ensure_ascii=False, indent=1), encoding="utf-8")
    print(json.dumps({step: {key: outcome[key] for key in (
        "passed", "exit_code", "timed_out", "crash_files", "script_errors", "seconds")}
        | {"stage": outcome["maya"].get("stage"), "errors": outcome["maya"].get("errors")}
        for step, outcome in summary["steps"].items()}, ensure_ascii=False, indent=1))
    return 0 if summary["passed"] else 1


if __name__ == "mtou_window_step":
    _in_maya()
elif __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    sys.exit(main(sys.argv[1:]))

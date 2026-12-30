"""Real Maya acceptance scenes for panel visuals, diagnostics and saved settings."""

from difflib import unified_diff
import hashlib
import socket
import threading

import maya.cmds as cmds
import maya_gui_controls as gui


def _character(group_name, root_name, outfit, display_label=None, morph=None):
    group = cmds.group(empty=True, name=group_name)
    root = cmds.createNode("joint", name=root_name, parent=group)
    mesh = cmds.polyCube(name=outfit, constructionHistory=False)[0]
    mesh = cmds.parent(mesh, group)[0]
    if morph:
        target = cmds.duplicate(mesh, name=morph)[0]
        cmds.move(0.5, 0, 0, f"{target}.vtx[0]", relative=True)
        cmds.blendShape(target, mesh, name="FixtureBlendShape")
        cmds.delete(target)
    cmds.skinCluster(root, mesh, toSelectedBones=True)
    node = None
    if display_label:
        node = cmds.circle(name="FixtureDisplay", constructionHistory=False)[0]
        node = cmds.parent(node, group)[0]
        cmds.addAttr(node, longName="wardrobe", attributeType="enum",
                     enumName=f"{display_label}:ClothesAlternate")
        node = cmds.ls(node, long=True)[0]
    return cmds.ls(root, long=True)[0], node


def _set_role(panel, root):
    gui.page(panel, gui.CONNECTION)
    cmds.select(root, replace=True)
    gui.click(panel, "setRoleButton")
    assert panel.controller.snapshot()["root"] == root


def _set_secondary(panel, root):
    gui.page(panel, gui.CONNECTION)
    cmds.select(root, replace=True)
    gui.click(panel, "setSecondaryButton")
    assert panel.controller.objects_state()["secondary"] == root


def outfit_refresh(panel, evidence, result, until_idle):
    dialogs = result["dialogs"] = []
    observer = gui.observe_dialogs(lambda dialog: dialogs.append(dialog.property("diagnosticCode")))
    root, display = _character("Rig", "Root", "CoatA", "Clothes01", "Smile")
    other = cmds.polyCube(name="CoatB", constructionHistory=False)[0]
    cmds.skinCluster(root, other, toSelectedBones=True)
    cmds.hide(other)
    _set_role(panel, root)
    cmds.select(display, replace=True)
    gui.click(panel, "setDisplayButton")
    records = result["outfits"] = {}

    def record(name, revision, mesh, outfit, status_prefix=""):
        yield from until_idle(name)
        label = gui.control(panel, "outfitName")
        status = gui.control(panel, "connectionStatus")
        assert label.isVisible() and status.isVisible()
        current = panel.controller._scene.snapshot()
        records[name] = dict(label=label.text(), full_label=label.toolTip(),
                             tooltip=status.toolTip(), revision=current.revision,
                             meshes=current.mesh_paths, curves=current.curve_names)
        gui.save_image(panel, evidence / (name + ".png"))
        assert current.revision == revision, records
        assert current.mesh_paths == (mesh,), records
        assert label.toolTip() == outfit, records
        visible = label.text()
        if "…" in visible:
            start, end = visible.split("…")
            assert start and end and outfit.startswith(start) and outfit.endswith(end), records
        else:
            assert visible == outfit, records
        assert status.toolTip().startswith(status_prefix), records
        assert "Clothes" not in status.toolTip(), records
        if status_prefix != switched:
            assert "切换" not in status.toolTip(), records

    first, second = "|Rig|CoatA", "|CoatB"
    original, alternate = "Clothes01", "ClothesAlternate"
    revision = panel.controller._scene.snapshot().revision
    updated, switched = "角色输入已更新。", "当前衣服已切换。"
    yield from record("initial", revision, first, original)
    cmds.aliasAttr("FixtureBlendShape.Smile", remove=True)
    cmds.aliasAttr("Grin", "FixtureBlendShape.weight[0]")
    yield from record("alias", revision + 1, first, original, updated)
    assert records["alias"]["curves"] == ("Grin",), records
    cmds.setAttr(display + ".wardrobe", 1)
    yield from record("label", revision + 1, first, alternate)
    cmds.undoInfo(openChunk=True)
    try:
        cmds.hide("CoatA")
        cmds.showHidden(other)
    finally:
        cmds.undoInfo(closeChunk=True)
    yield from record("switch", revision + 2, second, alternate, switched)
    cmds.undo()
    yield from record("undo", revision + 3, first, alternate, switched)
    cmds.redo()
    yield from record("redo", revision + 4, second, alternate, switched)
    cmds.setAttr(display + ".wardrobe", 0)
    yield from record("relabel", revision + 4, second, original)
    cmds.rename(other, "CoatNew")
    yield from record("path", revision + 4, "|CoatNew", original)
    matrix = list(cmds.getAttr(root + ".bindPose"))
    matrix[12] = 2.0
    cmds.setAttr(root + ".bindPose", *matrix, type="matrix")
    yield from record("bind", revision + 5, "|CoatNew", original, updated)
    cmds.createNode("joint", name="Child", parent=root)
    yield from record("bone", revision + 6, "|CoatNew", original, updated)
    assert "绑定矩阵冲突" in records["bone"]["tooltip"], records

    cmds.select(clear=True)
    gui.click(panel, "setDisplayButton")
    yield from until_idle("dismiss invalid Display selection")
    assert dialogs == ["DISPLAY_SELECTION_REQUIRED"], dialogs
    diagnostic = panel.controller.snapshot()["diagnostic"]
    assert diagnostic["code"] == dialogs[0], diagnostic
    cmds.hide("CoatNew")
    cmds.showHidden("CoatA")
    yield from record("switch_after_error", revision + 7, first, original, switched)
    cmds.setAttr(display + ".wardrobe", 1)
    yield from record("label_after_error", revision + 7, first, alternate, "角色显示信息已更新。")
    result["retained_diagnostic"] = panel.controller.snapshot()["diagnostic"]
    assert result["retained_diagnostic"] == diagnostic
    assert "绑定矩阵冲突" in records["label_after_error"]["tooltip"], records

    cmds.select(clear=True)
    gui.click(panel, "setRoleButton")
    yield from until_idle("dismiss invalid character root")
    assert dialogs == ["DISPLAY_SELECTION_REQUIRED", "INVALID_CHARACTER_ROOT"], dialogs
    current_error = panel.controller.snapshot()["diagnostic"]["summary"]
    assert gui.control(panel, "connectionStatus").toolTip() == current_error
    cmds.setAttr(display + ".wardrobe", 0)
    yield from record("label_during_error", revision + 7, first, original, current_error)

    cmds.hide("CoatA")
    cmds.showHidden("CoatNew")
    yield from record("switch_back", revision + 8, "|CoatNew", original, switched)
    cmds.delete(display)
    yield from record("no_display", revision + 8, "|CoatNew", "CoatNew")
    assert dialogs == ["DISPLAY_SELECTION_REQUIRED", "INVALID_CHARACTER_ROOT"], dialogs
    del observer


def _elision(panel, control_name, expected):
    label = gui.control(panel, control_name)
    text = label.text()
    assert label.isVisible() and label.toolTip() == expected, (control_name, label.toolTip())
    assert text and text != expected and "…" in text, (control_name, text)
    bounds = label.contentsRect().width()
    assert label.fontMetrics().horizontalAdvance(text) <= bounds, (control_name, text, bounds)
    return {"visible": text, "tooltip": label.toolTip(), "width": bounds}


def panel_visuals(panel, listener, evidence, result, stage, wait):
    from mock_sequence_server import MockUnrealPeer
    from mtou_livelink import qt_compat
    from mtou_livelink.qt_compat import QtWidgets

    long_detail = "故障详情首行\n" + "\n".join(
        f"第 {index:02d} 行｜" + "角色资源缺少可用的骨骼网格，" * 9 for index in range(1, 31)
    ) + "\n故障详情末行"

    class VisualPeer(MockUnrealPeer):
        def __init__(self, sequence_name):
            super().__init__(sequence_name)
            self._output_lock = threading.Lock()
            self._output_closed = False

        def _send(self, sock, message):
            with self._output_lock:
                if self._output_closed:
                    # Keep draining in-flight Maya frames without replying
                    # after sending this fixture's terminal error.
                    return
                if message["type"] == "ready":
                    message.update(missing_in_unreal=["FixtureSmile"], accepted_morph_count=0,
                                   target_morph_count=0)
                super()._send(sock, message)

        def fail(self, sock, details):
            with self._output_lock:
                super()._send(sock, {"type": "error", "kind": "failure", "code": "INVALID_BINDING",
                                    "message": "验收时绑定失败", "details": details})
                # Closing with unread frames can reset the connection on Windows.
                sock.shutdown(socket.SHUT_WR)
                self._output_closed = True

    sequence = "VeryLongProductionSequenceName_" * 10
    peer = VisualPeer(sequence)
    clients = []

    def serve():
        try:
            with listener:
                client, _ = listener.accept()
            with client:
                clients.append(client)
                peer.serve(client)
        except (OSError, ValueError) as exc:
            peer.errors.append(str(exc))

    server = threading.Thread(target=serve, name="MtoU visual acceptance peer", daemon=True)
    server.start()
    root, _ = _character("LongCharacter" * 9, "LongDeformationRoot" * 6,
                         "LongFixtureGarment" * 9, morph="FixtureSmile")
    controller = panel.controller

    def shot(name, widget=panel):
        output = evidence / (name + ".png")
        result.setdefault("shots", []).append(gui.save_image(widget, output))

    stage("connect with a difference and silence popups")
    gui.page(panel, gui.DIAGNOSTIC_PAGE)
    gui.set_checked(panel, "popupCheck", False)
    gui.page(panel, gui.CONNECTION)
    second, _ = _character("OtherCharacter", "OtherRoot", "OtherGarment")
    for selection in ((), (root, second)):
        cmds.select(selection, replace=True) if selection else cmds.select(clear=True)
        gui.click(panel, "connectButton")
        state = controller.snapshot()
        assert not state["root"] and not state["settings"].root and not clients
        assert state["diagnostic"]["code"] == "INVALID_CHARACTER_ROOT"
    cmds.select(root, replace=True)
    gui.click(panel, "connectButton")
    assert controller.settings.root == root
    outfit = controller.snapshot()["outfit"]
    assert outfit and "LongFixtureGarment" in outfit
    result["direct_connection"] = {"rejected_selection_counts": [0, 2], "root": root}
    yield wait("real connection with a difference", lambda:
               controller.snapshot()["connection"] == "connected"
               and controller.snapshot()["connection_difference"])
    assert not any(dialog.isVisible() for dialog in QtWidgets.QApplication.topLevelWidgets()
                   if isinstance(dialog, QtWidgets.QMessageBox))
    gui.page(panel, gui.CONNECTION)
    yield wait("connection page layout", lambda: gui.control(panel, "rootPath").isVisible())
    result["elision"] = {
        "root": _elision(panel, "rootPath", root),
        "outfit": _elision(panel, "outfitName", outfit),
    }
    assert "未完全匹配" in gui.control(panel, "expressionFeedback").text()
    shot("01-connection")

    stage("system animation disabled and reenabled")
    animations_enabled = qt_compat.animations_enabled
    try:
        qt_compat.animations_enabled = lambda: True
        yield wait("animated realtime beam", lambda: panel.beam.animation_active)
        qt_compat.animations_enabled = lambda: False
        yield wait("static realtime beam", lambda: not panel.beam.animation_active)
        result["realtime_beam_static"] = True
    finally:
        qt_compat.animations_enabled = animations_enabled

    stage("preview page")
    gui.page(panel, gui.PREVIEW)
    yield wait("preview page layout", lambda: gui.control(panel, "captureButton").isVisible())
    shot("02-preview")

    stage("keep the in-progress frame edit during background updates")
    gui.set_checked(panel, "rangeCustom", True)
    field = gui.control(panel, "rangeStart")
    field.setFocus()
    yield wait("frame editor owns focus", field.hasFocus)
    editor = field.findChild(QtWidgets.QLineEdit)
    original = editor.text()
    editor.setText("-")
    panel.render(controller.snapshot())
    assert field.hasFocus() and editor.text() == "-"
    result["frame_edit_retained"] = True
    editor.setText(original)
    field.clearFocus()
    gui.set_checked(panel, "rangePlayback", True)

    stage("read Unreal scene and explicitly import cameras")
    gui.page(panel, gui.CAMERA)
    yield wait("Sequence selection", lambda: gui.control(panel, "updateCameraButton").isEnabled()
               and peer.references and not peer.references[-1]["sequence_path"])
    assert gui.control(panel, "unrealLevel").text() == "Set"
    assert gui.control(panel, "unrealSublevels").text() == "Lights、Garden"
    assert gui.control(panel, "unrealSequence").toolTip() == peer.source["sequence_path"]
    assert gui.control(panel, "unrealStandIn").text() == "Hero"
    cmds.currentUnit(time="film", updateAnimation=False)
    cmds.setAttr("defaultResolution.width", 640)
    cmds.setAttr("defaultResolution.height", 480)
    notice = gui.control(panel, "cameraUpdateNotice")
    for action in ("cancel", "edit", "apply"):
        gui.click(panel, "updateCameraButton")
        yield wait("camera setting differences", lambda: gui.control(panel, "applyCameraButton").isVisible())
        assert "24 → 23.976" in notice.toPlainText() and "640 × 480 → 1920 × 1080" in notice.toPlainText()
        assert not cmds.objExists("|MtoU_Cameras")
        assert cmds.currentUnit(query=True, time=True) == "film"
        assert cmds.getAttr("defaultResolution.width") == 640
        if action == "cancel":
            yield wait("complete settings preview", lambda:
                       notice.height() >= notice.document().size().height())
            shot("camera-settings")
            right = notice.mapTo(panel, notice.rect().topRight()).x()
            assert right < panel.width(), (right, panel.width())
            gui.click(panel, "cancelCameraButton")
            assert not cmds.objExists("|MtoU_Cameras")
            assert gui.control(panel, "updateCameraButton").isEnabled()
        elif action == "edit":
            from mtou_livelink.shot_package import _content_digests

            assert not controller.snapshot()["sequence"]["shots_digest"]
            manifest = peer.manifest
            manifest["frames"][1]["camera"]["focal_length_mm"] = 70.0
            shots, peer.source["shots_digest"] = _content_digests(
                peer.source, manifest["shots"], manifest["frames"])
            for shot_data in manifest["shots"]:
                shot_data["content_digest"] = shots[shot_data["shot_id"]]
            gui.click(panel, "applyCameraButton")
            yield wait("reject changed camera before first import", lambda:
                       not controller.snapshot()["sequence"]["camera_pending"])
            assert controller.snapshot()["diagnostic"]["code"] == "CAMERA_UPDATE_EXPIRED"
            assert not cmds.objExists("|MtoU_Cameras")
            assert cmds.currentUnit(query=True, time=True) == "film"
            assert cmds.getAttr("defaultResolution.width") == 640
            assert gui.control(panel, "updateCameraButton").isEnabled()
        else:
            gui.click(panel, "applyCameraButton")
    digest = peer.source["shots_digest"]
    yield wait("camera-only package imported", lambda:
               controller.snapshot()["camera_import"].get("shots_digest") == digest
               and controller.snapshot()["sequence"]["shots_digest"] == digest
               and peer.references[-1]["shots_digest"] == digest)
    assert cmds.objExists("|MtoU_Cameras|MtoU_MasterCamera")
    result["elision"]["sequence"] = _elision(panel, "cameraSequence", sequence)
    gui.click(panel, "updateCameraButton")
    yield wait("matching settings update in one step", lambda:
               not controller.snapshot()["sequence"]["camera_pending"])
    assert not gui.control(panel, "applyCameraButton").isVisible()
    assert not notice.isVisible()
    peer.describe(clients[0], "b" * 64)
    yield wait("camera edit notice", lambda: notice.isVisible() and notice.toPlainText() == "UE 相机有更新")

    def scene_state():
        return {
            "time": cmds.currentTime(query=True),
            "range": [cmds.playbackOptions(query=True, minTime=True),
                      cmds.playbackOptions(query=True, maxTime=True)],
            "cameras": sorted(cmds.ls(type="camera", long=True)),
            "views": {name: cmds.modelEditor(name, query=True, camera=True)
                      for name in cmds.getPanel(type="modelPanel")},
            "undo": cmds.undoInfo(query=True, undoName=True),
        }

    stage("Maya drives Sequence time without any view changes")
    baseline = scene_state()
    gui.click(panel, "startSequenceButton")
    yield wait("UE follows Maya", lambda: controller.snapshot()["sequence"]["enabled"]
               and peer.poses and peer.poses[-1].metadata == {"mode_revision": peer.mode_revision})
    assert "Sequence" in gui.control(panel, "timeAuthority").text()
    assert "Maya 控制时间" in gui.control(panel, "sequenceStatus").text()
    assert gui.control(panel, "importCameraButton").isEnabled()
    assert baseline == scene_state()
    shot("03-camera")
    peer.describe(clients[0], digest)
    yield wait("camera notice cleared", lambda: not notice.isVisible())
    gui.click(panel, "stopSequenceButton")
    yield wait("ordinary realtime resumed", lambda: controller.snapshot()["mode"] == "realtime"
               and not peer.poses[-1].metadata)
    result["unchanged"] = baseline == scene_state()
    assert result["unchanged"], (baseline, scene_state())
    cmds.undo()
    assert cmds.objExists("|MtoU_Cameras|MtoU_MasterCamera")
    assert peer.references[-1]["shots_digest"] == digest
    cmds.undo()
    yield wait("undo explicit import", lambda: not cmds.objExists("|MtoU_Cameras")
               and not peer.references[-1]["sequence_path"])

    stage("complete diagnostics already open, then receive a long failure")
    gui.page(panel, gui.DIAGNOSTIC_PAGE)
    gui.click(panel, "diagnosticsButton")
    details, = gui.windows(gui.DIAGNOSTICS)
    browser = gui.control(details, "diagnosticDetails")
    before = browser.toPlainText()
    assert "此前的连接差异" in before and "FixtureSmile" in before, before
    peer.fail(clients[0], long_detail)
    latest = gui.control(panel, "diagnosticLatest")

    def failure_visible():
        state = controller.snapshot()
        result["wire_failure_observed"] = {
            "connection": state["connection"], "code": state["diagnostic"].get("code"),
            "operation": state["diagnostic"].get("operation"),
            "main": latest.toPlainText().splitlines()[:2],
            "details": browser.toPlainText().strip().splitlines()[:2],
        }
        return (state["connection"] == "interrupted"
                and "INVALID_BINDING" in latest.toPlainText()
                and "INVALID_BINDING" in browser.toPlainText())

    yield wait("updated diagnostics panel and already open window", failure_visible)
    peer.stop.set()
    open_text = browser.toPlainText()
    failure = controller.snapshot()["diagnostic"]
    solution = failure["solution"]
    assert failure["code"] == "INVALID_BINDING" and solution, failure
    assert failure["operation"] == "preview", failure
    latest_title = "实时预览 · 失败 · INVALID_BINDING"
    assert latest.toPlainText().splitlines()[0] == latest_title
    history_heading = "此前的连接差异"
    current_text, separator, history_text = open_text.partition(history_heading)
    # The diagnostic heading and result must precede the connection metadata.
    assert current_text.lstrip().startswith("[最近一次操作] " + latest_title), open_text
    assert separator, open_text
    assert all(part in current_text for part in (
        "INVALID_BINDING", "验收时绑定失败", solution, "故障详情首行", "故障详情末行")), open_text
    assert "FixtureSmile" in history_text, history_text
    assert all(part in latest.toPlainText() for part in (
        "INVALID_BINDING", solution, "故障详情首行", "故障详情末行")), latest.toPlainText()
    assert latest.wordWrapMode() != qt_compat.QtGui.QTextOption.NoWrap
    scroll_parent = latest.parentWidget()
    while scroll_parent is not None and not isinstance(scroll_parent, QtWidgets.QScrollArea):
        scroll_parent = scroll_parent.parentWidget()
    assert scroll_parent is not None
    assert browser.lineWrapMode() != QtWidgets.QTextEdit.NoWrap

    def text_is_scrollable():
        result["diagnostic_geometry"] = {
            "note_height": latest.height(),
            "note_document_height": latest.document().size().height(),
            "page_scroll_range": scroll_parent.verticalScrollBar().maximum(),
            "details_scroll_range": browser.verticalScrollBar().maximum(),
        }
        sizes = result["diagnostic_geometry"]
        return sizes["page_scroll_range"] > 0 and sizes["details_scroll_range"] > 0

    yield wait("both diagnostic views have laid out and can scroll", text_is_scrollable)
    shot("04-diagnostic")
    shot("05-complete-diagnostics", details)
    cursor = browser.document().find("故障详情末行")
    assert not cursor.isNull()
    browser.setTextCursor(cursor)
    browser.ensureCursorVisible()
    assert browser.viewport().rect().intersects(browser.cursorRect())
    clipboard = QtWidgets.QApplication.clipboard()
    saved_contents = qt_compat.QtCore.QMimeData()
    original = clipboard.mimeData()
    if original is not None:
        for mime_type in original.formats():
            saved_contents.setData(mime_type, original.data(mime_type))
    try:
        browser.copy()
        assert clipboard.text() == "故障详情末行"
    finally:
        if clipboard.text() == "故障详情末行":
            clipboard.setMimeData(saved_contents)
    browser.moveCursor(qt_compat.QtGui.QTextCursor.Start)

    stage("complete diagnostics opened after the same failure")
    details.close()
    yield wait("prior details destroyed",
               lambda: not gui.windows(gui.DIAGNOSTICS, visible_only=False))
    gui.click(panel, "diagnosticsButton")
    reopened, = gui.windows(gui.DIAGNOSTICS)
    reopened_text = gui.control(reopened, "diagnosticDetails").toPlainText()
    assert reopened_text == open_text, list(unified_diff(
        open_text.splitlines(keepends=True), reopened_text.splitlines(keepends=True),
        fromfile="already open", tofile="reopened", n=0))
    assert len(gui.windows(gui.DIAGNOSTICS, visible_only=False)) == 1
    result["latest_diagnostic"] = {
        "code": failure["code"], "operation": failure["operation"], "title": latest_title,
        "solution": solution, "same_text_reopened": True,
        "wrap_and_scroll": True, "copied_last_line": True,
    }
    yield wait("protocol fixture finished", lambda: not server.is_alive())
    assert not peer.errors, peer.errors


def _save_scene(path):
    cmds.file(rename=str(path))
    cmds.file(save=True, type="mayaAscii", force=True)


def _open_scene(path):
    cmds.file(str(path), open=True, force=True, prompt=False)


def _hash(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def scene_settings(evidence, step, result, stage, wait, until_idle, open_panel, close_panel,
                   current_panel):
    a = evidence / "scene-a.ma"
    b = evidence / "scene-b.ma"
    copy = evidence / "scene-a-copy.ma"
    binding, same, missing = (evidence / f"binding-{name}.ma"
                              for name in ("original", "same", "missing"))
    primary = "|binding:Rig|binding:Root"
    display = "|binding:Rig|binding:FixtureDisplay"
    secondary = "|SceneASecondary|Secondary"
    other = "|SceneB|LocalRoot"
    common = {"display": "", "display_attribute": "", "secondary_root": ""}
    settings_a = {"workflow": "model", "blendshapes_enabled": False, "show_popups": False,
                  "playback_cap": 24, "custom_range": True, "range_start": 11, "range_end": 37,
                  "root": primary, "secondary_root": secondary, "display": display,
                  "display_attribute": "wardrobe"}
    settings_b = {**common, "workflow": "animation", "blendshapes_enabled": True,
                  "show_popups": True, "playback_cap": 20, "custom_range": True,
                  "range_start": 41, "range_end": 63, "root": other}

    def snapshot():
        return current_panel().controller.snapshot()

    def verify(expected, label):
        settings = current_panel().controller.settings
        observed = {key: getattr(settings, key) for key in expected}
        assert observed == expected, (label, observed, expected)
        assert snapshot()["root"] == expected["root"], (label, snapshot())
        assert current_panel().controller.objects_state()["secondary"] == (
            expected["secondary_root"] or None)
        result.setdefault("settings", {})[label] = observed

    if step.endswith("_write"):
        stage("create disposable rig references and set unnamed scene preferences")
        for path, group, outfit in ((binding, "Rig", "ClothesAcceptance"),
                                    (same, "Rig", "ClothesReplacement"),
                                    (missing, "OtherRig", "ClothesUnrelated")):
            cmds.file(new=True, force=True)
            _character(group, "Root", "Garment", display_label=outfit)
            _save_scene(path)
        cmds.file(new=True, force=True)
        cmds.file(str(binding), reference=True, namespace="binding")
        _character("SceneASecondary", "Secondary", "SecondGarment")
        yield from until_idle("reference attached to unnamed scene")
        panel = current_panel()
        _set_role(panel, primary)
        cmds.select(display, replace=True)
        gui.click(panel, "setDisplayButton")
        _set_secondary(panel, secondary)
        gui.page(panel, gui.PREVIEW)
        gui.set_checked(panel, "cap30", True)
        gui.set_capture_range(panel, 11, 37)
        gui.page(panel, gui.CONNECTION)
        gui.click(panel, "removeSecondaryButton")
        assert not panel.controller.objects_state()["requested"]
        assert panel.controller.settings.secondary_root == secondary
        gui.set_checked(panel, "workflowModel", True)
        gui.set_checked(panel, "blendshapesCheck", False)
        assert "不能用于模型验收" in gui.control(panel, "expressionFeedback").text()
        gui.page(panel, gui.DIAGNOSTIC_PAGE)
        gui.set_checked(panel, "popupCheck", False)
        gui.page(panel, gui.PREVIEW)
        expected_unnamed = dict(settings_a, playback_cap=30)
        verify(expected_unnamed, "unnamed")

        stage("first save and preference commit leave scene content alone")
        _save_scene(a)
        yield from until_idle("first save")
        a_hash = _hash(a)
        assert not cmds.file(query=True, modified=True)
        gui.set_checked(panel, "cap24", True)
        verify(settings_a, "saved A")
        assert not cmds.file(query=True, modified=True) and _hash(a) == a_hash

        stage("save as preserves current settings")
        _save_scene(copy)
        yield from until_idle("save as")
        verify(settings_a, "saved as A")
        assert _hash(a) == a_hash
        copy_hash = _hash(copy)

        stage("second scene gets its own settings")
        cmds.file(new=True, force=True)
        yield from until_idle("new scene B")
        _character("SceneB", "LocalRoot", "LocalGarment")
        _save_scene(b)
        yield from until_idle("saved B")
        b_hash = _hash(b)
        _set_role(panel, other)
        assert panel.controller.settings.workflow == "animation"
        gui.page(panel, gui.PREVIEW)
        gui.set_checked(panel, "cap20", True)
        gui.set_capture_range(panel, 41, 63)
        verify(settings_b, "saved B")
        assert not cmds.file(query=True, modified=True) and _hash(b) == b_hash

        stage("same process isolates A, B and saved-as settings")
        for path, expected in ((a, settings_a), (b, settings_b), (copy, settings_a)):
            _open_scene(path)
            yield wait("restore " + path.name, lambda: snapshot()["root"] == expected["root"])
            verify(expected, "reopened " + path.name)
        cmds.select(clear=True)
        yield from close_panel()
        yield from open_panel()
        yield wait("restore without Maya selection", lambda: snapshot()["root"] == primary)
        verify(settings_a, "reopened panel")
        assert not cmds.ls(selection=True)
        result["file_hashes"] = {a.name: a_hash, b.name: b_hash, copy.name: copy_hash}
    else:
        import json

        expected_hashes = json.loads(
            (evidence / "scene_settings_write.json").read_text(encoding="utf-8"))["file_hashes"]
        stage("new Maya restores A, B and saved-as settings")
        for path, expected in ((b, settings_b), (copy, settings_a), (a, settings_a)):
            _open_scene(path)
            yield wait("restart restore " + path.name,
                       lambda: snapshot()["root"] == expected["root"])
            verify(expected, "after restart " + path.name)
            assert not cmds.file(query=True, modified=True)

        stage("replace the reference with a rig at the same long path")
        node = cmds.referenceQuery(primary, referenceNode=True)
        old_uuid = cmds.ls(primary, uuid=True)[0]
        cmds.file(str(same), loadReference=node)
        same_modified = cmds.file(query=True, modified=True)
        yield from until_idle("reference replaced")
        yield wait("recover same binding path and new Display contents", lambda:
                   snapshot()["root"] == primary and snapshot()["outfit"] == "ClothesReplacement")
        verify(settings_a, "reference with same paths")
        result["reference_uuid_changed"] = cmds.ls(primary, uuid=True)[0] != old_uuid
        assert result["reference_uuid_changed"]
        assert cmds.file(query=True, modified=True) == same_modified

        stage("a duplicate short name in a different hierarchy requires resetting")
        cmds.file(str(missing), loadReference=node)
        missing_modified = cmds.file(query=True, modified=True)
        yield from until_idle("missing path")
        yield wait("diagnostic for missing saved path", lambda:
                   (snapshot()["diagnostic"] or {}).get("code") == "PREFERENCES_ROLE_MISSING")
        assert cmds.objExists("|binding:OtherRig|binding:Root") and not cmds.objExists(primary)
        assert snapshot()["root"] is None
        assert current_panel().controller.settings.root == primary
        error_text = str(snapshot()["diagnostic"])
        assert primary in error_text, error_text
        gui.page(current_panel(), gui.DIAGNOSTIC_PAGE)
        assert "PREFERENCES_ROLE_MISSING" in gui.control(
            current_panel(), "diagnosticLatest").toPlainText()
        assert cmds.file(query=True, modified=True) == missing_modified

        stage("cancel replacement of a missing saved root")
        from mtou_livelink.qt_compat import QtCore, QtWidgets

        panel = current_panel()
        gui.page(panel, gui.CONNECTION)
        candidate = "|binding:OtherRig|binding:Root"
        cmds.select(candidate, replace=True)
        prompts = []

        def answer_replacement(accept):
            dialog = QtWidgets.QApplication.activeModalWidget()
            if isinstance(dialog, QtWidgets.QMessageBox):
                prompts.append((dialog.objectName(), dialog.text(), dialog.defaultButton().text()))
                if accept and dialog.objectName() == "replaceRoleDialog":
                    button, = [item for item in dialog.buttons()
                               if dialog.buttonRole(item) == QtWidgets.QMessageBox.AcceptRole]
                    prompts.append(button.text())
                    button.click()
                else:
                    dialog.defaultButton().click()

        QtCore.QTimer.singleShot(0, lambda: answer_replacement(False))
        gui.click(panel, "connectButton")
        assert len(prompts) == 1 and prompts[0][0] == "replaceRoleDialog", prompts
        assert primary in prompts[0][1] and candidate in prompts[0][1] and prompts[0][2] == "取消"
        assert panel.controller.settings.root == primary and not snapshot()["root"]
        assert not panel.controller.objects_state()["requested"]

        stage("reopen original saved scene after unsaved reference replacement")
        _open_scene(a)
        yield wait("original binding recovery", lambda: snapshot()["root"] == primary)
        verify(settings_a, "original reference recovered")
        assert not cmds.file(query=True, modified=True)

        stage("confirm a replacement even when Unreal is unreachable")
        node = cmds.referenceQuery(primary, referenceNode=True)
        cmds.file(str(missing), loadReference=node)
        yield from until_idle("missing path again")
        yield wait("missing original after reopen", lambda:
                   (snapshot()["diagnostic"] or {}).get("code") == "PREFERENCES_ROLE_MISSING")
        assert panel.controller.settings.root == primary
        cmds.select(candidate, replace=True)
        prompts.clear()
        QtCore.QTimer.singleShot(0, lambda: answer_replacement(True))
        gui.click(panel, "connectButton")
        assert len(prompts) == 2 and prompts[1] == "改用 binding:Root 并连接", prompts
        yield wait("unreachable after explicit replacement", lambda:
                   (snapshot()["diagnostic"] or {}).get("code") == "UNREAL_NOT_REACHABLE")
        assert panel.controller.settings.root == candidate and snapshot()["root"] == candidate
        result["confirmed_replacement"] = candidate
        result["file_hashes"] = expected_hashes

    assert {path.name: _hash(path) for path in (a, b, copy)} == result["file_hashes"]

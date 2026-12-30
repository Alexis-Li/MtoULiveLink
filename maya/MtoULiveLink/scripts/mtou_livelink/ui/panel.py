# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Four-page Maya window. All operations are supplied by the controller."""

from .. import qt_compat
from ..cache import CachedPlayback
from ..config import CACHED_MODE, CONTROL_UNREAL, SEQUENCE_MODE, PLAYBACK_CAP_CHOICES
from ..config import REALTIME_MODE, WORKFLOW_ANIMATION, WORKFLOW_MODEL, __version__
from ..diagnostics import (
    cache_summary_text, camera_checkpoint_warning, camera_import_time_text, camera_quality_text,
    camera_range_text, camera_retained_text, diagnostic_dialog_text, diagnostic_result,
)
from ..shot_package import ShotPackageError
from ..strings import DIAGNOSTICS, LEGAL_TITLE, legal_text, text
from ..qt_compat import QtCore, QtGui, QtWidgets
from . import style
from .details import DiagnosticWindow, metric_value
from .widgets import (
    CameraStrip, ElidedLabel, HostMark, LinkBeam, PerformanceBar, Segments, WrappingNote, button, card,
    label, named, numeric, refresh_style, row, scroll_page, section,
)

Qt = QtCore.Qt
WINDOW_NAME = "MtoULiveLinkWindow"
DIAGNOSTIC_WINDOW_NAME = "MtoULiveLinkDiagnosticWindow"


class _CameraPicker(QtWidgets.QFileDialog):
    """Keep settings visible while choosing a package, including typed paths."""

    def __init__(self, panel, title, folder):
        super().__init__(panel, title)
        self.setObjectName("cameraPackagePicker")
        self.setOption(QtWidgets.QFileDialog.DontUseNativeDialog)
        if folder:
            self.setFileMode(QtWidgets.QFileDialog.Directory)
            self.setOption(QtWidgets.QFileDialog.ShowDirsOnly)
        else:
            self.setFileMode(QtWidgets.QFileDialog.ExistingFile)
            self.setNameFilter(text("camera_manifest_filter"))
        self._controller = panel.controller
        self._selected = None
        self.prepared = None
        self._notice = label(name="cameraPackagePreview", wrap=True)
        grid = self.layout()
        grid.addWidget(self._notice, grid.rowCount(), 0, 1, grid.columnCount())
        self.currentChanged.connect(self._preview)
        self.directoryEntered.connect(self._preview)
        entry = self.findChild(QtWidgets.QLineEdit, "fileNameEdit")
        if entry:
            entry.textChanged.connect(lambda _: self._preview_selected())

    def _preview_selected(self):
        paths = self.selectedFiles()
        self._preview(paths[0] if paths else "")

    def _preview(self, path):
        if not path or self._selected == path:
            return
        self._selected = path
        self.prepared = None
        try:
            self.prepared = self._controller.preview_shot_package(path)
            self._notice.setText(self.prepared[2])
        except ShotPackageError as error:
            self._notice.setText("\n".join(DIAGNOSTICS[error.code]))

    def accept(self):
        previous = self.prepared
        self._preview_selected()
        # Pasted paths or a bookmarked folder can bypass currentChanged.
        if self.prepared is None or previous is not self.prepared:
            return
        super().accept()


class PanelWindow(QtWidgets.QDialog):
    def __init__(self, controller, on_close, parent=None):
        super().__init__(parent)
        self.setObjectName(WINDOW_NAME)
        self.setWindowTitle("MtoU Live Link")
        self.setWindowFlags((self.windowFlags() | Qt.WindowMinMaxButtonsHint)
                            & ~Qt.WindowContextHelpButtonHint)
        self.setAttribute(Qt.WA_DeleteOnClose)
        self.setAttribute(Qt.WA_AlwaysShowToolTips)
        self.resize(400, 680)
        self.setMinimumSize(400, 420)
        self.controller = controller
        self._on_close = on_close
        self._details = None
        self._message_boxes = set()
        self._closing = False
        self._recent_data = None
        self._render_state = None
        self.setStyleSheet(style.STYLESHEET)
        font = QtGui.QFont("Microsoft YaHei UI")
        font.setPixelSize(13)
        font.setStyleStrategy(QtGui.QFont.PreferAntialias)
        self.setFont(font)

        layout = QtWidgets.QVBoxLayout(self)
        layout.setContentsMargins(0, 0, 0, 0)
        layout.setSpacing(0)
        layout.addWidget(self._build_header())
        tabs = named(QtWidgets.QTabWidget(), "panelTabs")
        tabs.setDocumentMode(True)
        tabs.setUsesScrollButtons(False)
        tabs.tabBar().setExpanding(True)
        layout.addWidget(tabs, 1)
        for title, build in (
                (text("connect"), self._build_connection), (text("preview"), self._build_preview),
                (text("camera"), self._build_camera), (text("diagnostics"), self._build_diagnostics)):
            scroll, page = scroll_page()
            build(page)
            page.addStretch()
            tabs.addTab(scroll, title)

        self._unsubscribe = controller.subscribe(self.render)
        self._refresh = QtCore.QTimer(self)
        self._refresh.setInterval(350)
        self._refresh.timeout.connect(self._render_current)
        self._refresh.start()

    def start(self):
        self.controller.start(self._interact, self.close)
        self._render_current()

    def _build_header(self):
        head = QtWidgets.QFrame()
        head.setProperty("role", "header")
        content = QtWidgets.QVBoxLayout(head)
        content.setContentsMargins(16, 11, 16, 11)
        content.setSpacing(8)

        self._connection_status = label(name="connectionStatus")
        self._authority = label(name="timeAuthority", tone="dim")
        content.addLayout(row(label("MTOU LIVE LINK", role="wordmark"), None,
                              self._connection_status, self._authority))

        self._from, self._toward = HostMark("M", "Maya"), HostMark("U", "Unreal")

        self.beam = LinkBeam()
        self._beam_rate = numeric(label(name="beamRate"), 21)
        self._beam_mode = numeric(label(name="beamMode"), 15)
        for field in (self._beam_rate, self._beam_mode):
            field.setAlignment(Qt.AlignCenter)
            field.setMinimumWidth(28)
        self._beam_mode.hide()
        self._beam_unit = label("Hz", tone="dim")
        self._beam_unit.setAlignment(Qt.AlignVCenter)
        readout = QtWidgets.QFrame()
        readout.setStyleSheet("QFrame { background: #1C1E20; border: 0; }")
        readout_layout = row(self._beam_rate, self._beam_unit, self._beam_mode, spacing=4)
        readout_layout.setContentsMargins(7, 0, 7, 0)
        readout.setLayout(readout_layout)
        holder = QtWidgets.QWidget()
        stack = QtWidgets.QStackedLayout(holder)
        stack.setStackingMode(QtWidgets.QStackedLayout.StackAll)
        stack.addWidget(self.beam)
        overlay = QtWidgets.QWidget()
        overlay.setAttribute(Qt.WA_TransparentForMouseEvents)
        overlay_layout = row(None, readout, None)
        overlay_layout.setContentsMargins(0, 0, 0, 0)
        overlay.setLayout(overlay_layout)
        stack.addWidget(overlay)
        stack.setCurrentWidget(overlay)
        content.addLayout(row(self._from, holder, self._toward, spacing=10))

        self._character_line = ElidedLabel("currentCharacter", middle=True)
        self._scene_frame = numeric(label(name="sceneFrame", role="chip"))
        self._scene_frame.setFixedWidth(82)
        self._scene_frame.setAlignment(Qt.AlignCenter)
        self._connect = button(text("connect"), "connectButton", self._toggle_connection, "ghost")
        content.addLayout(row(self._character_line, self._scene_frame, self._connect))
        return head

    def _build_connection(self, page):
        c = self.controller
        self._workflow = Segments(
            ((WORKFLOW_ANIMATION, "workflowAnimation", text("animation")),
             (WORKFLOW_MODEL, "workflowModel", text("model"))), c.set_workflow)
        page.addLayout(row(label(text("workflow"), tone="dim"), self._workflow, None))
        page.addLayout(section(text("character")))

        frame, character = card()
        self._character = ElidedLabel("characterName", role="large")
        self._outfit = ElidedLabel("outfitName", role="chip", middle=True)
        self._outfit.setMaximumWidth(116)
        self._set_role = button(text("set_role"), "setRoleButton", c.set_role, "ghost")
        name_line = row(self._character, self._outfit, self._set_role)
        name_line.setStretch(0, 4)
        name_line.setStretch(1, 4)
        character.addLayout(name_line)
        self._root = numeric(ElidedLabel("rootPath", middle=True, tone="dim"), 12)
        character.addWidget(self._root)

        values = row()
        self._stats = {}
        for key, title in (("bone_count", text("bones")), ("curve_count", "BlendShape"),
                           ("mesh_count", text("outfit_meshes"))):
            tile, tile_content = card("stat", spacing=2)
            tile_content.setContentsMargins(9, 5, 9, 6)
            counter = numeric(label("0", name=key, role="large"), 17)
            tile_content.addWidget(counter)
            tile_content.addWidget(label(title, tone="dim"))
            self._stats[key] = counter
            values.addWidget(tile, 1)
        character.addLayout(values)
        self._select_display = button(text("choose_display"), "setDisplayButton",
                                      c.set_display_controller, "ghost")
        self._select_duplicates = button(text("select_duplicates"), "duplicateBonesButton",
                                         c.select_duplicate_bones, "ghost")
        character.addLayout(row(self._select_display, self._select_duplicates, None))
        page.addWidget(frame)

        self._blendshapes = self._checkbox(text("pass_bs"), "blendshapesCheck")
        self._blendshapes.toggled.connect(c.set_blendshapes)
        self._bs_explanation = named(label(tone="dim", wrap=True), "expressionFeedback")
        explanation = row(self._blendshapes, self._bs_explanation)
        explanation.setStretch(1, 1)
        page.addLayout(explanation)
        page.addLayout(section(text("secondary")))
        self._secondary_frame, secondary = card("empty")
        self._secondary_empty = label(text("secondary_empty"),
                                      tone="dim", wrap=True)
        self._secondary_path = ElidedLabel("secondaryRoot", middle=True)
        self._secondary_note = label(tone="dim", wrap=True)
        self._set_secondary = button(text("set_secondary"), "setSecondaryButton", c.set_secondary_object)
        self._remove_secondary = button(text("remove_secondary"), "removeSecondaryButton",
                                        c.remove_secondary_object)
        self._join_secondary = button(text("secondary_join"), "joinSecondaryButton",
                                      c.join_secondary_object)
        self._clear_secondary = button(text("secondary_clear"), "clearSecondaryButton",
                                       c.clear_secondary_object)
        secondary.addLayout(row(self._secondary_empty, self._secondary_path,
                                self._join_secondary, self._clear_secondary,
                                self._set_secondary, self._remove_secondary))
        secondary.addWidget(self._secondary_note)
        page.addWidget(self._secondary_frame)

    def _build_preview(self, page):
        c = self.controller
        self._mode = Segments(
            ((REALTIME_MODE, "realtimeMode", text("realtime")),
             (CACHED_MODE, "cachedMode", text("cached_playback"))), c.set_mode)
        page.addLayout(row(self._key(text("mode")), self._mode, None))
        self._cap = Segments(
            tuple((cap, "cap{0}".format(cap), str(cap)) for cap in PLAYBACK_CAP_CHOICES),
            c.set_playback_cap, monospace=True)
        page.addLayout(row(self._key(text("playback_cap")), self._cap, label("fps", tone="dim"), None))
        page.addLayout(section(text("cache")))

        frame, cache = card()
        self._range = Segments(
            ((False, "rangePlayback", text("playback_range")), (True, "rangeCustom", text("custom_range"))),
            c.set_capture_range)
        cache.addLayout(row(self._key(text("capture_range")), self._range, None))
        self._range_start = self._frame_field("rangeStart", text("start_frame"), True)
        self._range_end = self._frame_field("rangeEnd", text("end_frame"), False)
        self._frames_count = label(tone="dim", wrap=True)
        self._frames_count.setAlignment(Qt.AlignRight | Qt.AlignVCenter)
        cache.addLayout(row(self._key(text("frame")), self._range_start, label(text("until"), tone="dim"),
                            self._range_end, self._frames_count))
        self._cache_progress = named(QtWidgets.QProgressBar(), "cacheProgress")
        self._cache_progress.setRange(0, 100)
        self._cache_progress.setTextVisible(False)
        cache.addWidget(self._cache_progress)
        self._cache_status = named(label(tone="dim", wrap=True), "cacheStatus")
        self._capture = button(text("capture_upload"), "captureButton", c.capture_cache, "primary")
        self._upload = button(text("upload_retained"), "uploadButton", c.upload_cache)
        self._cancel = button(text("cancel_capture"), "cancelCaptureButton", c.cancel_capture)
        cache.addLayout(row(self._cache_status, self._capture))
        extra = row(None, self._cancel, self._upload)
        cache.addLayout(extra)
        page.addWidget(frame)
        page.addWidget(label(text("cache_in_unreal"), tone="dim", wrap=True))

    def _build_camera(self, page):
        c = self.controller
        page.addLayout(section(text("ue_camera")))
        frame, camera = card()
        self._sequence = ElidedLabel("cameraSequence", middle=True)
        camera.addWidget(self._sequence)
        self._cuts = named(CameraStrip(), "cameraStrip")
        camera.addWidget(self._cuts)
        self._camera_range = label(name="cameraRange", tone="dim", wrap=True)
        self._camera_imported = label(name="cameraImportTime", tone="dim")
        camera.addWidget(self._camera_range)
        camera.addWidget(self._camera_imported)
        self._import_camera = button(text("import_camera"), "importCameraButton", None, "primary")
        menu = QtWidgets.QMenu(self._import_camera)
        for key, folder in (("choose_camera_manifest", False), ("choose_camera_folder", True)):
            action = menu.addAction(text(key))
            action.setObjectName(key)
            action.triggered.connect(lambda checked=False, folder=folder: self._choose_camera_package(folder))
        self._import_camera.setMenu(menu)
        self._update_camera = button(text("update_camera"), "updateCameraButton", c.update_camera, "ghost")
        camera.addLayout(row(self._import_camera, self._update_camera, None))
        self._camera_notice = named(WrappingNote(), "cameraUpdateNotice")
        self._camera_notice.setProperty("tone", "amber")
        camera.addWidget(self._camera_notice)
        self._apply_camera = button(text("apply_camera_update"), "applyCameraButton", c.apply_camera_update, "primary")
        self._cancel_camera = button(text("cancel"), "cancelCameraButton", c.cancel_camera_update, "ghost")
        camera.addLayout(row(self._apply_camera, self._cancel_camera, None))
        self._toggle_scene = button(text("hide_imported_scene"), "toggleImportedSceneButton",
                                    c.toggle_imported_scene, "ghost")
        self._remove_scene = button(text("remove_imported_scene"), "removeImportedSceneButton",
                                    c.remove_imported_scene, "ghost")
        camera.addLayout(row(self._toggle_scene, self._remove_scene, None))
        self._camera_result = named(WrappingNote(), "cameraImportResult")
        camera.addWidget(self._camera_result)
        page.addWidget(frame)

        page.addLayout(section(text("sequence_follow")))
        frame, sequence = card()
        self._level = ElidedLabel("unrealLevel", middle=True)
        self._sublevels = ElidedLabel("unrealSublevels")
        self._ue_sequence = ElidedLabel("unrealSequence", middle=True)
        self._stand_in = ElidedLabel("unrealStandIn", middle=True)
        self._sequence_status = label(name="sequenceStatus", tone="dim", wrap=True)
        for title, widget in ((text("level"), self._level), (text("sublevels"), self._sublevels),
                              (text("sequence_name"), self._ue_sequence), (text("stand_in"), self._stand_in),
                              (text("time"), self._sequence_status)):
            line = row(self._key(title), widget)
            line.setStretch(1, 1)
            sequence.addLayout(line)
        page.addWidget(frame)
        self._start_sequence = button(text("start_sequence"), "startSequenceButton", c.start_sequence, "primary")
        self._stop_sequence = button(text("stop_sequence"), "stopSequenceButton", c.stop_sequence)
        page.addLayout(row(None, self._start_sequence, self._stop_sequence))

    def _build_diagnostics(self, page):
        page.addLayout(section(text("latest_operation")))
        self._recent_card, recent = card()
        self._recent = named(WrappingNote(), "diagnosticLatest")
        recent.addWidget(self._recent)
        page.addWidget(self._recent_card)

        page.addLayout(section(text("performance")))
        frame, performance = card()
        self._perf = []
        for name in (text("maya_sample"), text("ue_apply")):
            meter = PerformanceBar()
            value = numeric(label("—"), 12)
            value.setMinimumWidth(68)
            value.setAlignment(Qt.AlignRight | Qt.AlignVCenter)
            performance.addLayout(row(self._key(name), meter, value))
            self._perf.append((meter, value))
        self._perf_extra = label(tone="dim", wrap=True)
        self._perf_extra.setToolTip(text("metric_help"))
        performance.addWidget(self._perf_extra)
        page.addWidget(frame)

        page.addLayout(section(text("previous_difference")))
        self._difference = ElidedLabel("connectionDifference", tone="dim")
        page.addWidget(self._difference)
        page.addStretch()
        details = button(text("full_diagnostics"), "diagnosticsButton", self.show_diagnostics)
        self._popups = self._checkbox(text("popup_on_error"), "popupCheck")
        self._popups.setToolTip(text("popup_help"))
        self._popups.toggled.connect(self.controller.set_popups)
        page.addLayout(row(details, None, self._popups))
        page.addLayout(row(None, button(text("about"), "aboutButton", self._show_legal, "ghost")))

    def _checkbox(self, title, name):
        widget = named(QtWidgets.QCheckBox(title), name)
        checkbox_style = QtWidgets.QStyleFactory.create("Fusion")
        checkbox_style.setParent(widget)
        widget.setStyle(checkbox_style)
        palette = widget.palette()
        palette.setColor(QtGui.QPalette.Highlight, QtGui.QColor(style.MINT))
        palette.setColor(QtGui.QPalette.Base, QtGui.QColor(style.HEADER))
        palette.setColor(QtGui.QPalette.Window, QtGui.QColor(style.BACKGROUND))
        palette.setColor(QtGui.QPalette.Button, QtGui.QColor(style.CARD))
        palette.setColor(QtGui.QPalette.WindowText, QtGui.QColor(style.TEXT))
        palette.setColor(QtGui.QPalette.Text, QtGui.QColor(style.MINT))
        widget.setPalette(palette)
        return widget

    @staticmethod
    def _key(value):
        widget = label(value, tone="dim")
        widget.setMinimumWidth(62)
        return widget

    def _frame_field(self, name, accessible_name, start):
        field = numeric(named(QtWidgets.QSpinBox(), name))
        field.setRange(-2147483648, 2147483647)
        field.setButtonSymbols(QtWidgets.QAbstractSpinBox.NoButtons)
        field.setFixedWidth(70)
        field.setAlignment(Qt.AlignRight)
        field.setKeyboardTracking(False)
        field.setAccessibleName(accessible_name)
        field.editingFinished.connect(
            lambda: self.controller.set_capture_range(True, **{
                "start" if start else "end": field.value()}))
        return field

    @staticmethod
    def _enable(widget, action):
        enabled, reason = action
        widget.setEnabled(enabled)
        widget.setToolTip(reason if not enabled else "")
        widget.setAttribute(Qt.WA_AlwaysShowToolTips)

    @staticmethod
    def _check(widget, checked):
        blocked = widget.blockSignals(True)
        widget.setChecked(checked)
        widget.blockSignals(blocked)

    def _toggle_connection(self):
        if self.controller.actions()["disconnecting"][0]:
            self.controller.disconnect()
        else:
            self.controller.connect()

    def _render_current(self):
        if not self._closing:
            self.render(self.controller.snapshot())

    def render(self, state):
        if self._closing:
            return
        # Maya may dispatch a disconnect inside a Qt signal. Finish the
        # current pass, then apply the newest snapshot before returning.
        if self._render_state is not None:
            self._render_state = state
            return
        self._render_state = state
        try:
            while not self._closing:
                state = self._render_state
                self._render_snapshot(state)
                if self._render_state is state:
                    break
        finally:
            self._render_state = None

    def _render_snapshot(self, state):
        self._render_header(state)
        self._render_connection(state)
        self._render_preview(state)
        self._render_camera(state)
        self._render_diagnostics(state)
        if self._details is not None:
            self._details.refresh(state)

    def _render_header(self, state):
        connection = state["connection"]
        mode = state["mode"]
        badge, tone = {
            "idle": (text("disconnected"), "dim"),
            "connecting": (text("connecting"), "dim"),
            "connected": (text("connected"), "mint"),
            "reconnecting": (text("reconnecting"), "amber"),
            "interrupted": (text("interrupted"), "coral"),
        }[connection]
        self._connection_status.setText("●  " + badge)
        refresh_style(self._connection_status, "tone", tone)
        self._connection_status.setToolTip("\n".join(filter(None, (
            state["status"], text("close_disconnect") if connection == "connected" else ""))))
        driving = state["authority"]
        time_mode = {
            REALTIME_MODE: text("realtime"),
            CACHED_MODE: text("cached_playback"),
            SEQUENCE_MODE: text("sequence_follow"),
        }[mode]
        self._authority.setText(time_mode if connection == "connected" else "")
        self._authority.setToolTip(state["status"])
        self.beam.set_state(connection, driving)
        connected = connection == "connected"
        self._from.set_state(connected and driving != CONTROL_UNREAL, mode != REALTIME_MODE)
        self._toward.set_state(connected and driving == CONTROL_UNREAL, mode != REALTIME_MODE)
        # Maya's Qt can crash while releasing fonts on a live readout.
        # Keep both sizes fixed, even while the cache updates every frame.
        timed = mode in (CACHED_MODE, SEQUENCE_MODE)
        if timed:
            self._beam_mode.setText(text("ue_playback") if mode == CACHED_MODE else
                                    text("maya_controls_time"))
        else:
            self._beam_rate.setText(metric_value(state["metrics"].get("sent_hz"), digits=0))
        self._beam_rate.setVisible(not timed)
        self._beam_unit.setVisible(not timed)
        self._beam_mode.setVisible(timed)

        root = state["root"]
        character = self._character_name(root)
        self._character_line.set_full_text(
            "{0} · {1}".format(character, state["outfit"]) if root and state["outfit"]
            else character if root else text("no_character"))
        value = state["frame"] if mode == SEQUENCE_MODE else state["fps"]
        self._scene_frame.setText((text("current_frame") if mode == SEQUENCE_MODE else "{0:g} fps").format(value)
                                  if value is not None else "—")
        self._connect.setText(text("disconnect") if state["actions"]["disconnecting"][0] else text("connect"))

    @staticmethod
    def _character_name(root):
        if not root:
            return text("not_configured")
        leaf = root.rsplit("|", 1)[-1]
        return leaf.split(":", 1)[0] if ":" in leaf else leaf

    def _render_connection(self, state):
        root = state["root"]
        secondary = state["secondary"]
        settings = state["settings"]
        actions = state["actions"]
        self._workflow.select(settings.workflow)
        self._character.set_full_text(self._character_name(root))
        self._outfit.set_full_text(state["outfit"] or "—")
        refresh_style(self._outfit, "tone", "mint" if state["outfit"] else "dim")
        self._set_role.setText(text("reset_role") if root else text("set_role"))
        self._root.set_full_text(root or (text("missing_role").format(settings.root)
                                          if settings.root else text("root_unselected")))
        for key, tile in self._stats.items():
            tile.setText("{0:,}".format(state[key]))
        self._select_duplicates.setVisible(bool(state["duplicates"]))
        if state["duplicates"]:
            self._select_duplicates.setText(text("select_duplicate_count").format(len(state["duplicates"])))
        self._enable(self._select_display, actions["set_display"])
        self._enable(self._select_duplicates, actions["select_duplicates"])
        self._check(self._blendshapes, settings.blendshapes_enabled or settings.workflow == WORKFLOW_ANIMATION)
        self._enable(self._blendshapes, actions["blendshapes"])
        self._bs_explanation.setText(state["expression_feedback"])
        self._secondary_path.set_full_text(secondary or "")
        self._secondary_path.setVisible(bool(secondary))
        self._secondary_note.setVisible(bool(secondary))
        self._secondary_note.setText(state["objects"]["state"])
        self._secondary_empty.setVisible(not secondary)
        self._set_secondary.setVisible(not secondary)
        requested = state["objects"]["requested"]
        connected = actions["disconnecting"][0]
        self._set_secondary.setText(text("secondary_setup" if connected else
                                         "secondary_preset" if settings.workflow == WORKFLOW_MODEL
                                         else "set_secondary"))
        self._remove_secondary.setVisible(requested)
        self._remove_secondary.setText(text("secondary_stop" if state["mode"] == SEQUENCE_MODE
                                            else "secondary_only"))
        self._join_secondary.setVisible(
            bool(secondary) and (not requested or actions["join_secondary"][0]))
        self._join_secondary.setText(text("secondary_rejoin" if connected else "secondary_join"))
        self._clear_secondary.setVisible(bool(secondary) and not requested)
        self._enable(self._join_secondary, actions["join_secondary"])
        self._enable(self._clear_secondary, actions["clear_secondary"])
        self._enable(self._set_secondary, actions["set_secondary"])
        self._enable(self._remove_secondary, actions["remove_secondary"])
        refresh_style(self._secondary_frame, "role", "card" if secondary else "empty")

    def _render_preview(self, state):
        settings, actions = state["settings"], state["actions"]
        self._mode.select(CACHED_MODE if state["mode"] == CACHED_MODE else REALTIME_MODE)
        self._cap.select(settings.playback_cap)
        self._range.select(settings.custom_range)
        self._enable(self._mode.buttons[REALTIME_MODE], actions["realtime"])
        self._enable(self._mode.buttons[CACHED_MODE], actions["cached"])
        for option in self._cap.buttons.values():
            self._enable(option, actions["cap"])
        for option in self._range.buttons.values():
            self._enable(option, actions["range"])
        start, end = state["frame_range"]
        for field, value in ((self._range_start, start), (self._range_end, end)):
            self._enable(field, actions["range"] if settings.custom_range else
                         (False, text("custom_range_help")))
            # Qt remembers the editor while Maya is inactive (for example when
            # checking UE). hasFocus() alone becomes false during that interval.
            if not field.hasFocus() and self.focusWidget() is not field:
                field.setValue(int(value))
        count = max(0, int(end) - int(start) + 1)
        self._frames_count.setText(text("frames_count").format(count) if count else text("range_reversed"))
        view = state["cache"]
        progress = int(100 * view.current / view.total) if view and view.total else 0
        self._cache_progress.setValue(progress)
        summary = cache_summary_text(view.cache_summary) if view else ""
        status = state["cache_status"] or ("" if summary else text("cache_empty"))
        if actions["upload"][0]:
            status = text("cache_retained") if not status else status + "\n" + text("cache_retained")
        self._cache_status.setText("\n".join(filter(None, (status, summary))))
        self._cancel.setText(text("cancel_upload" if view and view.state == CachedPlayback.UPLOADING
                                  else "cancel_capture"))
        for widget, action in ((self._capture, "capture"), (self._upload, "upload"),
                               (self._cancel, "cancel")):
            self._enable(widget, actions[action])
            if action != "capture":
                widget.setVisible(actions[action][0])

    def _choose_camera_package(self, folder):
        title = text("choose_camera_folder" if folder else "choose_camera_manifest")
        dialog = _CameraPicker(self, title, folder)
        try:
            if qt_compat.dialog_exec(dialog):
                self.controller.import_shot_package(dialog.selectedFiles()[0], dialog.prepared)
        finally:
            dialog.deleteLater()

    def _render_camera(self, state):
        camera = state["camera_import"]
        self._sequence.set_full_text(camera.get("sequence_name") or text("camera_list_empty"))
        segments = camera.get("segments", ())
        self._cuts.set_segments(segments)
        self._cuts.setVisible(bool(segments))
        for field, value in ((self._camera_range, camera_range_text(camera)),
                             (self._camera_imported, camera_import_time_text(camera))):
            field.setText(value)
            field.setVisible(bool(value))
        actions = state["actions"]
        self._enable(self._import_camera, actions["import_camera"])
        self._enable(self._update_camera, actions["update_camera"])
        if self._update_camera.isEnabled():
            self._update_camera.setToolTip(text("camera_update_help"))
        sequence = state["sequence"]
        preview = sequence["camera_preview"]
        self._apply_camera.setVisible(bool(preview))
        self._cancel_camera.setVisible(bool(preview))
        self._update_camera.setVisible(not preview)
        self._import_camera.setVisible(not preview)
        notice = preview or (text("camera_waiting") if sequence["camera_pending"] else
                  text("camera_changed") if sequence["camera_update_available"] else "")
        if self._camera_notice.toPlainText() != notice:
            self._camera_notice.setPlainText(notice)
        self._camera_notice.setVisible(bool(notice))
        for widget in (self._toggle_scene, self._remove_scene):
            widget.setVisible(actions["imported_scene"][0])
        self._toggle_scene.setText(text("hide_imported_scene" if camera.get("scene_visible")
                                        else "show_imported_scene"))

        diagnosis = state["camera_diagnostic"]
        if diagnosis.get("operation") in ("camera_import", "camera_scene_remove", "camera_scene_visibility"):
            result = diagnostic_result(diagnosis)
            tone = {"failure": "coral", "warning": "amber"}.get(diagnosis["outcome"], "dim")
        else:
            result = "\n".join(filter(None, (camera_retained_text(camera.get("retained_shots")),
                                             camera_quality_text(camera))))
            tone = "amber" if camera_checkpoint_warning(camera) else "dim"
        if self._camera_result.toPlainText() != result:
            self._camera_result.setPlainText(result)
        self._camera_result.setVisible(bool(result))
        refresh_style(self._camera_result, "tone", tone)
        self._level.set_full_text(sequence["level"] or "—")
        self._sublevels.set_full_text("、".join(sequence["sublevels"]) or "—")
        self._ue_sequence.set_full_text(sequence["sequence_name"] or "—")
        self._ue_sequence.setToolTip(sequence["sequence_path"] or sequence["sequence_name"])
        self._stand_in.set_full_text(sequence["target"] or "—")
        switching = sequence.get("switching")
        cached = state["mode"] == CACHED_MODE and sequence.get("cache_follow_supported")
        self._start_sequence.setText(text("switch_sequence" if cached else "start_sequence"))
        self._stop_sequence.setText(text("switch_cancel" if switching else "stop_sequence"))
        status = sequence["message"]
        if not sequence["pending"] and not sequence["enabled"]:
            if not actions["start_sequence"][0]:
                status = actions["start_sequence"][1]
            elif cached:
                status = status + "\n" + text("switch_before")
        self._sequence_status.setText(status)
        refresh_style(self._sequence_status, "tone", "amber" if sequence["code"] else
                      "mint" if sequence["enabled"] else "dim")
        self._enable(self._start_sequence, actions["start_sequence"])
        self._enable(self._stop_sequence, actions["stop_sequence"])

    def _render_diagnostics(self, state):
        diagnosis = state["diagnostic"]
        if self._recent_data != diagnosis:
            self._recent_data = diagnosis
            self._recent.setPlainText(diagnostic_result(diagnosis))
            refresh_style(self._recent_card, "severity", diagnosis.get("outcome", ""))
        difference = state["connection_difference"]
        self._difference.set_full_text(
            difference["difference_summary"] if difference else text("no_connection_difference"))
        metrics = state["metrics"]
        budget = 1000.0 / state["fps"] if state["fps"] else None
        maya = metrics.get("stages", {}).get("sample_total", {})
        for (meter, field), ms in zip(self._perf, (maya.get("latest_ms"), metrics.get("ue_apply_ms"))):
            field.setText(metric_value(ms, " ms"))
            meter.set_measurement(ms, budget)
        self._perf_extra.setText(text("quick_performance").format(
            metric_value(metrics.get("sent_hz"), " Hz", 0),
            metric_value(metrics.get("replaced_frames"), text("frame_unit"), 0),
            metric_value(metrics.get("ue_editor_fps"), " fps", 0), metric_value(budget, " ms")))
        self._check(self._popups, state["settings"].show_popups)

    def show_diagnostics(self):
        if self._details is None:
            self._details = DiagnosticWindow(self, self._details_closed)
            self._details.setObjectName(DIAGNOSTIC_WINDOW_NAME)
        self._details.refresh(self.controller.snapshot())
        self._details.show()
        self._details.raise_()
        self._details.activateWindow()
        return self._details

    def _details_closed(self, window):
        if self._details is window:
            self._details = None

    def _show_legal(self):
        dialog = QtWidgets.QMessageBox(self)
        dialog.setWindowTitle(LEGAL_TITLE)
        dialog.setText(legal_text(__version__))
        dialog.addButton(text("close"), QtWidgets.QMessageBox.AcceptRole)
        qt_compat.dialog_exec(dialog)

    def _interact(self, kind, data):
        if kind == "choose_enum":
            return self._choose_outfit_attribute(data)
        if kind == "replace_role":
            original, candidate = data
            dialog = named(QtWidgets.QMessageBox(self), "replaceRoleDialog")
            dialog.setWindowTitle(text("connect"))
            dialog.setTextFormat(Qt.PlainText)
            dialog.setText(text("replace_role_question").format(original, candidate))
            change = dialog.addButton(text("replace_role").format(candidate.rsplit("|", 1)[-1]),
                                      QtWidgets.QMessageBox.AcceptRole)
            cancel = dialog.addButton(text("cancel"), QtWidgets.QMessageBox.RejectRole)
            dialog.setDefaultButton(cancel)
            dialog.setEscapeButton(cancel)
            try:
                qt_compat.dialog_exec(dialog)
                return dialog.clickedButton() is change
            finally:
                dialog.deleteLater()
        if kind == "import_camera_scene":
            dialog = named(QtWidgets.QMessageBox(self), "importCameraSceneDialog")
            dialog.setWindowTitle(text("camera_import_operation"))
            dialog.setTextFormat(Qt.PlainText)
            dialog.setText(data + "\n\n" + text("camera_scene_question"))
            camera = dialog.addButton(text("camera_scene_only"), QtWidgets.QMessageBox.AcceptRole)
            scene = dialog.addButton(text("camera_scene_apply"), QtWidgets.QMessageBox.DestructiveRole)
            cancel = dialog.addButton(text("cancel"), QtWidgets.QMessageBox.RejectRole)
            dialog.setDefaultButton(camera)
            dialog.setEscapeButton(cancel)
            try:
                qt_compat.dialog_exec(dialog)
                if dialog.clickedButton() is scene:
                    return "scene"
                if dialog.clickedButton() is camera:
                    return "camera"
                return None
            finally:
                dialog.deleteLater()
        if kind == "remove_imported_scene":
            dialog = named(QtWidgets.QMessageBox(self), "removeImportedSceneDialog")
            dialog.setWindowTitle(text("remove_imported_scene"))
            dialog.setText(text("remove_imported_scene_question"))
            remove = dialog.addButton(text("remove_imported_scene"), QtWidgets.QMessageBox.DestructiveRole)
            cancel = dialog.addButton(text("cancel"), QtWidgets.QMessageBox.RejectRole)
            dialog.setDefaultButton(cancel)
            dialog.setEscapeButton(cancel)
            try:
                qt_compat.dialog_exec(dialog)
                return dialog.clickedButton() is remove
            finally:
                dialog.deleteLater()
        self._show_popup(kind, data)
        return None

    def _choose_outfit_attribute(self, candidates):
        if len(candidates) > 5:
            dialog = QtWidgets.QInputDialog(self)
            dialog.setWindowTitle(text("choose_outfit_attribute"))
            dialog.setLabelText(text("multiple_outfit_attributes"))
            dialog.setComboBoxItems(candidates)
            dialog.setOkButtonText(text("ok"))
            dialog.setCancelButtonText(text("cancel"))
            return dialog.textValue() if qt_compat.dialog_exec(dialog) else None

        dialog = QtWidgets.QDialog(self)
        dialog.setWindowTitle(text("choose_outfit_attribute"))
        dialog.setWindowFlag(Qt.WindowContextHelpButtonHint, False)
        layout = QtWidgets.QVBoxLayout(dialog)
        layout.addWidget(label(text("multiple_outfit_attributes")))
        chosen = candidates[0]

        def choose(value):
            nonlocal chosen
            chosen = value

        options = Segments(
            [(value, "", value) for value in candidates], choose)
        options.select(chosen)
        layout.addWidget(options)
        buttons = QtWidgets.QDialogButtonBox()
        buttons.addButton(text("ok"), QtWidgets.QDialogButtonBox.AcceptRole)
        buttons.addButton(text("cancel"), QtWidgets.QDialogButtonBox.RejectRole)
        buttons.accepted.connect(dialog.accept)
        buttons.rejected.connect(dialog.reject)
        layout.addWidget(buttons)
        return chosen if qt_compat.dialog_exec(dialog) else None

    def _show_popup(self, kind, diagnostic):
        info = QtWidgets.QMessageBox(self)
        info.setWindowTitle(text("connection_warning") if kind == "warning" else text("connection_problem"))
        info.setIcon(QtWidgets.QMessageBox.Warning)
        info.setTextFormat(Qt.PlainText)
        info.setText(diagnostic_dialog_text(diagnostic))
        info.setProperty("diagnosticCode", diagnostic.get("code"))
        info.setAttribute(Qt.WA_DeleteOnClose)
        details = info.addButton(text("view_full_diagnostics"), QtWidgets.QMessageBox.ActionRole)
        details.clicked.connect(self.show_diagnostics)
        if diagnostic.get("duplicate_paths"):
            select = info.addButton(text("select_duplicates"), QtWidgets.QMessageBox.ActionRole)
            select.clicked.connect(self.controller.select_duplicate_bones)
        accept = info.addButton(text("ok"), QtWidgets.QMessageBox.AcceptRole)
        info.setDefaultButton(accept)
        info.setEscapeButton(accept)
        self._message_boxes.add(info)
        info.finished.connect(lambda _: self._message_boxes.discard(info))
        info.open()

    def keyPressEvent(self, event):
        if event.key() == Qt.Key_Escape:
            self.close()
        else:
            super().keyPressEvent(event)

    def closeEvent(self, event):
        if not self._closing:
            self._closing = True
            self._refresh.stop()
            if self._details is not None:
                self._details.close()
            for popup in tuple(self._message_boxes):
                popup.close()
            self._unsubscribe()
            self.controller.close()
            self._on_close(self)
        super().closeEvent(event)

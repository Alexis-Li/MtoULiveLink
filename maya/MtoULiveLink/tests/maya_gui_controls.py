"""Qt controls and resource observations shared by the Maya GUI checks."""

MAIN = "MtoULiveLinkWindow"
DIAGNOSTICS = "MtoULiveLinkDiagnosticWindow"
CONNECTION, PREVIEW, CAMERA, DIAGNOSTIC_PAGE = range(4)


def observe_dialogs(report):
    """Record each Show, including non-activating message boxes, without accepting native prompts."""
    from mtou_livelink.qt_compat import QtCore, QtWidgets, isValid

    class Observer(QtCore.QObject):
        def eventFilter(self, dialog, event):
            if (event.type() == QtCore.QEvent.Show and isinstance(dialog, QtWidgets.QDialog)
                    and dialog.objectName() not in (MAIN, DIAGNOSTICS)
                    and (isinstance(dialog, QtWidgets.QMessageBox) or dialog.isModal())):
                report(dialog)
                if isinstance(dialog, QtWidgets.QMessageBox) and dialog.property("diagnosticCode"):
                    QtCore.QTimer.singleShot(0, lambda: acknowledge(dialog))
            return False

    def acknowledge(dialog):
        if not isValid(dialog) or not dialog.isVisible():
            return
        owner = dialog.parentWidget()
        button = dialog.defaultButton()
        if (owner is not None and owner.objectName() == MAIN and button is not None
                and dialog.buttonRole(button) == QtWidgets.QMessageBox.AcceptRole):
            button.click()

    observer = Observer()
    QtWidgets.QApplication.instance().installEventFilter(observer)
    return observer


def windows(name, visible_only=True):
    """Find named plugin windows without wrapping unrelated Maya widgets."""
    from mtou_livelink.qt_compat import QtWidgets, maya_main_window

    owner = maya_main_window()
    if owner is None:
        return []
    return [window for window in owner.findChildren(QtWidgets.QWidget, name)
            if window.isWindow() and (window.isVisible() or not visible_only)]


def control(parent, name):
    from mtou_livelink.qt_compat import QtWidgets

    widget = parent.findChild(QtWidgets.QWidget, name)
    if widget is None:
        raise AssertionError("missing Qt control " + name)
    return widget


def exercise_header(panel, capture=None):
    """Render the takeover / cache / follow sequence on the visible panel."""
    from mtou_livelink.qt_compat import QtCore, QtWidgets

    changed = []

    class WatchStyle(QtCore.QObject):
        def eventFilter(self, widget, event):
            if event.type() in (QtCore.QEvent.StyleChange, QtCore.QEvent.FontChange):
                changed.append((widget.objectName(), event.type()))
            return False

    watcher = WatchStyle()
    marks = (panel._from, panel._toward)
    watched = [child for mark in marks for child in (mark, *mark.findChildren(QtWidgets.QLabel))]
    holder = control(panel, "beamRate").parentWidget()
    readouts = [w for w in holder.findChildren(QtWidgets.QLabel)
                if w.objectName() in ("beamRate", "beamMode")]
    watched.extend(readouts)
    for widget in watched:
        widget.installEventFilter(watcher)

    def check_readout(expected, timed):
        rate, = [w for w in readouts if w.isVisible()]
        assert rate.font().pixelSize() == (15 if timed else 21)
        assert panel._beam_unit.isVisible() == (not timed)
        # Deliver nested layout requests from the readout outwards before grabbing.
        # A full event loop would let the live refresh timer replace the test state.
        parent = rate.parentWidget()
        while parent is not None:
            QtCore.QCoreApplication.sendPostedEvents(parent, QtCore.QEvent.LayoutRequest)
            if parent is panel:
                break
            parent = parent.parentWidget()
        assert rate.isVisible() and rate.text() == expected, (rate.text(), expected)
        needed = rate.fontMetrics().horizontalAdvance(expected)
        available = rate.contentsRect().width()
        assert available >= needed, (expected, available, needed)

    def check_mark(mark, letter, tip, colors):
        assert mark.isVisible() and mark.size() == QtCore.QSize(38, 38)
        assert mark.toolTip() == tip
        image = mark.grab().toImage()
        face, = [w for w in watched if isinstance(w, QtWidgets.QLabel)
                 and w.isVisible() and (w is mark or mark.isAncestorOf(w))]
        assert face.text() == letter and face.font().bold() and face.font().pixelSize() == 15
        foreground = face.palette().color(face.foregroundRole()).name()
        border = image.pixelColor(image.width() // 2, 0).name()
        background = image.pixelColor(image.width() // 8, image.height() // 2).name()
        assert (foreground, border) == colors, (letter, foreground, border, colors)
        assert background == "#26282b", (letter, background)

    dim = ("#9aa1a9", "#3b3f44")
    live = ("#3ddc97", "#3b3f44")
    owner = ("#3ddc97", "#3ddc97")
    states = {
        "idle": ("idle", "realtime", "maya", "", "—", dim, dim),
        "realtime": ("connected", "realtime", "maya", "实时", "—", live, dim),
        "sequence": ("connected", "sequence", "maya", "Sequence 联动", "Maya 控制时间", owner, dim),
        "cached": ("connected", "cached", "unreal", "缓存播放", "UE 播放", dim, owner),
    }
    baseline = panel.controller.snapshot()
    saved = set()
    try:
        for name in ("idle", "realtime", "sequence", "realtime", "sequence",
                     "realtime", "cached", "realtime", "sequence"):
            connection, mode, authority, title, readout, maya, unreal = states[name]
            panel.render(dict(baseline, connection=connection, mode=mode, authority=authority))
            assert not changed, ("header style or font reset during " + name, changed)
            check_readout(readout, mode != "realtime")
            assert control(panel, "timeAuthority").text() == title
            check_mark(marks[0], "M", "Maya", maya)
            check_mark(marks[1], "U", "Unreal", unreal)
            if capture and name not in saved:
                capture(name, marks[0].parentWidget())
                saved.add(name)
    finally:
        for widget in watched:
            widget.removeEventFilter(watcher)
        panel.render(baseline)


def page(panel, index):
    tabs = control(panel, "panelTabs")
    tabs.setCurrentIndex(index)
    if tabs.currentIndex() != index:
        raise AssertionError(f"could not show panel tab {index}")


def click(panel, name):
    button = control(panel, name)
    if not button.isVisible() or not button.isEnabled():
        raise AssertionError(f"{name} is unavailable: {button.toolTip()}")
    button.click()


def set_checked(panel, name, value):
    if control(panel, name).isChecked() != value:
        click(panel, name)
    assert control(panel, name).isChecked() == value, name


def set_capture_range(panel, start, end):
    page(panel, PREVIEW)
    set_checked(panel, "rangeCustom", True)
    start_field = control(panel, "rangeStart")
    fields = ((start_field, int(start)), (control(panel, "rangeEnd"), int(end)))
    if end >= start_field.value():
        fields = tuple(reversed(fields))
    for field, value in fields:
        field.setValue(value)
        field.editingFinished.emit()


def save_image(widget, path):
    shot = widget.grab()
    if shot.isNull() or not shot.save(str(path)):
        raise RuntimeError(f"could not save screenshot {path}")
    return {"window": widget.objectName(), "path": str(path),
            "size": [widget.width(), widget.height()]}


class CallbackCensus:
    """Observe the tools' Maya callback IDs at registration and removal."""

    _families = ("MSceneMessage", "MTimerMessage", "MEventMessage", "MNodeMessage",
                 "MDGMessage", "MMessage")

    def __init__(self, open_maya):
        self._open_maya = open_maya
        self.live = {}

    @classmethod
    def install(cls):
        from mtou_livelink import mayaapi

        if not isinstance(mayaapi.om, cls):
            mayaapi.om = cls(mayaapi.om)
        return mayaapi.om

    def __getattr__(self, name):
        family = getattr(self._open_maya, name)
        return _CountedMessages(family, name, self.live) if name in self._families else family


class _CountedMessages:
    def __init__(self, real, family, live):
        self._real = real
        self._family = family
        self._live = live

    def __getattr__(self, name):
        method = getattr(self._real, name)
        if name.startswith("add") and callable(method):
            def add(*args, **kwargs):
                callback_id = method(*args, **kwargs)
                self._live[callback_id] = self._family
                return callback_id

            return add
        if name in ("removeCallback", "removeCallbacks") and callable(method):
            def remove(ids, *args, **kwargs):
                result = method(ids, *args, **kwargs)
                for callback_id in (ids if name == "removeCallbacks" else [ids]):
                    self._live.pop(callback_id, None)
                return result

            return remove
        return method

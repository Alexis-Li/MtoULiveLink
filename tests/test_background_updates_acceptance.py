"""Regressions for ordinary-host observations and the shared Maya driver commands."""

import ast
from collections import Counter
from contextlib import contextmanager
import importlib.util
import itertools
import json
import math
from pathlib import Path
import sys
import tempfile
import time
import traceback
import types
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "background_updates_acceptance.py"
DRIVER = ROOT / "maya" / "MtoULiveLink" / "tests" / "maya_gui_driver.py"
SPEC = importlib.util.spec_from_file_location("background_updates_acceptance", TOOL)
acceptance = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(acceptance)


def snapshot(connected=False, background=True):
    return {"automation_testing": False, "unattended": False,
            "foreground": not background, "has_focus": not background,
            "throttle_cpu_when_not_foreground": True, "connected": connected,
            "owner_cpu_delegate_count": int(connected),
            "should_throttle_cpu_usage": background and not connected,
            "viewports": [{"realtime": connected, "base_realtime": False}]}


def closure_value(function, name):
    return dict(zip(function.__code__.co_freevars, function.__closure__))[name].cell_contents


@contextmanager
def editor_driver():
    api = mock.Mock()
    actors = mock.Mock()
    editor = mock.Mock()
    levels = mock.Mock()
    api.get_editor_subsystem.side_effect = {
        api.EditorActorSubsystem: actors, api.UnrealEditorSubsystem: editor,
        api.LevelEditorSubsystem: levels}.__getitem__
    frame = itertools.count()
    api.SystemLibrary.get_frame_count.side_effect = lambda: next(frame)
    api.SystemLibrary.get_engine_version.return_value = "5.7.4"
    api.SystemLibrary.is_valid.side_effect = bool
    actor = actors.spawn_actor_from_object.return_value
    actor.get_path_name.return_value = "/Temp/Untitled.Actor"
    actor.get_components_by_class.return_value = []
    world = [mock.Mock(name="initial_world")]
    editor.get_editor_world.side_effect = lambda: world[0]

    def new_blank_map(save_existing_map):
        world[0] = mock.Mock(name="replacement_world")
        return world[0]

    api.EditorLoadingAndSavingUtils.new_blank_map.side_effect = new_blank_map
    fixture = {"primary_mesh": "/Game/Body", "display_bones": {"/Game/Body": ["pelvis"]}}
    command, published, displays, measurements = {}, {}, [], {}

    def read(path):
        if str(path) == "run.json":
            return {"fixture": "fixture.json", "evidence": "evidence"}
        if str(path) == "fixture.json":
            return fixture
        if Path(path).name == "editor-command.json":
            return command
        return {"actors": [{"actor": actor.get_path_name(), "displays": displays}]}

    def write(path, value):
        if Path(path).name == "editor-state.json":
            published.clear()
            published.update(json.loads(json.dumps(value)))
        elif Path(path).name == "motion.json":
            measurements.update(value)

    # Restoring os.environ in place loses empty variables in Windows child processes.
    with mock.patch.dict(sys.modules, {"unreal": api}), mock.patch.object(
            acceptance.os, "environ", dict(acceptance.os.environ, MTOU_BACKGROUND_RUN="run.json")
    ), mock.patch.object(
            acceptance, "read_json", side_effect=read), mock.patch.object(
            acceptance, "write_json", side_effect=write):
        acceptance.editor_main()
        tick = api.register_slate_post_tick_callback.call_args[0][0]
        sequence = itertools.count(1)

        def send(action, **fields):
            command.update(id=next(sequence), action=action, **fields)
            tick(0.01)
            return published

        yield types.SimpleNamespace(api=api, actors=actors, editor=editor, levels=levels,
                                    actor=actor, world=world, fixture=fixture, displays=displays,
                                    tick=tick, send=send, measurements=measurements)


def run_pose_oracle(fixture, shown):
    run = next(node for node in ast.parse(TOOL.read_text(encoding="utf-8")).body
               if isinstance(node, ast.FunctionDef) and node.name == "run")
    oracle = next(node for node in ast.walk(run) if isinstance(node, ast.FunctionDef) and node.name == "oracle")
    namespace = dict(vars(acceptance), fixture=fixture, out=Path("unused"),
                     required_meshes=Counter([fixture["primary_mesh"]] + [part["mesh"] for part in fixture.get("parts", [])]),
                     connected={"display_change_hz": dict.fromkeys(shown, 20)},
                     maya=types.SimpleNamespace(pid=42), foreground_pid=lambda: 42,
                     summary={"oracles": []}, write_json=mock.Mock(),
                     maya_box=mock.Mock(), editor_box=mock.Mock())
    namespace["maya_box"].send.return_value = {"snapshot": {"joints": {"pelvis": {"world": [1, 3, 2]}}}}
    namespace["editor_box"].send.return_value = {"pose": shown}
    exec(compile(ast.Module(body=[oracle], type_ignores=[]), str(TOOL), "exec"), namespace)
    namespace["oracle"]("background_connected")
    return namespace["summary"]["oracles"]


def display_pose(mesh, visible=True, registered=True):
    return {"mesh": mesh, "visible": visible, "registered": registered,
            "bones": {"pelvis": [1, 2, 3, 0, 0, 0, 1]}}


def motion_measurement(shown):
    data = {"before": {}, "after": {}, "samples": []}
    for index in range(3):
        poses = json.loads(json.dumps(shown))
        for row in poses.values():
            row["bones"]["pelvis"][0] += index
        data["samples"].append({"seconds": index * 0.05, "frame": index * 3,
                                "foreground_pid": 42, "preference": True, "poses": poses})
    return data


class BackgroundAcceptanceTests(unittest.TestCase):
    def test_editor_records_its_own_measurement_bounds(self):
        with editor_driver() as driver, mock.patch.object(acceptance, "foreground_pid", return_value=42):
            driver.send("begin", name="motion")
            driver.tick(0.01)
            driver.send("end")
            data = driver.measurements
            self.assertLessEqual(data["started_seconds"], data["samples"][0]["seconds"])
            self.assertLess(data["samples"][-1]["seconds"], data["stopped_seconds"])

    def test_producer_cadence_uses_full_editor_window_without_warmup_or_tail(self):
        data = {"stage": "motion", "started_seconds": 10, "stopped_seconds": 18}
        motion = {"stage": "motion", "started_seconds": 9, "stopped_seconds": 19, "samples": [
            {"frame": frame, "seconds": seconds}
            for frame, seconds in zip((300, 301, 302, 303, 300, 301), (9.1, 10, 13, 15, 18, 18.8))]}
        self.assertEqual({"producer_samples": 3, "producer_hz": 3 / 8},
                         acceptance.summarize_producer(motion, [300, 304], data))

    def test_producer_rejects_missing_out_of_order_or_untimed_samples(self):
        data = {"stage": "motion", "started_seconds": 10, "stopped_seconds": 18}
        motion = {"stage": "motion", "started_seconds": 9, "stopped_seconds": 19}
        for rows, error in (([], "No Maya producer"), ([(300, 9.1), (301, 18)], "No Maya producer"),
                            ([(301, 12)], "sequence"), ([(300, 12), (302, 13)], "sequence"),
                            ([(300, 12), (301, 13), (300, 14)], "sequence"),
                            ([(300, 12), (301, 11)], "monotonic"), ([(300, 12), (301, 12)], "monotonic"),
                            ([(300, math.nan)], "monotonic"), ([(300, 19.1)], "monotonic")):
            with self.subTest(rows=rows), self.assertRaisesRegex(RuntimeError, error):
                acceptance.summarize_producer(dict(motion, samples=[{"frame": frame, "seconds": seconds}
                                                                   for frame, seconds in rows]), [300, 304], data)
        motion["samples"] = [{"frame": 300, "seconds": 11}]
        for overrides, error in (({"stopped_seconds": None}, "cover"), ({"started_seconds": 11}, "cover"),
                                 ({"stopped_seconds": 17}, "cover"), ({"stage": "other"}, "stage")):
            with self.subTest(overrides=overrides), self.assertRaisesRegex(RuntimeError, error):
                acceptance.summarize_producer(dict(motion, **overrides), [300, 304], data)

    def test_preparation_acknowledges_every_measured_motion_frame(self):
        box = mock.Mock()
        box.send.side_effect = lambda action, frame: {"time_evaluated": {"frame": frame, "seconds": frame / 10}}
        prepared = acceptance.prepare_motion(box, [300, 304])
        self.assertEqual([300, 301, 302, 303], [row["frame"] for row in prepared])
        self.assertEqual([mock.call("time", frame=frame) for frame in range(300, 304)], box.send.call_args_list)
        box.send.side_effect = None
        box.send.return_value = {"time_evaluated": {"frame": 299}}
        with self.assertRaisesRegex(RuntimeError, "preparation frame"):
            acceptance.prepare_motion(box, [300, 304])

    def test_performance_preferences_observe_persisted_changes_and_keep_full_file_hashes(self):
        with tempfile.TemporaryDirectory() as directory, mock.patch.object(
                acceptance.os, "environ", dict(acceptance.os.environ, LOCALAPPDATA=directory)):
            root = Path(directory) / "UnrealEngine/5.7/Saved/Config/WindowsEditor"
            root.mkdir(parents=True)
            path = root / "EditorSettings.ini"
            content = ("[/Script/UnrealEd.EditorPerformanceSettings]\n"
                       "bThrottleCPUWhenNotForeground=False\n"
                       "[/Script/UnrealEd.EditorSettings]\nLastOpenTime=first\n")
            path.write_text(content, encoding="utf-8-sig")
            before = acceptance.performance_preferences()
            hashes = acceptance.settings_hashes()
            path.write_text(content.replace("first", "second"), encoding="utf-8-sig")
            self.assertEqual(before, acceptance.performance_preferences())
            self.assertNotEqual(hashes, acceptance.settings_hashes())
            path.write_text(content.replace("=False", "=True"), encoding="utf-8-sig")
            self.assertNotEqual(before, acceptance.performance_preferences())
            path.write_text("[/Script/UnrealEd.EditorSettings]\nLastOpenTime=first\n", encoding="utf-8-sig")
            self.assertNotEqual(before, acceptance.performance_preferences())
            path.unlink()
            self.assertNotEqual(before, acceptance.performance_preferences())
            path.write_text(content, encoding="utf-8-sig")
            (root / "EditorPerProjectUserSettings.ini").write_text(content, encoding="utf-8")
            self.assertNotEqual(before, acceptance.performance_preferences())

    def test_close_world_replaces_unsaved_map_repeatedly_in_one_host(self):
        with editor_driver() as driver:
            for unused in range(2):
                driver.send("place")
                previous = driver.world[0]
                state = driver.send("close_world")
                self.assertFalse(state["errors"])
                self.assertIsNot(previous, driver.world[0])
                self.assertIsNone(closure_value(driver.tick, "actor"))
            self.assertEqual([mock.call(False), mock.call(False)],
                             driver.api.EditorLoadingAndSavingUtils.new_blank_map.call_args_list)
            driver.levels.new_level.assert_not_called()

    def test_close_world_failure_keeps_actor_and_does_not_acknowledge_success(self):
        # NewBlankMap returns World or None. Unlike NewLevel it has no bool result.
        for failure in ("none", "unchanged", "different_current_world"):
            with self.subTest(failure=failure), editor_driver() as driver:
                driver.send("place")
                operation = driver.api.EditorLoadingAndSavingUtils.new_blank_map
                operation.side_effect = None
                operation.return_value = {"none": None, "unchanged": driver.world[0],
                                          "different_current_world": mock.Mock(name="unadopted_world")}[failure]
                # The former saved-map operation could fail without replacing the world.
                driver.levels.new_level.return_value = False
                state = driver.send("close_world")
                self.assertEqual(1, state["ack"])
                self.assertRegex("\n".join(state["errors"]), "World replacement failed.*editor log")
                self.assertIs(driver.actor, closure_value(driver.tick, "actor"))

    def test_stable_pose_oracle_rejects_configured_part_missing_from_every_observation(self):
        fixture = {"primary_mesh": "/Game/Body", "parts": [{"name": "Coat", "mesh": "/Game/Coat"}],
                   "oracle_frames": [10], "world_tolerance_cm": 0.1}
        shown = {"Primary": {"mesh": "/Game/Body.Body", "visible": True, "registered": True,
                             "bones": {"pelvis": [1, 2, 3, 0, 0, 0, 1]}}}
        with self.assertRaisesRegex(RuntimeError, "Display mesh counts.*Coat"):
            run_pose_oracle(fixture, shown)

    def test_connected_measurement_rejects_missing_part_even_when_all_observations_agree(self):
        fixture = {"primary_mesh": "/Game/Body", "parts": [{"name": "Coat", "mesh": "/Game/Coat"}]}
        data = motion_measurement({"Primary": display_pose("/Game/Body.Body")})
        # Both old cadence inputs could agree on just Primary and pass.
        old_summary = acceptance.summarize(data, 42)
        old_summary["producer_hz"] = 20
        limits = {"connected_min_hz": 20, "reference_ratio_min": 0.9,
                  "producer_min_hz": 5, "pose_ratio_min": 0.9}
        acceptance.check_connected_cadence(old_summary, old_summary, {"frame_hz": 3}, limits)
        with self.assertRaisesRegex(RuntimeError, "Display mesh counts.*Coat"):
            acceptance.summarize(data, 42, acceptance.required_display_meshes(fixture))

    def test_connected_measurement_and_oracle_require_visibility_and_registration(self):
        fixture = {"primary_mesh": "/Game/Body", "oracle_frames": [10], "world_tolerance_cm": 0.1}
        required = acceptance.required_display_meshes(fixture)
        for field in ("visible", "registered"):
            with self.subTest(field=field):
                shown = {"Primary": display_pose("/Game/Body.Body")}
                data = motion_measurement(shown)
                data["samples"][1]["poses"]["Primary"][field] = False
                with self.assertRaisesRegex(RuntimeError, "must be visible and registered"):
                    acceptance.summarize(data, 42, required)
                shown["Primary"][field] = False
                with self.assertRaisesRegex(RuntimeError, "must be visible and registered"):
                    run_pose_oracle(fixture, shown)

    def test_fixture_mesh_identities_and_duplicate_part_counts_apply_to_both_oracles(self):
        fixture = {"primary_mesh": "/Game/Body", "parts": [
            {"name": "Left", "mesh": "/Game/Coat"}, {"name": "Right", "mesh": "/Game/Coat"}],
            "oracle_frames": [10], "world_tolerance_cm": 0.1}
        required = acceptance.required_display_meshes(fixture)
        self.assertEqual(Counter({"/Game/Body": 1, "/Game/Coat": 2}), required)
        for coat_meshes in (("/Game/Coat.Coat",), ("/Game/Coat.Coat", "/Game/Other.Other")):
            with self.subTest(coat_meshes=coat_meshes):
                shown = {"Primary": display_pose("/Game/Body.Body")}
                shown.update({"Part%s" % index: display_pose(mesh) for index, mesh in enumerate(coat_meshes)})
                with self.assertRaisesRegex(RuntimeError, "Display mesh counts"):
                    acceptance.summarize(motion_measurement(shown), 42, required)
                with self.assertRaisesRegex(RuntimeError, "Display mesh counts"):
                    run_pose_oracle(fixture, shown)

    def test_single_primary_and_complete_repeated_mesh_composition_pass_both_oracles(self):
        for part_count in (0, 2):
            with self.subTest(part_count=part_count):
                fixture = {"primary_mesh": "/Game/Body", "parts": [
                    {"name": "Part%s" % index, "mesh": "/Game/Coat"} for index in range(part_count)],
                    "oracle_frames": [10], "world_tolerance_cm": 0.1}
                shown = {"Primary": display_pose("/Game/Body.Body")}
                shown.update({"Part%s" % index: display_pose("/Game/Coat.Coat") for index in range(part_count)})
                value = acceptance.summarize(motion_measurement(shown), 42, acceptance.required_display_meshes(fixture))
                self.assertEqual(set(shown), set(value["display_change_hz"]))
                self.assertEqual(0, run_pose_oracle(fixture, shown)[0]["observations"][0]["max_world_error_cm"])

    def test_poses_preserves_mesh_and_bad_display_status_before_reading_bones(self):
        with editor_driver() as driver:
            components = []
            for name, visible, registered in (("Primary", True, True), ("Invisible", False, True),
                                               ("Unregistered", True, False)):
                component = mock.Mock()
                component.get_name.return_value = name
                component.get_skeletal_mesh_asset.return_value.get_path_name.return_value = "/Game/Body.Body"
                component.get_bone_index.return_value = 0
                component.get_bone_transform.return_value = types.SimpleNamespace(
                    translation=types.SimpleNamespace(x=1, y=2, z=3),
                    rotation=types.SimpleNamespace(x=0, y=0, z=0, w=1))
                components.append(component)
                driver.displays.append({"component": name, "visible": visible, "registered": registered})
            driver.actor.get_components_by_class.return_value = components
            state = driver.send("place")
            self.assertFalse(state["errors"])
            shown = state["displays"]
            self.assertEqual({"Primary", "Invisible", "Unregistered"}, set(shown))
            self.assertFalse(shown["Invisible"]["visible"])
            self.assertFalse(shown["Unregistered"]["registered"])
            for component in components[1:]:
                component.get_bone_transform.assert_not_called()
            self.assertEqual("/Game/Body.Body", shown["Unregistered"]["mesh"])
            self.assertTrue(shown["Primary"]["registered"])
            self.assertIn("pelvis", shown["Primary"]["bones"])

    def test_localized_main_window_ignores_untitled_helper_and_smaller_windows(self):
        windows = [(101, "", 4000000), (102, "BackgroundHost - 虚幻编辑器", 2000000),
                   (103, "Output", 80000)]
        self.assertEqual(102, acceptance.largest_titled_window(windows, 42))
        with self.assertRaisesRegex(RuntimeError, "Cannot identify"):
            acceptance.largest_titled_window([(1, "A", 10), (2, "B", 10)], 42)

    def test_launcher_has_no_focus_or_input_mutation_calls(self):
        forbidden = {"SetForegroundWindow", "ShowWindow", "SetActiveWindow", "SwitchDesktop",
                     "keybd_event", "mouse_event", "SendInput", "AttachThreadInput"}
        calls = {node.func.attr for node in ast.walk(ast.parse(TOOL.read_text(encoding="utf-8")))
                 if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)}
        self.assertFalse(calls & forbidden)

    def test_startup_requests_nonactivating_window_and_records_owned_process(self):
        fake_subprocess = types.SimpleNamespace(
            STARTUPINFO=lambda: types.SimpleNamespace(), STARTF_USESHOWWINDOW=1,
            CREATE_NO_WINDOW=0x08000000, STDOUT=-2, Popen=mock.Mock())
        owned = []
        with tempfile.TemporaryDirectory() as directory, mock.patch.object(acceptance, "subprocess", fake_subprocess):
            process = acceptance.start_host(["host"], {"test": "env"}, Path(directory) / "log", owned)
        options = fake_subprocess.Popen.call_args[1]
        self.assertEqual(4, options["startupinfo"].wShowWindow)
        self.assertEqual(0x81, options["startupinfo"].dwFlags)
        self.assertEqual([process], owned)

    def test_snapshot_requires_real_engine_focus_and_owned_recovery(self):
        acceptance.check_snapshot(snapshot(), False, True)
        acceptance.check_snapshot(snapshot(True), True, True)
        acceptance.check_snapshot(snapshot(True, False), True, False)
        for field, bad in (("foreground", True), ("has_focus", True),
                           ("automation_testing", True), ("unattended", True),
                           ("throttle_cpu_when_not_foreground", False),
                           ("owner_cpu_delegate_count", 1)):
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                acceptance.check_snapshot(dict(snapshot(), **{field: bad}), False, True)
        bad = snapshot()
        bad["viewports"][0]["base_realtime"] = True
        acceptance.check_snapshot(bad, False, True)
        bad["viewports"][0].pop("base_realtime")
        with self.assertRaisesRegex(RuntimeError, "not observed"):
            acceptance.check_snapshot(bad, False, True)

    def test_summary_observes_actual_duration_pose_changes_and_foreground_loss(self):
        data = {"before": {}, "after": {}, "samples": []}
        for index in range(3):
            data["samples"].append({"seconds": 10 + index * 0.5, "frame": 100 + index * 5,
                                    "foreground_pid": 42 if index != 1 else 99,
                                    "preference": True,
                                    "poses": {"body": {"bones": {"pelvis": [index]}}}})
        value = acceptance.summarize(data, 42)
        self.assertEqual(1, value["duration_seconds"])
        self.assertEqual(10, value["frame_hz"])
        self.assertEqual({"body": 2}, value["display_change_hz"])
        self.assertAlmostEqual(2 / 3, value["foreground_fraction"])
        data["samples"][1]["frame"] = 100
        with self.assertRaisesRegex(RuntimeError, "deduplicated"):
            acceptance.summarize(data, 42)

    def test_fixture_requires_justified_limits_and_motion_oracles(self):
        fixture = json.loads((ROOT / "docs" / "acceptance-fixtures" / "background-updates.json").read_text(encoding="utf-8"))
        with self.assertRaisesRegex(RuntimeError, "rationale"):
            acceptance.validate_fixture(fixture)
        # These numbers exercise validation only. Every host run declares its own limits.
        fixture["thresholds"] = {"rationale": "Unit-test input",
                                  "connected_min_hz": 20, "baseline_max_hz": 4,
                                  "producer_min_hz": 5, "reference_ratio_min": 0.9,
                                  "recovery_ratio_max": 1.1, "pose_ratio_min": 0.9}
        acceptance.validate_fixture(fixture)
        fixture["motion_frames"] = [4, 4]
        with self.assertRaisesRegex(RuntimeError, "motion_frames"):
            acceptance.validate_fixture(fixture)

    def test_cadence_rejects_frozen_display_and_reference_rate_loss(self):
        limits = {"connected_min_hz": 20, "reference_ratio_min": 0.9,
                  "producer_min_hz": 5, "pose_ratio_min": 0.9}
        reference = {"frame_hz": 60, "producer_hz": 20, "display_change_hz": {"body": 19}}
        baseline = {"frame_hz": 3}
        acceptance.check_connected_cadence(reference, reference, baseline, limits)
        for change in ({"frame_hz": 30}, {"display_change_hz": {"body": 0}}):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                acceptance.check_connected_cadence(dict(reference, **change), reference, baseline, limits)

    def test_engine_preset_keeps_the_same_ready_connection_without_restart(self):
        ready = {"open": True, "ready": True, "session_id": 17}
        result = {"connections": [ready], "connection_attempts": [{}]}
        before = acceptance.ready_connection(result)
        next_stage = dict(result, connections=[ready, dict(ready, stage="clear_live_link_preset_connected")])
        acceptance.check_preset_connection(before, acceptance.ready_connection(next_stage))
        for changed in (
            dict(result, connections=[dict(ready, session_id=18)]),
            dict(result, connections=[ready, {"open": False}, ready]),
            dict(result, connection_attempts=[{}, {}]),
        ):
            with self.subTest(changed=changed), self.assertRaisesRegex(RuntimeError, "connection changed"):
                acceptance.check_preset_connection(before, acceptance.ready_connection(changed))
        with self.assertRaisesRegex(RuntimeError, "open ready connection"):
            acceptance.ready_connection(dict(result, connections=[dict(ready, ready=False)]))

    def test_startup_driver_errors_fail_immediately(self):
        process = mock.Mock()
        process.poll.return_value = None
        with mock.patch.object(acceptance, "read_json", return_value={"errors": ["missing mesh"]}):
            with self.assertRaisesRegex(RuntimeError, "missing mesh"):
                acceptance.host_state("state.json", process)

    def test_atomic_mailbox_write_handles_windows_reader_sharing_conflict(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "command.json"
            original_replace = Path.replace
            attempts = []

            def replace(source, destination):
                attempts.append(source)
                if len(attempts) == 1:
                    raise PermissionError("destination is still open in the host reader")
                return original_replace(source, destination)

            with mock.patch.object(Path, "replace", replace), mock.patch.object(acceptance.time, "sleep"):
                acceptance.write_json(path, {"id": 1})
            self.assertEqual({"id": 1}, acceptance.read_json(path))
            self.assertEqual(2, len(attempts))

    def test_maya_quit_can_complete_before_command_ack(self):
        process = mock.Mock()
        process.poll.return_value = 0
        mailbox = acceptance.Mailbox("command", "result", process)
        with mock.patch.object(acceptance, "write_json"), mock.patch.object(
                acceptance, "read_json", return_value={"ack": 0, "phase": "quit"}):
            self.assertEqual("quit", mailbox.send("quit", allow_exit=True)["phase"])
            with self.assertRaisesRegex(RuntimeError, "before acknowledging"):
                mailbox.send("time")


def driver_functions():
    tree = ast.parse(DRIVER.read_text(encoding="utf-8"))
    functions = [node for node in tree.body if isinstance(node, ast.FunctionDef)
                 and node.name in ("connect_role", "observing_swap", "open_scene", "record_connection",
                                   "reopen_scene", "run_command", "start", "start_motion", "step_motion",
                                   "stop_motion", "tick", "poll_command")]
    controller = mock.Mock()
    controller.settings.root = "|root"
    controller.settings.secondary_root = ""
    controller.objects_state.return_value = {"secondary": None, "requested": False}
    namespace = {"FIXTURE": {"root": "root"}, "CONTROLLER": controller,
                 "PANEL": mock.sentinel.panel, "gui": mock.Mock(),
                 "cmds": mock.Mock(), "RESULT": {}, "time": time,
                 "ATTEMPT_LOCK": mock.MagicMock(), "ATTEMPTS": [],
                 "QtCore": mock.Mock(), "MOTION_TIMER": [None], "MOTION_INTERVAL_MS": 100,
                 "math": math, "traceback": traceback,
                 "select_secondary": mock.Mock()}
    exec(compile(ast.Module(body=functions, type_ignores=[]), str(DRIVER), "exec"), namespace)
    return namespace


class MayaDriverCommandTests(unittest.TestCase):
    def test_background_motion_evaluates_one_frame_per_main_thread_timer_turn(self):
        state = driver_functions()
        commands = state["cmds"]
        timer = state["QtCore"].QTimer.return_value
        state["time"] = types.SimpleNamespace(perf_counter=mock.Mock(
            side_effect=[1, 1.1, 1.12, 1.2, 1.22, 1.3, 1.32, 1.4, 1.42, 1.5]))
        state["run_command"]({"action": "motion_start", "name": "motion", "frames": [300, 303],
                              "timeout_seconds": 15})
        timer.setSingleShot.assert_called_once_with(True)
        commands.currentTime.assert_not_called()
        latest = None

        def evaluate(frame=None, *, update=False, query=False):
            nonlocal latest
            if query:
                return latest
            self.assertTrue(update)
            latest = frame

        commands.currentTime.side_effect = evaluate
        step, = timer.timeout.connect.call_args.args
        for frame in (300, 301, 302, 300):
            step()
            self.assertEqual(frame, latest)
            self.assertEqual([mock.call(frame, update=True), mock.call(query=True)],
                             commands.currentTime.call_args_list[-2:])
        self.assertEqual(8, commands.currentTime.call_count)
        self.assertEqual(5, timer.start.call_count)
        state["run_command"]({"action": "motion_stop"})
        timer.stop.assert_called_once()
        self.assertIsNone(state["MOTION_TIMER"][0])
        self.assertEqual({"stage": "motion", "frames": [300, 303], "started_seconds": 1, "stopped_seconds": 1.5,
                          "samples": [{"frame": frame, "seconds": seconds}
                                      for frame, seconds in zip((300, 301, 302, 300), (1.12, 1.22, 1.32, 1.42))]},
                         state["RESULT"]["motion"])

    def test_background_motion_timeout_stops_timer_and_fails_driver(self):
        state = driver_functions()
        state["time"] = types.SimpleNamespace(perf_counter=mock.Mock(side_effect=[1, 8, 8.1]))
        state["fail"] = mock.Mock()
        state["run_command"]({"action": "motion_start", "name": "motion", "frames": [300, 303],
                              "timeout_seconds": 7})
        timer = state["QtCore"].QTimer.return_value
        step, = timer.timeout.connect.call_args.args
        step()
        timer.stop.assert_called_once()
        state["fail"].assert_called_once()
        self.assertIn("timed out", state["fail"].call_args.args[0])
        self.assertIsNone(state["MOTION_TIMER"][0])
        state["cmds"].currentTime.assert_not_called()

    def test_existing_fixture_still_connects_and_disconnected_role_does_not(self):
        state = driver_functions()
        state["connect_role"]()
        clicks = state["gui"].click
        panel = state["PANEL"]
        self.assertEqual([mock.call(panel, "setRoleButton"), mock.call(panel, "connectButton")],
                         clicks.call_args_list)
        clicks.reset_mock()
        state["FIXTURE"]["secondary"] = {"root": "secondary"}
        state["connect_role"](False)
        self.assertEqual([mock.call(panel, "setRoleButton"),
                          mock.call(panel, "setSecondaryButton")], clicks.call_args_list)

    def test_connection_rejoins_saved_secondary_only_when_not_already_requested(self):
        state = driver_functions()
        state["FIXTURE"]["secondary"] = {"root": "|secondary"}
        controller = state["CONTROLLER"]
        controller.settings.secondary_root = "|secondary"
        panel = state["PANEL"]
        for requested in (False, True):
            controller.objects_state.return_value = {"secondary": "|secondary", "requested": requested}
            state["gui"].click.reset_mock()
            state["connect_role"]()
            expected = [mock.call(panel, "setRoleButton")]
            if not requested:
                expected.append(mock.call(panel, "joinSecondaryButton"))
            expected.append(mock.call(panel, "connectButton"))
            self.assertEqual(expected, state["gui"].click.call_args_list)
            state["select_secondary"].assert_not_called()

    def test_connection_stop_reason_survives_a_new_role_or_scene(self):
        state = driver_functions()
        controller = state["CONTROLLER"]
        controller._session = None
        controller._session_id_of.return_value = None
        controller._connection_stop_diagnostic = {
            "code": "SUBJECT_CHANGED", "summary": "连接对象已变更，连接已停止"}
        state["record_connection"](
            {"connection": "idle", "status": "角色已设置", "diagnostic": {"operation": "role"}})
        state["record_connection"]({"connection": "idle", "status": "", "diagnostic": {}})
        stopped, = state["RESULT"]["connections"]
        self.assertEqual("SUBJECT_CHANGED", stopped["code"])
        self.assertEqual("连接对象已变更，连接已停止", stopped["status"])
        self.assertFalse(stopped["open"])

        controller._session = mock.sentinel.new_session
        controller._session_id_of.return_value = 2
        state["record_connection"](
            {"connection": "connected", "status": "已连接", "diagnostic": {}})
        new = state["RESULT"]["connections"][-1]
        self.assertTrue(new["open"])
        self.assertEqual(2, new["session_id"])
        self.assertIsNone(new["code"])

    def test_reopen_recreates_disposable_motion_before_connecting(self):
        state = driver_functions()
        calls = mock.Mock()
        state["FIXTURE"].update(scene="fixture.ma", start_frame=42)
        state.update(cmds=calls.cmds, key_test_motion=calls.key_test_motion,
                     key_test_morphs=calls.key_test_morphs, connect_role=calls.connect_role)
        state["reopen_scene"]()
        self.assertEqual([
            mock.call.cmds.file("fixture.ma", open=True, force=True, prompt=False,
                                executeScriptNodes=False, ignoreVersion=True),
            mock.call.key_test_motion(),
            mock.call.key_test_morphs(),
            mock.call.cmds.currentTime(42.0, update=True),
            mock.call.connect_role(),
        ], calls.mock_calls)

    def test_evaluated_time_ack_follows_synchronous_time_change(self):
        state = driver_functions()
        state["cmds"].currentTime.return_value = 123.0
        state["run_command"]({"action": "time", "frame": 123})
        self.assertEqual([mock.call(123.0, update=True), mock.call(query=True)],
                         state["cmds"].currentTime.call_args_list)
        self.assertEqual(123.0, state["RESULT"]["time_evaluated"]["frame"])
        self.assertGreater(state["RESULT"]["time_evaluated"]["seconds"], 0)

    def test_fatal_packet_uses_the_existing_session_sender(self):
        state = driver_functions()
        state["run_command"]({"action": "fatal_protocol"})
        state["CONTROLLER"]._session._worker.submit_control.assert_called_once_with(
            {"type": "invalid_pose_probe"})

    def test_start_disconnected_is_opt_in(self):
        for disconnected in (False, True):
            with self.subTest(disconnected=disconnected):
                state = driver_functions()
                state.update({name: mock.Mock() for name in (
                    "write_result", "open_scene",
                    "record_dialog", "QtCore", "launch_panel",
                    "install_session_census", "connect_role", "fail", "tick")})
                state["FIXTURE"]["start_disconnected"] = disconnected
                state["TIMER"] = [None]
                state["start"]()
                state["fail"].assert_not_called()
                state["gui"].observe_dialogs.assert_called_once_with(state["record_dialog"])
                state["connect_role"].assert_called_once_with(connect=not disconnected)


if __name__ == "__main__":
    unittest.main()

"""Editor restart keeps the Maya installation selected by the fixture."""

import argparse
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import verify_editor_restart as restart


class FixtureTests(unittest.TestCase):
    def test_launch_uses_selected_installation_and_checkout_driver(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            scripts = root / "installed" / "scripts"
            binary = scripts / "mtou_livelink" / "_maya_pose.cp310-win_amd64.pyd"
            binary.parent.mkdir(parents=True)
            (scripts / "MtoULiveLink.py").touch()
            fixture = root / "original.json"
            maya = {"scripts": str(scripts), "driver": "old-driver.py", "root": "|fixture"}
            fixture.write_text(json.dumps({"reconnect": {}, "maya": maya}), encoding="utf-8")
            args = argparse.Namespace(fixture=fixture, evidence=root / "without-native")
            with patch.object(restart, "start_editor") as start:
                with self.assertRaisesRegex(ValueError, "packaged Maya scripts"):
                    restart.verify(args)
                start.assert_not_called()

            binary.touch()
            args.evidence = root / "with-native"
            with patch.object(restart, "start_editor", side_effect=RuntimeError("launch observed")):
                with self.assertRaisesRegex(RuntimeError, "launch observed"):
                    restart.verify(args)
            prepared = restart.read_json(args.evidence / "workflow-reconnect.json")
            self.assertEqual(maya["scripts"], prepared["maya"]["scripts"])
            self.assertEqual(maya["root"], prepared["maya"]["root"])
            self.assertEqual((restart.REPO / "maya/MtoULiveLink/tests/maya_gui_linkage_driver.py").as_posix(),
                             prepared["maya"]["driver"])
            self.assertEqual(maya, restart.read_json(fixture)["maya"])

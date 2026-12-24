"""Check role/ID mapping and CLI compatibility without building or opening ports."""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tools import lab


class NamingTest(unittest.TestCase):
    def test_role_mapping(self):
        entries = {"uav-002": {"role": "uav", "root_id": "ugv-root"},
                   "micro-002": {"role": "micro_uav", "root_id": "ugv-root"}}
        path, settings, ssid = lab.plan("micro_uav", "micro-002", "uav-002", entries)
        self.assertEqual(ssid, "ChangAn-UAV-002")
        self.assertEqual(ssid, lab.plan("uav", "uav-002", None, entries)[2])
        self.assertEqual(path.parent.name, "micro-002")
        self.assertIn("CONFIG_APP_NODE_NUMBER=2", settings)
        self.assertIn('CONFIG_APP_NODE_ID="micro-002"', settings)

    def test_role_mismatch(self):
        with self.assertRaises(ValueError):
            lab.plan("micro_uav", "uav-001", None, None)
        with self.assertRaises(ValueError):
            lab.plan("uav", "uav-001", None, {"uav-001": {"role": "micro_uav"}})
        with self.assertRaises(ValueError):
            lab.plan("uav", "uav-001", None, {"uav-001": {"role": "uav", "enabled": False}})
        with self.assertRaises(ValueError):
            lab.plan("micro_uav", "micro-001", "uav-002", {})

    def test_compatibility_and_dry_run(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(lab, "ROOT", Path(tmp)), \
             patch.object(lab, "LOCAL", Path(tmp) / ".local"), \
             patch.object(lab, "INVENTORY", Path(tmp) / "inventory.json"), \
             patch.object(lab.subprocess, "run") as runner:
            for alias, role in lab.ALIASES.items():
                with contextlib.redirect_stdout(io.StringIO()) as legacy:
                    lab.main(["flash", alias, "-p", "COM4", "--dry-run"])
                with contextlib.redirect_stdout(io.StringIO()) as current:
                    lab.main(["--role", role, "--node-id", lab.DEFAULT_IDS[role],
                              "--port", "COM4", "--dry-run", "flash"])
                self.assertEqual(legacy.getvalue(), current.getvalue())
            runner.assert_not_called()
            self.assertEqual(list(Path(tmp).iterdir()), [])


if __name__ == "__main__":
    unittest.main()

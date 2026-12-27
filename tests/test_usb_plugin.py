"""Exercise the embedded USB transport script without a gadget or root access."""
import fcntl
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


SOURCE = Path(__file__).resolve().parents[1]


class DisplayUSB(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = root = Path(workspace.name)
        self.gadget = root / "sys/kernel/config/usb_gadget/epass-display"
        self.entry = root / "app with spaces/usb_display"
        self.disk = self.entry.with_name("drivers.iso")
        self.plugin_lock = root / "run/epass-usb-plugin.lock"
        self.wifi_lock = root / "run/epass-remote-disp.lock"
        self.log = root / "log"
        for folder in (self.entry.parent, root / "bin", self.wifi_lock.parent,
                       root / "sys/class/udc/mock-udc", self.gadget / "os_desc"):
            folder.mkdir(parents=True)
        self.disk.write_bytes(b"disk")
        self.log.touch()
        self.wifi_lock.write_text("pending")
        self.entry.write_text("""#!/bin/sh
set -eu
test "$1" = --usb-endpoints && test "$3" = mock-udc || exit 5
test "$4" = "$ROOT/dev/hidg3"
test -L "$G/configs/c.1/input" && test -L "$G/configs/c.1/display" || exit 6
test "$(cat "$G/functions/mass_storage.disk/lun.0/file")" = "$DISK"
test "$MODE" = legacy || test "$PWD/drivers.iso" = "$DISK"
echo "$3" > "$2"
echo receiver >> "$LOG"
if test "$FAIL" = signal; then kill -TERM "$5"; exec /bin/sleep 3; fi
exit "$RESULT"
""")
        self.entry.chmod(0o755)
        stub = root / "bin/stub"
        stub.write_text("""#!/bin/sh
set -eu
if flock -n "$LOCK" true; then echo unlocked >> "$LOG"; exit 9; fi
echo "${0##*/} $*" >> "$LOG"
case "${0##*/} $*" in
    'usbaioctl acquire display') if test "$FAIL" = acquire; then echo 'ERR usage:'; exit 4; fi ;;
    'usbaioctl display') if test "$FAIL" = old; then echo 'ERR usage:'; exit 4; fi ;;
    'usbaioctl status') echo 'OK func=mtp'; exit 0 ;;
    'modprobe usb_f_hid') if test "$FAIL" = hid; then exit 3; fi ;;
esac
echo OK
""")
        stub.chmod(0o755)
        for name in ("usbaioctl", "modprobe", "rmmod", "mount", "umount", "rmdir"):
            (root / "bin" / name).symlink_to(stub)

    def launch(self, mode="plugin", fail="", result=0):
        script = (SOURCE / "usb.sh").read_text()
        for name in ("/run/", "/sys/", "/dev/ffs-display", "/dev/hidg"):
            script = script.replace(name, str(self.root) + name)
        script = script.replace("/usr/sbin/usbaioctl", str(self.root / "bin/usbaioctl"))
        # configfs creates these attributes as a side effect of mkdir.
        script = """mkdir() {
    /bin/mkdir "$@"
    case "$1" in
        */mass_storage.disk) /bin/mkdir "$1/lun.0" ;;
        */hid.input) echo 239:3 > "$1/dev" ;;
    esac
}
""" + script
        lock = self.plugin_lock if mode == "plugin" else self.root / "run/epass-usb-display.lock"
        args = ["drivers.iso", "plugin"] if mode == "plugin" else [self.disk]
        process = subprocess.run(
            ["/bin/sh", "-c", script, "launcher", self.entry, *args],
            env=dict(PATH=f"{self.root}/bin:/bin:/usr/bin", ROOT=str(self.root), LOG=str(self.log),
                     G=str(self.gadget), LOCK=str(lock), DISK=str(self.disk), MODE=mode,
                     FAIL=fail, RESULT=str(result)),
            cwd=self.root, timeout=5, capture_output=True, text=True)
        if fail != "busy":
            with lock.open("a") as released:
                fcntl.flock(released, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.assertEqual(self.wifi_lock.read_text(), "pending")
        calls = self.log.read_text().splitlines()
        self.assertNotIn("unlocked", calls)
        self.assertFalse((self.gadget / "configs/c.1/input").is_symlink())
        self.assertFalse((self.gadget / "os_desc/c.1").is_symlink())
        return process, calls

    def test_manifest(self):
        config = json.loads((SOURCE / "usb_display/appconfig.json").read_text())
        self.assertEqual(config["type"], "fg")
        self.assertEqual(config["executable"]["file"], self.entry.name)
        mode = config["usb_mode"]
        self.assertEqual(mode["id"], "display")
        self.assertTrue(mode["exclusive"] and mode["requires_host"] and mode["hide_from_apps"])
        self.assertFalse(mode["remember"])

    def test_plugin(self):
        process, calls = self.launch()
        self.assertEqual(process.returncode, 0, process.stderr)
        self.assertEqual([line for line in calls if line.startswith("usbaioctl")],
                         ["usbaioctl acquire display"])
        self.assertIn("receiver", calls)
        self.assertEqual((self.gadget / "UDC").read_text().strip(), "")
        self.assertEqual(calls[-2:], ["rmmod usb_f_hid", "rmmod usb_f_mass_storage"])

    def test_missing_disk(self):
        self.disk.unlink()
        process, calls = self.launch()
        self.assertNotEqual(process.returncode, 0)
        self.assertEqual(calls, [])

    def test_wireless_busy(self):
        with self.wifi_lock.open() as busy:
            fcntl.flock(busy, fcntl.LOCK_EX)
            process, calls = self.launch()
            self.assertNotEqual(process.returncode, 0)
            self.assertEqual(calls, [])

    def test_plugin_busy(self):
        with self.plugin_lock.open("a") as busy:
            fcntl.flock(busy, fcntl.LOCK_EX)
            process, calls = self.launch(fail="busy")
            self.assertNotEqual(process.returncode, 0)
            self.assertEqual(calls, [])

    def test_denied_does_not_fall_back(self):
        process, calls = self.launch(fail="acquire")
        self.assertNotEqual(process.returncode, 0)
        self.assertEqual(calls, ["usbaioctl acquire display"])

    def test_incomplete_setup(self):
        process, calls = self.launch(fail="hid")
        self.assertNotEqual(process.returncode, 0)
        self.assertNotIn("receiver", calls)
        self.assertEqual(calls[-1], "rmmod usb_f_mass_storage")

    def test_receiver_error(self):
        process, calls = self.launch(result=7)
        self.assertEqual(process.returncode, 7, process.stderr)
        self.assertEqual((self.gadget / "UDC").read_text().strip(), "")
        self.assertEqual(calls[-1], "rmmod usb_f_mass_storage")

    def test_terminated(self):
        process, calls = self.launch(fail="signal")
        self.assertNotEqual(process.returncode, 0)
        self.assertIn("receiver", calls)
        self.assertEqual((self.gadget / "UDC").read_text().strip(), "")
        self.assertEqual(calls[-1], "rmmod usb_f_mass_storage")

    def test_legacy(self):
        process, calls = self.launch("legacy")
        self.assertEqual(process.returncode, 0, process.stderr)
        self.assertEqual(calls[0], "usbaioctl display")
        self.assertIn("receiver", calls)

    def test_legacy_manual(self):
        process, calls = self.launch("legacy", "old")
        self.assertEqual(process.returncode, 0, process.stderr)
        self.assertEqual(calls[:3], ["usbaioctl display", "usbaioctl status", "usbaioctl none"])
        self.assertEqual(calls[-1], "usbaioctl select mtp")


if __name__ == "__main__":
    unittest.main()

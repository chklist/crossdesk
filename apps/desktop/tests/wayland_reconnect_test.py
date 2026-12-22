"""Run the portable Wayland state tests without a compositor or a D-Bus session."""

import pathlib
import subprocess
import tempfile
import unittest


class WaylandReconnectTest(unittest.TestCase):
    def test_reconnect_and_pointer_state(self):
        desktop = pathlib.Path(__file__).resolve().parents[1]
        source = desktop / "src"
        with tempfile.TemporaryDirectory() as directory:
            binary = pathlib.Path(directory) / "wayland_reconnect_test"
            subprocess.run(
                [
                    "c++",
                    "-std=c++17",
                    "-pthread",
                    "-I", str(source),
                    "-I", str(desktop.parents[1] / "libs/wire/include"),
                    str(desktop / "tests/wayland_reconnect_test.cpp"),
                    str(source / "common/shared_cursor_state.cpp"),
                    str(source / "platform/linux/common/wayland_portal_shared.cpp"),
                    "-o", str(binary),
                ],
                check=True,
            )
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()

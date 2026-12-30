"""Run with python3 tests/launcher_test.py <path to packaged BambuScanLauncher>."""
import getpass
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading


def main(launcher):
    with tempfile.TemporaryDirectory(dir="/tmp") as user_home:
        env = dict(os.environ, CFFIXED_USER_HOME=user_home)
        base = Path(user_home, "Library/Application Support/BambuScan")

        def run(*args, expected=0):
            result = subprocess.run([launcher, *args], env=env, capture_output=True,
                                    text=True, timeout=180)
            assert result.returncode == expected, (args, result.stdout, result.stderr)
            return result.stdout

        run("--help")
        run("--import-installer", "missing.exe", "--out", expected=2)
        run("--import-installer", "missing.exe", "--out", "--skip-firmware", expected=2)
        run("--import-installer", "missing.exe", "--typo", expected=2)
        assert not base.exists()
        runtime = base / "Run"
        runtime.mkdir(parents=True)
        with socket.socket(socket.AF_UNIX) as listener:
            listener.bind(str(runtime / "engine.sock"))
            listener.listen()
            listener.settimeout(30)

            def drop_ping():
                connection, _ = listener.accept()
                with connection:
                    connection.recv(32)

            responder = threading.Thread(target=drop_ping, daemon=True)
            responder.start()
            assert "WineSmoke: cmd echo passed" in run("--headless-smoke")
            responder.join(5)
            assert not responder.is_alive()
            assert "listening on" in (base / "Logs/engine.log").read_text()

        prefix = base / "WinePrefix"
        projects = prefix / "drive_c/users" / getpass.getuser() / "Documents/BambuScan/Projects"
        assert projects.is_dir()
        studio = prefix / "drive_c/Program Files/Bambu Studio/bambu-studio.exe"
        if Path("/Applications/BambuStudio.app").exists():
            assert studio.is_symlink() and os.access(studio, os.X_OK)
            for args, expected in [([], 2), (["C:/missing.obj"], 1), (["C:/file.exe"], 2)]:
                assert subprocess.run([studio, *args], env=dict(env, WINEPREFIX=str(prefix))).returncode == expected
        studio.unlink(missing_ok=True)
        studio.parent.mkdir(parents=True, exist_ok=True)
        studio.write_bytes(b"existing Windows Studio")
        shutil.rmtree(projects)
        run("--headless-smoke")
        assert studio.read_bytes() == b"existing Windows Studio"
        assert projects.is_dir()

        with subprocess.Popen(["/bin/sleep", "120"]) as unrelated:
            try:
                (runtime / "engine.pid").write_text(str(unrelated.pid))
                run("--typo", "--reset-app-data", expected=2)
                assert runtime.is_dir()
                run("--reset-app-data")
                assert not base.exists()
                assert unrelated.poll() is None
            finally:
                unrelated.terminate()


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())

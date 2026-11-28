"""Toggle Bambu Scan's automatic performance dialog in the local Wine install."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import tempfile


DLL = Path.home() / (
    "Library/Application Support/BambuScan/WinePrefix/drive_c/BambuScan/userinterface_b.dll"
)
ORIGINAL_SHA256 = "c85c9d5fa36e742971fa25f7c782cf092ef019bdd1c541eebe9b0f5d0676d42a"
STARTUP_DIALOG_BRANCH = 0x262FB2 - 0x1000 + 0x400


def toggle(path, restore):
    image = bytearray(path.read_bytes())
    offset = STARTUP_DIALOG_BRANCH
    if image[offset:offset + 2] not in (b"\x74\x43", b"\xeb\x43"):
        raise SystemExit("Unrecognized startup dialog branch")
    current = image[offset]
    image[offset] = 0x74
    if hashlib.sha256(image).hexdigest() != ORIGINAL_SHA256:
        raise SystemExit("Unrecognized Bambu Scan build")
    image[offset] = 0x74 if restore else 0xEB
    if image[offset] == current:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as output:
        temporary = Path(output.name)
    try:
        temporary.write_bytes(image)
        shutil.copystat(path, temporary)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--restore", action="store_true")
    toggle(DLL, parser.parse_args().restore)

"""Apply the directory enumeration fix to the packaged WineHQ 11.0 x64 kernelbase."""
from hashlib import sha256
from pathlib import Path
import sys

original = "11c9458afed37ac0c472890d48ccd91e50268f02684a7232041689dfbdf2c31e"
patched = "f68a62f39d135f968714ec14d59377bb95157766f59328663a15f017228ee7c2"
further_patched = "0004ee7ebad2414a8a5275a9b4b5e3fff7ebc05f89644347224193034c00f373"  # after fix_wine_diskspace_file_path.py
path = Path(sys.argv[1])
image = bytearray(path.read_bytes())
digest = sha256(image).hexdigest()
if digest == original:
    image[0x1F14C] = 7  # FindFirstFileExW: FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
    image[0xD8] += 4  # PE checksum
    if sha256(image).hexdigest() != patched:
        sys.exit("Unexpected patched kernelbase checksum")
    path.write_bytes(image)
elif digest not in (patched, further_patched):
    print("Custom kernelbase build. Verify .bssub import with the directory rename test.", file=sys.stderr)

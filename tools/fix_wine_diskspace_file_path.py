"""Apply the disk space fix for file paths to the packaged WineHQ 11.0 x64 kernelbase.

Run after fix_wine_directory_sharing.py. Wine's open_device_root (used by
GetDiskFreeSpaceExW) opens the path with FILE_DIRECTORY_FILE and no sharing, so a
file path fails with ERROR_DIRECTORY and the MSVC STL fallback through
\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeN\\ cannot be resolved by Wine.
"""
from hashlib import sha256
from pathlib import Path
import struct
import sys

unpatched_wine = "11c9458afed37ac0c472890d48ccd91e50268f02684a7232041689dfbdf2c31e"  # raw WineHQ build
original = "f68a62f39d135f968714ec14d59377bb95157766f59328663a15f017228ee7c2"  # after fix_wine_directory_sharing.py
patched = "0004ee7ebad2414a8a5275a9b4b5e3fff7ebc05f89644347224193034c00f373"
signature = bytes.fromhex("c7442428210000000f29442470c744242000000000")  # NtOpenFile options/sharing in open_device_root
signature_offset = 0x88388
options_offset = signature_offset + 4  # movl $0x21, 0x28(%rsp)
sharing_offset = signature_offset + 17  # movl $0x0, 0x20(%rsp)
checksum_offset = 0xD8


def pe_checksum(image):
    data = bytearray(image)
    data[checksum_offset:checksum_offset + 4] = bytes(4)
    if len(data) % 2:
        data.append(0)
    total = 0
    for (word,) in struct.iter_unpack("<H", data):
        total += word
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return total + len(image)


path = Path(sys.argv[1])
image = bytearray(path.read_bytes())
digest = sha256(image).hexdigest()
if digest == original:
    if image.count(signature) != 1 or image.find(signature) != signature_offset:
        sys.exit("kernelbase open_device_root signature not found")
    image[options_offset] = 0x20  # drop FILE_DIRECTORY_FILE so regular files open
    image[sharing_offset] = 7  # FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
    image[checksum_offset:checksum_offset + 4] = struct.pack("<I", pe_checksum(image))
    if sha256(image).hexdigest() != patched:
        sys.exit("Unexpected patched kernelbase checksum")
    path.write_bytes(image)
elif digest == unpatched_wine:
    sys.exit("Unpatched WineHQ kernelbase: run tools/fix_wine_directory_sharing.py first, then this tool")
elif digest != patched:
    print("Custom kernelbase build. Verify GetDiskFreeSpaceExW on a file path with tests/gui_harness/diskspace.c.", file=sys.stderr)

#!/usr/bin/env python3
"""Link the prepared DEVELOPMENT objects for the fileset prelink input."""
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys

out = Path(sys.argv[1]).resolve()
objects = out / "UniXNU/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
name = "mach.development.bcm2837"
recipe = objects / (name + ".link")
flags = shlex.split((recipe / (name + ".linkarguments")).read_text())
archives = shlex.split((recipe / (name + ".linkarchives")).read_text())
# This extra argument is for the KDK static-cache archive, not the native image.
flags.remove("-Wl,-rename_segment,__LASTDATA_CONST,__LAST")
sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
linker = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--find", "ld"], text=True).strip()
directory = out / "kext-kernel"
directory.mkdir(exist_ok=False)
temporary = directory / "kernel.macho.part"
subprocess.run([os.environ["CXX"], "-nostdlib", "-isysroot", sdk, f"-fuse-ld={linker}", *flags,
                "-Wl,-add_split_seg_info", "-Wl,-kernel", f"-Wl,-alias_list,{objects}/all-alias.exp",
                f"-Wl,-sectcreate,__LINKINFO,__symbolsets,{objects}/symbolsets.plist",
                "-Wl,-segprot,__LINKINFO,r--,r--", "-filelist", "link.filelist",
                "lastkerneldataconst.o", "lastkernelconstructor.o", "nonlto.o", "version.o",
                "-o", str(temporary), *archives], cwd=objects, check=True)
with temporary.open("rb") as stream:
    magic, cpu, subtype, kind, count, size = struct.unpack("<6I", stream.read(24))
    if (magic, cpu, subtype & 0xff, kind) != (0xFEEDFACF, 0x100000C, 2, 2):
        raise SystemExit("Expected an arm64e executable")
    stream.seek(32)
    commands = stream.read(size)
offset = 0
seen = set()
for _ in range(count):
    command, length = struct.unpack_from("<II", commands, offset)
    seen.add(command)
    offset += length
if offset != size or not {0x1E, 0x80000034, 0x05} <= seen:
    raise SystemExit("Missing split-segment relocations, authenticated fixups, or entry command")
output = directory / "kernel.macho"
temporary.rename(output)
print(f"{output}: {output.stat().st_size} bytes")

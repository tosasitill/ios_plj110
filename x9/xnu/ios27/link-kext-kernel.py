#!/usr/bin/env python3
"""Link the prepared kernel objects for the fileset prelink input."""
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys

out = Path(sys.argv[1]).resolve()
variant = sys.argv[2]
if variant == "development":
    objects = out / "UniXNU/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    directory = out / "kext-kernel"
elif variant == "release":
    objects = out / "release-reference/obj/RELEASE_ARM64_BCM2837"
    directory = out / "kext-kernel-release"
elif variant == "plj110":
    # Full PLJ110 platform layer (build.sh plj110); the board objects are built in.
    # usage: link-kext-kernel.py OUT plj110 plj110-<identity> LABEL
    if len(sys.argv) != 5 or not sys.argv[3].startswith("plj110-") or "/" in sys.argv[3] \
            or not sys.argv[4].isascii() or not sys.argv[4].replace("-", "").isalnum():
        raise SystemExit("Expected OUT plj110 plj110-<identity> LABEL")
    tree = out / sys.argv[3]
    objects = tree / "reference/obj/RELEASE_ARM64_PLJ110"
    directory = tree / ("kext-kernel-" + sys.argv[4])
    if "plj110_boot_sample(" in (tree / "work/osfmk/kern/startup.c").read_text():
        # Darwin arm64 treats ';' as a comment in inline assembly. Reject a
        # truncated sample before linking, even if the C compiler accepted it.
        obj = (objects / "osfmk/RELEASE/startup.o").read_bytes()
        barriers = struct.pack("<II", 0xd5033f9f, 0xd5033fdf)  # dsb sy, isb
        samples = sum(obj.count(barriers + struct.pack("<I", 0xd538c100 | reg))
                      for reg in range(31))  # mrs Xn, ISR_EL1
        if not samples:
            raise SystemExit("Missing DSB/ISB/ISR_EL1 sequence in PLJ110 startup.o")
        print(f"PLJ110 startup.o: {samples} pending SError read sites")
else:
    raise SystemExit(f"Unknown kernel variant: {variant}")
filelist = objects / "link.filelist"
if len(sys.argv) == 4 and variant != "plj110":
    label = sys.argv[3]
    if variant != "release" or not label.isascii() or not label.replace("-", "").isalnum():
        raise SystemExit("Expected RELEASE and a new board build label")
    directory = out / ("plj110-" + label)
    subprocess.run([sys.executable, "-I", str(Path(__file__).with_name("board-objects.py")),
                    str(out), str(directory)], check=True)
    filelist = directory / "link.filelist"
name = "mach.release.plj110" if variant == "plj110" else f"mach.{variant}.bcm2837"
recipe = objects / (name + ".link")
flags = shlex.split((recipe / (name + ".linkarguments")).read_text())
archives = shlex.split((recipe / (name + ".linkarchives")).read_text())
# This extra argument is for the KDK static-cache archive, not the native image.
flags.remove("-Wl,-rename_segment,__LASTDATA_CONST,__LAST")
sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
linker = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--find", "ld"], text=True).strip()
if len(sys.argv) == 3 or variant == "plj110":
    directory.mkdir(exist_ok=False)
temporary = directory / "kernel.macho.part"
subprocess.run([os.environ["CXX"], "-nostdlib", "-isysroot", sdk, f"-fuse-ld={linker}", *flags,
                "-Wl,-add_split_seg_info", "-Wl,-kernel", f"-Wl,-alias_list,{objects}/all-alias.exp",
                f"-Wl,-sectcreate,__LINKINFO,__symbolsets,{objects}/symbolsets.plist",
                "-Wl,-segprot,__LINKINFO,r--,r--", "-filelist", str(filelist),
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

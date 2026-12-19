#!/usr/bin/env python3
"""Relink the XNU LTO objects as symbol references for fileset matching."""
import argparse
from pathlib import Path
import shlex
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("build", type=Path, help="prepared ios27 build directory")
parser.add_argument("output", type=Path, help="new reference directory")
args = parser.parse_args()
objects = args.build.resolve() / "release-reference-lto/obj/RELEASE_ARM64_BCM2837"
directory = args.output.resolve()
flags = shlex.split((objects / ".LDFLAGS").read_text().rstrip("\0"))
strip = "-Wl,-dead_strip,-no_dead_strip_inits_and_terms"
flags.remove(strip)
archives = shlex.split((objects / "mach.release.bcm2837.link/mach.release.bcm2837.linkarchives").read_text())
inputs = ["-filelist", "nonltolink.filelist", "justlto.o", *archives]
directory.mkdir()
full = directory / "full.macho"
kpi = directory / "kpi.macho"
subprocess.run([*flags, *inputs, "-o", full], cwd=objects, check=True)
# Use only global definitions provided by this build. Keep omitted names for review.
defined = set(subprocess.check_output(["nm", "-gjU", full], text=True).splitlines())
requested = set((objects / "all-kpi.exp").read_text().split())
available = directory / "available.exp"
available.write_text("".join(name + "\n" for name in sorted(defined & requested)))
(directory / "omitted.exp").write_text("".join(name + "\n" for name in sorted(requested - defined)))
if not defined & requested:
    raise SystemExit("No KPI exports found")
subprocess.run([*flags, strip, f"-Wl,-exported_symbols_list,{available}", *inputs, "-o", kpi],
               cwd=objects, check=True)
print(f"Reference images: full {full.stat().st_size} B, KPI {kpi.stat().st_size} B")
print(f"Exports: {len(defined & requested)} available, {len(requested - defined)} omitted")

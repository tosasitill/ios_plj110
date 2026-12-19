#!/usr/bin/env python3
"""Compile the actual torch cdev lifecycle against in-memory XNU/PMIF fixtures."""
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
DEV = HERE.parent / "kernel/src/bsd/dev"


def run(driver):
    src = driver.read_text()
    # Exclude the MMIO, worker and boot code. Retain actual registration,
    # policy, writes, shutdown, ownership and devfs clone callbacks.
    parts = (src[src.index("static struct plj110_torch_status st"):src.index("static uint64_t now_ns")],
             src[src.index("static bool faulted("):src.index("static int torch_read(")],
             "static void register_node(int mode) {\n" + src[src.index("    int major = cdevsw_add("):])
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / "driver.inc").write_text("\n".join(parts))
        exe = out / "owner"
        subprocess.run(["xcrun", "clang", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-I", str(DEV), "-I", str(out),
                        str(HERE / "test_torch_owner.c"), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    run(DEV / "plj110_torch.c")

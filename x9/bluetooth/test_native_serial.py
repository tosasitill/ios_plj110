#!/usr/bin/env python3
"""Exercise the board's actual native serial callbacks, without hardware or a daemon."""
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
DEV = HERE.parent / "kernel/src/bsd/dev"


def run():
    source = (DEV / "x9_bt_serial.c").read_text()
    # Keep the FIFO, wire claim/finish and cdev callbacks; mock only XNU
    # primitives. No device registration, interrupts, MMIO or system services.
    callbacks = source[source.index("#define BT_SERIAL_FIFO"):source.index("static const struct cdevsw serial_cdev")]
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / "serial.inc").write_text(callbacks)
        exe = out / "native_serial"
        subprocess.run(["xcrun", "clang", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-I", str(DEV), "-I", str(out),
                        str(HERE / "test_native_serial.c"), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    run()

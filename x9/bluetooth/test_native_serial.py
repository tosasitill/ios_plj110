#!/usr/bin/env python3
"""Exercise the board's actual native serial callbacks, without hardware or a daemon."""
from pathlib import Path
import os
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
DEV = HERE.parent / "kernel/src/bsd/dev"


def run():
    source = (DEV / "x9_bt_serial.c").read_text()
    # Keep the FIFO, wire claim/finish and cdev callbacks; mock only XNU
    # primitives. No device registration, interrupts, MMIO or system services.
    callbacks = source[source.index("#define BT_SERIAL_FIFO"):source.index("static const struct cdevsw serial_cdev")]
    board = (DEV / "x9_bluetooth.c").read_text()

    def section(start, end):
        pos = board.index(start)
        return board[pos:board.index(end, pos)]

    # Feed the real worker parser from an in-memory IRQ ring. Retain the
    # worker's actual frame handoff, including any retry after backpressure.
    parser = (
        section("#define RX_RING", "static uint64_t route_saved"),
        section("#define BT_WIRE_FRAME_MAX", "/* Bounded native HCI trace"),
        section("static int hci_trace_left", "static uint8_t native_tx"),
        section("static uint16_t stall_opcode", "static bool stall_outstanding"),
        section("static int rx_take", "static int raw_write"),
        section("static int frame_length", "static int native_to_wire"),
        section("static int next_frame", "static int exchange_frame"),
        section("static int exchange_frame", "static int exchange("),
        section("static int hci_exchange", "static int connfem"),
        section("static void stall_probe(", "/* LE host prelude"),
        section("static int le_wait_credit", "static void worker("),
        "static bool handoff(void) { bool have_rx=true;",
        section("if(have_rx && x9_bt_serial_rx(", "error=x9_bt_serial_tx_claim("),
        "return !have_rx; }",
    )
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / "serial.inc").write_text(callbacks)
        (out / "parser.inc").write_text("\n".join(parser))
        exe = out / "native_serial"
        # Prefer the host CLT sanitizer runtime, not the older board Xcode
        # runtime. Respect an explicit caller override; never change xcode-select.
        env = os.environ.copy()
        clt = Path("/Library/Developer/CommandLineTools")
        if (clt / "usr/bin/clang").is_file():
            env.setdefault("DEVELOPER_DIR", str(clt))
        env.pop("SDKROOT", None)
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-I", str(DEV), "-I", str(out),
                        str(HERE / "test_native_serial.c"), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    run()

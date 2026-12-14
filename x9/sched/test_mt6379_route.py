"""Test only the MT6379 topology handoff, never build an image or open a device."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

X9 = Path(__file__).resolve().parents[1]
SHIM = X9 / "shim"
sys.path.insert(0, str(SHIM))
sys.path.insert(0, str(X9 / "tools"))
from test_vcp_collect_termination import Blob, STUB_HW_H, cells
from mkadt import adt, build

KEY = b"x9-mt6379-route\0"
ROUTE = struct.pack("<12I", 1, 0x6800000, 0x1c018000, 14, 414, 4, 2, 0x13080000, 28, 61, 8, 120)
MAIN = r'''
#include <assert.h>
#include <stdio.h>
#include "fdt.h"
static uint64_t dt[0x400000 / 8];
static uint8_t adt[0x100000];
int main(int argc, char **argv) {
    assert(argc == 3);
    FILE *f = fopen(argv[1],"rb");
    assert(f && fread(dt,1,sizeof(dt),f) >= 40);
    fclose(f);
    f = fopen(argv[2],"rb");
    assert(f);
    size_t n = fread(adt,1,sizeof(adt),f);
    fclose(f);
    int result = fdt_mt6379_patch_adt((uintptr_t)dt,adt,n);
    assert(fwrite(adt,1,n,stdout)==n);
    return result+1;
}
'''


def sample(change=""):
    b = Blob()
    def text(k, v):
        b.prop(k, v.encode()+b"\0")
    def cell(k, *vs):
        b.prop(k, cells(*vs))
    b.begin("")
    text("compatible", "mediatek,MT6993")
    cell("#address-cells", 2); cell("#size-cells", 2); cell("interrupt-parent", 1)
    b.begin("interrupt-controller@6800000")
    text("compatible", "arm,gic-v3"); cell("phandle", 1); cell("interrupt-parent", 1)
    cell("#interrupt-cells", 4); cell("interrupt-controller")
    cell("reg", 0, 0x6800000, 0, 0x40000, 0, 0x6880000, 0, 0x200000)
    b.end_node()
    b.begin("soc")
    text("compatible", "simple-bus")
    cell("#address-cells", 2); cell("#size-cells", 2); cell("ranges")
    b.begin("pinctrl")
    text("compatible", "mediatek,mt6993-pinctrl")
    cell("phandle", 2); cell("gpio-controller"); cell("interrupt-controller")
    cell("#interrupt-cells", 2); cell("mediatek,eint", 3)
    b.end_node()
    b.begin("apirq@12080000")
    text("compatible", "mediatek,mt6983-eint"); cell("phandle", 3)
    cell("interrupts", 0, 446 if change == "intid" else 414, 4, 0)
    text("reg-name", "eint-e\0eint-s\0eint-w\0eint-n\0eint-c")
    cell("reg", *(v for base in (0x12080000,0x12880000,0x13080000,0x13850000,0x1c54a000)
                  for v in (0,base,0,0x1000)))
    cell("mediatek,instance-num", 5); cell("mediatek,total-pin-number", 276)
    matrix = [[i,j] for i,n in enumerate((82,36,38,33,24)) for j in range(n)]
    matrix[61],matrix[146] = matrix[146],matrix[61]
    matrix[37],matrix[28] = matrix[28],matrix[37]
    matrix[38],matrix[29] = matrix[29],matrix[38]
    if change == "duplicate": matrix[62] = matrix[61]
    if change == "permutation": matrix[61],matrix[62] = matrix[62],matrix[61]
    cell("mediatek,pins", *(v for i,pair in enumerate(matrix) for v in (i,*pair,0)))
    b.end_node(); b.end_node()
    b.begin("spmi@1c01a000")
    text("compatible", "mediatek,mt6993-spmi")
    text("reg-names", "pmif\0spmimst\0pmif-p\0spmimst-p")
    cell("reg", 0,0x1c01a000,0,0x111c,0,0x1c01c000,0,0x100,
         0,0x1c018000,0,0x111c,0,0x1c01c800,0,0x100)
    cell("#address-cells", 2); cell("#size-cells", 0)
    cell("spmi-dev-mask", 0x15a8 if change == "pmif" else 0x55a8)
    b.begin("mt6379@e")
    text("compatible", "mediatek,mt6379")
    cell("reg",14,0); cell("interrupt-controller"); cell("#interrupt-cells",1)
    cell("interrupt-parent", 1 if change == "gic" else 2)
    cell("interrupts",61,4 if change == "polarity" else 8); cell("phandle",4)
    b.begin("chg")
    text("compatible", "mediatek,mt6379-charger")
    text("chgdev-name", "primary_chg"); cell("phandle",5); b.end_node()
    b.begin("tcpc")
    text("compatible", "mediatek,mt6379-tcpc"); text("interrupt-names", "pd_evt")
    cell("interrupts", 61 if change == "nested" else 120); text("tcpc,name","type_c_port0")
    cell("charger", 1 if change == "charger" else 5)
    if change != "otp": cell("tcpc,en-typec-otp")
    cell("tcpc,en-floatgnd"); cell("tcpc,en-ctd")
    if change == "disabled": text("status","disabled")
    if change == "override": cell("interrupts-extended", 2,61,8)
    b.end_node(); b.end_node(); b.end_node()
    if change == "alias":
        b.begin("impostor"); cell("phandle",3); b.end_node()
    b.end_node()
    return b.build(tail=cells(9, 0x55 if change == "tail" else 0))


class TestRoute(unittest.TestCase):
    def test_handoff(self):
        raw = adt.serialize(build(seed=bytes(256)))
        eint = raw.index(b"x9-mt6993-eint\0") + 36
        at = raw.index(KEY) + 36
        self.assertEqual(raw[at:at+48], bytes(48))
        dirty = raw[:at] + bytes([0xab])*48 + raw[at+48:]
        patched = raw[:at] + ROUTE + raw[at+48:]
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            shim = out / "shim"
            shim.mkdir()
            for name in ("mt6379_route.c", "fdt_collect.c", "fdt.h"):
                shutil.copyfile(SHIM/name, shim/name)
            header = Path("kernel/src/iokit/Kernel/arm/X9MT6379Route.h")
            (out/header).parent.mkdir(parents=True)
            shutil.copyfile(X9/header, out/header)
            layout = header.with_name("X9MT6993EINTLayout.h")
            shutil.copyfile(X9/layout, out/layout)
            (shim/"hw.h").write_text(STUB_HW_H)
            (shim/"main.c").write_text(MAIN)
            subprocess.run(["clang", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "main.c", "fdt_collect.c", "mt6379_route.c", "-o", "test"], check=True, cwd=shim)

            dispatcher = Path(__file__).with_name("test_mt6993_eint.cpp")
            subprocess.run(["clang++", "-std=c++17", "-fno-rtti", "-fno-exceptions",
                            "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-I", str((X9/layout).parent), str(dispatcher), "-o", "eint"],
                           check=True, cwd=shim)

            def check(blob, expected, image=dirty, step=1):
                (out/"dt").write_bytes(blob)
                (out/"adt").write_bytes(image)
                run = subprocess.run([str(shim/"test"), str(out/"dt"), str(out/"adt")],
                                     stdout=subprocess.PIPE, env=dict(os.environ, STUB_STEP=str(step)), timeout=5)
                self.assertEqual(run.returncode, expected+1)
                result = run.stdout
                if expected == 1:
                    desc = struct.unpack_from("<9I214H",result,eint)
                    self.assertEqual(desc[:9], (1,0x6800000,414,4,0x12080000,0x12880000,
                                                0x13080000,0x13850000,0x1c54a000))
                    pins = desc[9:-1]
                    self.assertEqual((pins[28],pins[29],pins[146],desc[-1]),(37,38,61,0))
                    self.assertEqual(len(set(x & 0x7fff for x in pins)),213)
                    subprocess.run([str(shim/"eint")], input=result[eint:eint+464],check=True,timeout=5)
                    result = result[:eint]+bytes(464)+result[eint+464:]
                self.assertEqual(result, {1:patched, 0:raw, -1:image}[expected])

            check(sample(), 1)
            check(sample(), 0, step=3000000000)
            check(sample(), -1, dirty[:-1])
            check(sample(), -1, dirty.replace(KEY, bytes(len(KEY))))
            for change in ("alias","nested","intid","gic","permutation","duplicate","polarity",
                           "disabled","pmif","charger","otp","tail","override"):
                with self.subTest(change=change):
                    check(sample(change), 0)
            if os.getenv("X9_MT6379_DTB"):
                check(Path(os.environ["X9_MT6379_DTB"]).read_bytes(), 1)


if __name__ == "__main__":
    unittest.main()

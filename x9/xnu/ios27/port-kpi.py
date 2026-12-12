"""Select only the D93AP-required interfaces from pinned UniXNU."""
from pathlib import Path
import subprocess
import sys

root = Path(sys.argv[1])
work = root / ".cache/xnu-work"
patch = root / "profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-darwin26-kpi.patch"
files = {"iokit/DriverKit/IOService.iig", "iokit/DriverKit/OSObject.iig",
         "iokit/Kernel/IOUserServer.cpp", "libkern/image4/image4_v2.c"}
subprocess.run(["git", "apply", *("--include=" + path for path in sorted(files)), str(patch)],
               cwd=work, check=True)
# The other Libkern.exports hunk requires unrelated coprocessor logging code.
exports = work / "config/Libkern.exports"
text = exports.read_text()
anchor = "_image4_v2_interface_register\n"
if text.count(anchor) != 1:
    raise SystemExit("Unexpected Image4 exports")
names = ("load_diavlo_root_ca", "load_local_policy", "roll_nonce", "set_nonce_digest")
exports.write_text(text.replace(anchor, anchor + "".join("_image4_v2_" + n + "\n" for n in names)))

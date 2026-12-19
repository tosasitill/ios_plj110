#!/usr/bin/env python3
"""Import the selected stock IPSW components and inventory the first KEXT closure."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
INPUT = ROOT / ".local/apple/ios27-24A446"
IPSW = ("https://updates.cdn-apple.com/2026FallFCS/59ffd938-75b6-41e5-af04-f4295ee8aeb3/"
        "iPhone17%2C1_27.0.1_24A446_Restore.ipsw")
PRELINK_REV = "34c80648e10bb08c13c44502e165fab37342049f"
CACHE_SHA = "fa07057bf34f33af1ec26681ad0c87c13e5aaa548a300740eddb0e92876e5f95"
COMPONENTS = ("KernelCache", "DeviceTree", "StaticTrustCache", "Cryptex1,SystemTrustCache")
STORAGE_ROOT = "com.apple.iokit.IOStorageFamily"
CRYPTO_ROOT = "com.apple.kec.corecrypto"
ROOTS = ("com.apple.filesystems.apfs", STORAGE_ROOT, CRYPTO_ROOT)

sys.path.insert(0, str(ROOT / "plj110/tools/base"))
from adt import der
from remotezip import central_dir, extract


def identity(directory):
    with (directory / "BuildManifest.plist").open("rb") as stream:
        manifest = plistlib.load(stream)
    if (manifest["ProductBuildVersion"], manifest["ProductVersion"],
            manifest["SupportedProductTypes"]) != ("24A446", "27.0.1", ["iPhone17,1"]):
        raise ValueError("Expected iPhone17,1 iOS 27.0.1 (24A446)")
    matches = [entry for entry in manifest["BuildIdentities"]
               if entry["Info"]["DeviceClass"] == "d93ap"
               and entry["Info"]["Variant"] == "Customer Erase Install (IPSW)"
               and entry["Info"]["RestoreBehavior"] == "Erase"
               and entry["ApChipID"] == "0x8140" and entry["ApBoardID"] == "0x0C"]
    if len(matches) != 1:
        raise ValueError("Expected one D93AP customer erase identity")
    return matches[0]["Manifest"]


def verify_components(directory, manifest):
    result = {}
    for key in COMPONENTS:
        member = manifest[key]["Info"]["Path"]
        path = directory / member
        digest = hashlib.sha384(path.read_bytes()).digest()
        if digest != manifest[key]["Digest"]:
            raise ValueError(f"BuildManifest digest mismatch for {key}")
        result[key] = {"member": member, "sha384": digest.hex(), "bytes": path.stat().st_size}
    return result


def decompress(path, output):
    wrapper = path.read_bytes()
    tag, offset, end = der(wrapper, 0)
    fields = []
    while offset < end:
        kind, start, offset = der(wrapper, offset)
        fields.append((kind, start, offset))
    if tag != 0x30 or len(fields) < 5 or end != len(wrapper):
        raise ValueError("Malformed kernelcache IM4P")
    values = [wrapper[start:stop] for _, start, stop in fields[:4]]
    if values[:2] != [b"IM4P", b"krnl"] or fields[3][0] != 4 or values[3][:4] != b"bvx2":
        raise ValueError("Expected the D93AP LZFSE krnl IM4P")
    packed = output.with_suffix(".lzfse")
    packed.write_bytes(values[3])
    subprocess.run(["/usr/bin/compression_tool", "-decode", "-a", "lzfse",
                    "-i", str(packed), "-o", str(output)], check=True)
    packed.unlink()


def check_inputs(directory=INPUT):
    manifest = identity(directory)
    components = verify_components(directory, manifest)
    data = (directory / "kernelcache.macho").read_bytes()
    if (hashlib.sha256(data).hexdigest() != CACHE_SHA
            or struct.unpack_from("<4I", data) != (0xFEEDFACF, 0x100000C, 0xC0000002, 12)):
        raise ValueError("Expected the pinned arm64e MH_FILESET")
    return components, data


def describe(directory, prelink):
    components, data = check_inputs(directory)
    revision = subprocess.check_output(
        ["git", "-C", str(prelink), "rev-parse", "HEAD"], text=True).strip()
    if revision != PRELINK_REV:
        raise ValueError(f"Expected XnuPrelink {PRELINK_REV}")
    if subprocess.check_output(["git", "-C", str(prelink), "status", "--porcelain",
                                "--untracked-files=normal"]):
        raise ValueError("Expected an unmodified XnuPrelink checkout")
    sys.path.insert(0, str(prelink))
    from kc_image import Image
    from fileset_emit import dependency_closure, prelink_info

    cache = Image(data)
    kernel = Image(data, cache.entries["com.apple.kernel"][1])
    uuid = kernel.command(0x1B)
    version = re.search(rb"Darwin Kernel Version [^\0\n]+", data)
    if uuid is None or version is None or cache.command(0x80000034) is None:
        raise ValueError("Missing kernel UUID, version, or collection fixups")
    _, metadata = prelink_info(cache)
    closure = dependency_closure(cache, ROOTS)
    entries = {entry["CFBundleIdentifier"]: entry.get("CFBundleVersion")
               for entry in metadata["_PrelinkInfoDictionary"] if entry["CFBundleIdentifier"] in closure}
    return {"product": "iPhone17,1", "device_class": "d93ap", "build": "24A446",
            "components": components, "kernelcache_sha256": CACHE_SHA, "kernelcache_bytes": len(data),
            "kernel_uuid": data[uuid[0] + 8:uuid[0] + 24].hex(), "kernel_version": version[0].decode(),
            "fileset_entries": len(cache.entries), "roots": ROOTS, "closure": entries}


def install(prelink):
    if INPUT.exists():
        raise ValueError(f"Inputs already exist at {INPUT}")
    # Keep partial downloads in scratch and publish only validated inputs.
    with tempfile.TemporaryDirectory(prefix="ios27-import-", dir=ROOT / "plj110/out") as temporary:
        stage = Path(temporary) / INPUT.name
        stage.mkdir()
        members = {entry[0]: entry for entry in central_dir(IPSW)}
        extract(IPSW, members["BuildManifest.plist"], str(stage))
        manifest = identity(stage)
        for component in COMPONENTS:
            name = manifest[component]["Info"]["Path"]
            extract(IPSW, members[name], str(stage))
        verify_components(stage, manifest)
        decompress(stage / manifest["KernelCache"]["Info"]["Path"], stage / "kernelcache.macho")
        report = describe(stage, prelink)
        shutil.move(stage, INPUT)
        return report


def prelink_kernel(prelink, native, reference, name, storage_only, secondary=None):
    describe(INPUT, prelink)
    from kc_image import Image

    for image in (native, reference, secondary):
        if image is None:
            continue
        with image.open("rb") as stream:
            magic, cpu, subtype, kind = struct.unpack("<4I", stream.read(16))
        if (magic, cpu, subtype & 0xff, kind) != (0xFEEDFACF, 0x100000C, 2, 2):
            raise ValueError(f"Expected a symbol-bearing arm64e executable: {image}")
        executable = Image(image.read_bytes())
        if not executable.symbols():
            raise ValueError(f"Expected kernel symbols: {image}")
        if image == native and any(executable.command(cmd) is None for cmd in (0x1E, 0x80000034)):
            raise ValueError("Build the chained prelink input with kext-kernel or kext-kernel-release")
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]*", name):
        raise ValueError("Choose a simple plj110/out candidate name")
    directory = ROOT / "plj110/out" / name
    directory.mkdir(exist_ok=False)
    output = directory / "kernel.macho"
    emitter = directory / "prelink-tool"
    shutil.copytree(prelink, emitter, ignore=shutil.ignore_patterns(".git", "__pycache__"))
    reviewed = Path(__file__).with_name("fileset-D93AP-24A446-symbols.json")
    shutil.copyfile(reviewed, emitter / "fixtures" / reviewed.name)
    for patch in ("xnuprelink-stock-post.patch", "xnuprelink-plj110.patch"):
        subprocess.run(["patch", "-f", "-F", "0", "-p1", "-i", str(Path(__file__).with_name(patch))],
                       cwd=emitter, check=True)
    shutil.copyfile(Path(__file__).with_name("compact_fileset.py"), emitter / "compact_fileset.py")
    segmented = emitter / "fileset_segmented.py"
    text = segmented.read_text()
    marker = "    def place_kernel(self):\n"
    if text.count(marker) != 1:
        raise ValueError("Unknown segmented emitter")
    segmented.write_text(text.replace(marker, marker +
        "        from compact_fileset import clear_replaced_pages\n        clear_replaced_pages(self)\n"))
    command = [sys.executable, "-E", str(emitter / "emit_prelink.py"),
               "--kernel", str(native), "--prelinked", str(INPUT / "kernelcache.macho"),
               "--fileset-reference", str(reference), "--slide", "0",
               "--output", str(output)]
    if secondary is not None:
        patch = Path(__file__).with_name("xnuprelink-secondary.patch")
        subprocess.run(["patch", "-f", "-F", "0", "-p1", "-i", str(patch)],
                       cwd=emitter, check=True)
        command.extend(("--secondary-reference", str(secondary)))
    roots = (STORAGE_ROOT, CRYPTO_ROOT) if storage_only else ROOTS
    for root in roots:
        command.extend(("--root", root))
    subprocess.run(command, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    for action in ("import", "check", "prelink"):
        command = commands.add_parser(action)
        command.add_argument("--prelink", required=True, type=Path)
    builder = commands.choices["prelink"]
    builder.add_argument("--kernel", required=True, type=Path)
    builder.add_argument("--reference", required=True, type=Path)
    builder.add_argument("--secondary-reference", type=Path)
    builder.add_argument("--name", required=True)
    builder.add_argument("--storage-only", action="store_true", help="Probe the IOStorageFamily and stock corecrypto closure")
    args = parser.parse_args()
    prelink = args.prelink.resolve()
    try:
        if args.action == "prelink":
            prelink_kernel(prelink, args.kernel, args.reference, args.name, args.storage_only, args.secondary_reference)
            return
        report = install(prelink) if args.action == "import" else describe(INPUT, prelink)
    except (OSError, ValueError, KeyError, IndexError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()

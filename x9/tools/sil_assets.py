"""Pack only the D93 camera/mic indicator resources from the 24A446 ExclaveOS volume."""
import argparse
import hashlib
import plistlib
from pathlib import Path

DIRECTORY = "System/ExclaveKit/System/Library/PrivateFrameworks/SILManagerAssets.framework"
FILES = ("cam_mic.bin", "cam_mic_constraints.plist",
         "cam_mic_constraints_d9x_d4y~iphone.plist", "cam_mic.plist")


def pack(root, output):
    assets = [(root / DIRECTORY / name).read_bytes() for name in FILES]
    manifest = plistlib.loads(assets[-1])
    if "iPhone17,1" not in plistlib.loads(assets[2])["devices"]:
        raise ValueError("Missing D93 constraints")
    if hashlib.md5(assets[0]).digest() != manifest["blobmd5"]:
        raise ValueError("Indicator blob does not match manifest")
    if not {"Camera", "Microphone"} <= {i["name"] for i in manifest["indicators"]}:
        raise ValueError("Missing privacy indicators")
    if hashlib.sha256(b"".join(assets)).hexdigest() != "e845859596339f996e7aba21108803afb51cc4029ff830cb1afaf6940d4c0b68":
        raise ValueError("Expected iPhone17,1 24A446 assets")
    target = output / "private/preboot/Cryptexes/ExclaveOS" / DIRECTORY
    output.mkdir()
    target.mkdir(parents=True)
    for name, data in zip(FILES, assets):
        (target / name).write_bytes(data)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("volume", type=Path)
    parser.add_argument("extra_root", type=Path, help="New staging directory for package-plugins.py")
    args = parser.parse_args()
    pack(args.volume, args.extra_root)

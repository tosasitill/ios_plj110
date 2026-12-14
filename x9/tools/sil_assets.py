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
    tmp = output.with_suffix(".tmp")
    with tmp.open("x") as stream:
        print('/* Private generated 24A446 data. */', file=stream)
        for i, data in enumerate(assets):
            print(f'static const uint8_t sil_data_{i}[] __attribute__((section("__DATA,__x9fw"))) = {{', file=stream)
            for off in range(0, len(data), 32):
                print(",".join(map(str, data[off:off+32])) + ",", file=stream)
            print("};", file=stream)
        print("static const struct x9_sil_asset x9_sil_assets[] = {", file=stream)
        for i, (name, data) in enumerate(zip(FILES, assets)):
            digest = ",".join(map(str, hashlib.sha256(data).digest()))
            print(f'{{"{name}",sil_data_{i},sizeof(sil_data_{i}),{{{digest}}}}},', file=stream)
        print("};", file=stream)
    tmp.replace(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("volume", type=Path)
    root = Path(__file__).resolve().parents[1]
    pack(parser.parse_args().volume, root / "kernel/generated/x9_sil_assets.inc")

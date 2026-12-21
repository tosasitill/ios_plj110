#!/usr/bin/env python3
"""Build Sileo.app (storm prefix) without xcodebuild.

Why: Xcode 15.0.1 on the build Mac aborts deterministically in
IDEContainerQuery (DVTAssertions, exit 134) before compiling anything,
and its toolchain ships no swiftc. The CommandLineTools Swift compiler
does target arm64e-apple-ios against the iPhoneOS 17 SDK, so this script
drives swiftc/clang directly:

  1. SPM dependency targets (pinned by Sileo's Package.resolved, cloned
     under .local/plj110/sileo-deps) are compiled as static libraries +
     swiftmodules, in dependency order. Target layout comes from
     `swift package describe`, not from xcodebuild.
  2. DepictionKit (submodule) likewise.
  3. Sileo's ObjC/C files via clang, Swift files via swiftc with the
     bridging header, linked against the static libraries.
  4. giveMeRoot is the PLJ110 rootexec shim (rootexec/giveMeRoot.c),
     not upstream's setuid binary.
  5. The bundle is ad-hoc signed with Sileo's entitlements plus
     application-identifier, like PLJ110Installer.

Nothing is staged to a device. Output: <out>/Sileo.app + manifest.json
with per-file SHA256 (the Sileo binary hash pins rootexec callers.json).
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

# Dependency order (leaves first). Cross-imports: Down->libcmark,
# ZippyJSON->ZippyJSONCFamily+JJLISO8601DateFormatter, rest standalone.
DEP_ORDER = [
    ("Down", "libcmark"),
    ("JJLISO8601DateFormatter", "JJLISO8601DateFormatter"),
    ("ZippyJSONCFamily", "ZippyJSONCFamily"),
    ("ZippyJSON", "ZippyJSON"),
    ("Alderis", "Alderis"),
    ("Cosmos", "Cosmos"),
    ("Evander", "Evander"),
    ("LNPopupController", "LNPopupController"),
    ("LNZTreeView", "LNZTreeView"),
    ("Onboarding", "Onboarding"),
    ("SQLite.swift", "SQLite"),
    ("SwipeCellKit", "SwipeCellKit"),
    ("Down", "Down"),
]


def run(cmd, **kw):
    print("+", " ".join(map(str, cmd))[:300], flush=True)
    subprocess.run(list(map(str, cmd)), check=True, **kw)


def describe(swift, pkg_dir):
    out = subprocess.run([str(swift), "package", "describe", "--type", "json"],
                         cwd=pkg_dir, check=True, capture_output=True, text=True)
    return json.loads(out.stdout)


class Builder:
    def __init__(self, args):
        self.args = args
        self.src = args.src.resolve()
        self.deps = args.deps.resolve()
        self.out = args.out.resolve()
        self.work = self.out / "work"
        self.modules = self.work / "modules"
        self.libs = []
        self.modulemaps = []
        self.clang_includes = []
        dev = args.developer_dir
        self.sdk = dev / "Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk"
        self.swift_sdk = self.sdk  # replaced by overlay in build()
        self.clang = dev / "Toolchains/XcodeDefault.xctoolchain/usr/bin/clang"
        self.clangxx = dev / "Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++"
        self.actool = dev / "usr/bin/actool"
        self.target = f"{args.arch}-apple-ios{args.minos}"
        self.env = dict(os.environ, DEVELOPER_DIR=str(dev))

    def clang_flags(self):
        return [str(self.clang), "-target", self.target, "-isysroot", str(self.sdk),
                "-O2", "-fobjc-arc", "-fmodules", "-Wno-everything"]

    def swift_flags(self, opt="-O"):
        return [str(self.args.swiftc), "-target", self.target, "-sdk", str(self.swift_sdk),
                opt, "-swift-version", "5", "-D", "SWIFT_PACKAGE",
                "-I", str(self.modules)] + \
               [flag for mm in self.modulemaps for flag in ("-Xcc", f"-fmodule-map-file={mm}")] + \
               [flag for d in self.clang_includes for flag in ("-Xcc", f"-I{d}")]

    def build_clang_target(self, pkg_dir, target):
        name = target["c99name"]
        tpath = pkg_dir / target["path"]
        objs = []
        for rel in target["sources"]:
            src = tpath / rel
            if src.suffix not in (".c", ".m", ".mm", ".cpp", ".cc"):
                continue
            obj = self.work / "obj" / name / (rel.replace("/", "_") + ".o")
            obj.parent.mkdir(parents=True, exist_ok=True)
            compiler = self.clangxx if src.suffix in (".cpp", ".cc", ".mm") else self.clang
            flags = self.clang_flags()
            flags[0] = str(compiler)
            if src.suffix in (".cpp", ".cc", ".mm"):
                flags += ["-std=c++17"]
            run(flags + [f"-I{tpath}", f"-I{tpath}/include", "-c", src, "-o", obj],
                env=self.env)
            objs.append(obj)
        lib = self.work / f"lib{name}.a"
        run(["/usr/bin/libtool", "-static", "-o", lib] + objs, env=self.env)
        self.libs.append(lib)
        # Module map so Swift can `import <name>`.
        headers = sorted((tpath / "include").glob("*.h")) or sorted(tpath.glob("*.h"))
        mm_dir = self.modules / name
        mm_dir.mkdir(parents=True, exist_ok=True)
        lines = [f"module {name} {{"]
        for h in headers:
            lines.append(f'  header "{h}"')
        lines += ["  export *", "}"]
        mm = mm_dir / "module.modulemap"
        mm.write_text("\n".join(lines) + "\n")
        self.modulemaps.append(mm)
        self.clang_includes += [tpath, tpath / "include"]
        print(f"clang target {name}: {len(objs)} objs, {len(headers)} headers")

    def build_swift_target(self, pkg_dir, target, pkg_name):
        name = target["c99name"]
        tpath = pkg_dir / target["path"]
        sources = [tpath / rel for rel in target["sources"] if rel.endswith(".swift")]
        extra = []
        # SPM synthesizes Bundle.module for resource targets; reproduce it.
        if target.get("resources") and any("Bundle.module" in s.read_text(errors="ignore")
                                           for s in sources):
            accessor = self.work / f"{name}-resource-accessor.swift"
            bundle = f"{pkg_name}_{name}.bundle"
            accessor.write_text(
                "import Foundation\n"
                "extension Foundation.Bundle {\n"
                f'  static let module: Bundle = Bundle(path: Bundle.main.bundlePath + "/{bundle}")'
                " ?? Bundle.main\n}\n")
            extra.append(accessor)
        lib = self.work / f"lib{name}.a"
        run(self.swift_flags() + [
            "-module-name", name,
            "-emit-module", "-emit-module-path", self.modules / f"{name}.swiftmodule",
            "-emit-library", "-static", "-o", lib,
            "-Xcc", f"-I{tpath}", "-Xcc", f"-I{tpath}/include",
        ] + sources + extra, env=self.env)
        self.libs.append(lib)
        print(f"swift target {name}: {len(sources)} sources")

    def build_package_target(self, pkg_dir, target_name):
        info = describe(self.args.swift, pkg_dir)
        for target in info["targets"]:
            if target["name"] == target_name and target["type"] == "library":
                if target["module_type"] == "ClangTarget":
                    self.build_clang_target(pkg_dir, target)
                else:
                    self.build_swift_target(pkg_dir, target, info["name"])
                return target
        raise SystemExit(f"target {target_name} not found in {pkg_dir}")

    def make_sdk_overlay(self):
        # Swift 6.4 cannot parse the iOS 17 SDK's SwiftUI.swiftinterface
        # (os_log string interpolation in an @inlinable body), which AVKit's
        # Swift module imports. Copy the (stripped, ~64 MB) SDK and patch
        # that one interpolation; the generated code is unaffected because
        # nothing here inlines SwiftUI's Environment getter.
        overlay = self.work / "sdk-overlay"
        shutil.copytree(self.sdk, overlay, symlinks=True)
        for iface in overlay.glob(
                "System/Library/Frameworks/SwiftUI.framework/Modules/"
                "SwiftUI.swiftmodule/*.swiftinterface"):
            text = iface.read_text()
            patched = text.replace(r"Accessing Environment<\(Value.self)>",
                                   "Accessing Environment<Value>")
            if patched != text:
                iface.chmod(0o644)
                iface.write_text(patched)
                print(f"sdk overlay: patched {iface.name}")
        self.swift_sdk = overlay

    def build(self):
        if self.out.exists():
            raise SystemExit(f"output exists: {self.out} (remove it first)")
        self.modules.mkdir(parents=True)
        self.make_sdk_overlay()
        for pkg, target in DEP_ORDER:
            self.build_package_target(self.deps / pkg, target)
        self.build_package_target(self.src / "Deps/DepictionKit", "DepictionKit")

        app = self.out / "Sileo.app"
        app.mkdir(parents=True)

        # Generated Swift->ObjC header (WhiteBlur.m imports Sileo-Swift.h).
        swift_sources = sorted((self.src / "Sileo").rglob("*.swift"))
        header_dirs = sorted({str(p.parent) for p in (self.src / "Sileo").rglob("*.h")})
        header_dirs += [str(self.src / "Deps/libzstd"), str(self.src / "Deps/liblzma"),
                        str(self.src / "Deps/liblz4")]
        gen_header = self.work / "Sileo-Swift.h"
        run(self.swift_flags(opt="-Onone") + [
            "-module-name", "Sileo", "-typecheck",
            "-import-objc-header", self.src / "Sileo/Sileo-Bridging-Header.h",
            "-emit-objc-header-path", gen_header,
        ] + [flag for d in header_dirs for flag in ("-Xcc", f"-I{d}")] + swift_sources,
            env=self.env)
        # The generated header @imports Swift-only modules clang cannot
        # load; WhiteBlur.m only needs Sileo own classes from it.
        text = gen_header.read_text()
        for mod in ("Alderis", "LNZTreeView", "Onboarding", "SwipeCellKit",
                    "Cosmos", "Down", "DepictionKit", "Evander", "SQLite",
                    "ZippyJSON", "LNPopupController"):
            text = text.replace("@import " + mod + ";" + chr(10), "")
        # Forward declarations for types from the stripped Swift modules
        # (header parsing only; real classes link from the static libs).
        nl = chr(10)
        stubs = nl.join([
            "@protocol LNZTreeViewDataSource;",
            "@protocol LNZTreeViewDelegate;",
            "@protocol HBColorPickerDelegate;",
            "@interface OnboardingViewController : UIViewController",
            "@end",
            "@interface SwipeCollectionViewCell : UICollectionViewCell",
            "@end", ""])
        text = text.replace("@import UIKit;", "@import UIKit;" + nl + stubs, 1)
        gen_header.write_text(text)
        header_dirs.append(str(self.work))

        # Sileo ObjC/C sources.
        objs = []
        for src in sorted((self.src / "Sileo").rglob("*")):
            if src.suffix not in (".c", ".m"):
                continue
            obj = self.work / "obj" / "Sileo" / (src.name + ".o")
            obj.parent.mkdir(parents=True, exist_ok=True)
            # ZKSwizzle.m is manual-retain-release upstream (per-file
            # -fno-objc-arc in the Xcode project); ARC rejects its retain.
            mrc = ["-fno-objc-arc"] if src.name == "ZKSwizzle.m" else []
            run(self.clang_flags() + mrc + [f"-I{d}" for d in header_dirs] +
                ["-c", src, "-o", obj], env=self.env)
            objs.append(obj)

        # memrchr is glibc-only; dpkgversion.c expects it from the
        # jailbreak bootstrap libc. Provide a local compat definition.
        compat = self.work / "plj110-compat.c"
        compat.write_text(
            "#include <stddef.h>\n"
            "void *memrchr(const void *s, int c, size_t n) {\n"
            "    const unsigned char *p = (const unsigned char *)s;\n"
            "    while (n--) if (p[n] == (unsigned char)c) return (void *)(p + n);\n"
            "    return NULL;\n}\n")
        compat_obj = self.work / "obj" / "plj110-compat.o"
        run(self.clang_flags() + ["-c", compat, "-o", compat_obj], env=self.env)
        objs.append(compat_obj)

        # Sileo Swift sources, linked into the executable.
        print(f"Sileo: {len(swift_sources)} swift, {len(objs)} objc/c")
        frameworks = ["UIKit", "Foundation", "Security", "WebKit", "AVKit",
                      "MessageUI", "SafariServices", "BackgroundTasks"]
        run(self.swift_flags(opt="-Osize") + [
            "-module-name", "Sileo",
            "-import-objc-header", self.src / "Sileo/Sileo-Bridging-Header.h",
        ] + [flag for d in header_dirs for flag in ("-Xcc", f"-I{d}")] + [
            "-emit-executable", "-o", app / "Sileo",
        ] + swift_sources + objs + self.libs + self.storm_tbds() + [
            "-lsqlite3", "-lz", "-lbz2", "-lc++", "-liconv",
            # Swift references category selectors without referencing an archive
            # symbol. Load Objective-C category members before dead stripping.
            "-Xlinker", "-ObjC", "-Xlinker", "-dead_strip",
            "-Xlinker", "-rpath", "-Xlinker", "/var/storm/usr/lib",
        ] + [flag for fw in frameworks for flag in ("-framework", fw)],
            env=self.env)

        # giveMeRoot: PLJ110 rootexec shim, not upstream's setuid binary.
        rootexec = Path(__file__).resolve().parent / "rootexec/giveMeRoot.c"
        run([self.clang, "-target", self.target, "-isysroot", self.sdk, "-O2",
             "-Wall", "-Wextra", rootexec, "-o", app / "giveMeRoot"], env=self.env)

        self.assemble_resources(app)
        self.sign(app)
        self.manifest(app)

    def storm_tbds(self):
        # Upstream .tbd stubs are arm64-only with @rpath install names.
        # Keep the upstream tapi format verbatim (regenerating from scratch
        # produced stubs ld rejects as unknown file type); only add the
        # arm64e-ios target and point install-name at the storm bootstrap
        # copies (/var/storm/usr/lib/libzstd.1.dylib etc. from build.py).
        tbds = []
        for dep, lib in (("libzstd", "libzstd.1"), ("liblzma", "liblzma.5"),
                         ("liblz4", "liblz4.1")):
            text = (self.src / f"Deps/{dep}/{lib}.tbd").read_text()
            # Only targets: lists; the uuids target: is a single value.
            text = "\n".join(
                line.replace("arm64-ios", "arm64e-ios, arm64-ios")
                if line.lstrip().startswith(("targets:", "- targets:"))
                else line
                for line in text.splitlines()) + "\n"
            text = re.sub(r"install-name:\s*'[^']*'",
                          f"install-name:    '/var/storm/usr/lib/{lib}.dylib'",
                          text, count=1)
            out = self.work / f"{lib}.tbd"
            out.write_text(text)
            tbds.append(out)
        return tbds

    def assemble_resources(self, app):
        # Localizations and loose resources from the Sileo target.
        for item in sorted((self.src / "Sileo").iterdir()):
            if item.suffix in (".lproj", ".bundle"):
                shutil.copytree(item, app / item.name)
        for locale in (self.src / "Sileo/Sileo").glob("*.lproj"):
            shutil.copytree(locale, app / locale.name, dirs_exist_ok=True)
        # UIKit resolves UIMainStoryboardFile before AppDelegate launch.
        donor = self.args.compiled_ui
        if donor:
            metadata = plistlib.loads((donor / "Info.plist").read_bytes())
            if metadata["CFBundleShortVersionString"] != "2.5.1":
                raise ValueError("expected 2.5.1 UI resources")
            for pattern in ("*.nib", "*.png", "Assets.car", "Licenses.plist"):
                for resource in donor.glob(pattern):
                    (shutil.copytree if resource.is_dir() else shutil.copyfile)(resource, app / resource.name)
        def compile_ui(source, compiled):
            if donor:
                origin = donor / compiled.relative_to(app)
                if compiled.suffix == ".storyboardc":
                    shutil.copytree(origin, compiled)
                elif not compiled.exists():
                    raise FileNotFoundError(origin)
            else:
                run([self.args.developer_dir / "usr/bin/ibtool", "--compile", compiled,
                     "--module", "Sileo", "--minimum-deployment-target", self.args.minos,
                     "--target-device", "iphone", "--target-device", "ipad", source],
                    env=self.env)
        for source in sorted(app.glob("*.lproj/*.storyboard")):
            compile_ui(source, source.with_suffix(".storyboardc"))
            source.unlink()
        for source in sorted((self.src / "Sileo").rglob("*.xib")):
            compile_ui(source, app / (source.stem + ".nib"))
        for bundle in (self.deps / "Down/Sources/Down/Resources").glob("*.bundle"):
            if "macOS" not in bundle.name:
                shutil.copytree(bundle, app / "Down_Down.bundle")
        # Asset catalog (app icon + images) via actool if it runs standalone.
        partial = self.work / "asset-info.plist"
        if donor:
            partial.write_bytes(plistlib.dumps({k: v for k, v in metadata.items()
                                               if k.startswith("CFBundleIcon")}))
        else:
            try:
                run([self.actool, self.src / "Sileo/Assets.xcassets",
                     "--compile", app, "--platform", "iphoneos",
                     "--minimum-deployment-target", self.args.minos,
                     "--app-icon", "AppIcon",
                     "--output-partial-info-plist", partial], env=self.env)
                print("actool: Assets.car compiled")
            except (subprocess.CalledProcessError, OSError):
                print("actool failed; falling back to loose icon PNGs")
                for png in (self.src / "Sileo/Icons").rglob("*.png"):
                    shutil.copyfile(png, app / png.name)

        info = plistlib.loads((self.src / "Sileo/Info.plist").read_bytes())
        subs = {"$(EXECUTABLE_NAME)": "Sileo", "$(PRODUCT_NAME)": "Sileo",
                "$(DISPLAY_NAME)": "Sileo", "$(DEVELOPMENT_LANGUAGE)": "en",
                "$(PRODUCT_BUNDLE_IDENTIFIER)": "org.coolstar.SileoStore",
                "$(MARKETING_VERSION)": "2.5.1", "$(CURRENT_PROJECT_VERSION)": "1"}
        def fix(v):
            if isinstance(v, str):
                for k, val in subs.items():
                    v = v.replace(k, val)
                return v
            if isinstance(v, list):
                return [fix(x) for x in v]
            if isinstance(v, dict):
                return {k: fix(x) for k, x in v.items()}
            return v
        info = fix(info)
        info.update({
            "CFBundleIdentifier": "org.coolstar.SileoStore",
            "CFBundleExecutable": "Sileo",
            "CFBundleName": "Sileo",
            "CFBundleDisplayName": "Sileo",
            "CFBundlePackageType": "APPL",
            "CFBundleShortVersionString": "2.5.1",
            "CFBundleVersion": "1",
            "CFBundleSupportedPlatforms": ["iPhoneOS"],
            "MinimumOSVersion": self.args.minos,
            "DTPlatformName": "iphoneos",
            "UIDeviceFamily": [1, 2],
            "LSRequiresIPhoneOS": True,
        })
        if partial.exists():
            info.update(plistlib.loads(partial.read_bytes()))
        (app / "Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_BINARY))
        (app / "PkgInfo").write_bytes(b"APPL????")

    def sign(self, app):
        ents = plistlib.loads((self.src / "Sileo/Entitlements.entitlements").read_bytes())
        ents["application-identifier"] = "org.coolstar.SileoStore"
        ents_path = self.work / "Sileo.entitlements"
        ents_path.write_bytes(plistlib.dumps(ents))
        # Strip local symbols: boot payload has a 20 MiB ceiling and the
        # unstripped Swift binary alone pushes the candidate over it.
        strip = self.args.developer_dir / "Toolchains/XcodeDefault.xctoolchain/usr/bin/strip"
        run([strip, "-x", app / "Sileo"], env=self.env)
        run(["/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none",
             app / "giveMeRoot"], env=self.env)
        run(["/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none",
             "--entitlements", ents_path, app], env=self.env)
        run(["/usr/bin/codesign", "--verify", app], env=self.env)
        (app / "Sileo").chmod(0o755)
        (app / "giveMeRoot").chmod(0o755)

    def manifest(self, app):
        files = {}
        for path in sorted(app.rglob("*")):
            if path.is_file() and not path.is_symlink():
                data = path.read_bytes()
                files[str(path.relative_to(app))] = {
                    "size": len(data),
                    "sha256": hashlib.sha256(data).hexdigest(),
                    "mode": oct(path.stat().st_mode & 0o7777),
                }
        doc = {"app": "Sileo.app", "version": "2.5.1", "arch": self.args.arch,
               "minos": self.args.minos, "prefix": "/var/storm",
               "hardware_verified": False, "files": files}
        (self.out / "manifest.json").write_text(json.dumps(doc, indent=2) + "\n")
        print(f"SILEO_SHA256 {files['Sileo']['sha256']}")
        print(f"GIVEMEROOT_SHA256 {files['giveMeRoot']['sha256']}")
        print(f"Built {app} ({len(files)} files); NOT staged or hardware verified")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parents[2]
    ap.add_argument("--src", type=Path, default=root / ".local/plj110/sileo-src")
    ap.add_argument("--deps", type=Path, default=root / ".local/plj110/sileo-deps")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--compiled-ui", type=Path, help="Sileo 2.5.1 release Sileo.app (resources only)")
    ap.add_argument("--arch", default="arm64e")
    ap.add_argument("--minos", default="16.0")
    ap.add_argument("--developer-dir", type=Path,
                    default=Path.home() / "Downloads/Xcode.app/Contents/Developer")
    ap.add_argument("--swiftc", type=Path,
                    default=Path("/Library/Developer/CommandLineTools/usr/bin/swiftc"))
    ap.add_argument("--swift", type=Path,
                    default=Path("/Library/Developer/CommandLineTools/usr/bin/swift"))
    Builder(ap.parse_args()).build()


if __name__ == "__main__":
    main()

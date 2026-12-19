#!/usr/bin/env python3
"""Host-side validation for the CoreBrightness auto-brightness seed.

Checks, without a device:
  * the XML plist body embedded in plj110_seed_corebrightness
    (kern_exec.c) parses and carries the expected state + curve;
  * the display container UUID is byte-identical in kern_exec.c and in
    PLJ110Framebuffer.cpp (PLJ110_DISPLAY_CONTAINER_ID), in canonical form;
  * the framebuffer publishes VendorID/ProductID/kUSBContainerID;
  * the MG capabilities epoch marker is the 20261127 one;
  * the seeded two-segment curve approximates the OPPO factory
    lux -> level table (Android DisplayDeviceConfig, captured
    2026-11-27) within tolerance;
  * the merge design (2026-11-28): an existing CB plist is read whole
    (not just the first 2048 bytes) and searched for the state key; a
    file already carrying DisplayBrightnessAuto is left untouched; an
    XML file missing the key is merged by inserting the fragment
    before the root </dict> (simulated here in Python: unrelated keys
    survive, the curve lands complete, and a pre-existing
    DisplayPreferences dict is not duplicated); a binary plist falls
    back to backup (.plj110-before-seed) + replace, per the keyboard
    dictation seed's in-tree pattern;
  * force mode updates real XML and binary plist buffers using the
    kernel helpers, including shared binary boolean objects.
"""
import ctypes
import errno
import plistlib
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KERN = (ROOT / "plj110/kernel/src/bsd/kern/kern_exec.c").read_text()
FB = (ROOT / "plj110/kernel/src/iokit/Kernel/arm/PLJ110Framebuffer.cpp").read_text()

UUID = "7C9E6993-1102-4A5B-8C7D-202611270001"

# Android factory curve for this panel (dumpsys DisplayDeviceConfig):
# lux -> normalized brightness level.
FACTORY = {
    0: 0.011747006, 128: 0.23580436, 256: 0.37183917, 384: 0.3958453,
    512: 0.41985148, 640: 0.4438576, 768: 0.46786374, 896: 0.49186987,
    1024: 0.51587605, 2048: 0.7079252, 4096: 1.0,
}


def seed_function():
    start = KERN.index("plj110_seed_corebrightness(proc_t p")
    end = KERN.index("\n}\n", start)
    return KERN[start:end]


def unescape_c(raw):
    return raw.encode().decode("unicode_escape")


def seed_plist():
    fn = seed_function()
    m = re.search(r'static const char body\[\]="(.*?)";', fn, re.S)
    assert m, "body string not found"
    return plistlib.loads(unescape_c(m.group(1)).encode())


def seed_fragment(name):
    fn = seed_function()
    m = re.search(r'static const char %s\[\]="(.*?)";' % name, fn, re.S)
    assert m, "%s string not found" % name
    return unescape_c(m.group(1))


def merge_insert(existing_xml, fragment):
    """Mirror the kernel merge: insert before the LAST </dict>."""
    ins = existing_xml.rfind("</dict>")
    assert ins >= 0
    return existing_xml[:ins] + fragment + existing_xml[ins:]


def two_segment(lux, lux1, bl1, lux2, bl2, floor):
    if lux <= 0:
        return floor
    if lux < lux1:
        return floor + (bl1 - floor) * (lux / lux1)
    if lux < lux2:
        return bl1 + (bl2 - bl1) * ((lux - lux1) / (lux2 - lux1))
    return bl2


class TestCoreBrightnessSeed(unittest.TestCase):
    def test_plist_structure(self):
        p = seed_plist()
        self.assertIs(p["DisplayBrightnessAuto"], True)
        prefs = p["DisplayPreferences"]
        self.assertEqual(list(prefs.keys()), [UUID])
        curve = prefs[UUID]["AutoBrightnessCurve"]
        self.assertEqual(curve["Version"], 1)
        self.assertEqual(curve["Lux1"], 256.0)
        self.assertEqual(curve["Backlight1"], 0.3718)
        self.assertEqual(curve["Lux2"], 4096.0)
        self.assertEqual(curve["Backlight2"], 1.0)

    def test_uuid_canonical_and_shared(self):
        self.assertRegex(UUID, r"^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$")
        m = re.search(r'#define PLJ110_DISPLAY_CONTAINER_ID\s+"([^"]+)"', FB)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), UUID)
        self.assertIn(UUID, seed_function())

    def test_framebuffer_identity(self):
        self.assertIn("#define PLJ110_DISPLAY_VENDOR_ID", FB)
        self.assertIn("#define PLJ110_DISPLAY_PRODUCT_ID", FB)
        for key in ("VendorID", "ProductID", "kUSBContainerID"):
            self.assertIn(f'setProperty("{key}"', FB)
        # backlight-child identity rides the PLJ110 publishLevel branch
        i = FB.index("publishLevel(fBlLevel, 0, PLJ110_BL_DBV_MAX)")
        j = FB.index('bl->setProperty("kUSBContainerID"')
        self.assertLess(i, j)

    def test_epoch_bumped(self):
        self.assertIn("refresh-capabilities-20261127", KERN)
        self.assertNotIn("refresh-capabilities-20261126", KERN)

    def test_gate_and_call_site(self):
        fn = seed_function()
        self.assertIn('plj110_arg("plj110_cb_seed",2)', fn)  # default force-on
        self.assertIn("plj110_seed_corebrightness(p,scratch_addr", KERN)

    def test_whole_file_probe_and_untouched_when_key_present(self):
        fn = seed_function()
        # the state-key search runs over the whole read (srclen), not a
        # fixed 2048-byte prefix probe
        self.assertIn("plj110_local_storage_contains(src,(unsigned)srclen,probe", fn)
        self.assertNotIn("first 2048 bytes", fn)
        # a file already carrying the key returns before any rename
        has = fn.index("already has DisplayBrightnessAuto; not modified")
        rename = fn.index("rename_args")
        self.assertLess(has, rename)

    def test_merge_paths_present(self):
        fn = seed_function()
        self.assertIn("com.apple.CoreBrightness.plj110-before-seed.plist", fn)
        self.assertIn("merged (DisplayBrightnessAuto added", fn)
        self.assertIn("too large to merge; left alone", fn)
        self.assertIn("no </dict> in the existing", fn)
        # binary plist fallback: detect bplist00, replace with backup
        self.assertIn('"bplist00"', fn)
        self.assertIn("is a binary plist", fn)
        self.assertIn("original backed up", fn)

    def test_merge_simulation_preserves_existing_keys(self):
        existing = (
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<plist version="1.0">\n<dict>\n'
            "\t<key>CBBlueReductionStatus</key>\n\t<integer>2</integer>\n"
            "\t<key>SomeLearnedValue</key>\n\t<real>0.5</real>\n"
            "</dict>\n</plist>\n"
        )
        merged = merge_insert(existing, seed_fragment("frag_full"))
        p = plistlib.loads(merged.encode())
        # unrelated pre-existing keys survive untouched
        self.assertEqual(p["CBBlueReductionStatus"], 2)
        self.assertEqual(p["SomeLearnedValue"], 0.5)
        # state key + complete fitted curve landed
        self.assertIs(p["DisplayBrightnessAuto"], True)
        curve = p["DisplayPreferences"][UUID]["AutoBrightnessCurve"]
        self.assertEqual(curve["Version"], 1)
        self.assertEqual(curve["Lux1"], 256.0)
        self.assertEqual(curve["Backlight1"], 0.3718)
        self.assertEqual(curve["Lux2"], 4096.0)
        self.assertEqual(curve["Backlight2"], 1.0)

    def test_merge_simulation_keeps_existing_display_preferences(self):
        existing = (
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<plist version="1.0">\n<dict>\n'
            "\t<key>DisplayPreferences</key>\n\t<dict>\n"
            "\t\t<key>ADHOC-UUID</key>\n\t\t<dict/>\n\t</dict>\n"
            "</dict>\n</plist>\n"
        )
        # kernel picks frag_auto when DisplayPreferences already exists
        merged = merge_insert(existing, seed_fragment("frag_auto"))
        p = plistlib.loads(merged.encode())
        self.assertIs(p["DisplayBrightnessAuto"], True)
        self.assertEqual(list(p["DisplayPreferences"].keys()), ["ADHOC-UUID"])

    def test_fragment_matches_body(self):
        # the merge fragment must carry the same state + curve as the
        # create-only body, so both write paths converge
        frag = seed_fragment("frag_full")
        wrapped = ('<plist version="1.0">\n<dict>\n' + frag + "</dict>\n</plist>\n")
        p = plistlib.loads(wrapped.encode())
        self.assertEqual(p, seed_plist())

    def test_curve_fit(self):
        curve = seed_plist()["DisplayPreferences"][UUID]["AutoBrightnessCurve"]
        worst = 0.0
        for lux, want in FACTORY.items():
            got = two_segment(lux, curve["Lux1"], curve["Backlight1"],
                              curve["Lux2"], curve["Backlight2"], FACTORY[0])
            worst = max(worst, abs(got - want))
        self.assertLessEqual(worst, 0.05, f"worst fit error {worst}")


class TestCoreBrightnessForce(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        library = Path(temp.name) / "force.dylib"
        source = """
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "plj110_cb_force_auto.inc"

int force_binary(uint8_t *buffer, size_t *length, size_t capacity, bool *added)
{
    static const char key[] = "DisplayBrightnessAuto";
    return plj110_cb_force_binary(buffer, length, capacity, key, sizeof(key) - 1, added);
}

int force_xml(char *buffer, size_t length)
{
    return plj110_cb_force_xml(buffer, length);
}
"""
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-dynamiclib",
             "-I", str(ROOT / "plj110/kernel/src/bsd/kern"), "-x", "c", "-",
             "-o", str(library)],
            input=source, text=True, check=True,
        )
        cls.force = ctypes.CDLL(str(library))
        cls.force.force_binary.argtypes = [
            ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t), ctypes.c_size_t,
            ctypes.POINTER(ctypes.c_bool),
        ]
        cls.force.force_xml.argtypes = [ctypes.c_void_p, ctypes.c_size_t]

    def binary(self, original):
        buffer = ctypes.create_string_buffer(original, 8192)
        length = ctypes.c_size_t(len(original))
        added = ctypes.c_bool()
        status = self.force.force_binary(buffer, ctypes.byref(length), len(buffer),
                                         ctypes.byref(added))
        return status, added.value, buffer.raw[:length.value]

    def test_binary_preserves_other_references_to_false(self):
        before = {"DisplayBrightnessAuto": False, "NightShift": False,
                  "DisplayPreferences": {"panel": {"Learned": False}}}
        original = plistlib.dumps(before, fmt=plistlib.FMT_BINARY)
        status, added, updated = self.binary(original)
        self.assertEqual((status, added), (0, False))
        self.assertEqual(plistlib.loads(updated), dict(before, DisplayBrightnessAuto=True))
        self.assertEqual(self.binary(updated), (errno.EALREADY, False, updated))

    def test_binary_inserts_missing_key_and_keeps_nested_keys(self):
        for count in (0, 14, 65, 130):
            with self.subTest(count=count):
                before = {f"key{i}": i for i in range(count)}
                if count:
                    before["DisplayPreferences"] = {"DisplayBrightnessAuto": False}
                original = plistlib.dumps(before, fmt=plistlib.FMT_BINARY)
                status, added, updated = self.binary(original)
                self.assertEqual((status, added), (0, True))
                self.assertEqual(plistlib.loads(updated), dict(before, DisplayBrightnessAuto=True))

    def test_binary_rejects_invalid_trailer_and_wrong_value_type(self):
        original = plistlib.dumps({"DisplayBrightnessAuto": "false"}, fmt=plistlib.FMT_BINARY)
        for data in (original, original[:-1]):
            self.assertEqual(self.binary(data), (errno.EINVAL, False, data))

    def test_xml_preserves_nested_key_and_other_booleans(self):
        before = {"DisplayBrightnessAuto": False, "DisplayPreferences": {
            "DisplayBrightnessAuto": False, "NightShift": False}}
        original = plistlib.dumps(before)
        buffer = ctypes.create_string_buffer(original)
        self.assertEqual(self.force.force_xml(buffer, len(original)), 0)
        self.assertEqual(plistlib.loads(buffer.raw[:-1]), dict(before, DisplayBrightnessAuto=True))
        self.assertEqual(self.force.force_xml(buffer, len(original)), errno.EALREADY)
        original = plistlib.dumps({"DisplayPreferences": before})
        buffer = ctypes.create_string_buffer(original)
        self.assertEqual(self.force.force_xml(buffer, len(original)), errno.ENOENT)
        self.assertEqual(buffer.raw[:-1], original)


class TestAmbientLightBroadcastProbe(unittest.TestCase):
    """ALS HID: late subscriber replay + iOS27 setProperties key probe."""

    @classmethod
    def setUpClass(cls):
        cls.als = (ROOT / "plj110/kernel/src/iokit/Kernel/arm/hid/"
                   "PLJ110AmbientLight.inc").read_text()

    def test_open_replays_current_lux(self):
        self.assertIn("PLJ110AmbientLight::open", self.als)
        self.assertIn("fReplay = true", self.als)
        self.assertIn("sample.sequence != self->fSequence || self->fReplay", self.als)
        self.assertIn("PLJ110ALSOpenCount", self.als)

    def test_setproperties_keys_logged(self):
        self.assertIn("PLJ110 ALS: setProperties %s", self.als)
        self.assertIn("PLJ110ALSSetPropCount", self.als)
        self.assertIn("OSCollectionIterator::withCollection(properties)", self.als)


if __name__ == "__main__":
    unittest.main()

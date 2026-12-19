"""User-visible PLJ110 identity with an iOS 16-compatible product/artwork profile.

The compatibility product ID is from the locally captured D22AP identity
(work/legacy-import/hackios-plj110/xnuloader/identity.h). It selects an existing
MobileGestalt product table entry; DISPLAY_NAME is an independent custom label.
The compatible list also retains MT6993 for hardware isolation. Display labels
are separate from the internal iPhone10,3 identity used for DeviceClass.
"""
import struct

DISPLAY_NAME = 'iPhone20'
SERIAL_NUMBER = 'ST0RMYN0E'
COMPATIBILITY_PRODUCT = 'iPhone10,3'
COMPATIBILITY_BOARD = 'D22AP'
COMPATIBILITY_BOARD_ID = 0x06  # D22AP ApBoardID in the signed 20H392 BuildManifest
MODEL_NUMBER = 'PLJ110'
REGION_INFO = 'CN/A'  # software display suffix, not Apple factory data
PRODUCT_ID = bytes.fromhex('fd079b298144a7deb4d7c87fef3eb474d8f0e7eb')
# iOS 27 24A446 is the iPhone17,1 (D93AP) system. Its audio routing database,
# actuator settings and BBUpdater radio selection have no D22 entry, so the
# APFS/D93 boot presents the stock D93AP identity (EmbeddedDeviceTrees-12661.2.20).
D93_PRODUCT = 'iPhone17,1'
D93_BOARD = 'D93AP'
D93_TARGET = 'D93'
D93_BOARD_ID = 0x0C  # D93AP ApBoardID in the signed 24A446 BuildManifest
D93_PRODUCT_ID = bytes.fromhex('a351ffa1679865574bc0d49e674d563e3b996948')


def _cstr(value):
    if not value or '\0' in value:
        raise ValueError('identity strings must be nonempty and contain no NUL')
    return value.encode('utf-8') + b'\0'


def serial_property():
    serial = SERIAL_NUMBER.encode('ascii')
    if not 1 <= len(serial) <= 31 or any(c < 0x21 or c > 0x7e for c in serial):
        raise ValueError('serial must be 1..31 printable ASCII characters')
    return serial.ljust(32, b'\0')


def product_properties(island=False, d93=False):
    if len(PRODUCT_ID) != 20 or len(D93_PRODUCT_ID) != 20:
        raise ValueError('MobileGestalt product-id must contain 20 bytes')
    d93_extra = [
        ('unique-model', _cstr(D93_BOARD)),
        ('sub-product-type', _cstr(D93_PRODUCT)),
        ('fdr-product-type', _cstr(D93_PRODUCT)),
        ('app-macho-architecture', _cstr('arm64e')),
    ] if d93 else []
    return [
        ('product-name', _cstr(DISPLAY_NAME)),
        ('product-description', _cstr(DISPLAY_NAME)),
        ('product-id', D93_PRODUCT_ID if d93 else PRODUCT_ID),
        ('compatible-device-fallback', _cstr('iPhone16,1' if d93 else 'iPhone9,2')),
        ('artwork-device-idiom', _cstr('phone')),
        # 20H392 SBUIIsSystemApertureEnabled recognises 2556/2796, not
        # D22's 2436. Artwork only: do not spoof ProductType/board/canvas.
        ('artwork-device-subtype', struct.pack('<I', 2622 if d93 else 2556 if island else 2436)),
        ('artwork-scale-factor', struct.pack('<I', 3)),
        # Current framebuffer supports BGRA8/sRGB, not the D22AP P3 path.
        ('artwork-display-gamut', _cstr('sRGB')),
    ] + d93_extra


def model_properties():
    def padded(value):
        data = value.encode('ascii')
        if not 1 <= len(data) < 32 or b'\0' in data:
            raise ValueError('model fields must fit a 32-byte ASCII property')
        return data.ljust(32, b'\0')
    return [
        ('model-number', padded(MODEL_NUMBER)),
        ('region-info', padded(REGION_INFO)),
        ('regulatory-model-number', padded(MODEL_NUMBER)),
    ]

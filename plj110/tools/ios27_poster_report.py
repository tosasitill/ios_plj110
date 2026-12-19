"""Offline D93 24A446 PosterBoard health checks for ios27_boot_report.py.

Only inspect known public Firehose log signatures in Persist and Special.
No unified-log text dump, URL reconstruction, private record decoding or
device access. Times are archive continuous seconds, not USB timestamps.
"""
from collections import Counter
import ctypes
import re
import struct


# Offsets within this exact shared cache, not absolute PCs or process IDs.
# For shared-cache Firehose records bit 0x20 supplies the extended offset.
CACHE = bytes.fromhex('D199BC057E6735F8A8A575D1A71B2480')
MIGRATION = 0xA11535EA      # Failed to migrate to Version %lu from %lu (%@)
ASSERTION = 0xA1144280      # common assertion template; require the exact method below
SETTINGS = 0x456EBA0C       # public client registration, not successful presentation
EVENTS = {
    MIGRATION: 'store_migration_failed',
    0xA115F158: 'publisher_store_init_failed',
    SETTINGS: 'settings_observer',
    ASSERTION: 'modal_store_init_nil_assert',
    0x825F59DC: 'poster_scene_nil',
    0xA5675E2F: 'poster_style_still_nil',
    0x33C295F5: 'clock_view_off_center',
    0x33C296FA: 'clock_label_off_center',
}
BLOCKERS = ('store_migration_failed', 'publisher_store_init_failed', 'modal_store_init_nil_assert')
TRACE_NAME = re.compile(r'[0-9a-fA-F]{16}\.tracev3')
HEADER = struct.Struct('<IIQ')
RECORD = struct.Struct('<BBHIQQ')


def _require(ok):
    if not ok:
        raise ValueError('missing, inconsistent, unsupported or truncated 24A446 trace')


def _chunks(data):
    start = 0
    while start < len(data):
        _require(start + HEADER.size <= len(data))
        tag, sub, size = HEADER.unpack_from(data, start)
        start += HEADER.size
        end = start + size
        _require(end <= len(data))
        yield tag, sub, data[start:end]
        start = (end + 7) & ~7


def _decoder():
    # The legacy LZ4 tracev3_strings helper cannot read iOS 27 ZBM chunks.
    decode = ctypes.CDLL('/usr/lib/libcompression.dylib').compression_decode_buffer
    decode.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                       ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int)
    decode.restype = ctypes.c_size_t
    dest = ctypes.create_string_buffer(65537)

    def decompress(src):
        _require(src.startswith(b'ZBM\x0c'))
        n = decode(dest, len(dest), src, len(src), None, 0x702)  # COMPRESSION_LZBITMAP
        _require(0 < n < len(dest))
        return dest[:n]

    return decompress


def _batches(data, decode, boots, board=b'D93AP\0'):
    _require(board in (b'D93AP\0', b'D22AP\0'))
    chunks = _chunks(data)
    tag, sub, h = next(chunks, (None, None, b''))
    _require((tag, sub, len(h)) == (0x1000, 17, 208) and
             struct.unpack_from('<II', h) == (1, 1) and
             h[72:79] == b'24A446\0' and h[88:94] == board and
             struct.unpack_from('<II', h, 120) == (0x6102, 24))
    # Never aggregate different boots or emit the boot identifier.
    boots.add(h[128:144])
    _require(len(boots) == 1 and bytes(16) not in boots)
    have_cache = False
    for tag, sub, part in chunks:
        _require(sub == 17)
        if tag == 0x600B:  # catalog UUID array, before the format tables
            _require(len(part) >= 24)
            size = struct.unpack_from('<H', part)[0]
            _require(size % 16 == 0 and 24 + size <= len(part))
            have_cache = any(part[i:i+16] == CACHE for i in range(24, 24 + size, 16))
            _require(have_cache)
        elif tag == 0x600D:
            _require(have_cache)
            yield decode(part)


def _records(data, keys):
    for tag, sub, page in _chunks(data):
        if tag != 0x6001:  # skip oversize/private, signpost and other non-Firehose data
            continue
        _require(sub == 0 and len(page) >= 32)
        stop = 16 + struct.unpack_from('<H', page, 16)[0]
        _require(32 <= stop <= len(page))
        base = struct.unpack_from('<Q', page, 24)[0]
        pos = 32
        while pos < stop:
            _require(pos + RECORD.size <= stop)
            kind, level, flags, offset, _, stamp = RECORD.unpack_from(page, pos)
            begin = pos + RECORD.size
            end = begin + (stamp >> 48)
            _require(end <= stop)
            pos = (end + 7) & ~7
            if kind != 4 or flags & 0xE != 4:  # only shared-cache log records
                continue
            key = offset + (0x80000000 if flags & 0x20 else 0)
            if key in keys:
                seconds = (base + (stamp & 0xFFFFFFFFFFFF)) / 1e9
                yield key, seconds, level, flags, page[begin:end]


def _events(data):
    for key, seconds, level, flags, payload in _records(data, EVENTS):
        version = None
        if key == MIGRATION:
            # Skip optional activity ID, private-data descriptor (not its
            # contents), caller, extended offset and subsystem. Read just
            # the two public unsigned longs, never the optional object.
            i = (8 if flags & 1 else 0) + (4 if flags & 0x40 else 0) + 6
            i += 2 if flags & 0x200 else 0
            if (len(payload) >= i + 22 and payload[i:i+4] == b'\x23\x03\x00\x08'
                    and payload[i+12:i+14] == b'\x00\x08'):
                to = struct.unpack_from('<Q', payload, i+4)[0]
                old = struct.unpack_from('<Q', payload, i+14)[0]
                version = f'{old}->{to}'
        elif key == ASSERTION:
            if level != 16 or not all(token in payload for token in (
                    b'initWithScene:dataStore:\0', b'PBFModalRootViewController.m\0',
                    b'Invalid condition not satisfying: _bs_assert_object != nil\0')):
                continue
        elif key == SETTINGS:
            if not all(token in payload for token in (
                    b'PRSWallpaperPublisher\0', b'com.apple.Preferences:',
                    b'Wallpaper Settings Transition Observer:')):
                continue
        yield EVENTS[key], seconds, version


def scan_archive(archive, visit, decode=None, *, board=b'D93AP\0'):
    """Read one boot only, checking the exact expected board, build and cache."""
    _require(not archive.is_symlink())
    if decode is None:
        decode = _decoder()
    boots = set()
    files = batches = 0
    for source in ('Persist', 'Special'):
        folder = archive / source
        _require(not folder.is_symlink())
        if not folder.exists():
            continue
        for path in sorted(folder.glob('*.tracev3')):
            _require(TRACE_NAME.fullmatch(path.name) and not path.is_symlink() and path.is_file())
            _require(path.stat().st_size <= 32 << 20)
            files += 1
            for batch in _batches(path.read_bytes(), decode, boots, board):
                batches += 1
                visit(batch)
    _require(batches > 0)
    return files, batches


def summarize_archive(archive, decode=None):
    """Read one boot only; failure evidence blocks acceptance, silence never passes."""
    counts, versions, first = Counter(), Counter(), {}

    def visit(batch):
        for name, seconds, version in _events(batch):
            counts[name] += 1
            first[name] = min(first.get(name, seconds), seconds)
            if version:
                versions[version] += 1

    files, batches = scan_archive(archive, visit, decode)
    reasons = [key for key in BLOCKERS if counts[key]]
    return dict(files=files, chunksets=batches, counts=counts, migration_failures=versions,
                first_archive_s=first, store_status='blocked' if reasons else 'unverified',
                blockers=reasons)

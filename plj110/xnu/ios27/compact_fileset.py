"""Discard only complete donor pages owned exclusively by replaced images."""
from kc_image import Image

PAGE = 0x4000


def clear_replaced_pages(emit):
    if emit.closure is None:
        return
    cache = emit.cache
    dead, live = set(), set()
    for name, (_, offset) in cache.entries.items():
        removed = name == 'com.apple.kernel' or name not in emit.closure
        for segment in Image(cache.data, offset).segments:
            if segment['name'] == '__LINKEDIT' or not segment['size']:
                continue
            begin = segment['va'] - cache.base
            end = begin + segment['size']
            if begin < 0 or end > len(cache.data):
                raise ValueError(f'Invalid source range for {name}')
            if removed:
                dead.update(range((begin + PAGE - 1) // PAGE, end // PAGE))
            else:
                live.update(range(begin // PAGE, (end + PAGE - 1) // PAGE))
    # Preserve root metadata and any pages shared with a retained image.
    for segment in cache.segments:
        if segment['name'] not in ('__PRELINK_TEXT', '__DATA_CONST', '__DATA_SPTM',
                                   '__TEXT_EXEC', '__DATA'):
            begin = segment['fileoff']
            live.update(range(begin // PAGE, (begin + segment['filesize'] + PAGE - 1) // PAGE))
    dropped = dead - live
    for index in dropped:
        emit.data[index * PAGE:(index + 1) * PAGE] = bytes(PAGE)
    emit.report['replaced_pages_cleared_before_native_placement'] = len(dropped)

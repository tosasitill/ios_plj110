#ifndef PLJ110_HEIF_METADATA_H
#define PLJ110_HEIF_METADATA_H
#include "heif_items.h"
#include "hevc_bitstream.h"
#include <CoreMedia/CoreMedia.h>
/* Internal owned metadata shared by the CM sample and raster adapters.
 * Raw ordered properties, dimg, auxiliary and item-offset IDs survive. Optional
 * extensions receives both ICC and nclx without inventing their precedence,
 * and this item's original mdcv/clli/amve as exact big-endian CM data.
 * Descriptive pasp creates an owned standard CM sample-aspect dictionary
 * with exact unsigned32 horizontal/vertical values, including in info alone.
 * It is not colr/inherited color, a resize, or a transform-metric inference.
 * amve is nominal source environment, never a derived display condition. */
int plj110_heif_copy_item_info(const struct plj110_heif_document *,
    const struct plj110_heif_image *, CFDictionaryRef *info, CFMutableDictionaryRef extensions);
/* Only colr: mdcv/clli/amve are NOT inherited as a graph's color interpretation.
 * Empty means no recognized color property, not a default color.
 * Known CICP mapping only; unknown code points remain in raw item info. */
int plj110_heif_copy_color_extensions(const struct plj110_heif_document *,
    const struct plj110_heif_image *, CFDictionaryRef *extensions);
/* Merge this AU's resolved base-layer direct/scalable prefix137/144/147/148 with
 * the item's mdcv/clli/amve and any supplied ambient extension.
 * A duplicate must agree exactly; errors leave extensions unchanged. This
 * is not persistent-video SEI state, derived-output metadata or tone mapping. */
int plj110_heif_resolve_hdr_extensions(CFMutableDictionaryRef, const struct plj110_hevc_hdr *);
/* Container non-unspecified CICP wins per field. Only missing/CICP2 uses
 * the selected SPS; resolved SEI147 supersedes that SPS transfer fallback.
 * Original VUI is never rewritten. Unknown non-2 codes stay raw/unmapped, never fall back.
 * Range is container nclx if present, otherwise normative SPS inference.
 * The returned dictionary also has the real/default SPS chroma locations. */
int plj110_heif_resolve_color_extensions(CFDictionaryRef container,
    const struct plj110_hevc_vui *, const struct plj110_hevc_hdr *, CFDictionaryRef *extensions);
int plj110_heif_copy_vui_info(const struct plj110_hevc_vui *, CFDictionaryRef *info);
#endif

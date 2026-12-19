/* Preserve CMPhoto/VT color interpretation without modifying decoded pixels. */
#ifndef PLJ110_VT_IMAGE_METADATA_H
#define PLJ110_VT_IMAGE_METADATA_H
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include "hevc_bitstream.h"

/* Raw SEI147 code point and its independent standard CM alternative string.
 * Unknown/unspecified code points stay raw, never become invented labels.
 * Merge is conflict-checked and allocation-atomic; no ordinary transfer
 * overwrite here. These helpers return errno values, not OSStatus. */
int plj110_hevc_merge_preferred_transfer(CFMutableDictionaryRef, const struct plj110_hevc_hdr *);
/* Owned TransferFunction/Gamma dictionary: preferred CM/raw value when
 * present, ordinary source value otherwise. Raw unknown clears the effective
 * transfer instead of falling back to an explicitly superseded SPS value.
 * CICP4/5 carry exact gamma2.2/2.8. No inferred raw code from CFString aliases. */
int plj110_hevc_copy_transfer_extensions(CFDictionaryRef, CFDictionaryRef *);

/* Typed CM/CV sample spacings: both exactly integral CFNumbers in 1..INT64_MAX.
 * Raw pasp remains unsigned32; transformed raster ratios can exceed that
 * domain without narrowing. NULL means absent, returns two zeros.
 * No float-to-integer truncation, signed32 narrowing or inferred defaults.
 * errno result; outputs are cleared on failure and must be disjoint. */
int plj110_hevc_read_pixel_aspect(CFDictionaryRef, uint64_t *horizontal, uint64_t *vertical);
/* Owned immutable standard dictionary, same positive signed64 domain. A
 * zero pair returns NULL; mixed zero/nonzero is invalid, not a default. */
int plj110_hevc_copy_pixel_aspect(uint64_t horizontal, uint64_t vertical, CFDictionaryRef *);

/* Exact original CM/container bytes, before any SEI enrichment. Optional HDR
 * absent remains absent; all three CFData fields and optional raw preferred
 * transfer code/standard alternative string are validated before success.
 * Ambient illuminance/xy obey D.3.39's numeric constraints. Owned raw value
 * snapshot, cleared on failure; no inferred SEI provenance. */
OSStatus plj110_hevc_read_hdr_description(CMVideoFormatDescriptionRef, struct plj110_hevc_hdr *);

/* Owned immutable format snapshot: preserve every original extension and
 * merge only present resolved/persistent SEI137/144/147/148. CM/container and SEI must
 * agree byte-for-byte when both exist; absent SEI does not erase CM metadata.
 * Source format is never mutated. Cleared output on failure. */
OSStatus plj110_hevc_copy_hdr_description(CMVideoFormatDescriptionRef,
                                    const struct plj110_hevc_hdr *, CMVideoFormatDescriptionRef *);

/* The pixel buffer contains the already-cropped visible picture. Do not copy
 * the compressed description's coded-size clean aperture onto it a second
 * time. Color/ICC/HDR and sample-aspect metadata keep their original values;
 * Preferred transfer is resolved into this owned buffer's transfer/gamma, not
 * merely kept as an unused CM alternative key. No guessed BT.709 defaults
 * or software tone mapping. Exact 24/4/8-byte HDR
 * payloads only; missing HDR clears stale HDR on this owned output buffer. */
OSStatus plj110_hevc_attach_image_metadata(CMVideoFormatDescriptionRef,
                                     CVPixelBufferRef);
/* Read-only exact CM->callback HDR and effective preferred-transfer/gamma
 * identity check, including absence. Never
 * repairs/relabels a borrowed VT pixel to make this validation succeed.
 * Present CM sample-aspect also requires the SAME rational CV aspect;
 * absence does not infer a ratio from decoder/default CV metadata. */
OSStatus plj110_hevc_validate_hdr_metadata(CMVideoFormatDescriptionRef, CVPixelBufferRef);
#endif

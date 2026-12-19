/* Immutable HEIF item input, not an image/HEVC decoder. Item IDs are resolved
 * within one document; offsets refer ONLY to its borrowed immutable bytes.
 * Grid/identity/auxiliary relationships and ordered properties remain intact
 * for the image compositor. No hardware capability, pixels or color-space
 * conversion is inferred by parsing the container. */
#ifndef PLJ110_HEIF_ITEMS_H
#define PLJ110_HEIF_ITEMS_H
#include <stddef.h>
#include <stdint.h>
#define PLJ110_HEIF_MAX_FILE (256u * 1024u * 1024u)
#define PLJ110_HEIF_MAX_ITEMS 256u
#define PLJ110_HEIF_MAX_PROPERTIES 512u
#define PLJ110_HEIF_MAX_ASSOCIATIONS 32u
#define PLJ110_HEIF_MAX_EXTENTS 32u
#define PLJ110_HEIF_MAX_REFERENCES 1024u
#define PLJ110_HEIF_MAX_ITEM_DATA (8u * 1024u * 1024u)
#define PLJ110_HEIF_MAX_ITEM_METADATA (4u * 1024u * 1024u)
/* Independent item-data dependency/expansion implementation limits, not
 * hardware dimensions or the dimg/aux compositor's separate graph budget. */
#define PLJ110_HEIF_MAX_ITEM_DATA_DEPTH 32u
#define PLJ110_HEIF_MAX_READ_SPANS 65536u
#define PLJ110_HEIF_MAX_READ_VISITS (PLJ110_HEIF_MAX_READ_SPANS * PLJ110_HEIF_MAX_ITEM_DATA_DEPTH)
#define PLJ110_HEIF_TYPE(a,b,c,d) (((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(uint32_t)(d))
#define PLJ110_HEIF_HVC1 PLJ110_HEIF_TYPE('h','v','c','1')
#define PLJ110_HEIF_GRID PLJ110_HEIF_TYPE('g','r','i','d')
#define PLJ110_HEIF_IDEN PLJ110_HEIF_TYPE('i','d','e','n')
#define PLJ110_HEIF_IOVL PLJ110_HEIF_TYPE('i','o','v','l')
struct plj110_heif_document;
/* Resolved sample metric, separate from the raw container image.
 * COREMEDIA means an actually returned format value, not container/SPS
 * provenance or a locally inferred 1:1 default. IDENTITY_OUTPUT is only
 * assigned by the compositor to an absent-pasp identity's copied child
 * OUTPUT metric; it is not a coded-source resolver result. Zero pair means absent. */
enum plj110_heif_aspect_origin {
    PLJ110_HEIF_ASPECT_ABSENT = 0, PLJ110_HEIF_ASPECT_PASP,
    PLJ110_HEIF_ASPECT_SELECTED_SPS, PLJ110_HEIF_ASPECT_COREMEDIA,
    PLJ110_HEIF_ASPECT_IDENTITY_OUTPUT
};
struct plj110_heif_sample_aspect {
    uint64_t horizontal, vertical; /* positive signed64 if present */
    enum plj110_heif_aspect_origin origin;
};
struct plj110_heif_span { uint64_t offset, bytes; };
struct plj110_heif_property {
    uint32_t type, essential;
    struct plj110_heif_span payload; /* excludes box header, includes full-box prefix */
};
enum plj110_heif_auxiliary_type {
    PLJ110_HEIF_AUXILIARY_UNKNOWN = 0,
    PLJ110_HEIF_AUXILIARY_HEVC_ALPHA,
    PLJ110_HEIF_AUXILIARY_MIAF_ALPHA
};
/* Optional byte-shape observation, NOT normative auxC or SEI validation.
 * CMPhoto's observed HEVC165 producer emits BE32(inner+4), BE32(inner),
 * 4e01, a5, FF-coded payload size, then that exact payload. The first size
 * includes the INNER length field, not its own field: total bytes=inner+8.
 * The producer's final delimiter lies inside payload; there is no required
 * additional 80 byte. Unknown/nonmatching subtypes remain entirely opaque.
 * Recognition proves neither the actual auxC writer factory binding nor
 * canonical EBSP/RBSP, alpha scalars, associated PRIMARY/layer or pixels. */
struct plj110_heif_auxiliary_envelope {
    uint32_t recognized, outer_bytes;
    struct plj110_heif_span nal, payload; /* unchanged borrowed bytes, no unescaping */
};
struct plj110_heif_auxiliary_info {
    uint32_t present;
    enum plj110_heif_auxiliary_type type;
    struct plj110_heif_span urn; /* exact aux_type bytes, excludes terminating NUL */
    struct plj110_heif_span subtype; /* ALL bytes after NUL, not an AU or decoded SEI */
    struct plj110_heif_auxiliary_envelope envelope;
};
/* One selected master->alpha relationship, not pitm or an HEVC VPS/layer
 * association. An alpha source may have other masters; those are NOT silently
 * made the associated PRIMARY picture for alpha_channel_info bit-depth rules. */
struct plj110_heif_alpha_association {
    uint32_t master_id, alpha_id, premultiplied;
    struct plj110_heif_auxiliary_info auxiliary;
};
struct plj110_heif_image {
    uint32_t id, type, width, height, hidden;
    uint32_t location_present, construction_method;
    uint32_t channels, bit_depth[4]; /* raw pixi; absent remains0 */
    uint32_t pixel_aspect_h, pixel_aspect_v; /* raw pasp u32; absent remains0 */
    uint32_t rows, columns, derived_count;
    uint32_t derived[PLJ110_HEIF_MAX_ITEMS]; /* ordered dimg, no dedup/sorting */
    uint16_t canvas_fill_rgba[4]; /* iovl: unmodified unsigned16 RGB+alpha */
    int32_t overlay_x[PLJ110_HEIF_MAX_ITEMS], overlay_y[PLJ110_HEIF_MAX_ITEMS];
    uint32_t premultiplied_reference_count; /* prem is never silently ignored */
    struct plj110_heif_auxiliary_info auxiliary;
    uint32_t property_count;
    struct plj110_heif_property properties[PLJ110_HEIF_MAX_ASSOCIATIONS];
    struct plj110_heif_span hvcc; /* coded image only; unchanged hvcC payload */
    uint64_t item_bytes;
};
/* Data must remain resident and immutable until close, across every read and
 * image lookup. This parser owns its tables, never the input. A successful
 * open proves structure only; get_image/read_item check the selected item.
 * Protected/external/unknown-method items are retained, then ENOTSUP on
 * selection. Method2 follows item-data references, never file/idat offsets. */
int plj110_heif_open(const uint8_t *data, size_t bytes, struct plj110_heif_document **);
void plj110_heif_close(struct plj110_heif_document **);
int plj110_heif_primary(const struct plj110_heif_document *, uint32_t *id);
/* Borrow a bounded metadata span from THIS document. Returned bytes retain
 * the document's immutable input lifetime; no second unverified file pointer. */
int plj110_heif_span_data(const struct plj110_heif_document *, struct plj110_heif_span,
    const uint8_t **data);
/* Resolve hvc1/grid/iden/iovl geometry, ordered dimg and all associated properties.
 * iovl v0 retains exact unsigned16 RGBA fill and signed16/32 placement offsets.
 * Unknown essential properties fail ENOTSUP; known transform/color/auxiliary
 * properties are retained, NOT applied. Compositors must process them before
 * claiming an image. Missing/duplicate required properties fail closed. */
int plj110_heif_get_image(const struct plj110_heif_document *, uint32_t id, struct plj110_heif_image *);
/* Concatenate method0 file, method1 idat or method2 item-offset extents in
 * recorded order, including base offsets. Method2 extent_index is a 1-based
 * index into ONE ordered iref/iloc group; omitted index_size implies1, while
 * encoded index0 is invalid. Length0 for method2 names the entire referenced
 * item only with base/offset0; nonzero offset plus implicit length is ENOTSUP,
 * not a guessed source-to-end slice. All explicit-length ranges must fit.
 * Sources are recursively logical byte sequences, not their first extent.
 * A two-phase read resolves all dependencies/bounds/cycles/depth, then builds
 * bounded intersected file spans before any copy. DAG reuse is legal and its
 * full height is counted. Large source sequences need not be materialized;
 * selected output is limited to MAX_ITEM_DATA, spans/visits to the above caps.
 * NULL destination has the SAME validation/fragmentation limits as a copy.
 * No external reads, partial output, or mutation of document/input bytes.
 * Method0/1 implicit lengths and ambiguous duplicate iref/iloc groups remain
 * explicit ENOTSUP; invalid indices/ranges/overflow fail, never clamp. */
int plj110_heif_read_item(const struct plj110_heif_document *, uint32_t id,
    uint8_t *destination, size_t capacity, size_t *written);
/* Enumerate raw ordered iref/iloc destinations (including repetitions), not
 * dimg children or decoded auxiliary images. ENOENT ends enumeration. */
int plj110_heif_item_offset_reference(const struct plj110_heif_document *, uint32_t item,
    uint32_t index, uint32_t *id);
/* Raw ordered prem targets, including repetitions. This records a source
 * association; no color unpremultiplication or auxiliary decode is implied. */
int plj110_heif_premultiplied_reference(const struct plj110_heif_document *, uint32_t item,
    uint32_t index, uint32_t *id);
/* Enumerate auxl source items referencing master, including non-alpha aux.
 * No auxiliary is silently merged/discarded; caller resolves auxC from its
 * own ordered properties. ENOENT is end-of-enumeration. */
int plj110_heif_auxiliary(const struct plj110_heif_document *, uint32_t master,
    uint32_t index, uint32_t *id);
/* Raw ordered auxl destinations of the selected source, including repetitions.
 * Unlike the inverse enumeration above, this never deduplicates edges. */
int plj110_heif_auxiliary_reference(const struct plj110_heif_document *, uint32_t source,
    uint32_t index, uint32_t *master_id);
/* Resolve a bounded single-alpha compositor association BEFORE source/decode
 * callbacks: every inverse auxl source must carry auxC; at most one recognized
 * alpha and one prem edge are supported. prem is master->that same alpha, auxl
 * is alpha->master. Duplicate edges/multiple alpha sources return ENOTSUP as
 * an explicit implementation boundary, not a claim of normative invalidity.
 * Unrecognized auxiliary types stay in the graph and in raw metadata. Wrong
 * prem targets or absent auxC fail; no fallback/drop. Failure clears output.
 * Success proves container topology only, NOT subtype framing/SEI semantics,
 * PRIMARY bit depth, monochrome syntax, pixel alignment or hardware support. */
int plj110_heif_resolve_alpha_association(const struct plj110_heif_document *, uint32_t master,
    struct plj110_heif_alpha_association *);
#endif

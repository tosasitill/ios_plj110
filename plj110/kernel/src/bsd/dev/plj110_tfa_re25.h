/* Own-code factory Re25/SpeakerBoost Q16 codec; no calibration authority. */
#ifndef PLJ110_TFA_RE25_H
#define PLJ110_TFA_RE25_H
#include <stdint.h>
#include "plj110_tfa_multimsg.h"
#define PLJ110_TFA_RE25_VERSION 1u
#define PLJ110_TFA_RE25_SCALE 65536u
enum { PLJ110TFARe25Command=1u, PLJ110TFARe25Batch=2u };
struct plj110_tfa_re25_limits {
    uint32_t minimum_mohm[2],maximum_mohm[2];
}; /* Explicit independent bounds from the actual board/profile authority. */
struct plj110_tfa_re25_pair {
    uint32_t version,packing,q16[2],mohm[2];
}; /* 24B; observed numbers only, NOT calibration-done or channel authority. */
#ifdef __cplusplus
extern "C" {
#endif
/* Family-2 soft-DSP SetRe25C: selector/0x81/0x05, TWO independent Q16
 * coefficients. Explicit command (9/12B) or canonical batch (18/24B).
 * This is byte framing, not inferred cold/warm firmware state. Selector and
 * LEFT/RIGHT -> DSP channel order must already be proved by the supplier.
 * Both inputs and both explicit bounds must be positive, ordered, <=65534.
 * Zero/erased MTP, mono duplication, default 7399 and calibration triggers
 * are NEVER synthesized. This routine does not send, authenticate, set MTP,
 * validate PA/firmware state or grant playback/unmute. Whole-call immutable
 * pinned inputs; outputs may not alias either input or each other. Failure
 * leaves dest/size unchanged. Batch can enter the native SET's real policy. */
int plj110_tfa_re25_encode(const uint32_t mohms[2],
    const struct plj110_tfa_re25_limits *,uint32_t packing,uint32_t form,
    uint8_t selector,void *dest,uint32_t capacity,uint32_t *written_bytes);
/* Exact TWO raw GetRe25C reply words, not a header, status or batch.
 * Canonical signed24 BE24/LE32, positive only. Check independent bounds in
 * the same quantized Q16 domain as encode. mohms is floor(q16*1000/65536),
 * so a boundary value can print one mOhm below its unquantized source;
 * compare authoritative calibration using q16, NOT rounded mohms alone.
 * 64-bit scaling avoids unsigned32 overflow on otherwise canonical words.
 * Response identity/actual GET completion/route and calibration-done must
 * be independently proved by the production exchange supplier. This pure
 * codec also compiles for iOS; numbers/limits supplied to it are not trust.
 * Input and limits immutable/pinned; output disjoint, unchanged on error. */
int plj110_tfa_re25_decode(const void *,uint32_t bytes,uint32_t packing,
    const struct plj110_tfa_re25_limits *,struct plj110_tfa_re25_pair *);
/* Explicit family-2 GetRe25C selector/81/85: one command word (3/4B),
 * or canonical one-word batch (12/16B). No single-device selector4 fallback,
 * auto instance OR, inferred mode or GET execution. Two-word reply identity
 * still requires the native exchange's actual suppliers. No alias/output
 * mutation on error; dest and written_bytes disjoint and pinned. */
int plj110_tfa_re25_read_request(uint32_t packing,uint32_t form,uint8_t selector,
    void *dest,uint32_t capacity,uint32_t *written_bytes);
#ifdef __cplusplus
}
#endif
#endif

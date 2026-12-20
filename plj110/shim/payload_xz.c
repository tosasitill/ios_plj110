/* Single-CPU fileset transport. Each independent XZ stream expands directly
 * into its final, validated segment. There is no heap or second kernel copy. */
#include "loader.h"
#include <stdbool.h>

#if __STDC_HOSTED__
#include <string.h>
#else
/* ufs/ufs_runtime.c supplies the other two freestanding memory primitives. */
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
static int memcmp(const void *a, const void *b, size_t size)
{
	const uint8_t *x = a, *y = b;
	while (size--) {
		if (*x != *y)
			return *x - *y;
		x++;
		y++;
	}
	return 0;
}

static void *memmove(void *dst, const void *src, size_t size)
{
	uint8_t *d = dst;
	const uint8_t *s = src;
	if ((uintptr_t)d <= (uintptr_t)s) {
		for (size_t i = 0; i < size; i++)
			d[i] = s[i];
	} else {
		while (size) {
			size--;
			d[size] = s[size];
		}
	}
	return dst;
}
#endif

/* In XZ_SINGLE only the stream and LZMA2 states need storage. Each allocation
 * site owns its typed object. The output itself is the LZMA2 dictionary. */
#define PLJ110_XZ_FREESTANDING
#define XZ_DEC_SINGLE
#define kmalloc_obj(type) ({ static __typeof__(type) state; memset(&state, 0, sizeof(state)); &state; })
#define kfree(ptr) ((void)(ptr))
#define vmalloc(size) NULL
#define vfree(ptr) ((void)(ptr))
#include "../kernel/src/bsd/kern/plj110_xz_dec.inc"

int payload_decode_xz(void *dst, size_t wanted, const void *src, size_t bytes,
                      void (*kick)(void))
{
	if (!dst || !src || !wanted || !bytes)
		return XZ_BUF_ERROR;
	xz_crc32_init();
	struct xz_dec *decoder = xz_dec_init(XZ_SINGLE, 0);
	if (!decoder)
		return XZ_MEM_ERROR;

	struct xz_buf b = { .in = src, .in_size = bytes, .out = dst };
	while (wanted) {
		if (kick)
			kick();
		/* One CRC32-checked stream per MiB bounds watchdog latency. */
		if (b.in_size - b.in_pos < 12 || b.in[b.in_pos + 7] != XZ_CHECK_CRC32)
			return XZ_FORMAT_ERROR;
		b.out_pos = 0;
		b.out_size = min(wanted, 1u << 20);
		enum xz_ret rc = xz_dec_run(decoder, &b);
		if (rc != XZ_STREAM_END)
			return rc == XZ_OK ? XZ_BUF_ERROR : rc;
		if (b.out_pos != b.out_size)
			return XZ_DATA_ERROR;
		b.out += b.out_pos;
		wanted -= b.out_pos;
	}
	return b.in_pos == bytes ? 0 : XZ_DATA_ERROR;
}

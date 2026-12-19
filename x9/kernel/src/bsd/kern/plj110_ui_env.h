/* SPDX-License-Identifier: MIT */
#ifndef PLJ110_UI_ENV_H
#define PLJ110_UI_ENV_H

#include <stddef.h>
#include <stdbool.h>
#include <string.h>

/*
 * Append one colon-separated path to an existing environment assignment, or
 * add the assignment when it is absent. The strings live in exec's contiguous
 * NCARGS area: [env, *endp) is already packed and *endp is the next free byte.
 * The caller owns the ARG_MAX accounting; this helper only reports the exact
 * deltas it consumed.
 *
 * Returns 0 when changed, 1 when the path is already present, and -1 for a
 * malformed/ambiguous chain or insufficient space. A failed call never moves
 * bytes or changes any counter.
 */
static inline int
plj110_ui_env_append_path(char *env, char **endp, int *envcp, int *strspacep,
    int *argspacep, size_t pointer, const char *key, const char *path)
{
	char *entry = NULL;
	char *s = env;
	char *end = *endp;
	unsigned keys = 0;
	size_t keylen = strlen(key);
	size_t pathlen = strlen(path);
	size_t growth;

	if (env == NULL || endp == NULL || envcp == NULL || strspacep == NULL ||
	    argspacep == NULL || pointer == 0 || keylen == 0 || pathlen == 0 ||
	    *envcp < 0 || *strspacep < 0 || *argspacep < 0 || end < env) {
		return -1;
	}
	for (int i = 0; i < *envcp; i++) {
		char *nul;
		if (s >= end) return -1;
		nul = memchr(s, 0, (size_t)(end - s));
		if (nul == NULL) return -1;
		if ((size_t)(nul - s) >= keylen && !memcmp(s, key, keylen)) {
			entry = s;
			keys++;
		}
		s = nul + 1;
	}
	if (keys > 1 || s != end) return -1;

	if (entry != NULL) {
		char *value = entry + keylen;
		char *last = value + strlen(value);
		char *part;
		bool separator;
		for (part = value; part < last;) {
			char *colon = memchr(part, ':', (size_t)(last - part));
			char *part_end = colon != NULL ? colon : last;
			if ((size_t)(part_end - part) == pathlen &&
			    !memcmp(part, path, pathlen)) {
				return 1;
			}
			part = colon != NULL ? colon + 1 : last;
		}
		separator = last != value;
		growth = pathlen + (separator ? 1u : 0u);
		if (growth > (size_t)*strspacep || growth > (size_t)*argspacep) {
			return -1;
		}
		memmove(last + growth, last, (size_t)(end - last));
		if (separator) *last++ = ':';
		memcpy(last, path, pathlen);
		*endp = end + growth;
		*strspacep -= (int)growth;
		*argspacep -= (int)growth;
		return 0;
	}

	growth = keylen + pathlen + 1;
	if (growth > (size_t)*strspacep ||
	    growth + pointer > (size_t)*argspacep) {
		return -1;
	}
	memcpy(end, key, keylen);
	memcpy(end + keylen, path, pathlen + 1);
	*endp = end + growth;
	*strspacep -= (int)growth;
	*argspacep -= (int)(growth + pointer);
	(*envcp)++;
	return 0;
}

#endif

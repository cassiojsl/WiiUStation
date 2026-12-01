/*
 * WiiUStation - safe file replacement (header only, testable on a PC).
 */
#ifndef WIIUSTATION_FSUTIL_H
#define WIIUSTATION_FSUTIL_H

#include <stdio.h>
#include <string.h>

/* Puts the finished file `tmp` in place of `path`, keeping the old `path`
 * until the new one is installed. Returns 1 on success; on failure `path` is
 * as it was before (or absent if it was absent) and 0 is returned. `tmp` is
 * left for the caller to remove. */
static inline int wiiu_replace_file(const char *tmp, const char *path)
{
	char old[600];
	FILE *f;
	/* the common case: rename replaces the target in one step */
	if (rename(tmp, path) == 0) return 1;
	/* some file systems refuse to rename over an existing file:
	 * move the old one aside, install the new one, put the old one back on failure */
	f = fopen(path, "rb");
	if (!f) return 0;                              /* no old file: rename failed for another reason */
	fclose(f);
	if (snprintf(old, sizeof(old), "%s.old", path) >= (int)sizeof(old)) return 0;
	remove(old);
	if (rename(path, old) != 0) return 0;
	if (rename(tmp, path) == 0) { remove(old); return 1; }
	rename(old, path);
	return 0;
}

#endif

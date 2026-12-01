/* wiiu_replace_file: the old file survives every failure. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "fsutil.h"

static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } else printf("ok:   %s\n", msg); } while (0)

static void wr(const char *p, const char *s) { FILE *f = fopen(p, "w"); fputs(s, f); fclose(f); }
static int rd(const char *p, char *b, size_t n) { FILE *f = fopen(p, "r"); if (!f) return 0; size_t r = fread(b, 1, n - 1, f); b[r] = 0; fclose(f); return 1; }

int main(void)
{
	char b[64];
	if (system("rm -rf /tmp/wsu_fs && mkdir -p /tmp/wsu_fs/dir")) return 2;
	wr("/tmp/wsu_fs/new", "NEW"); wr("/tmp/wsu_fs/cur", "OLD");
	CHECK(wiiu_replace_file("/tmp/wsu_fs/new", "/tmp/wsu_fs/cur") && rd("/tmp/wsu_fs/cur", b, sizeof b) && !strcmp(b, "NEW"), "replaces an existing file");
	CHECK(!rd("/tmp/wsu_fs/new", b, sizeof b), "the temporary file is gone after install");

	wr("/tmp/wsu_fs/new2", "NEW2");
	CHECK(wiiu_replace_file("/tmp/wsu_fs/new2", "/tmp/wsu_fs/fresh") && rd("/tmp/wsu_fs/fresh", b, sizeof b) && !strcmp(b, "NEW2"), "installs when there is no old file");

	wr("/tmp/wsu_fs/keep", "KEEP");
	CHECK(!wiiu_replace_file("/tmp/wsu_fs/missing", "/tmp/wsu_fs/keep") && rd("/tmp/wsu_fs/keep", b, sizeof b) && !strcmp(b, "KEEP"), "missing temporary file: the old file is kept");

	CHECK(!wiiu_replace_file("/tmp/wsu_fs/missing", "/tmp/wsu_fs/nothing") , "nothing to install and no old file: fails cleanly");

	wr("/tmp/wsu_fs/new3", "NEW3");
	CHECK(!wiiu_replace_file("/tmp/wsu_fs/new3", "/tmp/wsu_fs/nodir/x") , "target folder missing: fails");
	CHECK(rd("/tmp/wsu_fs/new3", b, sizeof b), "...and the temporary file is left for the caller");

	printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
	return fails != 0;
}

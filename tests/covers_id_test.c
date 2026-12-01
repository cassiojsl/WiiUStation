/* Malformed ISO / PBP / M3U / ids.txt against covers_detect_id(). Run with tests/run.sh (ASan + UBSan). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "platform.h"

static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } else printf("ok:   %s\n", msg); } while (0)

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void wr(const char *path, const void *d, size_t n) { FILE *f = fopen(path, "wb"); fwrite(d, 1, n, f); fclose(f); }
static int detect(const char *path, char *id) { id[0] = 0; return covers_detect_id(path, id); }

/* a cooked ISO (2048-byte sectors): PVD at 16, root dir at 17, SYSTEM.CNF at 18 */
static uint8_t *make_iso(size_t *n, const char *rec_name, int len_override, int nlen_override)
{
	*n = 2048 * 19;
	uint8_t *d = calloc(1, *n), *pvd = d + 16 * 2048, *dir = d + 17 * 2048;
	pvd[0] = 1; memcpy(pvd + 1, "CD001", 5);
	put32(pvd + 156 + 2, 17); put32(pvd + 156 + 10, 2048);
	int nl = (int)strlen(rec_name), len = 33 + nl;
	dir[0] = len_override >= 0 ? len_override : len;
	put32(dir + 2, 18); put32(dir + 10, 64);
	dir[32] = nlen_override >= 0 ? nlen_override : nl;
	memcpy(dir + 33, rec_name, nl);
	strcpy((char *)d + 18 * 2048, "BOOT = cdrom:\\SLUS_007.77;1\r\nTCB = 4\r\n");
	return d;
}

int main(void)
{
	char id[32], p[256];
	size_t n;
	uint8_t *d;
	if (system("rm -rf /tmp/wsu_test && mkdir -p " WIIU_COVER_DIR)) return 2;

	d = make_iso(&n, "SYSTEM.CNF;1", -1, -1); wr("/tmp/wsu_test/good.iso", d, n); free(d);
	CHECK(detect("/tmp/wsu_test/good.iso", id) && !strcmp(id, "SLUS-00777"), "valid ISO is detected");

	d = make_iso(&n, "SYSTEM.CNF;1", 0, -1); wr("/tmp/wsu_test/len0.iso", d, n); free(d);
	CHECK(!detect("/tmp/wsu_test/len0.iso", id), "record length 0 is rejected");

	d = make_iso(&n, "SYSTEM.CNF;1", 5, -1); wr("/tmp/wsu_test/len5.iso", d, n); free(d);
	CHECK(!detect("/tmp/wsu_test/len5.iso", id), "record length shorter than the fixed fields is rejected");

	d = make_iso(&n, "SYSTEM.CNF;1", -1, 255); wr("/tmp/wsu_test/nlen.iso", d, n); free(d);
	CHECK(!detect("/tmp/wsu_test/nlen.iso", id), "name length beyond the record is rejected");

	/* the record sits at the very end of the sector, its name cut by the sector end */
	d = make_iso(&n, "SYSTEM.CNF;1", -1, -1);
	memcpy(d + 17 * 2048 + 2048 - 40, d + 17 * 2048, 40); memset(d + 17 * 2048, 0, 2048 - 40);
	memset(d + 17 * 2048 + 1, 0xff, 1);          /* first record: length 0 would stop; make it a valid skip */
	d[17 * 2048] = 0xf0;                          /* record of 240 bytes: past the sector from offset 0? no: inside */
	wr("/tmp/wsu_test/edge.iso", d, n); free(d);
	detect("/tmp/wsu_test/edge.iso", id);        /* must not read out of bounds (ASan) */
	CHECK(1, "record at the end of the sector does not read out of bounds");

	d = make_iso(&n, "SYSTEM.CNF;1", -1, -1);
	{ uint8_t *dir = d + 17 * 2048; memset(dir, 0, 2048); dir[0] = 200; memset(dir + 200, 0, 1); dir[200] = 50; dir[1848] = 200; dir[1848] = 0xC8; dir[2047 - 5] = 0; dir[2000] = 0xff; }
	wr("/tmp/wsu_test/tail.iso", d, n); free(d);
	detect("/tmp/wsu_test/tail.iso", id);
	CHECK(1, "records chained to the end of the sector do not read out of bounds");

	d = make_iso(&n, "SYSTEM.CNF;1", -1, -1); put32(d + 16 * 2048 + 156 + 2, 0xffffffffu); wr("/tmp/wsu_test/hugelba.iso", d, n); free(d);
	CHECK(!detect("/tmp/wsu_test/hugelba.iso", id), "root directory at a huge LBA (offset overflow) is rejected");

	d = make_iso(&n, "SYSTEM.CNF;1", -1, -1); wr("/tmp/wsu_test/trunc.iso", d, 2048 * 17 + 100); free(d);
	CHECK(!detect("/tmp/wsu_test/trunc.iso", id), "truncated ISO is rejected");

	/* PBP: header (40) + SFO at 40 */
	{
		uint8_t pbp[40 + 512] = { 0 };
		memcpy(pbp, "\0PBP", 4);
		put32(pbp + 8, 40); put32(pbp + 12, 40 + 512);
		uint8_t *s = pbp + 40;
		memcpy(s, "\0PSF", 4);
		put32(s + 8, 100);  put32(s + 12, 200); put32(s + 16, 1);
		s[20] = 0; s[21] = 0; put32(s + 32, 0);       /* key at 100, data at 200 */
		memcpy(s + 100, "DISC_ID", 8);
		memcpy(s + 200, "SCUS-94244", 11);
		wr("/tmp/wsu_test/good.pbp", pbp, sizeof(pbp));
		CHECK(detect("/tmp/wsu_test/good.pbp", id) && !strcmp(id, "SCUS-94244"), "valid PBP is detected");

		memset(s + 100, 'A', 400);                      /* key string with no terminator up to the end */
		wr("/tmp/wsu_test/noterm.pbp", pbp, sizeof(pbp));
		CHECK(!detect("/tmp/wsu_test/noterm.pbp", id), "PBP key without terminator is rejected");

		memcpy(s + 100, "DISC_ID", 8); put32(s + 12, 0xfffffff0u);
		wr("/tmp/wsu_test/wrap.pbp", pbp, sizeof(pbp));
		CHECK(!detect("/tmp/wsu_test/wrap.pbp", id), "PBP data offset that wraps around is rejected");

		put32(s + 12, 200); put32(s + 8, 0xfffffff0u);
		wr("/tmp/wsu_test/wrap2.pbp", pbp, sizeof(pbp));
		CHECK(!detect("/tmp/wsu_test/wrap2.pbp", id), "PBP key offset that wraps around is rejected");

		put32(s + 8, 100); put32(s + 16, 0xffffffffu);
		wr("/tmp/wsu_test/cnt.pbp", pbp, sizeof(pbp));
		detect("/tmp/wsu_test/cnt.pbp", id);
		CHECK(1, "PBP with a huge entry count stays inside the buffer");

		wr("/tmp/wsu_test/short.pbp", pbp, 30);
		CHECK(!detect("/tmp/wsu_test/short.pbp", id), "truncated PBP is rejected");
	}

	/* M3U that lists itself, or another playlist that lists it */
	wr("/tmp/wsu_test/self.m3u", "self.m3u\n", 9);
	CHECK(!detect("/tmp/wsu_test/self.m3u", id), "M3U that lists itself does not recurse forever");
	wr("/tmp/wsu_test/a.m3u", "b.m3u\n", 6); wr("/tmp/wsu_test/b.m3u", "a.m3u\n", 6);
	CHECK(!detect("/tmp/wsu_test/a.m3u", id), "two M3Us that list each other do not recurse forever");
	wr("/tmp/wsu_test/ok.m3u", "good.iso\n", 9);
	CHECK(detect("/tmp/wsu_test/ok.m3u", id) && !strcmp(id, "SLUS-00777"), "M3U with a valid disc is detected");
	wr("/tmp/wsu_test/bad.m3u", "../../nowhere.bin\n", 18);
	CHECK(!detect("/tmp/wsu_test/bad.m3u", id), "M3U with a missing path is rejected");

	/* CUE with a missing bin */
	wr("/tmp/wsu_test/bad.cue", "FILE \"missing.bin\" BINARY\n", 26);
	CHECK(!detect("/tmp/wsu_test/bad.cue", id), "CUE with a missing file is rejected");
	wr("/tmp/wsu_test/open.cue", "FILE \"nope", 10);
	CHECK(!detect("/tmp/wsu_test/open.cue", id), "CUE with an unterminated quote is rejected");

	/* a corrupt ids.txt with more lines than IDS_MAX */
	{
		snprintf(p, sizeof(p), "%s/ids.txt", WIIU_COVER_DIR);
		FILE *f = fopen(p, "w");
		for (int i = 0; i < 30000; i++) fprintf(f, "game%d.bin\tSLUS-%05d\n", i, i % 100000);
		fclose(f);
		CHECK(detect("/tmp/wsu_test/good.iso", id), "oversized ids.txt loads without crashing");
	}

	printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
	return fails != 0;
}

/*
 * WiiUStation - RetroAchievements (softcore).
 *
 * The work is done by rcheevos (MIT, RetroAchievements.org): this file gives it what it needs from the app:
 *   - the network: requests are made one at a time by a worker thread with libcurl; the answers are handed
 *     back on the main thread (ra_poll), so rcheevos itself never runs on two threads;
 *   - the disc: the core's own reader gives the sectors of the loaded image (cue/bin, iso, chd) for the hash;
 *   - the memory: the PS1's RAM, as the core keeps it (the PS1's own byte order).
 * Only softcore for now: save states, cheats and the like keep working, and the points count as softcore.
 * The password is typed once and never stored: the site answers with a token, and that is what is kept.
 */
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <coreinit/thread.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <utime.h>

#include "platform.h"
#include "rc_client.h"
#include "rc_consoles.h"
#include "rc_hash.h"
#include "rc_api_user.h"
#include "rc_api_info.h"
#include "rc_api_runtime.h"

#define RA_FILE  WIIU_APP_DIR "/ra.txt"
#define CA_FILE  "fs:/vol/content/cacert.pem"
/* rcheevos adds a fake "Warning: Unknown Emulator" achievement (ids from 101000001: rc_client_game.h) */
#define RA_WARNING_ID 101000001u
#define RA_BADGE_DIR WIIU_APP_DIR "/ra_badges"   /* the achievements' icons, kept on the card */

extern void *retro_get_memory_data(unsigned id);
extern size_t retro_get_memory_size(unsigned id);
extern int wiiustation_cd_read_raw(int lba, unsigned char *buf);     /* patches/0013 */
#define MEMORY_SYSTEM_RAM 2

static rc_client_t *client;
static char raToken[160], raName[80];
static char raStatus[200] = "";
static unsigned curGameId, gachGameId;      /* the loaded game / the game whose list is open: its icons go in its own folder */
static int raGameState;                      /* 0 none, 1 loading, 2 loaded, -1 failed or unknown game */
static int raTokenTried;
static char gameTitle[128];

/* ------------------------------------------------------------------------ */
/* the network: a worker thread, the answers delivered on the main thread    */
/* ------------------------------------------------------------------------ */
typedef struct req_s {
	struct req_s *next;
	char *url, *post, *ctype;
	rc_client_server_callback_t cb;
	void *cbd;
	char *body;
	size_t len;
	int status;
} req_t;

static req_t *pendHead, *pendTail, *doneHead, *doneTail;
static SDL_mutex *mtx;
static SDL_cond *cnd;
static SDL_Thread *worker;
static volatile int quitWorker;

static void push(req_t **head, req_t **tail, req_t *r)
{
	r->next = NULL;
	if (*tail) (*tail)->next = r; else *head = r;
	*tail = r;
}

static req_t *pop(req_t **head, req_t **tail)
{
	req_t *r = *head;
	if (!r) return NULL;
	*head = r->next;
	if (!*head) *tail = NULL;
	return r;
}

typedef struct { char *p; size_t n, cap; } mem_t;

static size_t mem_write(void *d, size_t sz, size_t nm, void *ud)
{
	mem_t *m = (mem_t *)ud;
	size_t k = sz * nm;
	if (m->n + k + 1 > m->cap) {
		size_t c = m->cap ? m->cap * 2 : 4096;
		while (c < m->n + k + 1) c *= 2;
		char *q = (char *)realloc(m->p, c);
		if (!q) return 0;
		m->p = q;
		m->cap = c;
	}
	memcpy(m->p + m->n, d, k);
	m->n += k;
	m->p[m->n] = 0;
	return k;
}

/* ---- the achievements' icons: downloaded in the background (core 0, low priority), kept on the card ----
 * Only what is looked at is downloaded, never a whole list in the background: the icon of a card shown now (an
 * unlock, the game's start) at once, even while the game runs (then into memory, written to the card once the game
 * stops), and the icons of the rows an achievements screen shows (no game running).  The rest stays in the queue. */
#define BQ_MAX 1024
enum { IC_OTHER, IC_GAME, IC_SHOWN, IC_NOW };   /* only IC_SHOWN and IC_NOW are downloaded */
typedef struct { char url[128]; char path[192]; int kind; } bq_t;
static bq_t bq[BQ_MAX];
static int bqHead, bqCount;                 /* a ring: the next one to download, how many wait */
static SDL_mutex *bmtx;
static SDL_cond *bcnd;
static SDL_Thread *bworker;

/* icons fetched while a game ran: kept in memory until they are written to the card */
#define MEMICONS 16
static struct { char path[192]; unsigned char *data; size_t len; } memIcon[MEMICONS];

/* the icons live in one folder per game, so the card stays tidy and a game's icons can go together */
static void badge_path(unsigned gid, const char *url, char *path, size_t n)
{
	const char *b = strrchr(url, '/');
	snprintf(path, n, "%s/%u/%s", RA_BADGE_DIR, gid, b ? b + 1 : url);
}

static void game_icon_path(unsigned gid, const char *url, char *path, size_t n)
{
	const char *b = strrchr(url, '/');
	snprintf(path, n, "%s/%u/game_%s", RA_BADGE_DIR, gid, b ? b + 1 : "icon.png");
}

/* the folder of an icon exists (called by the icon worker, never by the screen's thread) */
static void ensure_dir_of(const char *path)
{
	char d[192];
	snprintf(d, sizeof(d), "%s", path);
	char *sl = strrchr(d, '/');
	if (!sl) return;
	*sl = 0;
	wiiu_mkdirs(d);
}

/* ---- keeping the icon cache small ---- */
#define RA_BADGE_MAX (20u * 1024 * 1024)       /* the oldest games' icons go when the cache is over this */

static unsigned long dir_bytes(const char *dir, int remove_files)
{
	unsigned long tot = 0;
	DIR *d = opendir(dir);
	if (!d) return 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[256];
		snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
		struct stat st;
		if (stat(p, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) { tot += dir_bytes(p, remove_files); if (remove_files) rmdir(p); }
		else { tot += (unsigned long)st.st_size; if (remove_files) remove(p); }
	}
	closedir(d);
	return tot;
}

/* what the icon cache takes on the card */
unsigned long ra_badges_size(void) { return dir_bytes(RA_BADGE_DIR, 0); }

/* empties the cache: icons are downloaded again when a screen needs them */
void ra_badges_clear(void)
{
	dir_bytes(RA_BADGE_DIR, 1);
	wiiu_mkdirs(RA_BADGE_DIR);
}

/* old versions kept every icon loose in the folder: those go; then, over the limit, the games not used for the longest */
static void badges_prune(void)
{
	enum { MAXG = 512 };
	static struct { char name[24]; time_t when; unsigned long bytes; } g[MAXG];
	int n = 0;
	unsigned long total = 0;
	DIR *d = opendir(RA_BADGE_DIR);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[256];
		snprintf(p, sizeof(p), "%s/%s", RA_BADGE_DIR, e->d_name);
		struct stat st;
		if (stat(p, &st) != 0) continue;
		if (!S_ISDIR(st.st_mode)) { remove(p); continue; }       /* the old layout */
		if (n < MAXG) {
			snprintf(g[n].name, sizeof(g[n].name), "%s", e->d_name);
			g[n].when = st.st_mtime;
			g[n].bytes = dir_bytes(p, 0);
			total += g[n].bytes;
			n++;
		}
	}
	closedir(d);
	while (total > RA_BADGE_MAX) {
		int old = -1;
		for (int i = 0; i < n; i++)
			if (g[i].name[0] && (old < 0 || g[i].when < g[old].when)) old = i;
		if (old < 0) break;
		char p[256];
		snprintf(p, sizeof(p), "%s/%s", RA_BADGE_DIR, g[old].name);
		dir_bytes(p, 1);
		rmdir(p);
		total -= g[old].bytes;
		g[old].name[0] = 0;
	}
}

/* a game's folder is used now: its date moves up, so it is the last to go */
static void touch_game_dir(const char *path)
{
	static char last[192];
	char d[192];
	snprintf(d, sizeof(d), "%s", path);
	char *sl = strrchr(d, '/');
	if (!sl) return;
	*sl = 0;
	if (!strcmp(d, last)) return;
	snprintf(last, sizeof(last), "%s", d);
	utime(d, NULL);
}

static int file_ready(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0 && st.st_size > 0;
}

static void icon_enqueue(const char *url, const char *path, int kind)
{
	/* no look at the card here (this runs on the screen's thread): the worker skips the icons it already has */
	if (!url || !url[0] || strlen(url) >= sizeof(bq[0].url)) return;
	SDL_LockMutex(bmtx);
	for (int i = 0; i < bqCount; i++) {            /* already waiting: it may be wanted sooner now */
		bq_t *q = &bq[(bqHead + i) % BQ_MAX];
		if (!strcmp(q->path, path)) {
			if (kind > q->kind) { q->kind = kind; SDL_CondSignal(bcnd); }
			SDL_UnlockMutex(bmtx);
			return;
		}
	}
	if (bqCount < BQ_MAX) {
		bq_t *q = &bq[(bqHead + bqCount) % BQ_MAX];
		snprintf(q->url, sizeof(q->url), "%s", url);
		snprintf(q->path, sizeof(q->path), "%s", path);
		q->kind = kind;
		bqCount++;
		SDL_CondSignal(bcnd);
	}
	SDL_UnlockMutex(bmtx);
}

/* an icon a screen shows now and the card does not have yet: downloaded next */
void ra_icon_needed(const char *path)
{
	if (!path || !path[0] || !bmtx) return;
	SDL_LockMutex(bmtx);
	for (int i = 0; i < bqCount; i++) {
		int at = (bqHead + i) % BQ_MAX;
		if (strcmp(bq[at].path, path)) continue;
		if (bq[at].kind < IC_SHOWN) bq[at].kind = IC_SHOWN;
		SDL_CondSignal(bcnd);
		bq_t q = bq[at];
		for (int k = i; k > 0; k--) bq[(bqHead + k) % BQ_MAX] = bq[(bqHead + k - 1) % BQ_MAX];
		bq[bqHead] = q;
		break;
	}
	SDL_UnlockMutex(bmtx);
}

static void badge_enqueue(unsigned gid, const char *url, int kind)
{
	char path[192];
	if (!url || !url[0]) return;
	badge_path(gid, url, path, sizeof(path));
	icon_enqueue(url, path, kind);
}

static volatile uint32_t iconsShownAt;
void ra_icons_shown(void) { iconsShownAt = SDL_GetTicks() | 1; }
static int icons_shown(void) { return iconsShownAt && SDL_GetTicks() - iconsShownAt < 1000; }

/* an icon fetched while the game ran, as a picture (NULL if there is none) */
void *ra_icon_from_memory(const char *path)
{
	SDL_Surface *sf = NULL;
	if (!path || !path[0] || !bmtx) return NULL;
	SDL_LockMutex(bmtx);
	for (int i = 0; i < MEMICONS && !sf; i++)
		if (memIcon[i].data && !strcmp(memIcon[i].path, path))
			sf = IMG_Load_RW(SDL_RWFromConstMem(memIcon[i].data, (int)memIcon[i].len), 1);
	SDL_UnlockMutex(bmtx);
	return sf;
}

static size_t file_write(void *d, size_t sz, size_t nm, void *ud) { return fwrite(d, sz, nm, (FILE *)ud); }

/* the next icon this moment allows (-1: none), taken out of the queue; called with bmtx held */
static int pick_icon(bq_t *out, int running, int shown)
{
	int best = -1;
	for (int i = 0; i < bqCount && best < 0; i++)          /* a card shown now first */
		if (bq[(bqHead + i) % BQ_MAX].kind == IC_NOW) best = i;
	for (int i = 0; i < bqCount && best < 0 && !running && shown; i++)   /* then the rows on screen */
		if (bq[(bqHead + i) % BQ_MAX].kind == IC_SHOWN) best = i;
	if (best < 0) return -1;
	*out = bq[(bqHead + best) % BQ_MAX];
	for (int k = best; k > 0; k--) bq[(bqHead + k) % BQ_MAX] = bq[(bqHead + k - 1) % BQ_MAX];
	bqHead = (bqHead + 1) % BQ_MAX;
	bqCount--;
	return 0;
}

/* the icons kept in memory go to the card (no game running) */
static void write_mem_icons(void)
{
	for (int i = 0; i < MEMICONS; i++) {
		SDL_LockMutex(bmtx);
		unsigned char *d = memIcon[i].data;
		size_t n = memIcon[i].len;
		char path[192];
		snprintf(path, sizeof(path), "%s", memIcon[i].path);
		SDL_UnlockMutex(bmtx);
		if (!d || emu_running_now()) continue;
		char tmp[200];
		ensure_dir_of(path);
		snprintf(tmp, sizeof(tmp), "%s.part", path);
		FILE *f = fopen(tmp, "wb");
		int ok = f && fwrite(d, 1, n, f) == n;
		if (f) ok = fclose(f) == 0 && ok;
		if (ok) rename(tmp, path); else remove(tmp);
		SDL_LockMutex(bmtx);
		memIcon[i].data = NULL;                  /* from the card from now on */
		SDL_UnlockMutex(bmtx);
		free(d);
	}
}

static int badge_worker(void *ud)
{
	(void)ud;
	OSSetThreadAffinity(OSGetCurrentThread(), OS_THREAD_ATTRIB_AFFINITY_CPU0);
	OSSetThreadPriority(OSGetCurrentThread(), 26);
	CURL *c = NULL;                                   /* one connection for all the icons */
	badges_prune();
	for (;;) {
		bq_t q;
		int running = 1, got = 0;
		SDL_LockMutex(bmtx);
		for (;;) {
			if (quitWorker) break;
			running = emu_running_now();
			got = pick_icon(&q, running, icons_shown()) == 0;
			if (got) break;
			SDL_CondWaitTimeout(bcnd, bmtx, 250);   /* the moment changes too: look again */
			int pending = 0;
			for (int i = 0; i < MEMICONS; i++) pending |= memIcon[i].data != NULL;
			if (pending && !emu_running_now()) break;
		}
		SDL_UnlockMutex(bmtx);
		if (quitWorker) break;
		if (!running) write_mem_icons();
		if (!got) continue;
		if (file_ready(q.path)) { touch_game_dir(q.path); continue; }
		int inMem = 0;
		SDL_LockMutex(bmtx);
		for (int i = 0; i < MEMICONS; i++) inMem |= memIcon[i].data && !strcmp(memIcon[i].path, q.path);
		SDL_UnlockMutex(bmtx);
		if (inMem) continue;
		if (!c) c = curl_easy_init();
		if (!c) continue;
		long code = 0;
		curl_easy_setopt(c, CURLOPT_URL, q.url);
		curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
		curl_easy_setopt(c, CURLOPT_CAINFO, CA_FILE);
		curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiUStation");
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
		curl_easy_setopt(c, CURLOPT_MAXFILESIZE, 512L * 1024);
		if (emu_running_now()) {
			/* the game runs: nothing is written to the card now, the icon is kept in memory */
			mem_t m = { NULL, 0, 0 };
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
			CURLcode rc = (CURLcode)net_perform(c, 0);
			if (rc == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
			int stored = 0;
			if (rc == CURLE_OK && code == 200 && m.n) {
				SDL_LockMutex(bmtx);
				for (int i = 0; i < MEMICONS && !stored; i++)
					if (!memIcon[i].data) {
						snprintf(memIcon[i].path, sizeof(memIcon[i].path), "%s", q.path);
						memIcon[i].data = (unsigned char *)m.p;
						memIcon[i].len = m.n;
						stored = 1;
					}
				SDL_UnlockMutex(bmtx);
			}
			if (!stored) free(m.p);
			continue;
		}
		char tmp[200];
		ensure_dir_of(q.path);
		touch_game_dir(q.path);
		snprintf(tmp, sizeof(tmp), "%s.part", q.path);
		FILE *f = fopen(tmp, "wb");
		if (!f) continue;
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, file_write);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
		CURLcode rc = (CURLcode)net_perform(c, 0);
		if (rc == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		int ok = fflush(f) == 0;
		fclose(f);
		if (rc == CURLE_OK && code == 200 && ok) rename(tmp, q.path);
		else remove(tmp);
	}
	if (c) curl_easy_cleanup(c);
	return 0;
}

/* the icons of the loaded game: the ones needed now first (earned: the coloured one, the rest: the grey one),
 * then the other variant (the coloured one is shown when the achievement is earned) */
static void badges_prefetch(void)
{
	if (!client) return;
	rc_client_achievement_list_t *l = rc_client_create_achievement_list(client,
		RC_CLIENT_ACHIEVEMENT_CATEGORY_PROMOTED, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
	if (!l) return;
	char url[128];
	for (int pass = 0; pass < 2; pass++)
		for (uint32_t b = 0; b < l->num_buckets; b++)
			for (uint32_t i = 0; i < l->buckets[b].num_achievements; i++) {
				const rc_client_achievement_t *a = l->buckets[b].achievements[i];
				if (a->id >= RA_WARNING_ID) continue;
				int want = pass == 0 ? (a->unlocked ? RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED : RC_CLIENT_ACHIEVEMENT_STATE_ACTIVE)
				                     : (a->unlocked ? RC_CLIENT_ACHIEVEMENT_STATE_ACTIVE : RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED);
				if (rc_client_achievement_get_image_url(a, want, url, sizeof(url)) == RC_OK) badge_enqueue(curGameId, url, IC_GAME);
			}
	rc_client_destroy_achievement_list(l);
}

/* the site's clock: the Date header of its answers.  The Wii U's clock is local time (with no time zone), the
 * site's unlock times are UTC: the difference, rounded to a quarter of an hour, turns one into the other */
static volatile long srvOffset;
static volatile int srvOffsetKnown;

static size_t header_cb(char *buf, size_t sz, size_t nm, void *ud)
{
	size_t n = sz * nm;
	(void)ud;
	if (n > 5 && n < 200 && !strncasecmp(buf, "Date:", 5)) {
		char d[200];
		memcpy(d, buf + 5, n - 5);
		d[n - 5] = 0;
		time_t utc = curl_getdate(d, NULL);
		if (utc > 0) {
			long off = (long)(time(NULL) - utc);
			off = (off >= 0 ? off + 450 : off - 450) / 900 * 900;
			srvOffset = off;
			srvOffsetKnown = 1;
		}
	}
	return n;
}

/* the achievements earned in this session: their time is the Wii U's own (rcheevos uses time()) */
static uint32_t sessUnlocked[256];
static int sessUnlockedN;

static int worker_main(void *ud)
{
	(void)ud;
	/* the network work (TLS costs CPU) stays on core 0, away from the core that emulates (core 1), and at a low priority */
	OSSetThreadAffinity(OSGetCurrentThread(), OS_THREAD_ATTRIB_AFFINITY_CPU0);
	OSSetThreadPriority(OSGetCurrentThread(), 24);
	for (;;) {
		SDL_LockMutex(mtx);
		while (!pendHead && !quitWorker) SDL_CondWait(cnd, mtx);
		if (quitWorker) { SDL_UnlockMutex(mtx); return 0; }
		req_t *r = pop(&pendHead, &pendTail);
		SDL_UnlockMutex(mtx);

		mem_t m = { NULL, 0, 0 };
		long code = 0;
		CURL *c = curl_easy_init();
		if (c) {
			struct curl_slist *hdr = NULL;
			curl_easy_setopt(c, CURLOPT_URL, r->url);
			if (r->post) {
				curl_easy_setopt(c, CURLOPT_POSTFIELDS, r->post);
				if (r->ctype) {
					char h[200];
					snprintf(h, sizeof(h), "Content-Type: %s", r->ctype);
					hdr = curl_slist_append(hdr, h);
					curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
				}
			}
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
			curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, header_cb);
			curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
			curl_easy_setopt(c, CURLOPT_CAINFO, CA_FILE);
			curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiUStation");
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
			curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
			CURLcode rc = (CURLcode)net_perform(c, 0);
			if (rc == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
			else code = RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
			if (hdr) curl_slist_free_all(hdr);
			curl_easy_cleanup(c);
		} else {
			code = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
		}
		r->body = m.p;
		r->len = m.n;
		r->status = (int)code;
		SDL_LockMutex(mtx);
		push(&doneHead, &doneTail, r);
		SDL_UnlockMutex(mtx);
	}
}

/* rcheevos asks for a request: it is queued for the worker (and the strings copied: they do not outlive this call) */
static void server_call(const rc_api_request_t *request, rc_client_server_callback_t callback, void *cbd, rc_client_t *cl)
{
	(void)cl;
	req_t *r = (req_t *)calloc(1, sizeof(*r));
	if (!r) return;
	r->url = strdup(request->url);
	r->post = request->post_data ? strdup(request->post_data) : NULL;
	r->ctype = request->content_type ? strdup(request->content_type) : NULL;
	r->cb = callback;
	r->cbd = cbd;
	SDL_LockMutex(mtx);
	push(&pendHead, &pendTail, r);
	SDL_CondSignal(cnd);
	SDL_UnlockMutex(mtx);
}

/* ------------------------------------------------------------------------ */
/* memory and disc                                                          */
/* ------------------------------------------------------------------------ */
static uint32_t read_memory(uint32_t address, uint8_t *buffer, uint32_t num_bytes, rc_client_t *cl)
{
	(void)cl;
	const uint8_t *ram = (const uint8_t *)retro_get_memory_data(MEMORY_SYSTEM_RAM);
	size_t size = retro_get_memory_size(MEMORY_SYSTEM_RAM);
	if (!ram || address >= size) return 0;        /* the scratchpad (0x200000..) is not available */
	if (num_bytes > size - address) num_bytes = (uint32_t)(size - address);
	memcpy(buffer, ram + address, num_bytes);
	return num_bytes;
}

/* the disc reader for the hash: sectors of the image the core has loaded */
static int cdTrack;
static void *cd_open(const char *path, uint32_t track)
{
	(void)path; (void)track;
	return &cdTrack;                              /* the data track: the PS1 hash only needs the first one */
}

static size_t cd_read(void *handle, uint32_t sector, void *buffer, size_t requested)
{
	unsigned char raw[2352 + 32];
	(void)handle;
	if (wiiustation_cd_read_raw((int)sector, raw) < 2048) return 0;
	/* the user data starts after the sync and header (mode 1) or the sub-header (mode 2) */
	int off = 16;
	if (raw[0] == 0 && raw[1] == 0xFF && raw[11] == 0) off = raw[15] == 2 ? 24 : 16;
	else off = 0;                                 /* an image without headers */
	size_t n = requested > 2048 ? 2048 : requested;
	memcpy(buffer, raw + off, n);
	return n;
}

static void cd_close(void *handle) { (void)handle; }
static uint32_t cd_first(void *handle) { (void)handle; return 0; }

/* ------------------------------------------------------------------------ */
/* events                                                                    */
/* ------------------------------------------------------------------------ */
static void ra_message(const char *msg, const rc_client_t *cl)
{
	(void)cl;
	if (!msg || strstr(msg, "&p=") || strstr(msg, "?p=")) return;    /* never write a password */
	wlog("ra: %s", msg);
}

static void event_handler(const rc_client_event_t *ev, rc_client_t *cl)
{
	char m[200];
	(void)cl;
	switch (ev->type) {
	case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
		if (ev->achievement) {
			snprintf(m, sizeof(m), "%s %s (%u)", tr("Achievement unlocked:"), ev->achievement->title, ev->achievement->points);
			char url[128], icon[192] = "", line[160];
			if (rc_client_achievement_get_image_url(ev->achievement, RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED, url, sizeof(url)) == RC_OK) {
				badge_enqueue(curGameId, url, IC_NOW);    /* shown now: fetched even while the game runs */
				badge_path(curGameId, url, icon, sizeof(icon));
			}
			snprintf(line, sizeof(line), "%s  -  %u %s", tr("Achievement unlocked"), ev->achievement->points, tr("points"));
			if (sessUnlockedN < 256) sessUnlocked[sessUnlockedN++] = ev->achievement->id;
			video_ach_toast(ev->achievement->title, line, icon, 1, m);   /* once its icon is there */
			wlog("ra: achievement unlocked: %s (%u points)", ev->achievement->title, ev->achievement->points);
		}
		break;
	case RC_CLIENT_EVENT_GAME_COMPLETED:
		video_osd(tr("All achievements of this game unlocked!"));
		audio_ach_chime();
		wlog("ra: all achievements unlocked");
		break;
	case RC_CLIENT_EVENT_SERVER_ERROR:
		if (ev->server_error) wlog("ra: server error in %s: %s", ev->server_error->api, ev->server_error->error_message);
		break;
	case RC_CLIENT_EVENT_DISCONNECTED:
		wlog("ra: disconnected: unlocks wait until the connection is back");
		break;
	case RC_CLIENT_EVENT_RECONNECTED:
		wlog("ra: reconnected");
		break;
	default:
		break;
	}
}

static rc_clock_t get_time(const rc_client_t *cl) { (void)cl; return (rc_clock_t)SDL_GetTicks(); }

/* ------------------------------------------------------------------------ */
/* the public part                                                           */
/* ------------------------------------------------------------------------ */
static void save_token(void)
{
	FILE *f = fopen(RA_FILE, "w");
	if (!f) return;
	fprintf(f, "%s\n%s\n", raName, raToken);
	fclose(f);
}

static void load_token(void)
{
	FILE *f = fopen(RA_FILE, "r");
	if (!f) return;
	if (fgets(raName, sizeof(raName), f) && fgets(raToken, sizeof(raToken), f)) {
		raName[strcspn(raName, "\r\n")] = 0;
		raToken[strcspn(raToken, "\r\n")] = 0;
	} else {
		raName[0] = raToken[0] = 0;
	}
	fclose(f);
}

void ra_init(void)
{
	if (client) return;
	mtx = SDL_CreateMutex();
	cnd = SDL_CreateCond();
	worker = SDL_CreateThread(worker_main, "ra", NULL);
	bmtx = SDL_CreateMutex();
	bcnd = SDL_CreateCond();
	wiiu_mkdirs(RA_BADGE_DIR);
	bworker = SDL_CreateThread(badge_worker, "ra-icons", NULL);
	client = rc_client_create(read_memory, server_call);
	if (!client) return;
	rc_client_enable_logging(client, RC_CLIENT_LOG_LEVEL_INFO, ra_message);
	rc_client_set_get_time_millisecs_function(client, get_time);
	rc_client_set_event_handler(client, event_handler);
	rc_client_set_hardcore_enabled(client, 0);                  /* softcore only */
	{
		rc_hash_callbacks_t cb;
		memset(&cb, 0, sizeof(cb));
		cb.cdreader.open_track = cd_open;
		cb.cdreader.read_sector = cd_read;
		cb.cdreader.close_track = cd_close;
		cb.cdreader.first_track_sector = cd_first;
		rc_client_set_hash_callbacks(client, &cb);
	}
	load_token();
}

void ra_shutdown(void)
{
	if (!client) return;
	rc_client_destroy(client);
	client = NULL;
	quitWorker = 1;
	if (bworker) {
		SDL_LockMutex(bmtx);
		SDL_CondSignal(bcnd);
		SDL_UnlockMutex(bmtx);
		SDL_WaitThread(bworker, NULL);
		bworker = NULL;
	}
	if (worker) {
		SDL_LockMutex(mtx);
		SDL_CondSignal(cnd);
		SDL_UnlockMutex(mtx);
		SDL_WaitThread(worker, NULL);
		worker = NULL;
	}
}

static void login_done(int result, const char *error, rc_client_t *cl, void *ud)
{
	(void)ud;
	if (result == RC_OK) {
		const rc_client_user_t *u = rc_client_get_user_info(cl);
		if (u) {
			snprintf(raName, sizeof(raName), "%s", u->username);
			snprintf(raToken, sizeof(raToken), "%s", u->token);
			save_token();
			snprintf(raStatus, sizeof(raStatus), "%s", u->display_name);
			wlog("ra: logged in as %s", u->display_name);
		}
	} else {
		snprintf(raStatus, sizeof(raStatus), "%s", error ? error : "login failed");
		wlog("ra: login failed: %s", raStatus);
		if (raToken[0]) { raToken[0] = 0; remove(RA_FILE); }      /* the saved token no longer works */
	}
}

void ra_login(const char *user, const char *pass)
{
	if (!client || !user || !pass || !user[0] || !pass[0]) return;
	snprintf(raStatus, sizeof(raStatus), "...");
	rc_client_begin_login_with_password(client, user, pass, login_done, NULL);
}

void ra_logout(void)
{
	if (!client) return;
	rc_client_logout(client);
	raName[0] = raToken[0] = raStatus[0] = 0;
	remove(RA_FILE);
	raGameState = 0;
	wlog("ra: logged out");
}

int ra_logged_in(void) { return client && rc_client_get_user_info(client) != NULL; }
const char *ra_user(void)
{
	const rc_client_user_t *u = client ? rc_client_get_user_info(client) : NULL;
	return u ? u->display_name : "";
}
unsigned ra_score(void)
{
	const rc_client_user_t *u = client ? rc_client_get_user_info(client) : NULL;
	return u ? u->score_casual : 0;
}
const char *ra_status(void) { return raStatus; }
int ra_has_saved_login(void) { return raToken[0] != 0; }
int ra_game_state(void) { return raGameState; }
const char *ra_game_title(void) { return gameTitle; }

/* the answers that arrived, on the main thread; the saved login is used once the network is up */
void ra_poll(void)
{
	if (!client) return;
	if (!raTokenTried && raToken[0] && raName[0] && covers_net_ready()) {
		raTokenTried = 1;
		snprintf(raStatus, sizeof(raStatus), "...");
		rc_client_begin_login_with_token(client, raName, raToken, login_done, NULL);
	}
	for (;;) {
		SDL_LockMutex(mtx);
		req_t *r = pop(&doneHead, &doneTail);
		SDL_UnlockMutex(mtx);
		if (!r) break;
		rc_api_server_response_t resp;
		resp.body = r->body;
		resp.body_length = r->len;
		resp.http_status_code = r->status;
		r->cb(&resp, r->cbd);
		free(r->url); free(r->post); free(r->ctype); free(r->body); free(r);
	}
}

static void game_loaded(int result, const char *error, rc_client_t *cl, void *ud)
{
	(void)ud;
	if (result == RC_OK) {
		const rc_client_game_t *g = rc_client_get_game_info(cl);
		curGameId = g ? (unsigned)g->id : 0;
		snprintf(gameTitle, sizeof(gameTitle), "%s", g && g->title ? g->title : "");
		raGameState = 2;
		wlog("ra: game identified: %s", gameTitle);
		/* like other emulators: a card when the game starts, with its icon and what is already earned */
		{
			char url[128], icon[192] = "", line[160];
			rc_client_user_game_summary_t sm;
			memset(&sm, 0, sizeof(sm));
			rc_client_get_user_game_summary(cl, &sm);
			int show = ra_logged_in();            /* only with an account in use: never a RetroAchievements card otherwise */
			if (show && g && rc_client_game_get_image_url(g, url, sizeof(url)) == RC_OK) {
				game_icon_path(g->id, url, icon, sizeof(icon));
				icon_enqueue(url, icon, IC_NOW);  /* shown now: fetched even while the game runs */
			}
			if (!show) {
				/* nothing to show */
			} else if (sm.num_promoted_achievements) {
				snprintf(line, sizeof(line), tr("%u of %u unlocked, %u of %u points"),
				         sm.num_unlocked_achievements, sm.num_promoted_achievements, sm.points_unlocked, sm.points_available);
				video_toast(gameTitle, line, icon);
			} else {
				video_toast(gameTitle, tr("No achievements for this game."), icon);
			}
		}
		badges_prefetch();
	} else {
		gameTitle[0] = 0;
		raGameState = -1;
		wlog("ra: game not loaded: %s", error ? error : "unknown game");
	}
}

/* after the core has the image loaded */
void ra_game_begin(const char *path)
{
	if (!client || (!ra_logged_in() && !ra_has_saved_login())) return;
	gameTitle[0] = 0;
	raGameState = 1;
	rc_client_begin_identify_and_load_game(client, RC_CONSOLE_PLAYSTATION, path, NULL, 0, game_loaded, NULL);
}

void ra_game_end(void)
{
	sessUnlockedN = 0;
	if (!client) return;
	rc_client_unload_game(client);
	raGameState = 0;
	gameTitle[0] = 0;
}

/* after each emulated frame */
void ra_frame(void)
{
	if (!client) return;
	ra_poll();
	if (raGameState == 2) rc_client_do_frame(client);
	else rc_client_idle(client);
}

/* the achievements of the loaded game, for the list screen: unlocked or close ones first (the order
 * rc_client gives).  Returns how many; *out is allocated (free it). */
int ra_achievements(ra_ach_t **out)
{
	*out = NULL;
	if (!client || raGameState != 2) return 0;
	rc_client_achievement_list_t *l = rc_client_create_achievement_list(client,
		RC_CLIENT_ACHIEVEMENT_CATEGORY_PROMOTED, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
	if (!l) return 0;
	int n = 0;
	for (uint32_t b = 0; b < l->num_buckets; b++) n += (int)l->buckets[b].num_achievements;   /* an upper bound */
	ra_ach_t *a = n ? calloc((size_t)n, sizeof(ra_ach_t)) : NULL;
	int k = 0;
	if (a) {
		for (uint32_t b = 0; b < l->num_buckets; b++)
			for (uint32_t i = 0; i < l->buckets[b].num_achievements; i++) {
				const rc_client_achievement_t *c = l->buckets[b].achievements[i];
				if (c->id >= RA_WARNING_ID) continue;   /* rcheevos' "Unknown Emulator" notice, not an achievement */
				snprintf(a[k].title, sizeof(a[k].title), "%s", c->title ? c->title : "");
				snprintf(a[k].desc, sizeof(a[k].desc), "%s", c->description ? c->description : "");
				snprintf(a[k].progress, sizeof(a[k].progress), "%s", c->measured_progress);
				a[k].points = c->points;
				a[k].id = c->id;
				a[k].when = 0;
				if (c->unlocked && c->unlock_time > 0) {      /* shown in the Wii U's local time */
					int mine = 0;
					for (int q = 0; q < sessUnlockedN; q++) if (sessUnlocked[q] == c->id) mine = 1;
					a[k].when = (long long)c->unlock_time + (mine ? 0 : srvOffset);
				}
				a[k].unlocked = c->unlocked != 0;
				{
					char url[128];
					a[k].icon[0] = 0;
					if (rc_client_achievement_get_image_url(c, c->unlocked ? RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED : RC_CLIENT_ACHIEVEMENT_STATE_ACTIVE, url, sizeof(url)) == RC_OK)
						badge_path(curGameId, url, a[k].icon, sizeof(a[k].icon));
				}
				k++;
			}
	}
	rc_client_destroy_achievement_list(l);
	*out = a;
	return a ? k : 0;
}

void ra_game_summary(unsigned *unlocked, unsigned *total, unsigned *ptsUnlocked, unsigned *ptsTotal)
{
	rc_client_user_game_summary_t s;
	memset(&s, 0, sizeof(s));
	if (client && raGameState == 2) rc_client_get_user_game_summary(client, &s);
	*unlocked = s.num_unlocked_achievements;
	*total = s.num_promoted_achievements;
	*ptsUnlocked = s.points_unlocked;
	*ptsTotal = s.points_available;
}

/* the emulated system was reset, or a state was loaded: conditions start over */
void ra_reset(void)
{
	if (client && raGameState == 2) rc_client_reset(client);
}

/* ------------------------------------------------------------------------ */
/* the player's progress in every PlayStation game (the home screen's card) */
/* ------------------------------------------------------------------------ */
static ra_prog_t *prog;
static int progN, progHave, progBusy, progFailed, progVersion;   /* the list is kept: a new visit refreshes it */
static char progErr[160];

static void prog_failed(const char *why)
{
	snprintf(progErr, sizeof(progErr), "%s", why && why[0] ? why : "");
	progBusy = 0;
	if (!progHave) progFailed = 1;
	wlog("ra: progress list failed: %s", progErr);
}

/* the names and icons of those games arrived */
static void prog_titles_done(const rc_api_server_response_t *resp, void *ud)
{
	rc_api_fetch_game_titles_response_t r;
	(void)ud;
	memset(&r, 0, sizeof(r));
	if (rc_api_process_fetch_game_titles_server_response(&r, resp) != RC_OK || !r.response.succeeded) {
		prog_failed(r.response.error_message);
		rc_api_destroy_fetch_game_titles_response(&r);
		return;
	}
	for (uint32_t i = 0; i < r.num_entries; i++) {
		const rc_api_game_title_entry_t *e = &r.entries[i];
		for (int k = 0; k < progN; k++) {
			if (prog[k].id != e->id) continue;
			snprintf(prog[k].title, sizeof(prog[k].title), "%s", e->title ? e->title : "");
			if (e->image_url && e->image_url[0]) {
				game_icon_path(e->id, e->image_url, prog[k].icon, sizeof(prog[k].icon));
				icon_enqueue(e->image_url, prog[k].icon, IC_OTHER);
			}
		}
	}
	rc_api_destroy_fetch_game_titles_response(&r);
	progBusy = 0;
	progVersion++;
}

/* the list of games with progress arrived: ask for their names and icons */
static void prog_done(const rc_api_server_response_t *resp, void *ud)
{
	rc_api_fetch_all_user_progress_response_t r;
	(void)ud;
	memset(&r, 0, sizeof(r));
	if (rc_api_process_fetch_all_user_progress_server_response(&r, resp) != RC_OK || !r.response.succeeded) {
		prog_failed(r.response.error_message);
		rc_api_destroy_fetch_all_user_progress_response(&r);
		return;
	}
	ra_prog_t *old = prog;
	int oldN = progN;
	ra_prog_t *np = r.num_entries ? calloc(r.num_entries, sizeof(ra_prog_t)) : NULL;
	int nn = 0;
	uint32_t *ids = r.num_entries ? calloc(r.num_entries, sizeof(uint32_t)) : NULL;
	for (uint32_t i = 0; np && ids && i < r.num_entries; i++) {
		const rc_api_all_user_progress_entry_t *e = &r.entries[i];
		if (!e->num_unlocked_achievements && !e->num_unlocked_achievements_hardcore) continue;   /* never played */
		np[nn].id = e->game_id;
		np[nn].total = e->num_achievements;
		np[nn].unlocked = e->num_unlocked_achievements > e->num_unlocked_achievements_hardcore
		                ? e->num_unlocked_achievements : e->num_unlocked_achievements_hardcore;
		for (int k = 0; k < oldN; k++)            /* the name and icon of the last visit, at once */
			if (old[k].id == np[nn].id) { memcpy(np[nn].title, old[k].title, sizeof(np[nn].title)); memcpy(np[nn].icon, old[k].icon, sizeof(np[nn].icon)); break; }
		ids[nn] = e->game_id;
		nn++;
	}
	rc_api_destroy_fetch_all_user_progress_response(&r);
	/* the numbers are shown now; the names follow */
	/* the old list is freed only at the next refresh: a screen may still be drawing it in this frame */
	static ra_prog_t *retired;
	free(retired);
	retired = old;
	prog = np;
	progN = nn;
	progHave = 1;
	progVersion++;
	if (!progN) { free(ids); progBusy = 0; return; }
	rc_api_fetch_game_titles_request_t tp;
	rc_api_request_t req;
	memset(&tp, 0, sizeof(tp));
	tp.game_ids = ids;
	tp.num_game_ids = (uint32_t)progN;
	if (rc_api_init_fetch_game_titles_request(&req, &tp) == RC_OK) {
		server_call(&req, prog_titles_done, NULL, client);
		rc_api_destroy_request(&req);
	} else {
		progBusy = 0;                             /* the numbers without the names */
	}
	free(ids);
}

void ra_progress_fetch(void)
{
	const rc_client_user_t *u = client ? rc_client_get_user_info(client) : NULL;
	if (!u) { prog_failed("Not logged in"); return; }
	if (progBusy) return;                         /* already on its way */
	rc_api_fetch_all_user_progress_request_t p;
	rc_api_request_t req;
	memset(&p, 0, sizeof(p));
	p.username = u->username;
	p.api_token = u->token;
	p.console_id = RC_CONSOLE_PLAYSTATION;
	if (rc_api_init_fetch_all_user_progress_request(&req, &p) != RC_OK) { prog_failed(""); return; }
	progBusy = 1;
	progFailed = 0;
	progErr[0] = 0;
	server_call(&req, prog_done, NULL, client);
	rc_api_destroy_request(&req);
}

int ra_progress_state(void) { return progHave ? 2 : progBusy ? 1 : progFailed ? -1 : 0; }
int ra_progress_busy(void) { return progBusy; }
int ra_progress_version(void) { return progVersion; }
const char *ra_progress_error(void) { return progErr; }
int ra_progress_get(const ra_prog_t **out) { *out = prog; return progHave ? progN : 0; }

/* ------------------------------------------------------------------------ */
/* one game's achievements, from the home screen (no game running)          */
/* ------------------------------------------------------------------------ */
static ra_ach_t *gach;
static char (*gachUrl)[2][128];               /* the coloured and the grey icon of each */
static int gachN, gachState;                  /* 0 nothing, 1 loading, 2 ready, -1 failed */
static char gachTitle[96];

static void gach_unlocks_done(const rc_api_server_response_t *resp, void *ud)
{
	rc_api_fetch_user_unlocks_response_t r;
	(void)ud;
	memset(&r, 0, sizeof(r));
	if (rc_api_process_fetch_user_unlocks_server_response(&r, resp) == RC_OK && r.response.succeeded) {
		for (uint32_t i = 0; i < r.num_achievement_ids; i++)
			for (int k = 0; k < gachN; k++)
				if (gach[k].id == r.achievement_ids[i]) gach[k].unlocked = 1;
	}
	rc_api_destroy_fetch_user_unlocks_response(&r);
	/* the icon each one shows: coloured when earned, grey otherwise */
	for (int k = 0; k < gachN; k++) {
		const char *u = gachUrl[k][gach[k].unlocked ? 0 : 1];
		if (!u[0]) continue;
		badge_path(gachGameId, u, gach[k].icon, sizeof(gach[k].icon));
		badge_enqueue(gachGameId, u, IC_OTHER);
	}
	gachState = 2;
}

static void gach_data_done(const rc_api_server_response_t *resp, void *ud)
{
	rc_api_fetch_game_data_response_t r;
	(void)ud;
	memset(&r, 0, sizeof(r));
	if (rc_api_process_fetch_game_data_server_response(&r, resp) != RC_OK || !r.response.succeeded) {
		gachState = -1;
		rc_api_destroy_fetch_game_data_response(&r);
		return;
	}
	snprintf(gachTitle, sizeof(gachTitle), "%s", r.title ? r.title : "");
	free(gach); free(gachUrl);
	gach = r.num_achievements ? calloc(r.num_achievements, sizeof(ra_ach_t)) : NULL;
	gachUrl = r.num_achievements ? calloc(r.num_achievements, sizeof(*gachUrl)) : NULL;
	gachN = 0;
	for (uint32_t i = 0; gach && gachUrl && i < r.num_achievements; i++) {
		const rc_api_achievement_definition_t *d = &r.achievements[i];
		if (d->category != RC_ACHIEVEMENT_CATEGORY_PROMOTED || d->id >= RA_WARNING_ID) continue;
		ra_ach_t *a = &gach[gachN];
		snprintf(a->title, sizeof(a->title), "%s", d->title ? d->title : "");
		snprintf(a->desc, sizeof(a->desc), "%s", d->description ? d->description : "");
		a->points = d->points;
		a->id = d->id;
		snprintf(gachUrl[gachN][0], 128, "%s", d->badge_url ? d->badge_url : "");
		snprintf(gachUrl[gachN][1], 128, "%s", d->badge_locked_url ? d->badge_locked_url : "");
		gachN++;
	}
	uint32_t gid = r.id;
	rc_api_destroy_fetch_game_data_response(&r);
	/* which of them the player has */
	const rc_client_user_t *u = client ? rc_client_get_user_info(client) : NULL;
	rc_api_fetch_user_unlocks_request_t up;
	rc_api_request_t req;
	memset(&up, 0, sizeof(up));
	if (u) {
		up.username = u->username;
		up.api_token = u->token;
		up.game_id = gid;
		up.hardcore = 0;
	}
	if (u && rc_api_init_fetch_user_unlocks_request(&req, &up) == RC_OK) {
		server_call(&req, gach_unlocks_done, NULL, client);
		rc_api_destroy_request(&req);
	} else {
		gach_unlocks_done(&(rc_api_server_response_t){ 0 }, NULL);
	}
}

void ra_game_ach_fetch(unsigned gameId)
{
	const rc_client_user_t *u = client ? rc_client_get_user_info(client) : NULL;
	gachN = 0;
	gachTitle[0] = 0;
	if (!u) { gachState = -1; return; }
	rc_api_fetch_game_data_request_t p;
	rc_api_request_t req;
	memset(&p, 0, sizeof(p));
	p.username = u->username;
	p.api_token = u->token;
	p.game_id = gameId;
	gachGameId = gameId;
	if (rc_api_init_fetch_game_data_request(&req, &p) != RC_OK) { gachState = -1; return; }
	gachState = 1;
	server_call(&req, gach_data_done, NULL, client);
	rc_api_destroy_request(&req);
}

int ra_game_ach_state(void) { return gachState; }

/* a copy of the list (free it) */
int ra_game_ach_get(ra_ach_t **out)
{
	*out = NULL;
	if (gachState != 2 || !gachN) return 0;
	*out = malloc((size_t)gachN * sizeof(ra_ach_t));
	if (!*out) return 0;
	memcpy(*out, gach, (size_t)gachN * sizeof(ra_ach_t));
	return gachN;
}

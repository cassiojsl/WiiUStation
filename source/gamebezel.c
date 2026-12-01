/*
 * WiiUStation - game bezels from The Bezel Project (github.com/thebezelproject/bezelproject-PSX),
 * used with their permission.  One picture frame per game, named like the Redump entry of the game:
 * the app has the list of names (content/bezels_psx.txt), finds the one that fits the loaded game,
 * downloads it the first time (to sd:/wiiu/apps/WiiUStation/bezels/psx) and draws it around the picture.
 * The picture goes in the transparent window of the bezel (found from the image itself).
 */
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>

#include "platform.h"

#define BEZEL_URL "https://raw.githubusercontent.com/thebezelproject/bezelproject-PSX/master/retroarch/overlay/GameBezels/PSX/%s.png"
#define BEZEL_PSX_DIR WIIU_BEZEL_DIR "/psx"

extern int wiiu_mkdirs(const char *path);

static char *indexBuf;
static char **names;
static int nNames, indexTried;

static char gameName[256];                 /* the bezel chosen for the loaded game ("" = none) */
static volatile int dl;                    /* 1 downloading */
static volatile int dlDone;                /* a download finished: look again */
static char loaded[256];                   /* the bezel in 'tex' */
static SDL_Texture *tex;
static int wx, wy, ww, wh;                 /* window in 1280x720 */
static int valid;

static void load_index(void)
{
	if (indexTried) return;
	indexTried = 1;
	SDL_RWops *rw = SDL_RWFromFile("fs:/vol/content/bezels_psx.txt", "rb");
	if (!rw) return;
	Sint64 n = SDL_RWsize(rw);
	if (n <= 0 || n > 2 * 1024 * 1024) { SDL_RWclose(rw); return; }
	indexBuf = (char *)malloc((size_t)n + 1);
	if (!indexBuf) { SDL_RWclose(rw); return; }
	size_t got = SDL_RWread(rw, indexBuf, 1, (size_t)n);
	SDL_RWclose(rw);
	indexBuf[got] = 0;
	int cap = 0;
	for (char *p = indexBuf; *p; p++) if (*p == '\n') cap++;
	names = (char **)malloc(sizeof(char *) * (size_t)(cap + 2));
	if (!names) return;
	char *s = indexBuf;
	while (*s) {
		char *e = strchr(s, '\n');
		if (e) *e = 0;
		size_t l = strlen(s);
		while (l && s[l - 1] == '\r') s[--l] = 0;
		if (l) names[nNames++] = s;
		if (!e) break;
		s = e + 1;
	}
}

/* "Title (USA) (Disc 1)" -> "title": the parts in () and [] taken out, spaces tidied, lower case */
static void title_of(const char *in, char *out, size_t n)
{
	size_t k = 0;
	int depth = 0, space = 1;
	for (; *in && k + 1 < n; in++) {
		if (*in == '(' || *in == '[') { depth++; continue; }
		if (*in == ')' || *in == ']') { if (depth) depth--; continue; }
		if (depth) continue;
		if (*in == ' ') { if (!space) out[k++] = ' '; space = 1; continue; }
		out[k++] = (char)tolower((unsigned char)*in);
		space = 0;
	}
	while (k && out[k - 1] == ' ') k--;
	out[k] = 0;
}

/* the first group in () : the region */
static void region_of(const char *in, char *out, size_t n)
{
	out[0] = 0;
	const char *a = strchr(in, '(');
	if (!a) return;
	const char *b = strchr(a, ')');
	if (!b) return;
	size_t l = (size_t)(b - a - 1);
	if (l >= n) l = n - 1;
	for (size_t i = 0; i < l; i++) out[i] = (char)tolower((unsigned char)a[1 + i]);
	out[l] = 0;
}

static int disc_of(const char *in)
{
	for (; *in; in++)
		if (*in == '(' && !strncasecmp(in, "(Disc ", 6)) return atoi(in + 6);
	return 0;
}

/* the bezel name that fits the game's file name, or "" */
static void find_bezel(const char *path, char *out, size_t n)
{
	char base[256], t[256], bt[256], r[64], br[64];
	out[0] = 0;
	load_index();
	if (!nNames) return;
	const char *s = strrchr(path, '/');
	s = s ? s + 1 : path;
	snprintf(base, sizeof(base), "%s", s);
	char *dot = strrchr(base, '.');
	if (dot) *dot = 0;
	for (int i = 0; i < nNames; i++)                 /* exactly the same name */
		if (!strcasecmp(names[i], base)) { snprintf(out, n, "%s", names[i]); return; }
	title_of(base, t, sizeof(t));
	region_of(base, r, sizeof(r));
	int disc = disc_of(base), best = -1, bestScore = -1;
	if (!t[0]) return;
	for (int i = 0; i < nNames; i++) {
		title_of(names[i], bt, sizeof(bt));
		if (strcmp(t, bt)) continue;
		region_of(names[i], br, sizeof(br));
		int score = 1 + (r[0] && !strcmp(r, br) ? 4 : 0) + (disc_of(names[i]) == disc ? 2 : 0);
		if (score > bestScore) { bestScore = score; best = i; }
	}
	if (best >= 0) snprintf(out, n, "%s", names[best]);
}

static void path_of(const char *name, char *out, size_t n)
{
	snprintf(out, n, "%s/%s.png", BEZEL_PSX_DIR, name);
}

static int file_ok(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0 && st.st_size > 0;
}

static int download_thread(void *ud)
{
	char name[256], url[1024], path[512], esc[900];
	snprintf(name, sizeof(name), "%s", (const char *)ud);
	free(ud);
	size_t k = 0;
	for (const char *c = name; *c && k + 4 < sizeof(esc); c++) {       /* URL-encoded */
		if (isalnum((unsigned char)*c) || *c == '-' || *c == '_' || *c == '.' || *c == '~') esc[k++] = *c;
		else k += (size_t)snprintf(esc + k, sizeof(esc) - k, "%%%02X", (unsigned char)*c);
	}
	esc[k] = 0;
	snprintf(url, sizeof(url), BEZEL_URL, esc);
	wiiu_mkdirs(BEZEL_PSX_DIR);
	path_of(name, path, sizeof(path));
	int r = net_download_file(url, path, 6L * 1024 * 1024);
	if (r <= 0) wlog("bezel download %s: %s", r < 0 ? "not found" : "failed", name);
	dlDone = 1;
	dl = 0;
	return 0;
}

void gbezel_set_game(const char *path)
{
	char name[256];
	if (tex) { SDL_DestroyTexture(tex); tex = NULL; }
	loaded[0] = 0;
	valid = 0;
	gameName[0] = 0;
	if (!path || !path[0]) return;
	find_bezel(path, name, sizeof(name));
	snprintf(gameName, sizeof(gameName), "%s", name);
	if (!name[0]) { wlog("bezel: none for this game"); return; }
	char p[512];
	path_of(name, p, sizeof(p));
	if (file_ok(p)) { wlog("bezel: %s", name); return; }
	wlog("bezel: %s (downloading)", name);
	if (!dl && covers_net_ready()) {
		char *copy = strdup(name);
		if (!copy) return;
		dl = 1;
		SDL_Thread *t = SDL_CreateThread(download_thread, "bezel", copy);
		if (t) SDL_DetachThread(t); else { dl = 0; free(copy); }
	}
}

/* the transparent hole of the picture: along the middle row and column of the image */
static int find_window(SDL_Surface *s, int *x0, int *y0, int *x1, int *y1)
{
	SDL_Surface *c = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ARGB8888, 0);
	if (!c) return 0;
	const Uint32 *px = (const Uint32 *)c->pixels;
	int pitch = c->pitch / 4, W = c->w, H = c->h, cx = W / 2, cy = H / 2;
#define CLEAR(X, Y) ((px[(Y) * pitch + (X)] >> 24) < 16)
	int ok = CLEAR(cx, cy);
	if (ok) {
		int l = cx, r = cx, t = cy, b = cy;
		while (l > 0 && CLEAR(l - 1, cy)) l--;
		while (r < W - 1 && CLEAR(r + 1, cy)) r++;
		while (t > 0 && CLEAR(cx, t - 1)) t--;
		while (b < H - 1 && CLEAR(cx, b + 1)) b++;
		*x0 = l * 1280 / W; *x1 = (r + 1) * 1280 / W;
		*y0 = t * 720 / H;  *y1 = (b + 1) * 720 / H;
		ok = *x1 - *x0 > 200 && *y1 - *y0 > 150;
	}
#undef CLEAR
	SDL_FreeSurface(c);
	return ok;
}

/* the PNG is decoded and its window measured in a thread (it took 326 ms: a visible stall); the texture is made here */
static volatile int ldBusy, ldReady;
static SDL_Surface *ldSurf;
static int ldx0, ldy0, ldx1, ldy1;
static char ldName[256];

static int load_thread(void *ud)
{
	char name[256], p[512];
	snprintf(name, sizeof(name), "%s", (const char *)ud);
	free(ud);
	path_of(name, p, sizeof(p));
	SDL_Surface *s = IMG_Load(p);
	int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
	if (s && !find_window(s, &x0, &y0, &x1, &y1)) {
		wlog("bezel: no window in %s", name);
		SDL_FreeSurface(s);
		s = NULL;
	}
	snprintf(ldName, sizeof(ldName), "%s", name);
	ldSurf = s; ldx0 = x0; ldy0 = y0; ldx1 = x1; ldy1 = y1;
	__sync_synchronize();                   /* the picture is written before the flag (PowerPC reorders stores) */
	ldReady = 1;
	ldBusy = 0;
	return 0;
}

static void make_texture(SDL_Renderer *rn, SDL_Surface *s)
{
	tex = SDL_CreateTextureFromSurface(rn, s);
	/* the image is 1920x1080: made once at 1280x720 (smaller to draw every frame) */
	if (tex && (s->w != 1280 || s->h != 720)) {
		SDL_RendererInfo ri;
		Uint32 nf = (SDL_GetRendererInfo(rn, &ri) == 0 && ri.num_texture_formats > 0) ? ri.texture_formats[0] : SDL_PIXELFORMAT_ABGR8888;   /* the renderer's own: a render target in another format can come out with red and blue swapped */
		SDL_Texture *small = SDL_CreateTexture(rn, nf, SDL_TEXTUREACCESS_TARGET, 1280, 720);
		if (small) {
			SDL_Texture *prev = SDL_GetRenderTarget(rn);
			SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
			SDL_SetRenderTarget(rn, small);
			SDL_RenderSetLogicalSize(rn, 0, 0);
			SDL_SetRenderDrawBlendMode(rn, SDL_BLENDMODE_NONE);
			SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
			SDL_SetRenderDrawColor(rn, 0, 0, 0, 0);
			SDL_RenderClear(rn);
			SDL_RenderCopy(rn, tex, NULL, NULL);
			SDL_SetRenderTarget(rn, prev);
			SDL_RenderSetLogicalSize(rn, 1280, 720);
			SDL_DestroyTexture(tex);
			tex = small;
		}
	}
	if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
}

void *gbezel_get(void *renderer, int *x, int *y, int *w, int *h)
{
	if (!gameName[0]) return NULL;
	if (ldReady) {                                    /* the thread finished: texture from its picture */
		__sync_synchronize();
		ldReady = 0;
		SDL_Surface *s = ldSurf;
		ldSurf = NULL;
		if (!strcmp(ldName, gameName)) {
			if (tex) { SDL_DestroyTexture(tex); tex = NULL; }
			snprintf(loaded, sizeof(loaded), "%s", gameName);
			valid = 0;
			if (s) {
				make_texture((SDL_Renderer *)renderer, s);
				if (tex) { wx = ldx0; wy = ldy0; ww = ldx1 - ldx0; wh = ldy1 - ldy0; valid = 1; }
			}
		}
		if (s) SDL_FreeSurface(s);
	} else if ((strcmp(loaded, gameName) || (dlDone && !tex)) && !ldBusy) {
		dlDone = 0;
		char p[512];
		path_of(gameName, p, sizeof(p));
		if (!file_ok(p)) return NULL;                 /* still downloading */
		char *copy = strdup(gameName);
		if (copy) {
			ldBusy = 1;
			SDL_Thread *t = SDL_CreateThread(load_thread, "bezelpng", copy);
			if (t) SDL_DetachThread(t); else { ldBusy = 0; free(copy); }
		}
	}
	if (!valid || !tex) return NULL;
	*x = wx; *y = wy; *w = ww; *h = wh;
	return tex;
}

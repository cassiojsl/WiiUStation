/*
 * WiiUStation - 2x picture drawn by the Wii U GPU (Settings: 2x resolution, off by default).
 *
 * The core's software renderer keeps working as before (its VRAM is what the game reads back).  Every drawing
 * command list it gets is also handed to us (gpulib hook), and drawn again here with SDL's GX2 renderer into a
 * VRAM-shaped texture at twice the size (2048x1024).  The displayed area of that texture is the picture.
 *
 * Drawn: fills, flat and gouraud triangles and quads, rectangles, lines, the four semi-transparency modes, the
 * drawing area / offset, images written to VRAM by the CPU (videos, 2D pictures), VRAM copies and textures.
 * A 24-bit picture (most videos) is shown from the normal frame.  Not yet: mask bit, dithering, texture flips,
 * brightening above 0x80 (shown as 0x80).
 *
 * Each frame is gone through twice.  First on the CPU only: a 1x copy of VRAM follows the commands (uploads,
 * copies, fills), the texture pieces the frame uses are decoded with their palette, and images written to VRAM
 * are converted.  Then the frame is drawn, consecutive draws with the same texture and blending in one call.
 * The first pass runs on its own thread on CPU core 0 while the emulation goes on with the next frame; the
 * second (SDL) is done on the main thread at the next frame, so the 2x picture is one frame behind.
 * (Changing a texture between draws makes SDL wait for the GPU to finish: that was far too slow.)
 *
 * Textures: what a texture page with a palette is used for is decoded into a square piece of one of a few big
 * textures (atlases), as small as the part used (16 to 256 texels a side), in 16x16-texel cells.  A cell is
 * decoded again when the VRAM under it (a 64x16 piece) or under its palette has changed.  Pieces of VRAM that
 * textures are read from and that the frame drew into are compared with the core's VRAM after each frame.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL2/SDL.h>
#include <coreinit/thread.h>
#include <coreinit/cache.h>
#include <gx2/mem.h>
#include <gx2/event.h>
#include "platform.h"

extern void (*wiiustation_gpu_cmd_hook)(const uint32_t *list, int count);
extern void wiiustation_gpu_state(uint32_t *ex_regs, int *src_x, int *src_y, int *hres, int *vres);
extern void (*wiiustation_gpu_upload_hook)(int x, int y, int w, int h, const uint16_t *pix, int pitch);
extern int wiiustation_gpu_rgb24(void);
extern const uint16_t *wiiustation_gpu_vram(void);
extern void wiiustation_gpu_screen(int *x, int *y, int *w, int *h);

#define SCALE 2
#define MAX_WORDS (1 << 20)            /* 4 MB of commands per frame at most; the rest of a frame is dropped */
#define TFMT SDL_PIXELFORMAT_RGBA8888  /* textures filled by the CPU (16-bit ones came out wrong) */

static uint32_t *cmds;                 /* the frame's command words, little-endian as the core keeps them */
static int ncmds, capcmds, dropped;    /* (being captured: the frame the emulation is running) */
static uint32_t *wcmds;                /* the frame being prepared and drawn */
static int wcap;
static const uint32_t *rc;             /* what replay() goes through */
static int rn;
static SDL_Renderer *R;
static SDL_Texture *vramTex, *frameTex2, *upTex, *copyTex;
static int ready, failed, resync;
static unsigned shownW, shownH;      /* size of the last 2x picture */
static uint32_t ex[8];                 /* drawing state (host endian) */
static uint32_t exNext[8];             /* the core's state where the frame being captured starts */
static int pass;                       /* 0: prepare on the CPU, 1: draw */
static unsigned frameNo;
static unsigned stDraws, stTexels, stPieces, stMisses, stCalls, stEvicted, stSweeps, stMoves, stDrawnRead;

static inline uint32_t le32(uint32_t v) { return SDL_SwapLE32(v); }
static inline unsigned le16(uint16_t v) { return SDL_SwapLE16(v); }

static void release(void);

/* ---- command capture (called from the emulation, same thread) ---- */
static int room(int count)
{
	if (ncmds + count > capcmds) {
		int want = capcmds ? capcmds * 2 : 65536;
		while (want < ncmds + count) want *= 2;
		if (want > MAX_WORDS) { dropped = 1; return 0; }
		uint32_t *n = realloc(cmds, want * sizeof(uint32_t));
		if (!n) { dropped = 1; return 0; }
		cmds = n;
		capcmds = want;
	}
	return 1;
}

static void hook(const uint32_t *list, int count)
{
	if (!room(count)) return;
	memcpy(cmds + ncmds, list, count * sizeof(uint32_t));
	ncmds += count;
}

/* an image written to VRAM goes in the same stream, as the PS1 command would be (A0, position, size, pixels) */
static void upload_hook(int x, int y, int w, int h, const uint16_t *pix, int pitch)
{
	if (w <= 0 || h <= 0) return;
	int words = (w * h + 1) / 2;
	if (!room(3 + words)) return;
	cmds[ncmds++] = le32(0xa0000000);
	cmds[ncmds++] = le32((uint32_t)y << 16 | (uint32_t)x);
	cmds[ncmds++] = le32((uint32_t)h << 16 | (uint32_t)w);
	uint16_t *d = (uint16_t *)(cmds + ncmds);
	for (int j = 0; j < h; j++) memcpy(d + j * w, pix + j * pitch, w * 2);
	if ((w * h) & 1) d[w * h] = 0;
	ncmds += words;
}

void hires_enable(int on)
{
	if (on && !failed) {
		wiiustation_gpu_cmd_hook = hook;
		wiiustation_gpu_upload_hook = upload_hook;
		if (!ready) resync = 1;                          /* back from the menu: the VRAM is as it was left */
		int a, b, c, d;
		wiiustation_gpu_state(exNext, &a, &b, &c, &d);
	} else {
		wiiustation_gpu_cmd_hook = NULL;
		wiiustation_gpu_upload_hook = NULL;              /* the menu: the last 2x picture stays shown behind it */
	}
	ncmds = 0;
}

/* the game is closed: the memory goes back */
void hires_release(void) { wiiustation_gpu_cmd_hook = NULL; wiiustation_gpu_upload_hook = NULL; release(); ncmds = 0; }

void hires_resync(void) { resync = 1; ncmds = 0; }

int hires_active(void) { return wiiustation_gpu_cmd_hook != NULL; }

/* ---- 1x VRAM copy ---- */
static uint16_t *shadow;               /* 1024x512, little-endian as the core keeps it */
#define TILES (16 * 32)                /* 64x16 pieces of VRAM */
static uint32_t ver[TILES], counter;   /* change stamp of each piece */
static uint8_t watched[TILES];         /* textures are read from it: kept level with the core */
static uint8_t drawn[TILES];           /* inside a drawing area used this frame */
static uint32_t lut[32768];            /* BGR555 -> RGBA8888, opaque */

static inline int tile(int x, int y) { return ((x >> 6) & 15) | ((y >> 4) & 31) << 4; }

static void bump(int x, int y, int w, int h)
{
	if (w <= 0 || h <= 0) return;
	if (w > 1024) w = 1024;
	if (h > 512) h = 512;
	counter++;
	for (int ty = y >> 4; ty <= (y + h - 1) >> 4; ty++)
		for (int tx = x >> 6; tx <= (x + w - 1) >> 6; tx++)
			ver[(tx & 15) | (ty & 31) << 4] = counter;
}

static void copy_tile_to(uint16_t *d, int t, const uint16_t *v)
{
	int x = (t & 15) * 64, y = (t >> 4) * 16;
	for (int j = 0; j < 16; j++)
		memcpy(d + (y + j) * 1024 + x, v + (y + j) * 1024 + x, 128);
}
static void copy_tile(int t, const uint16_t *v) { copy_tile_to(shadow, t, v); }

/* with the first pass on core 0 the core is already drawing the next frame: the pieces the first pass compares
 * with the core (textures are read from them and the frame before drew into them) are copied at the end of the
 * frame and read from the copy.  Reading the core's VRAM from another core is slow (1 MB: 9 ms), so only those */
static uint16_t *vsnap;
static uint8_t snapHave[TILES];
static const uint16_t *tile_src(int t) { return snapHave[t] ? vsnap : wiiustation_gpu_vram(); }

static unsigned lastRead[TILES];       /* the frame a texture last read from it */
static void watch(int t)
{
	lastRead[t] = frameNo;
	if (watched[t]) return;
	const uint16_t *v = tile_src(t);
	if (v) copy_tile(t, v);
	watched[t] = 1;
	ver[t] = ++counter;
}

/* after a frame: what the core drew into pieces textures are read from */
static void shadow_sync(void)
{
	for (int t = 0; t < TILES; t++) {
		if (!watched[t] || !drawn[t]) continue;
		const uint16_t *v = tile_src(t);
		if (!v) return;
		/* no texture read from it for a second (a picture used once as a texture, then drawn into every frame):
		 * no longer kept level; copied again from the core's VRAM when a texture reads from it */
		if (frameNo - lastRead[t] > 60) { watched[t] = 0; continue; }
		int x = (t & 15) * 64, y = (t >> 4) * 16, diff = 0;
		for (int j = 0; j < 16 && !diff; j++)
			diff = memcmp(shadow + (y + j) * 1024 + x, v + (y + j) * 1024 + x, 128);
		if (!diff) continue;
		copy_tile(t, v);
		ver[t] = ++counter;
	}
}

/* first pass: the pieces of VRAM a draw covers (its box, inside the drawing area) */
static void mark_box(int x0, int y0, int x1, int y1)
{
	int ax = ex[3] & 0x3ff, ay = (ex[3] >> 10) & 0x1ff;
	int bx = ex[4] & 0x3ff, by = (ex[4] >> 10) & 0x1ff;
	if (x0 < ax) x0 = ax;
	if (y0 < ay) y0 = ay;
	if (x1 > bx) x1 = bx;
	if (y1 > by) y1 = by;
	if (x1 < x0 || y1 < y0) return;
	for (int ty = y0 >> 4; ty <= y1 >> 4; ty++)
		for (int tx = x0 >> 6; tx <= x1 >> 6; tx++) drawn[(tx & 15) | (ty & 31) << 4] = 1;
}

static void mark_verts(const SDL_Vertex *v, int nv)
{
	float x0 = v[0].position.x, y0 = v[0].position.y, x1 = x0, y1 = y0;
	for (int i = 1; i < nv; i++) {
		if (v[i].position.x < x0) x0 = v[i].position.x;
		if (v[i].position.x > x1) x1 = v[i].position.x;
		if (v[i].position.y < y0) y0 = v[i].position.y;
		if (v[i].position.y > y1) y1 = v[i].position.y;
	}
	int ix1 = (int)((x1 - 1) / SCALE), iy1 = (int)((y1 - 1) / SCALE);   /* the right and bottom edges are not drawn */
	int ix0 = (int)(x0 / SCALE), iy0 = (int)(y0 / SCALE);
	mark_box(ix0, iy0, ix1 < ix0 ? ix0 : ix1, iy1 < iy0 ? iy0 : iy1);
}


/* writes to the copy mark only the pieces whose content really changed (many games write the same images and
 * palettes again every frame: their textures are not decoded again for it) */
static uint8_t chg[TILES];
static int chgList[TILES], nchg;

static inline void put_px(int x, int y, uint16_t v)
{
	uint16_t *d = &shadow[(y & 511) * 1024 + (x & 1023)];
	if (*d == v) return;
	*d = v;
	int t = tile(x & 1023, y & 511);
	if (!chg[t]) { chg[t] = 1; chgList[nchg++] = t; }
}

static void bump_changed(void)
{
	if (!nchg) return;
	counter++;
	for (int k = 0; k < nchg; k++) { ver[chgList[k]] = counter; chg[chgList[k]] = 0; }
	nchg = 0;
}

static void shadow_upload(int x, int y, int w, int h, const uint8_t *px)
{
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++) {
			const uint8_t *p = px + (j * w + i) * 2;
			put_px(x + i, y + j, SDL_SwapLE16((uint16_t)(p[0] | p[1] << 8)));
		}
	bump_changed();
}

static void shadow_fill(int x, int y, int w, int h, uint32_t c)
{
	unsigned r = (c & 0xff) >> 3, g = (c >> 8 & 0xff) >> 3, b = (c >> 16 & 0xff) >> 3;
	uint16_t v = SDL_SwapLE16((uint16_t)(r | g << 5 | b << 10));
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++) put_px(x + i, y + j, v);
	bump_changed();
}

static void shadow_copy(int sx, int sy, int dx, int dy, int w, int h)
{
	static uint16_t line_[1024];
	/* the source as the core has it: a piece no texture reads from is not kept level, it is copied first */
	for (int j = 0; j < h; j += 16 - ((sy + j) & 15))
		for (int i = 0; i < w; i += 64 - ((sx + i) & 63))
			watch(tile((sx + i) & 1023, (sy + j) & 511));
	for (int j = 0; j < h; j++) {
		const uint16_t *s = shadow + ((sy + j) & 511) * 1024;
		for (int i = 0; i < w; i++) line_[i] = s[(sx + i) & 1023];
		for (int i = 0; i < w; i++) put_px(dx + i, dy + j, line_[i]);
	}
	bump_changed();
}

/* ---- what the first pass hands to the second ---- */
typedef struct { int a; float du, dv; } TexRef;   /* atlas (-1: none); atlas texel = page texel + (du, dv) */
static TexRef *tq;                     /* the texture of each textured draw, in order */
static int tqn, tqcap, tqpos;
static SDL_Rect *uq;                   /* where each image written to VRAM is in the upload texture */
static int uqn, uqcap, uqpos;

static void tq_push(TexRef r)
{
	if (tqn == tqcap) {
		int want = tqcap ? tqcap * 2 : 4096;
		TexRef *n = realloc(tq, want * sizeof(*n));
		if (!n) return;
		tq = n;
		tqcap = want;
	}
	tq[tqn++] = r;
}
static TexRef tq_pop(void) { TexRef none = { -1, 0, 0 }; return tqpos < tqn ? tq[tqpos++] : none; }

static void uq_push(SDL_Rect r)
{
	if (uqn == uqcap) {
		int want = uqcap ? uqcap * 2 : 256;
		SDL_Rect *n = realloc(uq, want * sizeof(*n));
		if (!n) return;
		uq = n;
		uqcap = want;
	}
	uq[uqn++] = r;
}
static SDL_Rect uq_pop(void) { SDL_Rect none = { 0, 0, 0, 0 }; return uqpos < uqn ? uq[uqpos++] : none; }

/* images written to VRAM: packed into one 1024x1024 texture, sent once per frame */
#define UP_W 1024
#define UP_H 1024
static uint32_t *upBuf;
static int ux, uy, ushelf;

static SDL_Rect up_place(int w, int h)
{
	SDL_Rect r = { 0, 0, 0, 0 };
	if (!upBuf || w > UP_W || h > UP_H) return r;
	if (ux + w > UP_W) { uy += ushelf; ux = 0; ushelf = 0; }
	if (uy + h > UP_H) return r;                             /* full: this one is not shown */
	r.x = ux; r.y = uy; r.w = w; r.h = h;
	ux += w;
	if (h > ushelf) ushelf = h;
	return r;
}

static void up_add(int w, int h, const uint8_t *px)
{
	SDL_Rect r = up_place(w, h);
	if (r.w) {
		for (int j = 0; j < h; j++) {
			uint32_t *o = upBuf + (r.y + j) * UP_W + r.x;
			const uint8_t *p = px + j * w * 2;
			for (int i = 0; i < w; i++, p += 2) *o++ = lut[(p[0] | p[1] << 8) & 0x7fff];
		}
	}
	uq_push(r);
}

/* the whole VRAM of the core (game start, state loaded) */
static void up_add_vram(void)
{
	const uint16_t *v = wiiustation_gpu_vram();
	SDL_Rect none = { 0, 0, 0, 0 };
	SDL_Rect r = v ? up_place(1024, 512) : none;
	if (r.w) {
		for (int j = 0; j < 512; j++) {
			uint32_t *o = upBuf + (r.y + j) * UP_W + r.x;
			for (int i = 0; i < 1024; i++) *o++ = lut[le16(v[j * 1024 + i]) & 0x7fff];
		}
	}
	uq_push(r);
}

/* ---- texture atlases: square pieces of 16..256 texels, handed out by halving (buddy) ---- */
#define NATLAS 12                      /* made as needed: 4 MB each, 48 MB at most (Vigilante 8 needs more than 16 MB) */
#define ATL 1024
#define LEVELS 7                       /* 1024, 512, 256, 128, 64, 32, 16 */
static SDL_Texture *atlas[NATLAS];
static uint8_t *tree[NATLAS];          /* per level, per node: 0 free, 1 split, 2 used */
static int levelOfs[LEVELS + 1];
/* the atlases' memory, written to straight: SDL_LockTexture waits until the GPU is done with the whole atlas and
 * SDL_UnlockTexture flushes all of its 4 MB from the cache; here only the rows written are flushed.  A piece is
 * written to only some frames after the last draw that read from it (pieces are freed a frame late) */
static uint32_t *atlasPix[NATLAS];
static int atlasPitch[NATLAS];
static int atlasBad;                   /* an atlas could not be made: no more are asked for */

/* decoded pieces wait here (the first pass is not on the SDL thread) until the main thread copies them */
typedef struct { int a, x, y, w, h; size_t off; } Stage;
static Stage *stg;
static int nstg, capstg;
static uint32_t *stBuf;
static size_t nstBuf, capstBuf;

static uint32_t *stage_rect(int a, int x, int y, int w, int h)
{
	size_t need = (size_t)w * h;
	if (nstBuf + need > capstBuf) {
		size_t want = capstBuf ? capstBuf * 2 : 256 * 1024;
		while (want < nstBuf + need) want *= 2;
		uint32_t *n = realloc(stBuf, want * 4);
		if (!n) return NULL;
		stBuf = n;
		capstBuf = want;
	}
	if (nstg == capstg) {
		int want = capstg ? capstg * 2 : 1024;
		Stage *n = realloc(stg, want * sizeof(*n));
		if (!n) return NULL;
		stg = n;
		capstg = want;
	}
	Stage st = { a, x, y, w, h, nstBuf };
	stg[nstg++] = st;
	uint32_t *p = stBuf + nstBuf;
	nstBuf += need;
	return p;
}

static void tree_init(void)
{
	int o = 0;
	for (int l = 0; l <= LEVELS; l++) { levelOfs[l] = o; o += 1 << (2 * l); }
}
static inline uint8_t *node(int a, int l, int ix, int iy) { return &tree[a][levelOfs[l] + iy * (1 << l) + ix]; }

static int tree_find(int a, int l, int ix, int iy, int want, int *ox, int *oy)
{
	uint8_t *n = node(a, l, ix, iy);
	if (*n == 2) return 0;
	if (l == want) {
		if (*n != 0) return 0;
		*n = 2;
		*ox = ix;
		*oy = iy;
		return 1;
	}
	if (*n == 0) {                                           /* split it */
		*n = 1;
		for (int k = 0; k < 4; k++) *node(a, l + 1, ix * 2 + (k & 1), iy * 2 + (k >> 1)) = 0;
	}
	for (int k = 0; k < 4; k++)
		if (tree_find(a, l + 1, ix * 2 + (k & 1), iy * 2 + (k >> 1), want, ox, oy)) return 1;
	return 0;
}

static void tree_free(int a, int l, int ix, int iy)
{
	*node(a, l, ix, iy) = 0;
	while (l > 0) {                                          /* join four free halves again */
		int px = ix >> 1, py = iy >> 1, all = 1;
		for (int k = 0; k < 4; k++) all &= *node(a, l, px * 2 + (k & 1), py * 2 + (k >> 1)) == 0;
		if (!all) break;
		l--; ix = px; iy = py;
		*node(a, l, ix, iy) = 0;
	}
}

/* a piece of size s (power of two, 16..256): atlas number and its place, or -1 */
static int prefAtlas = -1;
static int piece_alloc(int s, int *x, int *y)
{
	int want = 0;
	while ((ATL >> want) > s) want++;
	/* the atlas of the last textured draw first: draws one after the other then share a texture and go to the
	 * GPU together, and fewer atlases are written to in a frame */
	if (prefAtlas >= 0 && tree[prefAtlas]) {
		int ix, iy;
		if (tree_find(prefAtlas, 0, 0, 0, want, &ix, &iy)) {
			*x = ix * (ATL >> want);
			*y = iy * (ATL >> want);
			return prefAtlas;
		}
	}
	for (int a = 0; a < NATLAS; a++) {
		if (!tree[a]) {                                  /* its texture is made by the main thread before drawing */
			if (atlasBad) return -1;
			tree[a] = calloc(levelOfs[LEVELS], 1);
			if (!tree[a]) return -1;
		}
		int ix, iy;
		if (tree_find(a, 0, 0, 0, want, &ix, &iy)) {
			*x = ix * (ATL >> want);
			*y = iy * (ATL >> want);
			return a;
		}
	}
	return -1;
}

static void piece_free(int a, int x, int y, int s)
{
	int l = 0;
	while ((ATL >> l) > s) l++;
	tree_free(a, l, x / s, y / s);
}

/* pieces to give back after this frame (the frame's draws may still use them) */
typedef struct { int a, x, y, s; } Later;
static Later *later;
static int nlater, caplater;

static void free_later(int a, int x, int y, int s)
{
	if (nlater == caplater) {
		int want = caplater ? caplater * 2 : 64;
		Later *n = realloc(later, want * sizeof(*n));
		if (!n) { piece_free(a, x, y, s); return; }
		later = n;
		caplater = want;
	}
	Later l = { a, x, y, s };
	later[nlater++] = l;
}

/* ---- decoded textures: a page with a palette, the texel kind, in a piece of an atlas ---- */
#define NENT 2048
#define HASH 1024
enum { V_ALL, V_OPQ, V_STP };          /* every texel / those without the semi-transparency bit / those with it */
typedef struct {
	uint32_t key, win;
	int var, live;
	unsigned frameUsed;
	int a, ax, ay, size, ox, oy;       /* piece: atlas, place, size; page texels ox..ox+size-1 (same for v) */
	int next;                          /* hash chain */
	uint32_t cell[256];                /* stamp of each decoded 16x16 cell of the page, 0: not decoded */
} Ent;
static Ent *ents;
static int head[HASH];
static int freeEnt[NENT], nfree;

static inline int hkey(uint32_t key, uint32_t win, int var) { return (int)((key * 2654435761u ^ win * 40503u ^ (uint32_t)var * 977u) >> 7) & (HASH - 1); }

static void ents_reset(void)
{
	for (int h = 0; h < HASH; h++) head[h] = -1;
	nfree = 0;
	for (int i = NENT - 1; i >= 0; i--) { if (ents) ents[i].live = 0; freeEnt[nfree++] = i; }
	for (int a = 0; a < NATLAS; a++) if (tree[a]) memset(tree[a], 0, levelOfs[LEVELS]);
	nlater = 0;
}

static void ent_unlink(int i)
{
	int h = hkey(ents[i].key, ents[i].win, ents[i].var);
	for (int *p = &head[h]; *p >= 0; p = &ents[*p].next)
		if (*p == i) { *p = ents[i].next; break; }
	ents[i].live = 0;
	freeEnt[nfree++] = i;
}

/* the least recently used entry not used this frame goes, with its piece */
static int evict_one(void)
{
	int best = -1;
	for (int i = 0; i < NENT; i++) {
		Ent *e = &ents[i];
		if (!e->live || e->frameUsed == frameNo) continue;
		if (best < 0 || e->frameUsed < ents[best].frameUsed) best = i;
	}
	if (best < 0) return 0;
	piece_free(ents[best].a, ents[best].ax, ents[best].ay, ents[best].size);
	ent_unlink(best);
	stEvicted++;
	return 1;
}

/* the atlases are full: every entry this frame has not used goes at once (one pass, not one search per entry) */
static unsigned sweptFrame;
static void evict_all_unused(unsigned before)
{
	for (int i = 0; i < NENT; i++) {
		Ent *e = &ents[i];
		if (!e->live || e->frameUsed >= before) continue;
		piece_free(e->a, e->ax, e->ay, e->size);
		ent_unlink(i);
		stEvicted++;
	}
}

static int alloc_piece(int s, int *x, int *y)
{
	int a = piece_alloc(s, x, y);
	if (a >= 0) return a;
	/* a few of the oldest first: most of the time that makes room */
	for (int tries = 0; tries < 8; tries++) {
		if (!evict_one()) break;
		if ((a = piece_alloc(s, x, y)) >= 0) return a;
	}
	/* then all the unused ones, once a frame; after that this frame's draws do without (no long searches) */
	if (sweptFrame == frameNo) return -1;
	sweptFrame = frameNo;
	stSweeps++;
	evict_all_unused(frameNo - 1);                           /* those the last frame did not use either */
	if ((a = piece_alloc(s, x, y)) >= 0) return a;
	evict_all_unused(frameNo);                               /* then the rest this frame has not used */
	return piece_alloc(s, x, y);
}

static int decode_rect(Ent *e, int u0, int v0, int u1, int v1)
{
	int pitch = u1 - u0;
	uint32_t *dst = stage_rect(e->a, e->ax + (u0 - e->ox), e->ay + (v0 - e->oy), pitch, v1 - v0);
	if (!dst) return 0;
	int tp = e->key & 0x1ff, depth = (tp >> 7) & 3, var = e->var;
	int bx = (tp & 15) * 64, by = ((tp >> 4) & 1) * 256;
	int clut = e->key >> 16, cx = (clut & 63) * 16, cy = (clut >> 6) & 511;
	uint32_t win = e->win;
	int mx = (win & 31) * 8, my = (win >> 5 & 31) * 8, ox = (win >> 10 & 31) * 8, oy = (win >> 15 & 31) * 8;
	const uint16_t *crow = shadow + cy * 1024;
	for (int v = v0; v < v1; v++) {
		int vv = (v & ~my) | (oy & my);
		const uint16_t *row = shadow + ((by + vv) & 511) * 1024;
		uint32_t *o = dst + (v - v0) * pitch;
		for (int u = u0; u < u1; u++) {
			int uu = (u & ~mx) | (ox & mx);
			unsigned t;
			if (depth == 0) {
				unsigned hw = le16(row[(bx + (uu >> 2)) & 1023]);
				t = le16(crow[(cx + ((hw >> ((uu & 3) * 4)) & 15)) & 1023]);
			} else if (depth == 1) {
				unsigned hw = le16(row[(bx + (uu >> 1)) & 1023]);
				t = le16(crow[(cx + ((hw >> ((uu & 1) * 8)) & 255)) & 1023]);
			} else {
				t = le16(row[(bx + uu) & 1023]);
			}
			int show = var == V_ALL ? t != 0 : var == V_OPQ ? (t != 0 && !(t & 0x8000)) : (t & 0x8000) != 0;
			*o++ = show ? lut[t & 0x7fff] : 0;
		}
	}
	stPieces++;
	stTexels += (unsigned)((u1 - u0) * (v1 - v0));
	return 1;
}

static void watch_range(int x, int y, int w)
{
	for (int tx = x >> 6; tx <= (x + w - 1) >> 6; tx++) watch(tile(tx * 64 & 1023, y));
}

static uint32_t newest_range(int x, int y, int w)
{
	uint32_t n = 0;
	for (int tx = x >> 6; tx <= (x + w - 1) >> 6; tx++) {
		uint32_t v = ver[tile(tx * 64 & 1023, y)];
		if (v > n) n = v;
	}
	return n;
}

/* the smallest aligned square (16..256) holding u0..u1 and v0..v1 */
static int square(int u0, int v0, int u1, int v1, int *ox, int *oy)
{
	int s = 16;
	while (s < 256 && ((u0 / s) != (u1 / s) || (v0 / s) != (v1 / s))) s *= 2;
	*ox = u0 / s * s;
	*oy = v0 / s * s;
	return s;
}

/* first pass: the texture for page texels u0..u1, v0..v1 (inclusive), decoded where needed */
static TexRef texture(int tp, int clut, int var, int u0, int v0, int u1, int v1)
{
	TexRef none = { -1, 0, 0 };
	if (!ents) return none;
	int depth = (tp >> 7) & 3;
	uint32_t key = (uint32_t)(tp & 0x19f) | (depth < 2 ? (uint32_t)clut << 16 : 0);   /* not the blending bits */
	uint32_t win = ex[2] & 0xfffff;
	int h = hkey(key, win, var), i;
	for (i = head[h]; i >= 0; i = ents[i].next)
		if (ents[i].key == key && ents[i].win == win && ents[i].var == var) break;
	Ent *e = i >= 0 ? &ents[i] : NULL;

	int bx = (tp & 15) * 64, by = ((tp >> 4) & 1) * 256;
	int shift = depth == 0 ? 2 : depth == 1 ? 1 : 0;
	int cx = (clut & 63) * 16, cy = (clut >> 6) & 511, cw = depth == 0 ? 16 : 256;
	int c0 = u0 >> 4, c1 = u1 >> 4, r0 = v0 >> 4, r1 = v1 >> 4;
	/* the VRAM read: kept level with the core from now on */
	if (depth < 2) watch_range(cx, cy, cw);
	if (win) {
		for (int y = by; y < by + 256; y += 16) watch_range(bx, y, 256 >> shift);
	} else {
		for (int r = r0; r <= r1; r++) watch_range(bx + ((c0 * 16) >> shift), by + r * 16, ((c1 - c0 + 1) * 16) >> shift);
	}
	/* what the cells hang on: the palette, and with a texture window the whole page */
	uint32_t base = depth < 2 ? newest_range(cx, cy, cw) : 0;
	if (win) {
		for (int y = by; y < by + 256; y += 16) {
			uint32_t n = newest_range(bx, y, 256 >> shift);
			if (n > base) base = n;
		}
	}

	/* a piece big enough; moved to a new one (the old one kept until the frame is drawn) when it is not, or when
	 * texels this frame already drew with have changed */
	int fits = e && u0 >= e->ox && v0 >= e->oy && u1 < e->ox + e->size && v1 < e->oy + e->size;
	int stale = 0;
	if (e && fits && e->frameUsed == frameNo) {
		for (int r = r0; r <= r1 && !stale; r++)
			for (int c = c0; c <= c1; c++) {
				uint32_t need = ver[tile((bx + ((c * 16) >> shift)) & 1023, by + r * 16)];
				if (base > need) need = base;
				uint32_t have = e->cell[r * 16 + c];
				if (have && have < need) { stale = 1; break; }
			}
	}
	if (!e || !fits || stale) {
		if (stale) stMoves++;
		int nu0 = u0, nv0 = v0, nu1 = u1, nv1 = v1;
		if (e && !stale) {                                   /* grow: keep what it held */
			if (e->ox < nu0) nu0 = e->ox;
			if (e->oy < nv0) nv0 = e->oy;
			if (e->ox + e->size - 1 > nu1) nu1 = e->ox + e->size - 1;
			if (e->oy + e->size - 1 > nv1) nv1 = e->oy + e->size - 1;
		}
		int ox, oy, s = square(nu0, nv0, nu1, nv1, &ox, &oy), x, y;
		if (!e) {
			if (!nfree && (sweptFrame == frameNo || !evict_one())) { stMisses++; return none; }
			i = freeEnt[--nfree];
			e = &ents[i];
			e->key = key; e->win = win; e->var = var; e->live = 1; e->frameUsed = 0;
			e->next = head[h];
			head[h] = i;
			e->a = -1;
		}
		unsigned keepUsed = e->frameUsed;
		e->frameUsed = frameNo;                              /* not evicted to make room for itself */
		int a = alloc_piece(s, &x, &y);
		if (a < 0) {
			if (e->a < 0) ent_unlink(i);
			else e->frameUsed = keepUsed;
			stMisses++;
			return none;
		}
		if (e->a >= 0) {
			if (keepUsed == frameNo) free_later(e->a, e->ax, e->ay, e->size);
			else piece_free(e->a, e->ax, e->ay, e->size);
		}
		e->a = a; e->ax = x; e->ay = y; e->size = s; e->ox = ox; e->oy = oy;
		memset(e->cell, 0, sizeof(e->cell));
	}
	e->frameUsed = frameNo;

	int dc0 = 16, dc1 = -1, dr0 = 16, dr1 = -1;
	for (int r = r0; r <= r1; r++)
		for (int c = c0; c <= c1; c++) {
			uint32_t need = ver[tile((bx + ((c * 16) >> shift)) & 1023, by + r * 16)];
			if (base > need) need = base;
			uint32_t have = e->cell[r * 16 + c];
			if (have && have >= need) continue;
			if (c < dc0) dc0 = c;
			if (c > dc1) dc1 = c;
			if (r < dr0) dr0 = r;
			if (r > dr1) dr1 = r;
		}
	if (dc1 >= 0 && decode_rect(e, dc0 * 16, dr0 * 16, dc1 * 16 + 16, dr1 * 16 + 16)) {
		uint32_t st = counter ? counter : 1;
		for (int r = dr0; r <= dr1; r++)
			for (int c = dc0; c <= dc1; c++) e->cell[r * 16 + c] = st;
	}
	prefAtlas = e->a;
	TexRef ref = { e->a, (float)(e->ax - e->ox), (float)(e->ay - e->oy) };
	return ref;
}

/* between the passes: the atlases written to and the images written to VRAM go to the GPU */
static void send_textures(void)
{
	for (int a = 0; a < NATLAS; a++)
		if (tree[a] && !atlas[a] && !atlasBad) {
			atlas[a] = SDL_CreateTexture(R, TFMT, SDL_TEXTUREACCESS_STREAMING, ATL, ATL);
			if (atlas[a]) SDL_SetTextureScaleMode(atlas[a], SDL_ScaleModeNearest);
			else { atlasBad = 1; wlog("hires: no memory for texture atlas %d (%s)", a, SDL_GetError()); }
		}
	for (int a = 0; a < NATLAS; a++)
		if (atlas[a] && !atlasPix[a]) {
			void *p;
			int pitch;
			if (SDL_LockTexture(atlas[a], NULL, &p, &pitch) < 0) continue;
			atlasPix[a] = p;
			atlasPitch[a] = pitch / 4;
			SDL_UnlockTexture(atlas[a]);
		}
	int touched[NATLAS] = { 0 };
	for (int k = 0; k < nstg; k++) {
		Stage *st = &stg[k];
		int a = st->a;
		if (!atlasPix[a]) continue;
		int pitch = atlasPitch[a];
		const uint32_t *src = stBuf + st->off;
		for (int j = 0; j < st->h; j++) {
			uint32_t *d = atlasPix[a] + (st->y + j) * pitch + st->x;
			memcpy(d, src + j * st->w, st->w * 4);
			DCFlushRange(d, st->w * 4);
		}
		touched[a] = 1;
	}
	for (int a = 0; a < NATLAS; a++)
		if (touched[a]) GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, atlasPix[a], (uint32_t)atlasPitch[a] * ATL * 4);
	nstg = 0;
	nstBuf = 0;
	if (uy + ushelf > 0 && upTex) {
		SDL_Rect r = { 0, 0, UP_W, uy + ushelf };
		SDL_UpdateTexture(upTex, &r, upBuf, UP_W * 4);
	}
}

/* ---- setup, and giving everything back ---- */
static void wait_worker(void);
static int prepared;
static void release(void)
{
	if (!ready) return;
	wait_worker();                                           /* the first pass is not left running */
	prepared = 0;
	video_forget_texture(frameTex2);
	SDL_Texture *all[4] = { vramTex, frameTex2, copyTex, upTex };
	for (int i = 0; i < 4; i++) if (all[i]) SDL_DestroyTexture(all[i]);
	vramTex = frameTex2 = copyTex = upTex = NULL;
	for (int a = 0; a < NATLAS; a++) {
		atlasPix[a] = NULL;
		if (atlas[a]) SDL_DestroyTexture(atlas[a]);
		atlas[a] = NULL;
		free(tree[a]);
		tree[a] = NULL;
	}
	free(shadow); shadow = NULL;
	free(vsnap); vsnap = NULL;
	memset(snapHave, 0, sizeof(snapHave));
	free(upBuf); upBuf = NULL;
	free(ents); ents = NULL;
	free(cmds); cmds = NULL; capcmds = 0;
	free(wcmds); wcmds = NULL; wcap = 0;
	free(stg); stg = NULL; capstg = nstg = 0;
	free(stBuf); stBuf = NULL; capstBuf = nstBuf = 0;
	atlasBad = 0;
	free(tq); tq = NULL; tqcap = 0;
	free(uq); uq = NULL; uqcap = 0;
	free(later); later = NULL; caplater = 0; nlater = 0;
	ready = 0;
}

static int setup(SDL_Renderer *r)
{
	if (ready) return 1;
	if (failed) return 0;
	/* the renderer's own format: a render target in another one is not converted (wrong colours) */
	SDL_RendererInfo info;
	Uint32 fmt = SDL_GetRendererInfo(r, &info) == 0 && info.num_texture_formats > 0 ? info.texture_formats[0] : SDL_PIXELFORMAT_RGBA8888;
	vramTex = SDL_CreateTexture(r, fmt, SDL_TEXTUREACCESS_TARGET, 1024 * SCALE, 512 * SCALE);
	frameTex2 = SDL_CreateTexture(r, fmt, SDL_TEXTUREACCESS_TARGET, 640 * SCALE, 512 * SCALE);
	copyTex = SDL_CreateTexture(r, fmt, SDL_TEXTUREACCESS_TARGET, 1024 * SCALE, 512 * SCALE);
	upTex = SDL_CreateTexture(r, TFMT, SDL_TEXTUREACCESS_STREAMING, UP_W, UP_H);
	shadow = malloc(1024 * 512 * 2);
	upBuf = malloc(UP_W * UP_H * 4);
	ents = calloc(NENT, sizeof(Ent));
	ready = 1;                                               /* so that release() frees what was made */
	if (!vramTex || !frameTex2 || !copyTex || !upTex || !shadow || !upBuf || !ents) {
		wlog("hires: no memory for the 2x picture (%s), 2x is off", SDL_GetError());
		release();
		failed = 1;
		wiiustation_gpu_cmd_hook = NULL;
		wiiustation_gpu_upload_hook = NULL;
		return 0;
	}
	SDL_Texture *all[4] = { vramTex, frameTex2, copyTex, upTex };
	for (int i = 0; i < 4; i++) {
		SDL_SetTextureBlendMode(all[i], SDL_BLENDMODE_NONE);
		SDL_SetTextureScaleMode(all[i], SDL_ScaleModeNearest);
	}
	for (unsigned v = 0; v < 32768; v++) {
		unsigned cr = (v & 31) << 3, cg = (v >> 5 & 31) << 3, cb = (v >> 10 & 31) << 3;
		cr |= cr >> 5; cg |= cg >> 5; cb |= cb >> 5;
		lut[v] = cr << 24 | cg << 16 | cb << 8 | 0xff;
	}
	tree_init();
	ents_reset();
	resync = 1;
	wlog("hires: 2x GPU picture on (%dx%d VRAM, format %s)", 1024 * SCALE, 512 * SCALE, SDL_GetPixelFormatName(fmt));
	return 1;
}

/* ---- drawing (second pass): consecutive draws with the same texture and blending go in one call ---- */
enum { B_NONE, B_BLEND, B_ADD, B_SUB };
static SDL_BlendMode subMode;
static SDL_Vertex bv[4096];
static int bi[6144];
static int bnv, bni;
static SDL_Texture *bTex;
static int bBlend = -1;

static SDL_BlendMode sdl_blend(int b)
{
	return b == B_BLEND ? SDL_BLENDMODE_BLEND : b == B_ADD ? SDL_BLENDMODE_ADD : b == B_SUB ? subMode : SDL_BLENDMODE_NONE;
}

static int texDirty;                   /* something was drawn into vramTex since the last wait for the GPU */
static void flush(void)
{
	if (!bni) return;
	texDirty = 1;
	if (bTex) SDL_SetTextureBlendMode(bTex, sdl_blend(bBlend));
	else SDL_SetRenderDrawBlendMode(R, sdl_blend(bBlend));
	SDL_RenderGeometry(R, bTex, bv, bnv, bi, bni);
	stCalls++;
	bnv = bni = 0;
}

static void add(SDL_Texture *t, int blend, const SDL_Vertex *v, int nv)
{
	if (t != bTex || blend != bBlend || bnv + 4 > (int)(sizeof(bv) / sizeof(bv[0]))) {
		flush();
		bTex = t;
		bBlend = blend;
	}
	static const int idx6[6] = { 0, 1, 2, 1, 2, 3 };
	for (int k = 0; k < (nv == 4 ? 6 : 3); k++) bi[bni++] = bnv + idx6[k];
	for (int k = 0; k < nv; k++) bv[bnv++] = v[k];
}

static int semi_blend(int semi)
{
	if (!semi) return B_NONE;
	int m = (ex[1] >> 5) & 3;
	return m == 0 ? B_BLEND : m == 2 ? B_SUB : B_ADD;
}
static Uint8 semi_alpha(int semi)
{
	if (!semi) return 255;
	int m = (ex[1] >> 5) & 3;
	return m == 0 ? 128 : m == 3 ? 64 : 255;
}

static void set_clip(void)
{
	if (pass == 0) return;
	flush();
	int x1 = ex[3] & 0x3ff, y1 = (ex[3] >> 10) & 0x1ff;
	int x2 = ex[4] & 0x3ff, y2 = (ex[4] >> 10) & 0x1ff;
	SDL_Rect c = { x1 * SCALE, y1 * SCALE, (x2 - x1 + 1) * SCALE, (y2 - y1 + 1) * SCALE };
	if (c.w <= 0 || c.h <= 0) c.w = c.h = 0;
	SDL_RenderSetClipRect(R, &c);
}

static int offx(void) { return ((int32_t)(ex[5] << 21)) >> 21; }
static int offy(void) { return ((int32_t)(ex[5] << 10)) >> 21; }
static float vx(uint32_t w) { return (float)(((int32_t)(w << 21) >> 21) + offx()) * SCALE; }
static float vy(uint32_t w) { return (float)(((int32_t)(w << 5) >> 21) + offy()) * SCALE; }
static SDL_Color col(uint32_t c, Uint8 a) { SDL_Color k = { (Uint8)c, (Uint8)(c >> 8), (Uint8)(c >> 16), a }; return k; }

static void poly(const uint32_t *w, int cmd)
{
	int quad = cmd & 8, gour = cmd & 0x10, semi = cmd & 2, nv = quad ? 4 : 3;
	int step = gour ? 2 : 1;
	Uint8 a = semi_alpha(semi);
	SDL_Vertex v[4];
	for (int i = 0; i < nv; i++) {
		uint32_t c = le32(w[gour ? i * 2 : 0]) & 0xffffff;
		uint32_t p = le32(w[1 + i * step]);
		v[i].position.x = vx(p);
		v[i].position.y = vy(p);
		v[i].color = col(c, a);
		v[i].tex_coord.x = v[i].tex_coord.y = 0;
	}
	if (pass == 0) { mark_verts(v, nv); return; }
	add(NULL, semi_blend(semi), v, nv);
}

static void line(uint32_t c0, uint32_t p0, uint32_t c1, uint32_t p1, int semi)
{
	float x0 = vx(p0), y0 = vy(p0), x1 = vx(p1), y1 = vy(p1);
	if (pass == 0) {
		int a0 = (int)(x0 / SCALE), b0 = (int)(y0 / SCALE), a1 = (int)(x1 / SCALE), b1 = (int)(y1 / SCALE);
		mark_box(a0 < a1 ? a0 : a1, b0 < b1 ? b0 : b1, a0 < a1 ? a1 : a0, b0 < b1 ? b1 : b0);
		return;
	}
	/* one PS1 pixel wide: a quad around the line, with the ends covered */
	float dx = x1 - x0, dy = y1 - y0;
	float len = SDL_sqrtf(dx * dx + dy * dy);
	float h = SCALE * 0.5f;
	float nx = len > 0 ? -dy / len * h : 0, ny = len > 0 ? dx / len * h : h;
	float ex_ = len > 0 ? dx / len * h : h, ey = len > 0 ? dy / len * h : 0;
	x0 += h; y0 += h; x1 += h; y1 += h;   /* pixel centres */
	Uint8 a = semi_alpha(semi);
	SDL_Vertex v[4] = {
		{ { x0 - ex_ + nx, y0 - ey + ny }, col(c0, a), { 0, 0 } },
		{ { x0 - ex_ - nx, y0 - ey - ny }, col(c0, a), { 0, 0 } },
		{ { x1 + ex_ + nx, y1 + ey + ny }, col(c1, a), { 0, 0 } },
		{ { x1 + ex_ - nx, y1 + ey - ny }, col(c1, a), { 0, 0 } },
	};
	add(NULL, semi_blend(semi), v, 4);
}

static void rect(int x, int y, int w, int h, uint32_t c, int semi)
{
	if (w <= 0 || h <= 0) return;
	if (pass == 0) { mark_box(x + offx(), y + offy(), x + offx() + w - 1, y + offy() + h - 1); return; }
	Uint8 a = semi_alpha(semi);
	SDL_Color k = col(c, a);
	float x0 = (float)(x + offx()) * SCALE, y0 = (float)(y + offy()) * SCALE;
	float x1 = x0 + w * SCALE, y1 = y0 + h * SCALE;
	SDL_Vertex v[4] = { { { x0, y0 }, k, { 0, 0 } }, { { x1, y0 }, k, { 0, 0 } }, { { x0, y1 }, k, { 0, 0 } }, { { x1, y1 }, k, { 0, 0 } } };
	add(NULL, semi_blend(semi), v, 4);
}

static SDL_Color over[4];
static int anyOver;

/* textured triangles/quads (nv 3 or 4) and rectangles, tex_coord in page texels: two draws when semi-transparent */
static void draw_textured(SDL_Vertex *v, int nv, int tp, int clut, int semi)
{
	if (pass == 0) {
		mark_verts(v, nv);
		float fu0 = 256, fv0 = 256, fu1 = 0, fv1 = 0;
		for (int i = 0; i < nv; i++) {
			if (v[i].tex_coord.x < fu0) fu0 = v[i].tex_coord.x;
			if (v[i].tex_coord.x > fu1) fu1 = v[i].tex_coord.x;
			if (v[i].tex_coord.y < fv0) fv0 = v[i].tex_coord.y;
			if (v[i].tex_coord.y > fv1) fv1 = v[i].tex_coord.y;
		}
		int u0 = (int)fu0, v0 = (int)fv0, u1 = (int)fu1, v1 = (int)fv1;
		if (u1 > 255) u1 = 255;
		if (v1 > 255) v1 = 255;
		/* for the log: a texture from VRAM the GPU drew into earlier this frame (a picture drawn, then used as a texture) */
		int depth = (tp >> 7) & 3, bx = (tp & 15) * 64, by = ((tp >> 4) & 1) * 256, hit = 0;
		int shift = depth == 0 ? 2 : depth == 1 ? 1 : 0;
		for (int y = (by + v0) >> 4; y <= (by + v1) >> 4 && !hit; y++)
			for (int x = (bx + (u0 >> shift)) >> 6; x <= (bx + (u1 >> shift)) >> 6 && !hit; x++)
				hit = drawn[(x & 15) | (y & 31) << 4];
		stDrawnRead += hit;
		if (!semi) tq_push(texture(tp, clut, V_ALL, u0, v0, u1, v1));
		else {
			tq_push(texture(tp, clut, V_OPQ, u0, v0, u1, v1));
			tq_push(texture(tp, clut, V_STP, u0, v0, u1, v1));
		}
		stDraws++;
		return;
	}
	SDL_Vertex w[4];
	TexRef t = tq_pop();
	for (int i = 0; i < nv; i++) {
		w[i] = v[i];
		w[i].tex_coord.x = (v[i].tex_coord.x + t.du) / (float)ATL;
		w[i].tex_coord.y = (v[i].tex_coord.y + t.dv) / (float)ATL;
	}
	SDL_Texture *tt = t.a >= 0 ? atlas[t.a] : NULL;
	if (tt) {
		add(tt, B_BLEND, w, nv);
		if (anyOver) {                                       /* brighter than the texture: the rest added */
			for (int i = 0; i < nv; i++) w[i].color = over[i];
			add(tt, B_ADD, w, nv);
		}
	}
	if (!semi) return;
	t = tq_pop();
	tt = t.a >= 0 ? atlas[t.a] : NULL;
	if (!tt) return;
	Uint8 a = semi_alpha(1);
	for (int i = 0; i < nv; i++) {
		w[i] = v[i];
		w[i].color.a = a;
		w[i].tex_coord.x = (v[i].tex_coord.x + t.du) / (float)ATL;
		w[i].tex_coord.y = (v[i].tex_coord.y + t.dv) / (float)ATL;
	}
	add(tt, semi_blend(1), w, nv);
}

/* the texture times the colour / 128: up to twice as bright.  The GPU's colour goes up to 1, the part above it
 * (over[]) is added by a second draw */

static SDL_Color tcol(uint32_t c, int raw, int i)
{
	SDL_Color o = { 0, 0, 0, 255 };
	if (raw) { SDL_Color k = { 255, 255, 255, 255 }; over[i] = o; return k; }
	/* 0x80 is the texture as it is: 255 here (x2 would make it 256, and a second draw for nothing) */
	unsigned r = (c & 0xff) * 255 / 128, g = (c >> 8 & 0xff) * 255 / 128, b = (c >> 16 & 0xff) * 255 / 128;
	SDL_Color k = { (Uint8)(r > 255 ? 255 : r), (Uint8)(g > 255 ? 255 : g), (Uint8)(b > 255 ? 255 : b), 255 };
	o.r = (Uint8)(r > 255 ? r - 255 : 0);
	o.g = (Uint8)(g > 255 ? g - 255 : 0);
	o.b = (Uint8)(b > 255 ? b - 255 : 0);
	if (o.r > 2 || o.g > 2 || o.b > 2) anyOver = 1;      /* a hardly visible difference is not worth a draw */
	over[i] = o;
	return k;
}

static void tpoly(const uint32_t *w, int cmd)
{
	int quad = cmd & 8, gour = cmd & 0x10, semi = cmd & 2, raw = cmd & 1, nv = quad ? 4 : 3;
	int stride = gour ? 3 : 2;
	uint32_t clut = le32(w[2]) >> 16, tp = (le32(w[2 + stride]) >> 16) & 0x1ff;
	ex[1] = (ex[1] & ~0x1ffu) | tp;
	SDL_Vertex v[4];
	anyOver = 0;
	for (int i = 0; i < nv; i++) {
		int at = 1 + i * stride;
		uint32_t c = le32(w[gour && i ? at - 1 : 0]) & 0xffffff;
		uint32_t p = le32(w[at]), t = le32(w[at + 1]);
		v[i].position.x = vx(p);
		v[i].position.y = vy(p);
		v[i].color = tcol(c, raw, i);
		v[i].tex_coord.x = (float)(t & 0xff);
		v[i].tex_coord.y = (float)((t >> 8) & 0xff);
	}
	draw_textured(v, nv, tp, clut, semi);
}

static void trect(int x, int y, int w, int h, uint32_t c, uint32_t uvclut, int cmd)
{
	if (w <= 0 || h <= 0) return;
	anyOver = 0;
	SDL_Color k = tcol(c, cmd & 1, 0);
	over[1] = over[2] = over[3] = over[0];
	float x0 = (float)(x + offx()) * SCALE, y0 = (float)(y + offy()) * SCALE;
	float x1 = x0 + w * SCALE, y1 = y0 + h * SCALE;
	float u0 = (float)(uvclut & 0xff), v0 = (float)((uvclut >> 8) & 0xff);
	float u1 = u0 + w, v1 = v0 + h;
	/* the texels used end one before u1 / v1 */
	SDL_Vertex v[4] = { { { x0, y0 }, k, { u0, v0 } }, { { x1, y0 }, k, { u1, v0 } },
	                    { { x0, y1 }, k, { u0, v1 } }, { { x1, y1 }, k, { u1, v1 } } };
	if (pass == 0) {
		v[1].tex_coord.x = v[3].tex_coord.x = u1 - 1;
		v[2].tex_coord.y = v[3].tex_coord.y = v1 - 1;
	}
	draw_textured(v, 4, ex[1] & 0x1ff, uvclut >> 16, cmd & 2);
}

/* an image from the upload texture to its place in VRAM (no clip, no blending) */
static void put_image(int x, int y, int w, int h)
{
	SDL_Rect src = uq_pop();
	if (!src.w) return;
	flush();
	SDL_Rect dst = { x * SCALE, y * SCALE, w * SCALE, h * SCALE };
	texDirty = 1;
	SDL_RenderSetClipRect(R, NULL);
	SDL_RenderCopy(R, upTex, &src, &dst);
	set_clip();
}

/* How a VRAM copy waits for the GPU before the next copy or draw reads what it wrote.  Without any wait the Vigilante 8
 * menu's moving icon left striped copies of itself (rows of older contents were read); waiting twice per copy fixed that
 * but cost frames.  What fixed it was invalidating the GPU's texture cache (waiting alone did not).
 * <app>/hires_sync.txt holds a digit to try the cheaper ones without a new build:
 *   0 nothing (the original, stripes)
 *   1 invalidate the texture cache and wait for the GPU after both steps (the build that fixed it, the default)
 *   2 invalidate, wait once after the second step      3 invalidate only, no wait
 *   4 wait after both steps without invalidating (did NOT fix it)
 *   5 invalidate, and wait for the GPU only when this copy reads what was drawn or copied since the last wait
 *   6 no wait: after each step the GPU's colour buffer cache is flushed as well as the texture cache (a render target's
 *     writes may still sit in that cache when it is sampled next)
 *   7 like 6, but only after the second step of the copy */
static int syncMode = -1;
static unsigned stCopies, stWaits;
static double stCopyMs;
static int cdX0, cdY0, cdX1, cdY1;     /* VRAM rectangle written by copies since the last wait (empty when x1 <= x0) */

static void sync_mode_load(void)
{
	syncMode = 1;
	FILE *f = fopen(WIIU_APP_DIR "/hires_sync.txt", "r");
	if (f) {
		int v = fgetc(f);
		fclose(f);
		if (v >= '0' && v <= '7') syncMode = v - '0';
	}
	wlog("hires: VRAM copy sync mode %d (hires_sync.txt: 0 none, 1 invalidate + wait twice, 2 invalidate + wait once, 3 invalidate only, 4 wait twice, 5 invalidate + wait only when needed, 6 colour buffer + texture flush, 7 the same after the second step only)", syncMode);
}

static void vram_copy(int sx, int sy, int dx, int dy, int w, int h)
{
	if (sx + w > 1024) w = 1024 - sx;
	if (dx + w > 1024) w = 1024 - dx;
	if (sy + h > 512) h = 512 - sy;
	if (dy + h > 512) h = 512 - dy;
	if (w <= 0 || h <= 0) return;
	if (syncMode < 0) sync_mode_load();
	flush();
	uint64_t c0 = SDL_GetPerformanceCounter();
	SDL_Rect a = { sx * SCALE, sy * SCALE, w * SCALE, h * SCALE }, t = { 0, 0, w * SCALE, h * SCALE };
	SDL_Rect b = { dx * SCALE, dy * SCALE, w * SCALE, h * SCALE };
	int inval = syncMode >= 1 && syncMode <= 3, wantWait = 0;
	GX2InvalidateMode im = GX2_INVALIDATE_MODE_TEXTURE;
	if (syncMode == 6 || syncMode == 7) im |= GX2_INVALIDATE_MODE_COLOR_BUFFER;
	if (syncMode == 5) {
		inval = 1;
		wantWait = texDirty || (cdX1 > cdX0 && sx < cdX1 && sx + w > cdX0 && sy < cdY1 && sy + h > cdY0);
	}
	SDL_RenderSetClipRect(R, NULL);
	if (syncMode == 6) { SDL_RenderFlush(R); GX2Invalidate(im, NULL, 0xFFFFFFFFu); }
	if (inval) {
		SDL_RenderFlush(R);
		if (wantWait) {
			GX2DrawDone();
			texDirty = 0;
			cdX0 = cdY0 = cdX1 = cdY1 = 0;
			stWaits++;
		}
		GX2Invalidate(im, NULL, 0xFFFFFFFFu);
	}
	SDL_SetRenderTarget(R, copyTex);
	SDL_RenderCopy(R, vramTex, &a, &t);
	if (syncMode != 0) SDL_RenderFlush(R);
	if (syncMode == 1 || syncMode == 4) GX2DrawDone();
	if (inval || syncMode == 6) GX2Invalidate(im, NULL, 0xFFFFFFFFu);
	SDL_SetRenderTarget(R, vramTex);
	SDL_RenderCopy(R, copyTex, &t, &b);
	if (syncMode != 0) SDL_RenderFlush(R);
	if (syncMode == 1 || syncMode == 2 || syncMode == 4) GX2DrawDone();
	if (inval || syncMode == 6 || syncMode == 7) GX2Invalidate(im, NULL, 0xFFFFFFFFu);
	set_clip();
	if (syncMode == 5) {
		if (cdX1 <= cdX0) { cdX0 = dx; cdY0 = dy; cdX1 = dx + w; cdY1 = dy + h; }
		else {
			if (dx < cdX0) cdX0 = dx;
			if (dy < cdY0) cdY0 = dy;
			if (dx + w > cdX1) cdX1 = dx + w;
			if (dy + h > cdY1) cdY1 = dy + h;
		}
	}
	stCopies++;
	stCopyMs += (double)(SDL_GetPerformanceCounter() - c0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

#ifdef WIIU_DEV
/* ---- Dev build: a trace of what the 2x texture holds, step by step.  hires_dump_request() arms it for the next two
 * frames drawn; at every VRAM copy the source rectangle (before) and the destination rectangle (after) are read back
 * from the 2x texture, and at the end of the frame the two rectangles of the Vigilante 8 menu's animated icon.
 * dump_write() puts them on one sheet (<n>-trace.bmp, 96x80 each, 8 a row) and lists them in <n>-trace.txt. */
#define TRACE_MAX 40
static int traceLeft, ntrace, traceFrame;
static struct { char label[64]; uint32_t px[96 * 80]; } trace[TRACE_MAX];

/* the 2x texture's rectangle (x, y, w, h in VRAM pixels, at most 48x40) as w*SCALE x h*SCALE ARGB pixels in out[row * 96 + col] */
static int region_read(int x, int y, int w, int h, uint32_t *out)
{
	if (w > 48) w = 48;
	if (h > 40) h = 40;
	if (x < 0 || y < 0 || x + w > 1024 || y + h > 512 || w <= 0 || h <= 0) return -1;
	flush();
	static SDL_Texture *tt;
	Uint32 fmt = 0;
	SDL_QueryTexture(vramTex, &fmt, NULL, NULL, NULL);
	if (!tt) tt = SDL_CreateTexture(R, fmt, SDL_TEXTUREACCESS_TARGET, 96, 320);
	uint32_t *tmp = (uint32_t *)malloc(96 * 320 * 4);
	if (!tt || !tmp) { free(tmp); return -1; }
	SDL_Texture *prev = SDL_GetRenderTarget(R);
	SDL_BlendMode ob;
	SDL_GetTextureBlendMode(vramTex, &ob);
	SDL_SetTextureBlendMode(vramTex, SDL_BLENDMODE_NONE);
	SDL_RenderSetClipRect(R, NULL);
	SDL_SetRenderTarget(R, tt);
	SDL_Rect src = { x * SCALE, y * SCALE, w * SCALE, h * SCALE }, dst = { 0, 0, w * SCALE, h * SCALE };
	SDL_RenderCopy(R, vramTex, &src, &dst);
	SDL_RenderFlush(R);
	GX2DrawDone();
	int rc = SDL_RenderReadPixels(R, NULL, SDL_PIXELFORMAT_ARGB8888, tmp, 96 * 4);
	memset(out, 0, 96 * 80 * 4);
	if (rc == 0)
		for (int k = 0; k < h * SCALE; k++)
			memcpy(out + k * 96, tmp + (size_t)(4 * k) * 96, (size_t)w * SCALE * 4);
	SDL_SetRenderTarget(R, prev);
	SDL_SetTextureBlendMode(vramTex, ob);
	set_clip();
	free(tmp);
	return rc;
}

static void trace_snap(const char *label, int x, int y, int w, int h)
{
	if (ntrace >= TRACE_MAX) return;
	if (w > 48) w = 48;
	if (h > 40) h = 40;
	int rc = region_read(x, y, w, h, trace[ntrace].px);
	if (rc == -1 && (x < 0 || y < 0 || x + w > 1024 || y + h > 512 || w <= 0 || h <= 0)) return;
	snprintf(trace[ntrace].label, sizeof(trace[ntrace].label), "frame %d: %s (%d,%d %dx%d)%s", traceFrame, label, x, y, w, h, rc ? " READ FAILED" : "");
	ntrace++;
}
#endif

/* one pass over the frame's commands */
static void replay(void)
{
	int i = 0;
	while (i < rn) {
		uint32_t w0 = le32(rc[i]);
		int cmd = w0 >> 24;
		int n = 1;
		if (cmd == 0x02) {                                   /* fill: no clip, no offset, no blending */
			n = 3;
			if (i + n > rn) break;
			uint32_t p = le32(rc[i + 1]), s = le32(rc[i + 2]);
			int x = p & 0x3f0, y = (p >> 16) & 0x1ff;
			int w = ((s & 0x3ff) + 15) & ~15, h = (s >> 16) & 0x1ff;
			if (pass == 0) shadow_fill(x, y, w, h, w0);
			else {
				flush();
				SDL_RenderSetClipRect(R, NULL);
				SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
				SDL_SetRenderDrawColor(R, w0 & 0xff, (w0 >> 8) & 0xff, (w0 >> 16) & 0xff, 255);
				SDL_Rect rr = { x * SCALE, y * SCALE, w * SCALE, h * SCALE };
				texDirty = 1;
				SDL_RenderFillRect(R, &rr);
				set_clip();
			}
		} else if (cmd >= 0x20 && cmd <= 0x3f) {
			int quad = cmd & 8, gour = cmd & 0x10, tex = cmd & 4;
			int nv = quad ? 4 : 3;
			n = 1 + nv * (1 + (tex ? 1 : 0) + (gour ? 1 : 0)) - (gour ? 1 : 0);
			if (i + n > rn) break;
			if (tex) tpoly(rc + i, cmd);
			else poly(rc + i, cmd);
		} else if (cmd >= 0x40 && cmd <= 0x5f) {
			int gour = cmd & 0x10, poly_ = cmd & 8, semi = cmd & 2;
			uint32_t c0 = w0 & 0xffffff, p0 = i + 1 < rn ? le32(rc[i + 1]) : 0;
			int j = i + 2;
			for (;;) {
				uint32_t c1 = c0, p1;
				if (gour) { if (j >= rn) break; c1 = le32(rc[j++]) & 0xffffff; }
				if (j >= rn) break;
				p1 = le32(rc[j++]);
				line(c0, p0, c1, p1, semi);
				c0 = c1; p0 = p1;
				if (!poly_) break;
				if (j >= rn || (le32(rc[j]) & 0xf000f000) == 0x50005000) { j++; break; }
			}
			n = j - i;
		} else if (cmd >= 0x60 && cmd <= 0x7f) {
			int tex = cmd & 4, size = (cmd >> 3) & 3, semi = cmd & 2;
			n = 2 + (tex ? 1 : 0) + (size == 0 ? 1 : 0);
			if (i + n > rn) break;
			uint32_t p = le32(rc[i + 1]);
			int x = ((int32_t)(p << 21)) >> 21, y = ((int32_t)(p << 5)) >> 21;
			int w = size == 1 ? 1 : size == 2 ? 8 : 16, h = w;
			if (size == 0) {
				uint32_t s = le32(rc[i + n - 1]);
				w = s & 0x3ff; h = (s >> 16) & 0x1ff;
			}
			if (tex) trect(x, y, w, h, w0 & 0xffffff, le32(rc[i + 2]), cmd);
			else rect(x, y, w, h, w0 & 0xffffff, semi);
		} else if (cmd >= 0x80 && cmd <= 0x9f) {
			n = 4;
			if (i + n > rn) break;
			uint32_t s0 = le32(rc[i + 1]), d0 = le32(rc[i + 2]), sz = le32(rc[i + 3]);
			int cw = (int)(((sz & 0xffff) - 1) & 0x3ff) + 1, ch = (int)(((sz >> 16) - 1) & 0x1ff) + 1;
			int sx = s0 & 0x3ff, sy = (s0 >> 16) & 0x1ff, dx = d0 & 0x3ff, dy = (d0 >> 16) & 0x1ff;
			if (pass == 0) shadow_copy(sx, sy, dx, dy, cw, ch);
			else {
#ifdef WIIU_DEV
				int tr = traceLeft > 0 && cw * ch >= 64;
				if (tr) trace_snap("before copy, source", sx, sy, cw, ch);
#endif
				vram_copy(sx, sy, dx, dy, cw, ch);
#ifdef WIIU_DEV
				if (tr) {
					char l[48];
					snprintf(l, sizeof(l), "after copy %d,%d->%d,%d %dx%d, destination", sx, sy, dx, dy, cw, ch);
					trace_snap(l, dx, dy, cw, ch);
				}
#endif
			}
		} else if (cmd == 0xa0) {
			if (i + 3 > rn) break;
			uint32_t p = le32(rc[i + 1]), sz = le32(rc[i + 2]);
			int x = p & 0xffff, y = p >> 16, w = sz & 0xffff, h = sz >> 16;
			n = 3 + (w * h + 1) / 2;
			if (i + n > rn) break;
			if (pass == 0) {
				shadow_upload(x, y, w, h, (const uint8_t *)(rc + i + 3));
				up_add(w, h, (const uint8_t *)(rc + i + 3));
			} else {
				put_image(x, y, w, h);
			}
		} else if (cmd >= 0xe1 && cmd <= 0xe6) {
			ex[cmd & 7] = w0;
			if (cmd == 0xe3 || cmd == 0xe4) set_clip();
		}
		i += n;
	}
	if (pass == 1) flush();
#ifdef WIIU_DEV
	if (pass == 1 && traceLeft > 0) {
		trace_snap("end of frame, icon work area", 640, 446, 48, 40);
		trace_snap("end of frame, clean background", 696, 141, 48, 40);
		trace_snap("end of frame, first menu item", 42, 280, 48, 40);
		traceLeft--;
		traceFrame++;
	}
#endif
}

/* ---- the first pass on its own thread (CPU core 0) ---- */
typedef struct {
	int n, dropped, full;
	uint32_t ex0[8], real[8];          /* the core's state where the frame starts and where it ends */
	int sx, sy, hres, vres, px, py, pw, ph, rgb24;
	unsigned w, h;
	double prepMs;
} Job;
static Job job;
static SDL_Thread *wThread;
static SDL_sem *goSem, *doneSem;
static int threaded = 1, inflight;
static double snapMs;            /* copying VRAM for the frame before */

static void prepare(void)
{
	Uint64 t0 = SDL_GetPerformanceCounter();
	frameNo++;
	tqn = tqpos = uqn = uqpos = 0;
	ux = uy = ushelf = 0;
	for (int k = 0; k < nlater; k++) piece_free(later[k].a, later[k].x, later[k].y, later[k].s);
	nlater = 0;
	if (job.full) {
		ents_reset();
		memset(watched, 0, sizeof(watched));
		const uint16_t *v = wiiustation_gpu_vram();
		if (v) memcpy(shadow, v, 1024 * 512 * 2);
		bump(0, 0, 1024, 512);
		up_add_vram();
	}
	memset(drawn, 0, sizeof(drawn));
	memcpy(ex, job.ex0, sizeof(ex));
	rc = wcmds;
	rn = job.n;
	pass = 0;
	replay();
	shadow_sync();
	job.prepMs = (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

static int worker(void *ud)
{
	(void)ud;
	OSSetThreadAffinity(OSGetCurrentThread(), OS_THREAD_ATTRIB_AFFINITY_CPU0);
	OSSetThreadPriority(OSGetCurrentThread(), 17);
	for (;;) {
		SDL_SemWait(goSem);
		prepare();
		SDL_SemPost(doneSem);
	}
	return 0;
}

static void wait_worker(void)
{
	if (inflight) { SDL_SemWait(doneSem); inflight = 0; prepared = 1; }
}

static void start_worker(void)
{
	if (wThread || !threaded) return;
	goSem = SDL_CreateSemaphore(0);
	doneSem = SDL_CreateSemaphore(0);
	if (goSem && doneSem) wThread = SDL_CreateThreadWithStackSize(worker, "hires", 64 * 1024, NULL);
	if (!wThread) {
		threaded = 0;
		wlog("hires: no thread for the first pass (%s), done on the main thread", SDL_GetError());
	}
}

/* second pass of the prepared frame: the picture goes to frameTex2.  1: it is shown */
static int draw_prepared(double waitMs)
{
	prepared = 0;
	Uint64 t1 = SDL_GetPerformanceCounter();
	send_textures();
	Uint64 t2 = SDL_GetPerformanceCounter();
	SDL_Texture *prev = SDL_GetRenderTarget(R);
	SDL_BlendMode prevBlend;
	SDL_GetRenderDrawBlendMode(R, &prevBlend);
	Uint8 pr, pg, pb, pa;
	SDL_GetRenderDrawColor(R, &pr, &pg, &pb, &pa);
	if (!subMode)
		subMode = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_REV_SUBTRACT,
		                                     SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
	memcpy(ex, job.ex0, sizeof(ex));
	rc = wcmds;
	rn = job.n;
	pass = 1;
	bnv = bni = 0;
	bTex = NULL;
	bBlend = -1;
	SDL_SetRenderTarget(R, vramTex);
	if (job.full) {                                          /* the core's whole VRAM, at 2x */
		SDL_Rect src = uq_pop(), dst = { 0, 0, 1024 * SCALE, 512 * SCALE };
		SDL_RenderSetClipRect(R, NULL);
		if (src.w) SDL_RenderCopy(R, upTex, &src, &dst);
	}
	set_clip();
	replay();
	SDL_RenderSetClipRect(R, NULL);
	Uint64 t3 = SDL_GetPerformanceCounter();
	memcpy(ex, job.real, sizeof(ex));

	/* as the core's own picture (vout_update): the shown part of VRAM at its place in a hres x vres frame, black around */
	unsigned w = job.w, h = job.h;
	int sx = job.sx, sy = job.sy, hres = job.hres, vres = job.vres;
	int shown = !job.rgb24;                                  /* a 24-bit picture (videos): the normal frame */
	if (hres > 0 && vres > 0 && hres <= 640 && vres <= 512) { w = (unsigned)hres; h = (unsigned)vres; }
	int px = job.px, py = job.py, pw = job.pw, ph = job.ph;
	if (px < 0) { pw += px; sx -= px; px = 0; }
	if (py < 0) { ph += py; sy -= py; py = 0; }
	if (pw > (int)w - px) pw = (int)w - px;
	if (ph > (int)h - py) ph = (int)h - py;
	if (shown) {
		SDL_SetRenderTarget(R, frameTex2);
		SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
		if (px > 0 || py > 0 || pw < (int)w || ph < (int)h) {
			SDL_SetRenderDrawColor(R, 0, 0, 0, 255);
			SDL_RenderClear(R);
		}
		if (pw > 0 && ph > 0) {
			SDL_Rect src = { (sx & 1023) * SCALE, (sy & 511) * SCALE, pw * SCALE, ph * SCALE };
			SDL_Rect dst = { px * SCALE, py * SCALE, pw * SCALE, ph * SCALE };
			SDL_RenderCopy(R, vramTex, &src, &dst);
		}
	}
	SDL_SetRenderTarget(R, prev);
	SDL_SetRenderDrawBlendMode(R, prevBlend);
	SDL_SetRenderDrawColor(R, pr, pg, pb, pa);
	shownW = w;
	shownH = h;

	static unsigned frames, sDraws, sTexels, sPieces, sMisses, sCalls, sEvicted, sSweeps, sMoves, sDrawnRead;
	static double sPrep, sWait, sSend, sDraw, sMain, sMax, sSnap, sCopyMs;
	static unsigned stCopiesSum, stWaitsSum;
	double f = 1000.0 / (double)SDL_GetPerformanceFrequency();
	double ms = waitMs + (double)(SDL_GetPerformanceCounter() - t1) * f;   /* what the main thread spent */
	sPrep += job.prepMs;
	sSnap += snapMs;
	ms += snapMs;
	sWait += waitMs;
	sSend += (double)(t2 - t1) * f;
	sDraw += (double)(t3 - t2) * f;
	sMain += ms;
	if (ms > sMax) sMax = ms;
	stCopiesSum += stCopies; stWaitsSum += stWaits; sCopyMs += stCopyMs; stCopies = stWaits = 0; stCopyMs = 0;
	sDraws += stDraws; sTexels += stTexels; sPieces += stPieces; sMisses += stMisses; sCalls += stCalls; sEvicted += stEvicted; sSweeps += stSweeps; sMoves += stMoves; sDrawnRead += stDrawnRead;
	if (++frames % 600 == 1) {
		int nf = frames > 600 ? 600 : (int)frames;
		int nw = 0, live = 0, na = 0;
		for (int t = 0; t < TILES; t++) nw += watched[t];
		for (int k = 0; k < NENT; k++) live += ents[k].live;
		for (int a = 0; a < NATLAS; a++) na += atlas[a] != NULL;
		wlog("hires: frame %u, per frame: main thread %.2f ms (waiting %.2f, copying VRAM %.2f, sending %.2f, drawing %.2f; max %.2f), "
		     "first pass %.2f ms on %s, %u textured, %u GPU calls, "
		     "%u texels decoded in %.1f pieces; %d textures in %d atlases, %u put out and %u draws without one, %u times full, "
		     "%u changed while in use, %u read from VRAM drawn that frame (in 600 frames); "
		     "%.1f VRAM copies (%.1f waited for the GPU) taking %.2f ms per frame (sync mode %d); "
		     "%d words%s; %d of 512 VRAM pieces followed; shown %d,%d %dx%d at %d,%d in %ux%u",
		     frames, sMain / nf, sWait / nf, sSnap / nf, sSend / nf, sDraw / nf, sMax, sPrep / nf, threaded ? "core 0" : "the main thread",
		     sDraws / nf, sCalls / nf, sTexels / nf,
		     (double)sPieces / nf, live, na, sEvicted, sMisses, sSweeps, sMoves, sDrawnRead,
		     (double)stCopiesSum / nf, (double)stWaitsSum / nf, sCopyMs / nf, syncMode,
		     job.n, job.dropped ? " (dropped some)" : "", nw, sx, sy, pw, ph, px, py, w, h);
		sPrep = sWait = sSend = sDraw = sMain = sMax = sSnap = sCopyMs = 0;
		stCopiesSum = stWaitsSum = 0;
		sDraws = sTexels = sPieces = sMisses = sCalls = sEvicted = sSweeps = sMoves = sDrawnRead = 0;
	}
	stDraws = stTexels = stPieces = stMisses = stCalls = stEvicted = stSweeps = stMoves = stDrawnRead = 0;
	return shown;
}

#ifdef WIIU_DEV
/* ---- Dev build: a VRAM comparison.  hires_dump_request() (the screenshot hotkey) asks for it; two frames later
 * the core's VRAM (how the game really drew) and the 2x VRAM texture (how we drew it) of the SAME frame are
 * written to the card, to be compared on a computer.
 *   <app>/dumps/<n>-ps1.bmp       the core's VRAM, 1024x512 (mask bit shown as a lighter red channel LSB: see .vram)
 *   <app>/dumps/<n>-ps1.vram      the core's VRAM as the core keeps it: 1024x512 little-endian 16-bit words
 *   <app>/dumps/<n>-2x.bmp        the 2x VRAM texture, 2048x1024, colour
 *   <app>/dumps/<n>-2x-alpha.bmp  the same texture's alpha channel (grey)
 *   <app>/dumps/<n>-shadow.vram   the first pass's 1x copy of VRAM; <n>-diff.bmp marks (red) where it differs from the core's
 *   <app>/dumps/<n>-info.txt      drawing state, display area, size of the frame, this frame's commands */
static int dumpStage;                  /* 0 none, 1: the core's VRAM is copied, the 2x one is read at the next frame */
static int dumpNo;
static uint16_t *dumpVram;             /* the core's VRAM at the end of the frame the dump asks for */
static uint32_t dumpEx[8];
static int dumpSx, dumpSy, dumpHres, dumpVres, dumpPx, dumpPy, dumpPw, dumpPh, dumpRgb24;
static int dumpWords;
/* file: "HCMD", count, then per frame: call number, word count, dropped flag, the 8 drawing-state words at its start, the words.
 * the command lists of the last frames (the 2x picture is built from them), saved with the dump so the
 * commands that drew or erased something can be found offline */
#define DUMP_RING 180                   /* about 3 seconds: move the selection, then press the dump hotkey */
#define DUMP_FRAME_MAX 32768            /* words kept of one frame (a big image or video frame is cut: dropped = 2) */
static struct { uint32_t *w; int n, cap, dropped; unsigned call; uint32_t ex0[8]; } cring[DUMP_RING];
static int cringPos;
static unsigned hiresCalls;
static uint8_t *dumpBlob;               /* what goes to <n>-cmds.bin: "HCMD", count, then per frame: call, words, dropped, words... */
static size_t dumpBlobLen;

static void ring_push(const uint32_t *w, int n, int dropped_)
{
	int i = cringPos++ % DUMP_RING;
	if (n > DUMP_FRAME_MAX) { n = DUMP_FRAME_MAX; dropped_ = 2; }
	if (n > cring[i].cap) {
		uint32_t *nw = (uint32_t *)realloc(cring[i].w, (size_t)n * 4);
		if (!nw) { cring[i].n = 0; return; }
		cring[i].w = nw;
		cring[i].cap = n;
	}
	memcpy(cring[i].w, w, (size_t)n * 4);
	cring[i].n = n;
	cring[i].dropped = dropped_;
	cring[i].call = hiresCalls;
	memcpy(cring[i].ex0, exNext, sizeof(exNext));      /* the drawing state where this frame starts */
}

static void ring_snapshot(void)         /* oldest first */
{
	free(dumpBlob);
	dumpBlob = NULL;
	dumpBlobLen = 0;
	int cnt = cringPos < DUMP_RING ? cringPos : DUMP_RING;
	size_t total = 8;
	for (int k = 0; k < cnt; k++) total += 12 + 32 + (size_t)cring[(cringPos - cnt + k) % DUMP_RING].n * 4;
	uint8_t *b = (uint8_t *)malloc(total);
	if (!b) return;
	uint32_t *o = (uint32_t *)b;
	*o++ = 0x444d4348;                  /* "HCMD" (little-endian file: 48 43 4d 44) */
	*o++ = (uint32_t)cnt;
	for (int k = 0; k < cnt; k++) {
		int i = (cringPos - cnt + k) % DUMP_RING;
		*o++ = cring[i].call;
		*o++ = (uint32_t)cring[i].n;
		*o++ = (uint32_t)cring[i].dropped;
		memcpy(o, cring[i].ex0, 32);
		o += 8;
		memcpy(o, cring[i].w, (size_t)cring[i].n * 4);
		o += cring[i].n;
	}
	dumpBlob = b;
	dumpBlobLen = total;
}

/* The watcher: the first press of the hotkey arms it, and it compares, after every frame drawn, the 48x40 rectangle at
 * (696,141) of the 2x texture (the Vigilante 8 menu's saved "clean background" of the animated icon) with the core's VRAM.
 * When more than WATCH_BAD pixels differ for WATCH_FRAMES frames in a row it asks for the dump by itself, so the
 * commands that dirtied the rectangle are still in the ring.  A second press while it is armed asks for the dump now. */
#define WATCH_X 696
#define WATCH_Y 141
#define WATCH_BAD 150
#define WATCH_FRAMES 3
static int watchOn, watchRun;
/* the rectangles that are compared (the Vigilante 8 menu: the saved background, the icon's work area, the three items) */
static const struct { const char *name; int x, y; } watchReg[] = {
	{ "bg", WATCH_X, WATCH_Y }, { "work", 640, 446 }, { "item1", 42, 280 }, { "item2", 42, 320 }, { "item3", 42, 360 } };
#define NWATCH 5
static unsigned watchFlags = ~0u;

static void dump_ask(void)
{
	if (!dumpStage) { dumpStage = 1; traceLeft = 3; ntrace = 0; traceFrame = 0; }
}

/* pixels of the rectangle where the 2x texture and the core's VRAM differ (of 1920) */
static int watch_bad(const uint16_t *v, int rx, int ry)
{
	static uint32_t px[96 * 80];
	if (region_read(rx, ry, 48, 40, px) != 0) return -1;
	int bad = 0;
	for (int y = 0; y < 40; y++)
		for (int x = 0; x < 48; x++) {
			uint32_t p = px[(y * SCALE) * 96 + x * SCALE];
			uint16_t c = le16(v[(ry + y) * 1024 + rx + x]);
			int r = (c & 31) << 3 | (c & 31) >> 2, g = (c >> 5 & 31) << 3 | (c >> 5 & 31) >> 2, b = (c >> 10 & 31) << 3 | (c >> 10 & 31) >> 2;
			int dr = (int)(p >> 16 & 255) - r, dg = (int)(p >> 8 & 255) - g, db = (int)(p & 255) - b;
			if (dr < 0) dr = -dr;
			if (dg < 0) dg = -dg;
			if (db < 0) db = -db;
			if (dr > 24 || dg > 24 || db > 24) bad++;
		}
	return bad;
}

static void watch_check(void)
{
	const uint16_t *v = wiiustation_gpu_vram();
	if (!watchOn || dumpStage || !v) return;
	int bad[NWATCH];
	unsigned flags = 0;
	for (int i = 0; i < NWATCH; i++) {
		bad[i] = watch_bad(v, watchReg[i].x, watchReg[i].y);
		if (bad[i] > 40) flags |= 1u << i;
	}
	if (flags != watchFlags) {       /* only when the set of differing rectangles changes: which one went first, and at which call */
		char l[160];
		int n = 0;
		for (int i = 0; i < NWATCH; i++) n += snprintf(l + n, sizeof(l) - n, " %s=%d", watchReg[i].name, bad[i]);
		wlog("hires watch: call %u, differing pixels of 1920:%s", hiresCalls, l);
		watchFlags = flags;
	}
	/* The icon is drawn a little darker in 2x (the brightness above 0x80 is not done), so the selected item always differs.
	 * A ghost is a second item that differs: only the selected one holds the icon in the core. */
	int items = 0;
	for (int i = 2; i < NWATCH; i++) if (bad[i] > 40) items++;
	watchRun = items >= 2 ? watchRun + 1 : 0;
	if (watchRun >= WATCH_FRAMES) {
		wlog("hires watch: %d menu items differ from the core for %d frames (call %u): dumping", items, watchRun, hiresCalls);
		watchOn = 0; watchRun = 0; watchFlags = ~0u;
		dump_ask();
	}
}

void hires_dump_request(void)
{
	wlog("hires dump: asked (2x %s, stage %d, watcher %s)", hires_active() ? "on" : "off", dumpStage, watchOn ? "armed" : "off");
	if (!hires_active()) return;
	if (!watchOn && !dumpStage) {
		watchOn = 1; watchRun = 0; watchFlags = ~0u;
		wlog("hires watch: armed (press again for a dump now)");
		return;
	}
	watchOn = 0; watchRun = 0;
	dump_ask();
}

static void dump_save(SDL_Surface *s, const char *name)
{
	char path[160];
	snprintf(path, sizeof(path), WIIU_APP_DIR "/dumps/%03d-%s", dumpNo, name);
	if (SDL_SaveBMP(s, path) != 0) wlog("hires dump: %s: %s", path, SDL_GetError());
}

/* Reads the 2x VRAM texture back to the CPU.
 * SDL's Wii U SDL_RenderReadPixels cannot be used as it is: it gives the surface's pitch, which GX2 counts
 * in pixels, to SDL_ConvertPixels as a pitch in bytes, and starts at "y * pitch" bytes. So a read of a W x H
 * rectangle returns, in its row r, the bytes that start at r * W of the real picture: every 4th returned row
 * (r = 4 * k) is the real row k, complete. Only the real rows 0 .. H/4 - 1 can be reached that way.
 * The 4 bands of H/4 rows are copied one by one to the top of a second texture and read from there. */
/* The whole 2x texture, read in small tiles through region_read() (the path the watcher takes every frame without any
 * trouble) instead of one big render target: with the big one the screen stayed black after the dump. */
static int read_vram_texture(uint32_t *out, int W, int H)
{
	static uint32_t tile[96 * 80];
	if (W != 1024 * SCALE || H != 512 * SCALE) return -1;
	for (int y = 0; y < 512; y += 40)
		for (int x = 0; x < 1024; x += 48) {
			int w = 1024 - x < 48 ? 1024 - x : 48, h = 512 - y < 40 ? 512 - y : 40;
			int rc = region_read(x, y, w, h, tile);
			if (rc != 0) return rc;
			for (int k = 0; k < h * SCALE; k++)
				memcpy(out + (size_t)(y * SCALE + k) * W + x * SCALE, tile + k * 96, (size_t)w * SCALE * 4);
		}
	return 0;
}

static void dump_write(void)
{
	wlog("hires dump %03d: writing starts", dumpNo);
	wiiu_mkdirs(WIIU_APP_DIR "/dumps");
	wlog("hires dump %03d: folder ready", dumpNo);
	char path[160];
	/* the core's VRAM */
	snprintf(path, sizeof(path), WIIU_APP_DIR "/dumps/%03d-ps1.vram", dumpNo);
	FILE *f = fopen(path, "wb");
	if (f) { fwrite(dumpVram, 1, 1024 * 512 * 2, f); fclose(f); }
	wlog("hires dump %03d: ps1.vram %s", dumpNo, f ? "written" : "NOT written");
	/* the first pass's 1x copy of VRAM (the commands replayed on the CPU) against the core's VRAM: where they differ,
	 * a command did not reach us (or was replayed wrong), so the 2x picture cannot be right there either */
	int shDiff = 0, shX0 = 1024, shY0 = 512, shX1 = -1, shY1 = -1;
	if (shadow) {
		snprintf(path, sizeof(path), WIIU_APP_DIR "/dumps/%03d-shadow.vram", dumpNo);
		f = fopen(path, "wb");
		if (f) { fwrite(shadow, 1, 1024 * 512 * 2, f); fclose(f); }
		uint32_t *dp = malloc(1024 * 512 * 4);
		for (int y = 0; y < 512; y++)
			for (int x = 0; x < 1024; x++) {
				unsigned a = le16(shadow[y * 1024 + x]) & 0x7fff, b = le16(dumpVram[y * 1024 + x]) & 0x7fff;
				int d = a != b;
				if (d) {
					shDiff++;
					if (x < shX0) shX0 = x;
					if (x > shX1) shX1 = x;
					if (y < shY0) shY0 = y;
					if (y > shY1) shY1 = y;
				}
				if (dp) {
					unsigned g = ((b & 31) + ((b >> 5) & 31) + ((b >> 10) & 31)) * 8 / 3 / 3;   /* the core's picture, dark */
					dp[y * 1024 + x] = d ? 0xFFFF0000u : (0xFF000000u | g << 16 | g << 8 | g);
				}
			}
		if (dp) {
			SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(dp, 1024, 512, 32, 1024 * 4, SDL_PIXELFORMAT_ARGB8888);
			if (s) { dump_save(s, "diff.bmp"); SDL_FreeSurface(s); }
			free(dp);
		}
		wlog("hires dump %03d: the 1x copy differs from the core's VRAM in %d pixels, box %d,%d - %d,%d", dumpNo, shDiff, shX0, shY0, shX1, shY1);
	}
	if (dumpBlob) {
		snprintf(path, sizeof(path), WIIU_APP_DIR "/dumps/%03d-cmds.bin", dumpNo);
		f = fopen(path, "wb");
		if (f) { fwrite(dumpBlob, 1, dumpBlobLen, f); fclose(f); }
		wlog("hires dump %03d: cmds.bin %s (%u bytes)", dumpNo, f ? "written" : "NOT written", (unsigned)dumpBlobLen);
	}
	uint32_t *px = malloc(1024 * 512 * 4);
	if (px) {
		for (int i = 0; i < 1024 * 512; i++) {
			unsigned v = le16(dumpVram[i]);
			unsigned r = (v & 31) << 3, g = ((v >> 5) & 31) << 3, b = ((v >> 10) & 31) << 3;
			r |= r >> 5; g |= g >> 5; b |= b >> 5;
			px[i] = 0xFF000000u | r << 16 | g << 8 | b;
		}
		SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(px, 1024, 512, 32, 1024 * 4, SDL_PIXELFORMAT_ARGB8888);
		if (s) { dump_save(s, "ps1.bmp"); SDL_FreeSurface(s); }
		free(px);
	}
	wlog("hires dump %03d: ps1.bmp done", dumpNo);
	/* the 2x texture */
	int W = 1024 * SCALE, H = 512 * SCALE;
	uint32_t *t = malloc((size_t)W * H * 4);
	uint8_t *a = malloc((size_t)W * H * 3);
	if (t && a) {
		wlog("hires dump %03d: reading the 2x texture", dumpNo);
		int rc2 = read_vram_texture(t, W, H);
		wlog("hires dump %03d: 2x texture read (result %d)", dumpNo, rc2);
		if (rc2 == 0) {
			SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(t, W, H, 32, W * 4, SDL_PIXELFORMAT_ARGB8888);
			if (s) { dump_save(s, "2x.bmp"); SDL_FreeSurface(s); }
			for (int i = 0; i < W * H; i++) a[i * 3] = a[i * 3 + 1] = a[i * 3 + 2] = (uint8_t)(t[i] >> 24);
			s = SDL_CreateRGBSurfaceWithFormatFrom(a, W, H, 24, W * 3, SDL_PIXELFORMAT_BGR24);
			if (s) { dump_save(s, "2x-alpha.bmp"); SDL_FreeSurface(s); }
		} else wlog("hires dump: reading the 2x texture: %s", SDL_GetError());
	}
	free(t);
	free(a);
	wlog("hires dump %03d: 2x files done", dumpNo);
	/* the state */
	snprintf(path, sizeof(path), WIIU_APP_DIR "/dumps/%03d-info.txt", dumpNo);
	f = fopen(path, "w");
	if (f) {
		fprintf(f, "ex_regs:");
		for (int i = 0; i < 8; i++) fprintf(f, " %08x", (unsigned)dumpEx[i]);
		fprintf(f, "\nsource (display start in VRAM): %d,%d\nhres x vres: %d x %d\n"
		           "shown area in the frame: %d,%d %dx%d\n24-bit picture: %d\ncommand words in the frame: %d\n"
		           "scale: %d\nshown frame (hires_frame w x h): %u x %u\nframe number: %u\n",
		        dumpSx, dumpSy, dumpHres, dumpVres, dumpPx, dumpPy, dumpPw, dumpPh, dumpRgb24, dumpWords, SCALE,
		        shownW, shownH, frameNo);
		fprintf(f, "1x copy vs core VRAM: %d pixels differ, box %d,%d - %d,%d (diff.bmp: red = differs; shadow.vram is the copy)\n",
		        shDiff, shX0, shY0, shX1, shY1);
		fprintf(f, "settings: hires_fast=%d frameskip=%d dithering=%d gpu_thread=%d\n", cfg.hires_fast, cfg.frameskip, cfg.dithering, cfg.gpu_thread);
		fclose(f);
	}
	if (ntrace) {
		const int cols = 8, rows = (ntrace + cols - 1) / cols;
		uint32_t *sh = (uint32_t *)calloc((size_t)cols * 96 * rows * 80, 4);
		snprintf(path, sizeof(path), WIIU_APP_DIR "/dumps/%03d-trace.txt", dumpNo);
		FILE *tf = fopen(path, "w");
		if (sh) {
			for (int n = 0; n < ntrace; n++) {
				int cx = (n % cols) * 96, cy = (n / cols) * 80;
				for (int y = 0; y < 80; y++)
					memcpy(sh + (size_t)(cy + y) * cols * 96 + cx, trace[n].px + y * 96, 96 * 4);
				if (tf) fprintf(tf, "%d (column %d, row %d): %s\n", n, n % cols, n / cols, trace[n].label);
			}
			for (size_t i = 0; i < (size_t)cols * 96 * rows * 80; i++) sh[i] |= 0xFF000000u;
			SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(sh, cols * 96, rows * 80, 32, cols * 96 * 4, SDL_PIXELFORMAT_ARGB8888);
			if (s) { dump_save(s, "trace.bmp"); SDL_FreeSurface(s); }
			free(sh);
		}
		if (tf) fclose(tf);
		wlog("hires dump %03d: trace of %d steps written", dumpNo, ntrace);
		ntrace = 0;
	}
	traceLeft = 0;
	wlog("hires dump %03d written to " WIIU_APP_DIR "/dumps", dumpNo);
	dumpNo++;
}
#endif

/* Called at the end of each frame of the emulation.  The frame before this one is drawn (its first pass was done
 * meanwhile on core 0), and this one is handed to core 0.  Gives the picture (the display area at 2x); 0: use the
 * normal frame. */
int hires_frame(void *renderer, unsigned w, unsigned h, void **tex, int *tw, int *th)
{
	R = (SDL_Renderer *)renderer;
	if (!hires_active() || !setup(R)) { ncmds = 0; return 0; }
	start_worker();
#ifdef WIIU_DEV
	if (dumpStage) wlog("hires dump: frame with stage %d, waiting for the first pass", dumpStage);
#endif
	Uint64 tw0 = SDL_GetPerformanceCounter();
	wait_worker();
	double waitMs = (double)(SDL_GetPerformanceCounter() - tw0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
#ifdef WIIU_DEV
	if (dumpStage) wlog("hires dump: first pass done, drawing");
#endif
	int shown = prepared ? draw_prepared(waitMs) : -1;
#ifdef WIIU_DEV
	if (dumpStage) wlog("hires dump: drawn (shown %d)", shown);
	if (watchOn && shown >= 0) watch_check();
#endif
#ifdef WIIU_DEV
	if (dumpStage == 2) {       /* the 2x texture now holds the frame the core's VRAM copy was taken at */
		dump_write();
		dumpStage = 0;
	}
#endif

	if (w > 640 || h > 512) { ncmds = 0; dropped = 0; return 0; }
	/* this frame: its commands and the core's state now */
	uint32_t *tb = wcmds;
	int tc = wcap;
	wcmds = cmds; wcap = capcmds;
	job.n = ncmds; job.dropped = dropped;
	cmds = tb; capcmds = tc;
#ifdef WIIU_DEV
	hiresCalls++;
	ring_push(wcmds, job.n, job.dropped);      /* this frame's commands, kept for the dump */
#endif
	ncmds = 0; dropped = 0;
	job.full = resync;
	resync = 0;
	memcpy(job.ex0, exNext, sizeof(exNext));
	wiiustation_gpu_state(job.real, &job.sx, &job.sy, &job.hres, &job.vres);
	memcpy(exNext, job.real, sizeof(exNext));                /* back in step with the core (skipped frames, etc.) */
	wiiustation_gpu_screen(&job.px, &job.py, &job.pw, &job.ph);
	job.rgb24 = wiiustation_gpu_rgb24();
#ifdef WIIU_DEV
	if (dumpStage == 1) {       /* the core's VRAM at the end of this frame: the 2x texture has it after the next draw */
		const uint16_t *v = wiiustation_gpu_vram();
		if (v && (dumpVram || (dumpVram = malloc(1024 * 512 * 2)))) {
			memcpy(dumpVram, v, 1024 * 512 * 2);
			memcpy(dumpEx, job.real, sizeof(dumpEx));
			dumpSx = job.sx; dumpSy = job.sy; dumpHres = job.hres; dumpVres = job.vres;
			dumpPx = job.px; dumpPy = job.py; dumpPw = job.pw; dumpPh = job.ph;
			dumpRgb24 = job.rgb24; dumpWords = job.n;
			ring_snapshot();
			dumpStage = 2;
			wlog("hires dump: VRAM copied (%d command words, source %d,%d, %d x %d)", dumpWords, dumpSx, dumpSy, dumpHres, dumpVres);
		} else { dumpStage = 0; wlog("hires dump: no memory or no VRAM for the copy"); }
	}
#endif
	job.w = w;
	job.h = h;
	if (threaded && !vsnap && !(vsnap = malloc(1024 * 512 * 2))) {
		threaded = 0;
		wlog("hires: no memory for the VRAM copy, the first pass is done on the main thread");
	}
	if (threaded) {
		/* the pieces the first pass will compare with the core: as they are at the end of this frame */
		const uint16_t *v = wiiustation_gpu_vram();
		Uint64 ts = SDL_GetPerformanceCounter();
		for (int t = 0; t < TILES; t++) {
			snapHave[t] = v && watched[t] && drawn[t] && frameNo - lastRead[t] <= 60;
			if (snapHave[t]) copy_tile_to(vsnap, t, v);
		}
		snapMs = (double)(SDL_GetPerformanceCounter() - ts) * 1000.0 / (double)SDL_GetPerformanceFrequency();
		inflight = 1;
		SDL_SemPost(goSem);
	} else {
		memset(snapHave, 0, sizeof(snapHave));
		snapMs = 0;
		prepare();
		prepared = 1;
		shown = draw_prepared(0);
	}

	if (shown <= 0) return 0;
	*tex = frameTex2;
	*tw = (int)shownW * SCALE;
	*th = (int)shownH * SCALE;
	return 1;
}

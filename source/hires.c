/*
 * WiiUStation - 2x picture drawn by the Wii U GPU (proof of concept, settings.cfg: hires_test = 1).
 *
 * The core's software renderer keeps working as before (its VRAM is what the game reads back).  Every drawing
 * command list it gets is also handed to us (gpulib hook), and drawn again here with SDL's GX2 renderer into a
 * VRAM-shaped texture at twice the size (2048x1024).  The displayed area of that texture is the picture.
 *
 * Drawn so far: fills, flat and gouraud triangles and quads, rectangles, lines, the four semi-transparency modes,
 * the drawing area / offset, images written to VRAM by the CPU (videos, 2D pictures), VRAM copies and textures.
 * A 24-bit picture (most videos) is shown from the normal frame.  Not yet: mask bit, dithering, texture flips,
 * brightening above 0x80 (shown as 0x80).
 *
 * Textures: a 1x copy of VRAM is kept here, changed in the order of the commands (uploads, copies, fills) and
 * brought level with the core's VRAM after each frame (to see what was drawn into texture areas).  A texture
 * page with its palette is decoded on the CPU into a 256x256 texture, kept in a cache until the VRAM under it
 * changes.  Texels with the semi-transparency bit are drawn in a second pass with the blending.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <SDL2/SDL.h>
#include "platform.h"

extern void (*wiiustation_gpu_cmd_hook)(const uint32_t *list, int count);
extern void wiiustation_gpu_state(uint32_t *ex_regs, int *src_x, int *src_y, int *hres, int *vres);
extern void (*wiiustation_gpu_upload_hook)(int x, int y, int w, int h, const uint16_t *pix, int pitch);
extern int wiiustation_gpu_rgb24(void);
extern const uint16_t *wiiustation_gpu_vram(void);
extern void wiiustation_gpu_screen(int *x, int *y, int *w, int *h);

#define SCALE 2
#define MAX_WORDS (1 << 20)            /* 4 MB of commands per frame at most; the rest of a frame is dropped */

static uint32_t *cmds;                 /* the frame's command words, little-endian as the core keeps them */
static int ncmds, capcmds, dropped;
static SDL_Texture *vramTex, *frameTex2, *upTex, *copyTex;
static uint32_t *upBuf;                /* an uploaded image converted to 32 bits */
static int ready, failed;
static uint32_t ex[8];                 /* drawing state (host endian) */
static unsigned texDraws, texDecodes;
static Uint32 tfmt;                    /* format of the decoded textures */

static inline uint32_t le32(uint32_t v) { return SDL_SwapLE32(v); }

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

static int resync;                     /* copy the whole VRAM again and forget the decoded textures */

void hires_enable(int on)
{
	if (on && !failed) {
		wiiustation_gpu_cmd_hook = hook;
		wiiustation_gpu_upload_hook = upload_hook;
		resync = 1;
		int a, b, c, d;
		wiiustation_gpu_state(ex, &a, &b, &c, &d);
	} else {
		wiiustation_gpu_cmd_hook = NULL;
		wiiustation_gpu_upload_hook = NULL;
	}
	ncmds = 0;
}

int hires_active(void) { return wiiustation_gpu_cmd_hook != NULL; }

static int setup(SDL_Renderer *r)
{
	if (ready) return 1;
	if (failed) return 0;
	/* the renderer's own format: a render target in another one is not converted (wrong colours) */
	SDL_RendererInfo info;
	Uint32 fmt = SDL_GetRendererInfo(r, &info) == 0 && info.num_texture_formats > 0 ? info.texture_formats[0] : SDL_PIXELFORMAT_RGBA8888;
	vramTex = SDL_CreateTexture(r, fmt, SDL_TEXTUREACCESS_TARGET, 1024 * SCALE, 512 * SCALE);
	frameTex2 = SDL_CreateTexture(r, fmt, SDL_TEXTUREACCESS_TARGET, 640 * SCALE, 512 * SCALE);
	if (!vramTex || !frameTex2) {
		wlog("hires: no render target (%s), 2x is off", SDL_GetError());
		if (vramTex) SDL_DestroyTexture(vramTex);
		if (frameTex2) SDL_DestroyTexture(frameTex2);
		vramTex = frameTex2 = NULL;
		failed = 1;
		hires_enable(0);
		return 0;
	}
	/* uploads: a 1x image converted on the CPU and scaled up by the GPU; copies: through a second VRAM texture */
	upTex = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 1024, 512);
	copyTex = SDL_CreateTexture(r, fmt, SDL_TEXTUREACCESS_TARGET, 1024 * SCALE, 512 * SCALE);
	upBuf = malloc(1024 * 512 * 4);
	if (!upTex || !copyTex || !upBuf) wlog("hires: no texture for VRAM uploads/copies (%s)", SDL_GetError());
	if (upTex) { SDL_SetTextureBlendMode(upTex, SDL_BLENDMODE_NONE); SDL_SetTextureScaleMode(upTex, SDL_ScaleModeNearest); }
	if (copyTex) { SDL_SetTextureBlendMode(copyTex, SDL_BLENDMODE_NONE); SDL_SetTextureScaleMode(copyTex, SDL_ScaleModeNearest); }
	tfmt = fmt == SDL_PIXELFORMAT_RGBA8888 ? fmt : SDL_PIXELFORMAT_ARGB8888;
	SDL_SetTextureScaleMode(vramTex, SDL_ScaleModeNearest);
	SDL_SetTextureBlendMode(vramTex, SDL_BLENDMODE_NONE);
	SDL_SetTextureBlendMode(frameTex2, SDL_BLENDMODE_NONE);
	SDL_Texture *prev = SDL_GetRenderTarget(r);
	SDL_SetRenderTarget(r, vramTex);
	SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
	SDL_RenderClear(r);
	SDL_SetRenderTarget(r, prev);
	ready = 1;
	wlog("hires: 2x GPU picture on (%dx%d VRAM, format %s)", 1024 * SCALE, 512 * SCALE, SDL_GetPixelFormatName(fmt));
	return 1;
}

/* ---- drawing ---- */
static SDL_Renderer *R;
static int curBlend = -1;               /* -1 opaque, 0-3 the PS1 semi-transparency modes */
static SDL_BlendMode subMode;

static void set_blend(int semi)
{
	int m = semi ? (int)((ex[1] >> 5) & 3) : -1;
	if (m == curBlend) return;
	curBlend = m;
	switch (m) {
	case -1: SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE); break;
	case 0:  SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_BLEND); break;   /* B/2 + F/2: alpha 128 */
	case 1:  SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_ADD); break;     /* B + F */
	case 2:                                                                /* B - F */
		if (SDL_SetRenderDrawBlendMode(R, subMode) < 0) SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
		break;
	case 3:  SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_ADD); break;     /* B + F/4: alpha 64 */
	}
}
static Uint8 semi_alpha(int semi)
{
	if (!semi) return 255;
	int m = (ex[1] >> 5) & 3;
	return m == 0 ? 128 : m == 3 ? 64 : 255;
}

static void set_clip(void)
{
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
	static const int idx[6] = { 0, 1, 2, 1, 2, 3 };
	set_blend(semi);
	SDL_RenderGeometry(R, NULL, v, nv, idx, quad ? 6 : 3);
}

static void line(uint32_t c0, uint32_t p0, uint32_t c1, uint32_t p1, int semi)
{
	float x0 = vx(p0), y0 = vy(p0), x1 = vx(p1), y1 = vy(p1);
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
	static const int idx[6] = { 0, 1, 2, 1, 2, 3 };
	set_blend(semi);
	SDL_RenderGeometry(R, NULL, v, 4, idx, 6);
}

static void rect(int x, int y, int w, int h, uint32_t c, int semi)
{
	if (w <= 0 || h <= 0) return;
	Uint8 a = semi_alpha(semi);
	SDL_Color k = col(c, a);
	float x0 = (float)(x + offx()) * SCALE, y0 = (float)(y + offy()) * SCALE;
	float x1 = x0 + w * SCALE, y1 = y0 + h * SCALE;
	SDL_Vertex v[4] = { { { x0, y0 }, k, { 0, 0 } }, { { x1, y0 }, k, { 0, 0 } }, { { x0, y1 }, k, { 0, 0 } }, { { x1, y1 }, k, { 0, 0 } } };
	static const int idx[6] = { 0, 1, 2, 1, 2, 3 };
	set_blend(semi);
	SDL_RenderGeometry(R, NULL, v, 4, idx, 6);
}


/* ---- 1x VRAM copy and decoded texture pages ---- */
static uint16_t *shadow;               /* 1024x512, little-endian as the core keeps it */
#define TILES (16 * 32)                /* change stamps of 64x16 pieces of VRAM */
static uint32_t ver[TILES], counter;
static uint32_t lut[32768];            /* BGR555 -> packed colour, opaque */

static inline unsigned le16(uint16_t v) { return SDL_SwapLE16(v); }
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

static void shadow_full(void)
{
	const uint16_t *v = wiiustation_gpu_vram();
	if (!shadow || !v) return;
	memcpy(shadow, v, 1024 * 512 * 2);
	bump(0, 0, 1024, 512);
}

/* after a frame: pieces the core changed in other ways (drawing into texture areas) */
static void shadow_sync(void)
{
	const uint16_t *v = wiiustation_gpu_vram();
	if (!shadow || !v) return;
	for (int t = 0; t < TILES; t++) {
		int x = (t & 15) * 64, y = (t >> 4) * 16, diff = 0;
		for (int j = 0; j < 16 && !diff; j++)
			diff = memcmp(shadow + (y + j) * 1024 + x, v + (y + j) * 1024 + x, 128);
		if (!diff) continue;
		for (int j = 0; j < 16; j++)
			memcpy(shadow + (y + j) * 1024 + x, v + (y + j) * 1024 + x, 128);
		ver[t] = ++counter;
	}
}

static void shadow_upload(int x, int y, int w, int h, const uint8_t *px)
{
	if (!shadow) return;
	for (int j = 0; j < h; j++) {
		uint16_t *row = shadow + ((y + j) & 511) * 1024;
		for (int i = 0; i < w; i++) {
			const uint8_t *p = px + (j * w + i) * 2;
			row[(x + i) & 1023] = SDL_SwapLE16((uint16_t)(p[0] | p[1] << 8));
		}
	}
	bump(x, y, w, h);
	if (x + w > 1024) bump(0, y, x + w - 1024, h);
	if (y + h > 512) bump(x, 0, w, y + h - 512);
}

static void shadow_fill(int x, int y, int w, int h, uint32_t c)
{
	if (!shadow) return;
	unsigned r = (c & 0xff) >> 3, g = (c >> 8 & 0xff) >> 3, b = (c >> 16 & 0xff) >> 3;
	uint16_t v = SDL_SwapLE16((uint16_t)(r | g << 5 | b << 10));
	for (int j = 0; j < h; j++) {
		uint16_t *row = shadow + ((y + j) & 511) * 1024;
		for (int i = 0; i < w; i++) row[(x + i) & 1023] = v;
	}
	bump(x, y, w, h);
}

static void shadow_copy(int sx, int sy, int dx, int dy, int w, int h)
{
	static uint16_t line_[1024];
	if (!shadow) return;
	for (int j = 0; j < h; j++) {
		const uint16_t *s = shadow + ((sy + j) & 511) * 1024;
		uint16_t *d = shadow + ((dy + j) & 511) * 1024;
		for (int i = 0; i < w; i++) line_[i] = s[(sx + i) & 1023];
		for (int i = 0; i < w; i++) d[(dx + i) & 1023] = line_[i];
	}
	bump(dx, dy, w, h);
}

/*
 * A page is decoded only where it is used, in 16x16-texel cells.  A cell is decoded again when the VRAM under it
 * (one 64x16 piece, as a cell is 16 texel lines) or under its palette has changed since.
 */
#define NPAGES 64
enum { V_ALL, V_OPQ, V_STP };          /* every texel / those without the semi-transparency bit / those with it */
typedef struct {
	uint32_t key, win;
	int live;
	uint32_t cell[3][256];             /* stamp of each decoded cell, 0: not decoded */
	SDL_Texture *t[3];
	unsigned used;
} Page;
static Page pages[NPAGES];
static uint32_t *decBuf;
static unsigned frameNo;

static void decode_rect(Page *pg, int var, int u0, int v0, int u1, int v1)
{
	int tp = pg->key & 0x1ff, depth = (tp >> 7) & 3;
	int bx = (tp & 15) * 64, by = ((tp >> 4) & 1) * 256;
	int clut = pg->key >> 16, cx = (clut & 63) * 16, cy = (clut >> 6) & 511;
	uint32_t win = pg->win;
	int mx = (win & 31) * 8, my = (win >> 5 & 31) * 8, ox = (win >> 10 & 31) * 8, oy = (win >> 15 & 31) * 8;
	const uint16_t *crow = shadow + cy * 1024;
	uint32_t *o = decBuf;
	for (int v = v0; v < v1; v++) {
		int vv = (v & ~my) | (oy & my);
		const uint16_t *row = shadow + ((by + vv) & 511) * 1024;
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
	SDL_Rect r = { u0, v0, u1 - u0, v1 - v0 };
	SDL_UpdateTexture(pg->t[var], &r, decBuf, (u1 - u0) * 4);
	texDecodes += (unsigned)((u1 - u0) * (v1 - v0));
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

/* the page's texture, decoded at least over texels u0..u1, v0..v1 (inclusive) */
static SDL_Texture *texture(int tp, int clut, int var, int u0, int v0, int u1, int v1)
{
	if (!shadow || !decBuf) return NULL;
	int depth = (tp >> 7) & 3;
	uint32_t key = (uint32_t)(tp & 0x19f) | (depth < 2 ? (uint32_t)clut << 16 : 0);   /* not the blending bits */
	uint32_t win = ex[2] & 0xfffff;
	Page *pg = NULL, *old = NULL;
	for (int k = 0; k < NPAGES && !pg; k++) {
		Page *q = &pages[k];
		if (q->live && q->key == key && q->win == win) pg = q;
		else if (!q->live) { if (!old || old->live) old = q; }   /* an empty one first */
		else if (!old || (old->live && q->used < old->used)) old = q;
	}
	if (!pg) {
		pg = old;
		pg->key = key;
		pg->win = win;
		pg->live = 1;
		memset(pg->cell, 0, sizeof(pg->cell));
	}
	pg->used = frameNo;
	if (!pg->t[var]) {
		pg->t[var] = SDL_CreateTexture(R, tfmt, SDL_TEXTUREACCESS_STREAMING, 256, 256);
		if (!pg->t[var]) return NULL;
		SDL_SetTextureScaleMode(pg->t[var], SDL_ScaleModeNearest);
	}
	/* what the cells hang on: the palette, and with a texture window the whole page */
	int bx = (tp & 15) * 64, by = ((tp >> 4) & 1) * 256;
	int shift = depth == 0 ? 2 : depth == 1 ? 1 : 0;
	uint32_t base = 0;
	if (depth < 2) base = newest_range((clut & 63) * 16, (clut >> 6) & 511, depth == 0 ? 16 : 256);
	if (win) {
		for (int y = by; y < by + 256; y += 16) {
			uint32_t n = newest_range(bx, y, 256 >> shift);
			if (n > base) base = n;
		}
	}
	int c0 = u0 >> 4, c1 = u1 >> 4, r0 = v0 >> 4, r1 = v1 >> 4;
	int dc0 = 16, dc1 = -1, dr0 = 16, dr1 = -1;              /* cells to decode */
	uint32_t *cs = pg->cell[var];
	for (int r = r0; r <= r1; r++)
		for (int c = c0; c <= c1; c++) {
			uint32_t need = ver[tile((bx + ((c * 16) >> shift)) & 1023, by + r * 16)];
			if (base > need) need = base;
			if (cs[r * 16 + c] && cs[r * 16 + c] >= need) continue;
			if (c < dc0) dc0 = c;
			if (c > dc1) dc1 = c;
			if (r < dr0) dr0 = r;
			if (r > dr1) dr1 = r;
		}
	if (dc1 >= 0) {
		decode_rect(pg, var, dc0 * 16, dr0 * 16, dc1 * 16 + 16, dr1 * 16 + 16);
		uint32_t st = counter ? counter : 1;
		for (int r = dr0; r <= dr1; r++)
			for (int c = dc0; c <= dc1; c++) cs[r * 16 + c] = st;
	}
	return pg->t[var];
}

static int tex_setup(void)
{
	if (decBuf) return 1;
	shadow = malloc(1024 * 512 * 2);
	decBuf = malloc(256 * 256 * 4);
	if (!shadow || !decBuf) { free(shadow); free(decBuf); shadow = NULL; decBuf = NULL; return 0; }
	for (unsigned v = 0; v < 32768; v++) {
		unsigned r = (v & 31) << 3, g = (v >> 5 & 31) << 3, b = (v >> 10 & 31) << 3;
		r |= r >> 5; g |= g >> 5; b |= b >> 5;
		lut[v] = tfmt == SDL_PIXELFORMAT_RGBA8888 ? (r << 24 | g << 16 | b << 8 | 0xff) : (0xff000000u | r << 16 | g << 8 | b);
	}
	return 1;
}

/* textured triangles/quads (n 3 or 4) and rectangles: two passes when semi-transparent */
static void draw_textured(SDL_Vertex *v, int nv, int tp, int clut, int semi)
{
	static const int idx[6] = { 0, 1, 2, 1, 2, 3 };
	int ni = nv == 4 ? 6 : 3;
	texDraws++;
	float fu0 = 1, fv0 = 1, fu1 = 0, fv1 = 0;
	for (int i = 0; i < nv; i++) {
		if (v[i].tex_coord.x < fu0) fu0 = v[i].tex_coord.x;
		if (v[i].tex_coord.x > fu1) fu1 = v[i].tex_coord.x;
		if (v[i].tex_coord.y < fv0) fv0 = v[i].tex_coord.y;
		if (v[i].tex_coord.y > fv1) fv1 = v[i].tex_coord.y;
	}
	int u0 = (int)(fu0 * 256), v0 = (int)(fv0 * 256), u1 = (int)(fu1 * 256), v1 = (int)(fv1 * 256);
	if (u1 > 255) u1 = 255;
	if (v1 > 255) v1 = 255;
	if (!semi) {
		SDL_Texture *t = texture(tp, clut, V_ALL, u0, v0, u1, v1);
		if (!t) return;
		SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
		SDL_RenderGeometry(R, t, v, nv, idx, ni);
		return;
	}
	SDL_Texture *t = texture(tp, clut, V_OPQ, u0, v0, u1, v1);
	if (t) {
		SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
		SDL_RenderGeometry(R, t, v, nv, idx, ni);
	}
	t = texture(tp, clut, V_STP, u0, v0, u1, v1);
	if (!t) return;
	int m = (ex[1] >> 5) & 3;
	Uint8 a = semi_alpha(1);
	for (int i = 0; i < nv; i++) v[i].color.a = a;
	SDL_SetTextureBlendMode(t, m == 0 ? SDL_BLENDMODE_BLEND : m == 2 ? subMode : SDL_BLENDMODE_ADD);
	SDL_RenderGeometry(R, t, v, nv, idx, ni);
}

static SDL_Color tcol(uint32_t c, int raw)
{
	if (raw) { SDL_Color k = { 255, 255, 255, 255 }; return k; }
	unsigned r = (c & 0xff) * 2, g = (c >> 8 & 0xff) * 2, b = (c >> 16 & 0xff) * 2;
	SDL_Color k = { (Uint8)(r > 255 ? 255 : r), (Uint8)(g > 255 ? 255 : g), (Uint8)(b > 255 ? 255 : b), 255 };
	return k;
}

static void tpoly(const uint32_t *w, int cmd)
{
	int quad = cmd & 8, gour = cmd & 0x10, semi = cmd & 2, raw = cmd & 1, nv = quad ? 4 : 3;
	int stride = gour ? 3 : 2;
	uint32_t clut = le32(w[2]) >> 16, tp = (le32(w[2 + stride]) >> 16) & 0x1ff;
	ex[1] = (ex[1] & ~0x1ffu) | tp;
	SDL_Vertex v[4];
	for (int i = 0; i < nv; i++) {
		int at = 1 + i * stride;
		uint32_t c = le32(w[gour && i ? at - 1 : 0]) & 0xffffff;
		uint32_t p = le32(w[at]), t = le32(w[at + 1]);
		v[i].position.x = vx(p);
		v[i].position.y = vy(p);
		v[i].color = tcol(c, raw);
		v[i].tex_coord.x = (float)(t & 0xff) / 256.0f;
		v[i].tex_coord.y = (float)((t >> 8) & 0xff) / 256.0f;
	}
	draw_textured(v, nv, tp, clut, semi);
}

static void trect(int x, int y, int w, int h, uint32_t c, uint32_t uvclut, int cmd)
{
	if (w <= 0 || h <= 0) return;
	SDL_Color k = tcol(c, cmd & 1);
	float x0 = (float)(x + offx()) * SCALE, y0 = (float)(y + offy()) * SCALE;
	float x1 = x0 + w * SCALE, y1 = y0 + h * SCALE;
	float u0 = (float)(uvclut & 0xff) / 256.0f, v0 = (float)((uvclut >> 8) & 0xff) / 256.0f;
	float u1 = u0 + w / 256.0f, v1 = v0 + h / 256.0f;
	SDL_Vertex v[4] = { { { x0, y0 }, k, { u0, v0 } }, { { x1, y0 }, k, { u1, v0 } },
	                    { { x0, y1 }, k, { u0, v1 } }, { { x1, y1 }, k, { u1, v1 } } };
	draw_textured(v, 4, ex[1] & 0x1ff, uvclut >> 16, cmd & 2);
}

static void upload(int x, int y, int w, int h, const uint8_t *px)
{
	if (!upTex || !upBuf || w > 1024 || h > 512) return;
	for (int k = 0; k < w * h; k++) {
		unsigned v = px[k * 2] | px[k * 2 + 1] << 8;       /* little-endian BGR555 */
		unsigned r = (v & 31) << 3, g = (v >> 5 & 31) << 3, b = (v >> 10 & 31) << 3;
		upBuf[k] = 0xff000000u | (r | r >> 5) << 16 | (g | g >> 5) << 8 | (b | b >> 5);
	}
	SDL_Rect src = { 0, 0, w, h }, dst = { x * SCALE, y * SCALE, w * SCALE, h * SCALE };
	SDL_UpdateTexture(upTex, &src, upBuf, w * 4);
	SDL_RenderSetClipRect(R, NULL);
	set_blend(0);
	SDL_RenderCopy(R, upTex, &src, &dst);
	set_clip();
}

static void vram_copy(int sx, int sy, int dx, int dy, int w, int h)
{
	if (!copyTex) return;
	if (sx + w > 1024) w = 1024 - sx;
	if (dx + w > 1024) w = 1024 - dx;
	if (sy + h > 512) h = 512 - sy;
	if (dy + h > 512) h = 512 - dy;
	if (w <= 0 || h <= 0) return;
	SDL_Rect a = { sx * SCALE, sy * SCALE, w * SCALE, h * SCALE }, t = { 0, 0, w * SCALE, h * SCALE };
	SDL_Rect b = { dx * SCALE, dy * SCALE, w * SCALE, h * SCALE };
	SDL_RenderSetClipRect(R, NULL);
	set_blend(0);
	SDL_SetRenderTarget(R, copyTex);
	SDL_RenderCopy(R, vramTex, &a, &t);
	SDL_SetRenderTarget(R, vramTex);
	SDL_RenderCopy(R, copyTex, &t, &b);
	set_clip();
}

static void replay(void)
{
	int i = 0;
	while (i < ncmds) {
		uint32_t w0 = le32(cmds[i]);
		int cmd = w0 >> 24;
		int n = 1;
		if (cmd == 0x02) {                                   /* fill: no clip, no offset, no blending */
			uint32_t p = le32(cmds[i + 1]), s = le32(cmds[i + 2]);
			int x = p & 0x3f0, y = (p >> 16) & 0x1ff;
			int w = ((s & 0x3ff) + 15) & ~15, h = (s >> 16) & 0x1ff;
			SDL_RenderSetClipRect(R, NULL);
			set_blend(0);
			SDL_SetRenderDrawColor(R, w0 & 0xff, (w0 >> 8) & 0xff, (w0 >> 16) & 0xff, 255);
			SDL_Rect rr = { x * SCALE, y * SCALE, w * SCALE, h * SCALE };
			SDL_RenderFillRect(R, &rr);
			set_clip();
			shadow_fill(x, y, w, h, w0);
			n = 3;
		} else if (cmd >= 0x20 && cmd <= 0x3f) {
			int quad = cmd & 8, gour = cmd & 0x10, tex = cmd & 4;
			int nv = quad ? 4 : 3;
			n = 1 + nv * (1 + (tex ? 1 : 0) + (gour ? 1 : 0)) - (gour ? 1 : 0);
			if (tex) tpoly(cmds + i, cmd);
			else poly(cmds + i, cmd);
		} else if (cmd >= 0x40 && cmd <= 0x5f) {
			int gour = cmd & 0x10, poly_ = cmd & 8, semi = cmd & 2;
			uint32_t c0 = w0 & 0xffffff, p0 = le32(cmds[i + 1]);
			int j = i + 2;
			for (;;) {
				uint32_t c1 = c0, p1;
				if (gour) { if (j >= ncmds) break; c1 = le32(cmds[j++]) & 0xffffff; }
				if (j >= ncmds) break;
				p1 = le32(cmds[j++]);
				line(c0, p0, c1, p1, semi);
				c0 = c1; p0 = p1;
				if (!poly_) break;
				if (j >= ncmds || (le32(cmds[j]) & 0xf000f000) == 0x50005000) { j++; break; }
			}
			n = j - i;
		} else if (cmd >= 0x60 && cmd <= 0x7f) {
			int tex = cmd & 4, size = (cmd >> 3) & 3, semi = cmd & 2;
			uint32_t p = le32(cmds[i + 1]);
			int x = ((int32_t)(p << 21)) >> 21, y = ((int32_t)(p << 5)) >> 21;
			int w = size == 1 ? 1 : size == 2 ? 8 : 16, h = w;
			n = 2 + (tex ? 1 : 0);
			if (size == 0) {
				uint32_t s = le32(cmds[i + n]);
				w = s & 0x3ff; h = (s >> 16) & 0x1ff;
				n++;
			}
			if (tex) trect(x, y, w, h, w0 & 0xffffff, le32(cmds[i + 2]), cmd);
			else rect(x, y, w, h, w0 & 0xffffff, semi);
		} else if (cmd >= 0x80 && cmd <= 0x9f) {
			uint32_t s0 = le32(cmds[i + 1]), d0 = le32(cmds[i + 2]), sz = le32(cmds[i + 3]);
			int cw = (int)(((sz & 0xffff) - 1) & 0x3ff) + 1, ch = (int)(((sz >> 16) - 1) & 0x1ff) + 1;
			vram_copy(s0 & 0x3ff, (s0 >> 16) & 0x1ff, d0 & 0x3ff, (d0 >> 16) & 0x1ff, cw, ch);
			shadow_copy(s0 & 0x3ff, (s0 >> 16) & 0x1ff, d0 & 0x3ff, (d0 >> 16) & 0x1ff, cw, ch);
			n = 4;
		} else if (cmd == 0xa0) {
			uint32_t p = le32(cmds[i + 1]), sz = le32(cmds[i + 2]);
			int x = p & 0xffff, y = p >> 16, w = sz & 0xffff, h = sz >> 16;
			upload(x, y, w, h, (const uint8_t *)(cmds + i + 3));
			shadow_upload(x, y, w, h, (const uint8_t *)(cmds + i + 3));
			n = 3 + (w * h + 1) / 2;
		} else if (cmd >= 0xe1 && cmd <= 0xe6) {
			ex[cmd & 7] = w0;
			if (cmd == 0xe3 || cmd == 0xe4) set_clip();
		}
		i += n;
	}
}

/* Draws the frame's commands and gives the picture (the display area at 2x).  0: use the normal frame. */
int hires_frame(void *renderer, unsigned w, unsigned h, void **tex, int *tw, int *th)
{
	R = (SDL_Renderer *)renderer;
	if (!hires_active() || !setup(R)) { ncmds = 0; return 0; }
	if (w > 640 || h > 512) { ncmds = 0; return 0; }
	int rgb24 = wiiustation_gpu_rgb24();
	Uint64 t0 = SDL_GetPerformanceCounter();
	if (!tex_setup()) { ncmds = 0; return 0; }
	if (resync) {
		resync = 0;
		for (int k = 0; k < NPAGES; k++) pages[k].live = 0;
		shadow_full();
	}
	frameNo++;
	SDL_Texture *prev = SDL_GetRenderTarget(R);
	SDL_BlendMode prevBlend;
	SDL_GetRenderDrawBlendMode(R, &prevBlend);
	Uint8 pr, pg, pb, pa;
	SDL_GetRenderDrawColor(R, &pr, &pg, &pb, &pa);
	if (!subMode)
		subMode = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_REV_SUBTRACT,
		                                     SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);

	SDL_SetRenderTarget(R, vramTex);
	curBlend = -2;
	set_blend(0);
	set_clip();
	replay();
	SDL_RenderSetClipRect(R, NULL);
	Uint64 t1 = SDL_GetPerformanceCounter();
	shadow_sync();
	Uint64 t2 = SDL_GetPerformanceCounter();

	int sx, sy, hres, vres;
	uint32_t real[8];
	wiiustation_gpu_state(real, &sx, &sy, &hres, &vres);
	memcpy(ex, real, sizeof(ex));                            /* back in step with the core (skipped frames, etc.) */
	if (rgb24) {                                             /* a 24-bit picture (videos): the normal frame */
		SDL_SetRenderTarget(R, prev);
		SDL_SetRenderDrawBlendMode(R, prevBlend);
		SDL_SetRenderDrawColor(R, pr, pg, pb, pa);
		ncmds = 0;
		dropped = 0;
		texDraws = texDecodes = 0;
		return 0;
	}
	/* as the core's own picture (vout_update): the shown part of VRAM at its place in a hres x vres frame, black around */
	if (hres > 0 && vres > 0 && hres <= 640 && vres <= 512) { w = (unsigned)hres; h = (unsigned)vres; }
	int px, py, pw, ph;
	wiiustation_gpu_screen(&px, &py, &pw, &ph);
	if (px < 0) { pw += px; sx -= px; px = 0; }
	if (py < 0) { ph += py; sy -= py; py = 0; }
	if (pw > (int)w - px) pw = (int)w - px;
	if (ph > (int)h - py) ph = (int)h - py;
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
	SDL_SetRenderTarget(R, prev);
	SDL_SetRenderDrawBlendMode(R, prevBlend);
	SDL_SetRenderDrawColor(R, pr, pg, pb, pa);

	static unsigned frames, decSum;
	static double msSum, msMax, syncSum;
	double f = 1000.0 / (double)SDL_GetPerformanceFrequency();
	double ms = (double)(SDL_GetPerformanceCounter() - t0) * f;
	msSum += ms;
	syncSum += (double)(t2 - t1) * f;
	if (ms > msMax) msMax = ms;
	decSum += texDecodes;
	if (++frames % 600 == 1) {
		int nf = frames > 600 ? 600 : (int)frames;
		wlog("hires: frame %u, %d words, %u textured, %u texels decoded (%u per frame), %.2f ms (avg %.2f of which VRAM sync %.2f, max %.2f)%s, shown %d,%d %dx%d at %d,%d in %ux%u",
		     frames, ncmds, texDraws, texDecodes, decSum / nf, ms, msSum / nf, syncSum / nf, msMax,
		     dropped ? ", commands dropped" : "", sx, sy, pw, ph, px, py, w, h);
		msSum = msMax = syncSum = 0;
		decSum = 0;
	}
	texDraws = texDecodes = 0;
	ncmds = 0;
	dropped = 0;
	*tex = frameTex2;
	*tw = (int)w * SCALE;
	*th = (int)h * SCALE;
	return 1;
}

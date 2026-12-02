/*
 * WiiUStation - 2x picture drawn by the Wii U GPU (proof of concept, settings.cfg: hires_test = 1).
 *
 * The core's software renderer keeps working as before (its VRAM is what the game reads back).  Every drawing
 * command list it gets is also handed to us (gpulib hook), and drawn again here with SDL's GX2 renderer into a
 * VRAM-shaped texture at twice the size (2048x1024).  The displayed area of that texture is the picture.
 *
 * Drawn so far: fills, flat and gouraud triangles and quads, rectangles, lines, the four semi-transparency modes,
 * the drawing area / offset, images written to VRAM by the CPU (videos, 2D pictures) and VRAM copies.  A 24-bit
 * picture (most videos) is shown from the normal frame.  Not yet: textures (they are skipped), mask bit, dithering.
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

#define SCALE 2
#define MAX_WORDS (1 << 20)            /* 4 MB of commands per frame at most; the rest of a frame is dropped */

static uint32_t *cmds;                 /* the frame's command words, little-endian as the core keeps them */
static int ncmds, capcmds, dropped;
static SDL_Texture *vramTex, *frameTex2, *upTex, *copyTex;
static uint32_t *upBuf;                /* an uploaded image converted to 32 bits */
static int ready, failed;
static uint32_t ex[8];                 /* drawing state (host endian) */
static unsigned skippedTextured;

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

void hires_enable(int on)
{
	if (on && !failed) {
		wiiustation_gpu_cmd_hook = hook;
		wiiustation_gpu_upload_hook = upload_hook;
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
			n = 3;
		} else if (cmd >= 0x20 && cmd <= 0x3f) {
			int quad = cmd & 8, gour = cmd & 0x10, tex = cmd & 4;
			int nv = quad ? 4 : 3;
			n = 1 + nv * (1 + (tex ? 1 : 0) + (gour ? 1 : 0)) - (gour ? 1 : 0);
			if (tex) {
				skippedTextured++;
				ex[1] = (ex[1] & ~0x1ffu) | ((le32(cmds[i + (gour ? 5 : 4)]) >> 16) & 0x1ff);   /* the texpage */
			} else {
				poly(cmds + i, cmd);
			}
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
			if (tex) skippedTextured++;
			else rect(x, y, w, h, w0 & 0xffffff, semi);
		} else if (cmd >= 0x80 && cmd <= 0x9f) {
			uint32_t s0 = le32(cmds[i + 1]), d0 = le32(cmds[i + 2]), sz = le32(cmds[i + 3]);
			vram_copy(s0 & 0x3ff, (s0 >> 16) & 0x1ff, d0 & 0x3ff, (d0 >> 16) & 0x1ff,
			          (int)(((sz & 0xffff) - 1) & 0x3ff) + 1, (int)(((sz >> 16) - 1) & 0x1ff) + 1);
			n = 4;
		} else if (cmd == 0xa0) {
			uint32_t p = le32(cmds[i + 1]), sz = le32(cmds[i + 2]);
			int x = p & 0xffff, y = p >> 16, w = sz & 0xffff, h = sz >> 16;
			upload(x, y, w, h, (const uint8_t *)(cmds + i + 3));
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
		return 0;
	}
	SDL_SetRenderTarget(R, frameTex2);
	SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
	SDL_Rect src = { sx * SCALE, sy * SCALE, (int)w * SCALE, (int)h * SCALE }, dst = { 0, 0, (int)w * SCALE, (int)h * SCALE };
	SDL_RenderCopy(R, vramTex, &src, &dst);
	SDL_SetRenderTarget(R, prev);
	SDL_SetRenderDrawBlendMode(R, prevBlend);
	SDL_SetRenderDrawColor(R, pr, pg, pb, pa);

	static unsigned frames;
	if (++frames % 600 == 1)
		wlog("hires: frame %u, %d words, textured skipped %u%s, display %d,%d %ux%u", frames, ncmds, skippedTextured,
		     dropped ? ", commands dropped" : "", sx, sy, w, h);
	ncmds = 0;
	dropped = 0;
	*tex = frameTex2;
	*tw = (int)w * SCALE;
	*th = (int)h * SCALE;
	return 1;
}

/* Minimal PS1 program: draws a test scene straight through the GPU ports (no SDK). */
typedef unsigned int u32; typedef unsigned short u16;
#define GP0 (*(volatile u32 *)0x1f801810)
#define GP1 (*(volatile u32 *)0x1f801814)
#define GPUSTAT (*(volatile u32 *)0x1f801814)
static void w(u32 v) { while (!(GPUSTAT & (1u << 26))) ; GP0 = v; }
static void wd(u32 v) { GP0 = v; }
static void c1(u32 v) { GP1 = v; }
static u32 xy(int x, int y) { return ((u32)(y & 0xffff) << 16) | (x & 0xffff); }
static u32 uv(int u, int v, int hi) { return ((u32)hi << 16) | ((v & 0xff) << 8) | (u & 0xff); }
static void upload(int x, int y, int wdt, int ht, u16 (*pix)(int, int))
{
	w(0x01000000); w(0xa0000000); w(xy(x, y)); w(xy(wdt, ht));
	for (int j = 0; j < ht; j++)
		for (int i = 0; i < wdt; i += 2)
			wd((u32)pix(i, j) | ((u32)pix(i + 1, j) << 16));
}
static u16 tex16(int i, int j) { return (u16)(((i * 31 / 63) & 31) | (((j * 31 / 63) & 31) << 5) | (((i ^ j) & 8) ? 31 << 10 : 0)); }
static u16 tex8(int i, int j) { int a = (i * 2 + j * 3) & 255; return (u16)(a | (((a + 40) & 255) << 8)); }
static u16 tex4(int i, int j) { return (u16)(((i + j) & 15) | (((i * 3 + j) & 15) << 4) | (((j * 5) & 15) << 8) | (((i ^ j) & 15) << 12)); }
static u16 clutrow(int i, int j) { int k = i / 16, e = i % 16; (void)j; return e == 0 ? 0 : (u16)(((k * 4) & 31) | (((e * 2) & 31) << 5) | (((31 - k / 2) & 31) << 10)); }
static u16 clut(int i, int j) { (void)j; return i == 0 ? 0 : (u16)((i * 7 & 31) | ((i * 3 & 31) << 5) | ((31 - (i & 31)) << 10)); }

void main(void)
{
	c1(0x00000000);                                  /* reset */
	c1(0x08000001);                                  /* 320x240 NTSC 15 bit */
	c1(0x06000000 | 0x260 | ((0x260 + 320 * 8) << 12));
	c1(0x07000000 | 16 | ((16 + 240) << 10));
	c1(0x05000000);                                  /* display from 0,0 */
	c1(0x03000000);                                  /* display on */
	upload(640, 0, 64, 64, tex16);
	upload(704, 0, 64, 64, tex8);
	upload(768, 0, 64, 64, tex4);
	upload(0, 480, 256, 1, clut);
	upload(0, 481, 16, 1, clut);
	upload(0, 482, 1024, 1, clutrow);                /* 64 palettes */
	int page16 = (640 / 64) | (2 << 7), page8 = (704 / 64) | (1 << 7), page4 = (768 / 64);
	for (u32 frame = 0;; frame++) {
		w(0xe1000000 | (1 << 9) | (1 << 10)); w(0xe3000000); w(0xe4000000 | (239 << 10) | 319); w(0xe5000000); w(0xe6000000);
		w(0x02102030); w(xy(0, 0)); w(xy(320, 240));
		w(0x20ff0000); w(xy(10, 10)); w(xy(150, 30)); w(xy(40, 120));
		w(0x300000ff); w(xy(160, 10)); w(0x0000ff00); w(xy(310, 60)); w(0x00ff0000); w(xy(200, 130));
		w(0x22808080); w(xy(60, 40)); w(xy(250, 50)); w(xy(120, 200));
		w(0x2c808080); w(xy(10, 140)); w(uv(0, 0, 0)); w(xy(90, 140)); w(uv(63, 0, page16)); w(xy(10, 230)); w(uv(0, 63, 0)); w(xy(90, 230)); w(uv(63, 63, 0));
		w(0x2c606060); w(xy(100, 140)); w(uv(0, 0, 480 << 6)); w(xy(180, 150)); w(uv(127, 0, page8)); w(xy(95, 225)); w(uv(0, 63, 0)); w(xy(185, 235)); w(uv(127, 63, 0));
		w(0x3c90a0b0); w(xy(190, 140)); w(uv(0, 0, 481 << 6)); w(0x00405060); w(xy(300, 140)); w(uv(255, 0, page4)); w(0x00a0a0a0); w(xy(190, 235)); w(uv(0, 63, 0)); w(0x00303030); w(xy(310, 230)); w(uv(255, 63, 0));
		w(0xe1000000 | (1 << 10) | page16); w(0x64808080); w(xy(230 + (frame & 31), 70)); w(uv(8, 8, 0)); w(xy(48, 40));
		w(0xe1000000 | (1 << 10) | page4); w(0x7c808080); w(xy(280, 100)); w(uv(16, 0, 481 << 6));
		w(0x60ff00ff); w(xy(5, 200)); w(xy(30, 30));
		w(0x40ffffff); w(xy(0, 239)); w(xy(319, 0));
		w(0x50ff0000); w(xy(0, 0)); w(0x000000ff); w(xy(319, 239));
		w(0xe1000000 | (1 << 10) | page4);              /* 64 sprites, each with its own palette */
		for (int k = 0; k < 64; k++) { w(0x74808080); w(xy(4 + (k & 15) * 9, 60 + (k >> 4) * 9)); w(uv(0, 0, k | (482 << 6))); }
		upload(250, 176, 64, 32, tex16);                 /* a picture written by the CPU, as videos are */
		w(0x01000000); w(0x80000000); w(xy(640, 0)); w(xy(200, 4)); w(xy(48, 48));   /* VRAM copy */
		for (volatile int d = 0; d < 200000; d++) ;
	}
}
void _start(void) { main(); }

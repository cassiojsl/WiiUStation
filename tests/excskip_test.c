/* excskip_access: which faulting instructions the app can step over, and what it leaves in the registers. */
#include <stdio.h>
#include <string.h>
#include "excskip.h"

static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } else printf("ok:   %s\n", msg); } while (0)

#define D(op, rt, ra, d) (((unsigned)(op) << 26) | ((rt) << 21) | ((ra) << 16) | ((d) & 0xffff))
#define X(rt, ra, rb, xo) ((31u << 26) | ((rt) << 21) | ((ra) << 16) | ((rb) << 11) | ((xo) << 1))

static unsigned g[32];
static void fill(void) { for (int i = 0; i < 32; i++) g[i] = 0x1000 + i; }

int main(void)
{
	/* a load gives 0 and leaves the other registers alone */
	fill();
	CHECK(excskip_access(D(32, 23, 26, 0xb4), g, 0xB12000B4) && g[23] == 0 && g[26] == 0x101a && g[22] == 0x1016, "lwz r23,0xb4(r26): r23 = 0, others untouched");
	fill(); CHECK(excskip_access(D(34, 5, 6, 0), g, 0x40000000) && g[5] == 0, "lbz");
	fill(); CHECK(excskip_access(D(40, 5, 6, 0), g, 0x40000000) && g[5] == 0, "lhz");
	fill(); CHECK(excskip_access(D(42, 5, 6, 0), g, 0x40000000) && g[5] == 0, "lha");
	fill(); CHECK(excskip_access(X(7, 8, 9, 534), g, 0x40000000) && g[7] == 0 && g[8] == 0x1008 && g[9] == 0x1009, "lwbrx (byte-reversed load)");
	fill(); CHECK(excskip_access(X(7, 8, 9, 790), g, 0x40000000) && g[7] == 0, "lhbrx");
	fill(); CHECK(excskip_access(X(7, 8, 9, 23), g, 0x40000000) && g[7] == 0, "lwzx");

	/* the update forms still update rA with the address */
	fill(); CHECK(excskip_access(D(33, 7, 8, 4), g, 0xDEAD0000) && g[7] == 0 && g[8] == 0xDEAD0000, "lwzu: rD = 0, rA = address");
	fill(); CHECK(excskip_access(X(7, 8, 9, 119), g, 0xDEAD0001) && g[7] == 0 && g[8] == 0xDEAD0001, "lbzux: rD = 0, rA = address");

	/* a store changes nothing; the update forms put the address in rA */
	fill(); { unsigned c[32]; memcpy(c, g, sizeof c);
	CHECK(excskip_access(D(36, 7, 8, 0), g, 0x40000000) && !memcmp(c, g, sizeof c), "stw: nothing changes"); }
	fill(); CHECK(excskip_access(D(37, 7, 8, 0), g, 0x77770000) && g[7] == 0x1007 && g[8] == 0x77770000, "stwu: rS kept, rA = address");
	fill(); { unsigned c[32]; memcpy(c, g, sizeof c);
	CHECK(excskip_access(D(38, 7, 8, 0), g, 0x1) && excskip_access(D(44, 7, 8, 0), g, 0x1) && excskip_access(X(7, 8, 9, 151), g, 0x1)
	      && excskip_access(X(7, 8, 9, 918), g, 0x1) && !memcmp(c, g, sizeof c), "stb sth stwx sthbrx: nothing changes"); }

	/* r0 as rA never means a register: no update */
	fill(); CHECK(excskip_access(D(33, 7, 0, 4), g, 0x5555) && g[0] == 0x1000, "update form with rA = 0 leaves r0");

	/* other instructions are not touched */
	fill(); { unsigned c[32]; memcpy(c, g, sizeof c);
	CHECK(!excskip_access(D(14, 3, 4, 5), g, 0), "addi: not handled");
	CHECK(!excskip_access(D(48, 1, 2, 0), g, 0), "lfs (floating point load): not handled");
	CHECK(!excskip_access(X(3, 4, 5, 20), g, 0), "lwarx: not handled");
	CHECK(!excskip_access(X(3, 4, 5, 266), g, 0), "add: not handled");
	CHECK(!excskip_access(0x4e800020u, g, 0), "blr: not handled");
	CHECK(!memcmp(c, g, sizeof c), "registers untouched after the refusals"); }

	printf(fails ? "%d FAILED\n" : "all passed\n", fails);
	return fails ? 1 : 0;
}

/* Surviving a bad guest memory access.
 *
 * The PS1 core runs the game as PowerPC code (Lightrec) that reads and writes the emulated memory directly,
 * without checking the address.  When a game (or a cheat that corrupts it) uses a pointer that is not memory on a
 * PS1, such as 0x712000B4, the host address is unmapped and the whole app dies with a DSI exception.  A real PS1
 * would raise a bus error that most games do not handle either; the app can do better than closing: the load
 * gives 0 (an unmapped read is harmless, 0 is a null pointer, and a null pointer is real RAM), the store is dropped.
 *
 * excskip_access() looks at the instruction that faulted.  If it is a plain integer load or store it fixes the
 * registers the way the instruction would have, and returns 1: the caller then continues at the next instruction.
 * Anything else returns 0 and nothing is touched. */
#ifndef WIIU_EXCSKIP_H
#define WIIU_EXCSKIP_H

static inline int excskip_access(unsigned in, unsigned *gpr, unsigned dar)
{
	unsigned op = in >> 26, rt = (in >> 21) & 31, ra = (in >> 16) & 31;
	int load = 0, store = 0, update = 0;

	switch (op) {
	case 32: case 34: case 40: case 42:                   /* lwz lbz lhz lha */
		load = 1; break;
	case 33: case 35: case 41: case 43:                   /* lwzu lbzu lhzu lhau */
		load = update = 1; break;
	case 36: case 38: case 44:                            /* stw stb sth */
		store = 1; break;
	case 37: case 39: case 45:                            /* stwu stbu sthu */
		store = update = 1; break;
	case 31:
		switch ((in >> 1) & 0x3ff) {
		case 23: case 87: case 279: case 343: case 534: case 790:   /* lwzx lbzx lhzx lhax lwbrx lhbrx */
			load = 1; break;
		case 55: case 119: case 311: case 375:                      /* lwzux lbzux lhzux lhaux */
			load = update = 1; break;
		case 151: case 215: case 407: case 662: case 918:           /* stwx stbx sthx stwbrx sthbrx */
			store = 1; break;
		case 183: case 247: case 439:                               /* stwux stbux sthux */
			store = update = 1; break;
		}
		break;
	}
	if (!load && !store) return 0;
	if (load) gpr[rt] = 0;
	if (update && ra) gpr[ra] = dar;        /* the update forms put the address in rA (the real access never ran) */
	return 1;
}

#endif

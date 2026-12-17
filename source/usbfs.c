/*
 * WiiUStation - USB drive (FAT32) support.
 *
 * The Wii U only mounts its own format (WFS) for USB drives, so a FAT32 drive shows up as a "raw" storage.  The
 * Aroma environment gives homebrew raw access to it (libmocha), and libfat turns the sectors into files:
 * the drive becomes the device "usb:", used with the normal file functions (fopen, opendir...).  Read only
 * in practice: the app never writes to it.
 *
 * Two drives at once: the console has two raw USB slots (/dev/usb01, /dev/usb02).  libmocha's own disc interface
 * opens only the first one that works, so the raw access is done here, one interface per slot.  The first FAT32
 * drive found is "usb:", the second one "usb2:".
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <coreinit/ios.h>
#include <coreinit/filesystem_fsa.h>
#include <mocha/mocha.h>
#include <mocha/fsa.h>
#include <mocha/disc_interface.h>
#include "libfat/fat.h"
#include "platform.h"

#define NSLOTS 2
static const char *const RAW_DEV[NSLOTS] = { "/dev/usb01", "/dev/usb02" };
static const char *const MOUNT_NAME[NSLOTS] = { "usb", "usb2" };

static int mochaOk, noneLogged, mountedCount;
static int notFat[NSLOTS];                     /* the slot holds a drive that is not FAT32: it is not opened again */
static FSAClientHandle fsa = -1;               /* one /dev/fsa client, shared by the raw handles */
static int32_t rawFd[NSLOTS] = { -1, -1 };     /* the open raw device of each slot */
static int slotDrive[NSLOTS] = { -1, -1 };     /* the drive (0 = "usb:", 1 = "usb2:") the slot is mounted as, or -1 */
static int driveSlot[NSLOTS] = { -1, -1 };

/* ---- the raw disc interface of one slot (libfat gets no context pointer, so one set of functions per slot) ---- */
static bool raw_startup(int s)
{
	if (rawFd[s] >= 0) return true;
	if (fsa < 0) {
		IOSHandle h = IOS_Open("/dev/fsa", IOS_OPEN_READWRITE);
		if (h < 0) return false;
		if (Mocha_UnlockFSClientEx(h) != MOCHA_RESULT_SUCCESS) { IOS_Close(h); return false; }
		fsa = h;
	}
	int32_t fd = -1;
	if (FSAEx_RawOpenEx(fsa, RAW_DEV[s], &fd) < 0 || fd < 0) return false;
	rawFd[s] = fd;
	return true;
}
static bool raw_inserted(int s) { return rawFd[s] >= 0; }
static bool raw_read(int s, uint32_t sector, uint32_t n, void *buf)
{
	if (fsa < 0 || rawFd[s] < 0) return false;
	return FSAEx_RawReadEx(fsa, buf, 512, n, sector, rawFd[s]) >= 0;
}
static bool raw_shutdown(int s)
{
	if (rawFd[s] >= 0 && fsa >= 0) FSAEx_RawCloseEx(fsa, rawFd[s]);
	rawFd[s] = -1;
	return true;
}
static bool raw_write(uint32_t sector, uint32_t n, const void *buf) { (void)sector; (void)n; (void)buf; return false; }   /* read only */
static bool raw_clear(void) { return true; }

#define SLOT_FUNCS(S) \
	static bool st##S(void) { return raw_startup(S); } \
	static bool in##S(void) { return raw_inserted(S); } \
	static bool rd##S(uint32_t a, uint32_t n, void *b) { return raw_read(S, a, n, b); } \
	static bool sh##S(void) { return raw_shutdown(S); } \
	static const DISC_INTERFACE iface##S = { DEVICE_TYPE_WII_U_USB, FEATURE_MEDIUM_CANREAD | FEATURE_WII_U_USB, st##S, in##S, rd##S, raw_write, raw_clear, sh##S };
SLOT_FUNCS(0)
SLOT_FUNCS(1)
static const DISC_INTERFACE *const IFACE[NSLOTS] = { &iface0, &iface1 };

static int mount_slot(int s, int drive)
{
	const DISC_INTERFACE *d = IFACE[s];
	if (!d->startup() || !d->isInserted()) { d->shutdown(); return 0; }
	if (!fatMount(MOUNT_NAME[drive], d, 0, 32, 64)) {
		wlog("usb: %s is not FAT32 (or has no FAT partition): ignored until the app restarts", RAW_DEV[s]);
		notFat[s] = 1;
		d->shutdown();
		return 0;
	}
	slotDrive[s] = drive;
	driveSlot[drive] = s;
	mountedCount++;
	char label[16] = "", root[16];
	fatGetVolumeLabel(MOUNT_NAME[drive], label);
	snprintf(root, sizeof(root), "%s:/", MOUNT_NAME[drive]);
	int n = 0;
	DIR *dir = opendir(root);
	if (dir) { while (readdir(dir)) n++; closedir(dir); }
	wlog("usb: %s mounted as %s (volume '%s', %d entries in the root)", RAW_DEV[s], root, label, n);
	return 1;
}

/* mounts every FAT32 drive that is not mounted yet; returns how many drives are mounted */
int usbfs_mount(void)
{
	if (mountedCount >= NSLOTS) return mountedCount;
	if (!mochaOk) {
		MochaUtilsStatus st = Mocha_InitLibrary();
		if (st != MOCHA_RESULT_SUCCESS) { if (!noneLogged) { noneLogged = 1; wlog("usb: libmocha not available (%s)", Mocha_GetStatusStr(st)); } return 0; }
		mochaOk = 1;
	}
	for (int s = 0; s < NSLOTS; s++) {
		if (slotDrive[s] >= 0 || notFat[s]) continue;     /* a drive that is not FAT32 is left alone */
		int drive = driveSlot[0] < 0 ? 0 : driveSlot[1] < 0 ? 1 : -1;
		if (drive < 0) break;
		mount_slot(s, drive);
	}
	if (!mountedCount && !noneLogged) { noneLogged = 1; wlog("usb: no FAT32 USB drive found"); }
	return mountedCount;
}

/* A drive that was unplugged is dropped (its device is closed and unmounted), one that was plugged in is mounted.
 * One 512-byte read per mounted drive, so it is cheap; called when the game list is opened, not every frame.
 * Returns 1 when the set of drives changed. */
int usbfs_refresh(void)
{
	static uint8_t probe[512] __attribute__((aligned(64)));
	int changed = 0;
	for (int s = 0; s < NSLOTS; s++) {
		if (slotDrive[s] < 0) continue;
		if (IFACE[s]->readSectors(0, 1, probe)) continue;
		wlog("usb: %s was removed (%s:)", RAW_DEV[s], MOUNT_NAME[slotDrive[s]]);
		fatUnmount(MOUNT_NAME[slotDrive[s]]);
		driveSlot[slotDrive[s]] = -1;
		slotDrive[s] = -1;
		IFACE[s]->shutdown();
		mountedCount--;
		changed = 1;
	}
	if (mountedCount < NSLOTS) {
		int before = mountedCount;
		usbfs_mount();
		if (mountedCount != before) changed = 1;
	}
	return changed;
}

int usbfs_mounted(void) { return mountedCount; }

int usbfs_count(void) { return mountedCount; }

/* is the drive 0 ("usb:") / 1 ("usb2:") there? */
int usbfs_drive_mounted(int drive) { return drive >= 0 && drive < NSLOTS && driveSlot[drive] >= 0; }

void usbfs_unmount(void)
{
	for (int s = 0; s < NSLOTS; s++) {
		if (slotDrive[s] >= 0) {
			fatUnmount(MOUNT_NAME[slotDrive[s]]);
			driveSlot[slotDrive[s]] = -1;
			slotDrive[s] = -1;
		}
		IFACE[s]->shutdown();
	}
	mountedCount = 0;
	notFat[0] = notFat[1] = 0;
	if (fsa >= 0) { IOS_Close(fsa); fsa = -1; }
	if (mochaOk) { Mocha_DeInitLibrary(); mochaOk = 0; }
}

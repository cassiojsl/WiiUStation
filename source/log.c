/*
 * WiiUStation - log file: sd:/wiiu/apps/WiiUStation/log.txt
 *
 * What happened, to understand a problem afterwards: start and exit, games
 * loaded or not (and why), write errors, update and download failures,
 * warnings from the core. Every line is written at once, so it survives a
 * crash; a run that ended without a clean exit is reported by the next one.
 * The file is kept small: past 256 KB it becomes log.old.txt.
 */
#include <SDL2/SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "platform.h"

#define LOG_FILE   WIIU_APP_DIR "/log.txt"
#define LOG_OLD    WIIU_APP_DIR "/log.old.txt"
#define RUN_FLAG   WIIU_APP_DIR "/running.flag"
#define LOG_MAX    (256 * 1024)
#ifdef WIIU_DEV
#define LINES_MAX  4000                    /* dev build: the beat (a line every 2 s) and the slow lines need room */
#else
#define LINES_MAX  500                     /* per run: routine lines (sound, slow stretches, alive) */
#endif
#define IMPORTANT_MAX 1500                 /* per run: loads, errors, sessions, exits are always kept */

static FILE *lf;
static SDL_mutex *lock;
/* while a game runs nothing is written to the card: the lines wait here and are written when it closes
 * (a game streaming from the disc and the app writing to the same card at the same time is what we avoid) */
#define HOLD_MAX (64 * 1024)
static char *holdBuf;
static size_t holdLen;
static int hold, holdDropped;
static int lines, important;
static char last[400];

void wlog(const char *fmt, ...)
{
	char b[400];
	if (!lf) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	b[strcspn(b, "\r\n")] = 0;
	if (!b[0]) return;
	if (lock) SDL_LockMutex(lock);
	/* what matters when something went wrong is never dropped: only the
	 * routine lines (sound state, slow stretches, alive) have a limit */
	int routine = !strncmp(b, "spu ", 4) || !strncmp(b, "slow:", 5) || !strncmp(b, "alive", 5) || !strncmp(b, "cd:", 3);
#ifdef WIIU_DEV
	routine = routine || !strncmp(b, "beat ", 5) || !strncmp(b, "spike:", 6) || !strncmp(b, "slow+:", 6);
#endif
	int room = routine ? lines < LINES_MAX : important < IMPORTANT_MAX;
	if (strcmp(b, last) && room) {                    /* no repeats, no floods */
		time_t now = time(NULL);
		struct tm *tm = localtime(&now);
		char ts[16] = "--:--:--";
		if (tm) strftime(ts, sizeof(ts), "%H:%M:%S", tm);
		if (hold && holdBuf) {
			int k = snprintf(holdBuf + holdLen, HOLD_MAX - holdLen, "[%s] %s\n", ts, b);
			if (k > 0 && holdLen + (size_t)k < HOLD_MAX) holdLen += (size_t)k;
			else { holdBuf[holdLen] = 0; holdDropped++; }
		} else {
			fprintf(lf, "[%s] %s\n", ts, b);
		}
		if (routine) {
			if (++lines == LINES_MAX && !hold) fprintf(lf, "(more routine lines in this run are not logged)\n");
		} else {
			important++;
		}
		if (!hold) fflush(lf);
		snprintf(last, sizeof(last), "%s", b);
	}
	if (lock) SDL_UnlockMutex(lock);
}

#ifdef WIIU_DEV
/* dev build: writes the held lines to the card now and keeps holding (called about once a second by the
 * watchdog thread, never by the game's own threads). Never waits for the lock: if a thread is writing, the
 * next call does it. */
void wlog_checkpoint(void)
{
	if (!lock || SDL_TryLockMutex(lock) != 0) return;
	if (hold && holdBuf && holdLen && lf) {
		fwrite(holdBuf, 1, holdLen, lf);
		fflush(lf);
		holdLen = 0;
	}
	SDL_UnlockMutex(lock);
}
#endif

/* on: the lines wait in memory (a game is running); off: they are written now */
void wlog_hold(int on)
{
	if (lock) SDL_LockMutex(lock);
	if (on) {
		if (!holdBuf) holdBuf = malloc(HOLD_MAX);
		holdLen = 0;
		holdDropped = 0;
		hold = holdBuf != NULL;
	} else if (hold) {
		hold = 0;
		if (lf && holdLen) fwrite(holdBuf, 1, holdLen, lf);
		if (lf && holdDropped) fprintf(lf, "(%d lines of this game were not kept: too many)\n", holdDropped);
		if (lf) fflush(lf);
		holdLen = 0;
	}
	if (lock) SDL_UnlockMutex(lock);
}

void wlog_init(void)
{
	struct stat st;
	wiiu_mkdirs(WIIU_APP_DIR);
	if (stat(LOG_FILE, &st) == 0 && st.st_size > LOG_MAX) {
		remove(LOG_OLD);
		rename(LOG_FILE, LOG_OLD);
	}
	int crashed = stat(RUN_FLAG, &st) == 0;
	char was[420] = "";
	if (crashed) {                       /* what the previous run was doing */
		FILE *rf = fopen(RUN_FLAG, "r");
		if (rf) {
			if (fgets(was, sizeof(was), rf)) was[strcspn(was, "\r\n")] = 0;
			fclose(rf);
		}
	}
	lf = fopen(LOG_FILE, "a");
	if (!lf) return;
	lock = SDL_CreateMutex();
	time_t now = time(NULL);
	struct tm *tm = localtime(&now);
	char date[32] = "";
	if (tm) strftime(date, sizeof(date), "%Y-%m-%d", tm);
	fprintf(lf, "\n===== WiiUStation %s - %s =====\n", app_version(), date);
	fflush(lf);
	if (crashed) {
		if (strncmp(was, "playing ", 8) == 0) {
			wlog("the previous run did not end normally (crash or power off) while %s", was);
			wlog("(that was the last state it saved: the freeze or crash came right after it)");
		}
		else wlog("the previous run did not end normally (crash or power off)");
	}
	FILE *f = fopen(RUN_FLAG, "w");
	if (f) { fputs("running\n", f); fclose(f); }
}

/* what the app is doing now, kept in the run flag: if the app dies, the next
 * start says what it was doing (the game name, or "" for the menu) */
void wlog_activity(const char *what)
{
	FILE *f = fopen(RUN_FLAG, "w");
	if (!f) return;
	fprintf(f, "%s\n", what && what[0] ? what : "running");
	fclose(f);
}

void wlog_exit(void)
{
	wlog_hold(0);
	wlog("exit");
	remove(RUN_FLAG);
	if (lf) { fclose(lf); lf = NULL; }
}

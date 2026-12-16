/*
 * WiiUStation - standalone PlayStation emulator for the Wii U (Aroma),
 * built on the PCSX-ReARMed core.
 */
#ifndef WIIUSTATION_PLATFORM_H
#define WIIUSTATION_PLATFORM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SD card layout ----
 *   sd:/wiiu/apps/WiiUStation.wuhb      the app
 *   sd:/wiiu/apps/WiiUStation/{games,bios,saves,states,covers,bezels,...}
 * (versions 1.0.0 and 1.0.1 kept the data folder at sd:/WiiUStation; it is
 * moved back on the first start, see app_folder_move in main.c)
 */
#ifndef WIIU_SD_ROOT
#define WIIU_SD_ROOT     "fs:/vol/external01"
#endif
#define WIIU_APP_DIR     WIIU_SD_ROOT "/wiiu/apps/WiiUStation"
#define WIIU_PREV_APP_DIR WIIU_SD_ROOT "/WiiUStation"
#define WIIU_ISO_DIR     WIIU_APP_DIR "/games"
#define WIIU_BIOS_DIR    WIIU_APP_DIR "/bios"
#define WIIU_SAVE_DIR    WIIU_APP_DIR "/saves"
#define WIIU_STATE_DIR   WIIU_APP_DIR "/states"
#define WIIU_COVER_DIR   WIIU_APP_DIR "/covers"
#define WIIU_BEZEL_DIR   WIIU_APP_DIR "/bezels"
#define WIIU_CONFIG_FILE WIIU_APP_DIR "/settings.cfg"

int wiiu_mkdirs(const char *path);

/* ---- settings ---- */
/* ZOOM: 4:3 with the black borders the game itself draws cropped away */
enum { WIIU_ASPECT_4_3 = 0, WIIU_ASPECT_STRETCH, WIIU_ASPECT_INTEGER, WIIU_ASPECT_ZOOM };   /* ZOOM: 4:3 with the zoom locked at 110% */
/* values are stored in settings.cfg: keep the first three as they were */
enum { BEZEL_OFF = 0, BEZEL_AMBIENT, BEZEL_CUSTOM,
       BEZEL_TV, BEZEL_GREY, BEZEL_CARBON, BEZEL_SYNTHWAVE, BEZEL_WOOD,
       BEZEL_WHITE, BEZEL_SPACE,
       BEZEL_TUBETV, BEZEL_CLASSICTV, BEZEL_PIXELSKY, BEZEL_PIXELCITY, BEZEL_PIXELCASTLE,
       BEZEL_SHADOW,      /* solid background (colour from bezel_bg), small soft shadow around the picture */
       BEZEL_GAME,        /* the game's own bezel from The Bezel Project (downloaded the first time) */
       BEZEL_COUNT };
const char *bezel_name(int b);   /* "Retro TV", ... */
int bezel_next(int b, int dir);  /* menu order */
enum { WIIU_FILTER_LINEAR = 0, WIIU_FILTER_NEAREST, WIIU_FILTER_SHARP_BILINEAR };
/* screen effects drawn on top of the filter */
enum { FX_OFF = 0, FX_CURVE, FX_LCD, FX_GLOW, FX_COUNT };

/* hotkeys: hold the modifier (hk[HK_MOD]) and press the action's button */
enum { HK_MOD = 0, HK_SAVE, HK_LOAD, HK_SLOTUP, HK_SLOTDOWN, HK_SHOT, HK_FFWD, HK_PAUSE, HK_RESET, HK_COUNT };
const char *hotkey_name(int i);
const char *button_name(int bit);       /* "A", "ZL", "None" for -1 ... */

/* what the GamePad screen shows during a game */
enum { DRC_MIRROR = 0, DRC_ONLY, DRC_TV_ONLY, DRC_PANEL, DRC_COUNT };
/* control panel buttons (DRC_PANEL): hotkey actions, plus the menu */
#define PANEL_MENU HK_COUNT

/* controller types */
enum { PAD_AUTO = -1, PAD_DIGITAL = 0, PAD_DUALSHOCK, PAD_NEGCON, PAD_MOUSE, PAD_GUNCON, PAD_JUSTIFIER, PAD_COUNT };
const char *pad_type_name(int t);        /* PAD_AUTO shows what it picked */
int  emu_touch_is_input(void);           /* 1: GamePad touch is the gun / mouse */

/* interface language */
enum { LANG_AUTO = -1, LANG_EN = 0, LANG_PT, LANG_ES, LANG_FR, LANG_DE, LANG_IT, LANG_NL, LANG_RU, LANG_JA, LANG_COUNT };
const char *lang_name(int lang);        /* in its own language */
int  lang_system(void);                  /* the Wii U's language */
int  lang_current(void);                 /* the one in use */
const char *tr(const char *en);          /* translated text (lang.c) */

enum { THEME_BLUE, THEME_PURPLE, THEME_PINK, THEME_RED, THEME_ORANGE, THEME_GOLD, THEME_GREEN, THEME_TEAL, THEME_GRAPHITE, THEME_COUNT };

typedef struct {
	int dynarec;        /* Lightrec */
	int gpu_thread;     /* render on core 2 */
	int spu_thread;     /* mix on core 0 */
	int frameskip;      /* 0 off, 1 auto */
	int show_fps;
	int aspect;
	int zoom;            /* picture zoom from the centre, in % (100 = none) */
	int stretch_w, stretch_h;   /* picture width / height, in % (100 = the normal shape) */
	int pos_x, pos_y;    /* picture shift, in 4 px steps of the 1280x720 screen */
	int filter;
	int scanlines;
	int crt;            /* CRT aperture-grille mask */
	int fx;             /* FX_* */
	int vsync;          /* wait for the screen refresh (no tearing) */
	int widescreen;     /* 16:9 with the game's widescreen code (per game) */
	int gyroaim;        /* light gun aimed by turning the GamePad */
	int drc;            /* DRC_*: GamePad screen during a game */
	int reverb;         /* SPU reverb (costs CPU) */
	int dithering;      /* 0 off, 1 on, 2 force */
	int bios_hle;       /* 1 = always HLE */
	int bootlogo;       /* show BIOS boot logo */
	int analog;         /* player 1 controller: PAD_* */
	int analog2;        /* players 2+: PAD_DIGITAL, PAD_DUALSHOCK or PAD_NEGCON */
	int aimx, aimy;     /* Wii Remote light gun aim correction, 1 = 1% of the picture */
	int deadzone;       /* analog stick dead zone, in 5% steps */
	int multitap;       /* 4 players on port 1 */
	int tex565;         /* 16-bit picture sent to the screen without converting it */
	int menumusic;      /* soft background music in the menus */
	int hires_fast;     /* 640x480 frames: 0 full, 1 half the lines when slow (auto), 2 always */
	int p1first;        /* player 1: 0 the GamePad (when on), 1 the first Pro/Classic/Wii Remote */
	int padsleep;       /* controllers turn off after: 0 never, 1..5 = 5/10/15/30/60 minutes without input */
	int pointer;        /* Wii Remote pointer in the menu: 0 off, 1 GamePad sensor bar, 2 TV sensor bar */
	int wmap[16];       /* PSX button <- Wii Remote/Nunchuk button (WR_*), -1 none */
	int region;         /* 0 auto, 1 NTSC, 2 PAL */
	int resume;         /* offer to continue where you left off */
	int ffwd;           /* fast forward: 0 off, 1 hold R3, 2 toggle R3, 3 hold ZL+ZR */
	int ffspeed;        /* 2..4x */
	int rumble;
	int audio;
	int bezel;          /* BEZEL_* */
	int bezel_bg;       /* background colour of the Solid frame border (0..7, 8 = automatic from the theme) */
	int bezel_grad;     /* 1: the background fades from that colour to a darker one at the bottom */
	int bg_anim;        /* menu background animation: 0 shapes, 1 waves, 2 snow, (3 neon grid and 4 removed), 5 off */
	int lang;           /* LANG_*, LANG_AUTO = follow the Wii U */
	int sort;           /* game list: 0 name, 1 last played, 2 most played */
	int regionf;        /* game list: 0 all, 1 USA, 2 Europe, 3 Japan, 4 favourites, 5+ a collection */
	int theme;          /* menu colours (THEME_*) */
	int menusfx;        /* menu sounds: 0 off, 1 classic, 2 soft, 3 retro, 4 crystal, 5 marimba, 6 click */
	int autostart;      /* open the last game when the app starts */
	int autofix;        /* apply the built-in fixes for known games */
	int cover3d;        /* covers: 0 = 2D front, 1 = 3D box */
	int view;           /* game browser: 0 grid, 1 list, 2 compact, 3 shelf, 4 carousel */
	int core[32];       /* extra PCSX-ReARMed options, see core_opt_* */
	int hk[HK_COUNT];   /* hotkeys: WIIU_BTN bit index, -1 = none; hk[0] = modifier */
	int map[16];        /* PSX button (RETRO_DEVICE_ID_JOYPAD_*) -> WIIU_BTN bit index */
	char games_dir[256];  /* folder the game browser opens (on the SD card) */
	char games_dir_usb[256]; /* the same on the USB drive ("usb:" is its root) */
	char games_dir_usb2[256];/* and on a second USB drive ("usb2:") */
	int usb2_use;         /* the second drive's folder is chosen (0 = skipped: only the first drive is used) */
	int games_src;        /* where the games are: 0 SD, 1 USB, 2 both */
	int cheat_warned;     /* 1 once the first-time cheats warning was accepted */
	int games_chosen;     /* 1 once the user chose the games folder (until then the home screen asks) */
	/* development build only (make DEV=1): the Dev section of Settings. Kept LAST, so the fields above sit at
	 * the same place in both kinds of build. */
#ifdef WIIU_DEV
	int dev_livelog;    /* write the game's log lines to the card every second, not when the game closes */
	int dev_beat;       /* a line every 2 s: frames, stage, PS1 state, memory (needs the live log to survive a freeze) */
	int dev_slow;       /* no limit on the "slow" lines, plus a line for every frame that took too long */
	int dev_threads;    /* when the watchdog reports a freeze, also where every thread is */
#endif
} wiiu_settings;

extern wiiu_settings cfg;
void settings_load(void);
int  settings_save(void);
void settings_reset_all(void);       /* every setting back to its default (the games folder stays) */
/* per-game settings: game_key = game ID or file name */
void settings_enter_game(const char *game_key);  /* global + overrides */
void settings_leave_game(void);                  /* back to global */
int  settings_game_scope(void);                  /* 1 if editing this game's file */
int  settings_set_game_scope(int on);            /* create / delete the file */

/* extra core options shown in Advanced (main.c) */
int  core_opt_count(void);
const char *core_opt_label(int i);
const char *core_opt_value(int i);     /* current value, as shown */
const char *core_opt_section(int i);   /* first option of a group: its title */
const char *core_opt_help(int i);
void core_opt_cycle(int i, int dir);

/* ---- video (video.c) ---- */
int  video_init(void);
void video_shutdown(void);
void *video_renderer(void);
void video_set_pixel_format(int fmt);  /* RETRO_PIXEL_FORMAT_* */
void video_upload(const void *data, unsigned w, unsigned h, size_t pitch);
void video_draw_game(int dim);
void video_present(void);
void video_osd(const char *msg);
void video_toast(const char *title, const char *line, const char *icon);
void video_ach_toast(const char *title, const char *line, const char *icon, int chime, const char *osd);   /* shown with its icon, sound and line once the icon is there (4 s at most) */   /* a card with an icon (an achievement), on the picture for a few seconds */
void video_set_fps(int fps, int target);  /* shown when Show FPS is on */
void video_set_game_id(const char *id);
/* screen point (1280x720) -> game frame, -32767..32767; 0 when outside the picture */
int  video_screen_to_game(int sx, int sy, int *gx, int *gy);
int  video_pos_limit(int vertical);      /* how far "Move the picture" may go now (4 px units), 0 = left/right, 1 = up/down */
void video_set_widescreen(int on);
void video_set_crosshair(int on, int gx, int gy);   /* game coords -32767..32767 */
void video_set_crosshair2(int on, int gx, int gy);  /* player 2's gun */
void video_fade_in(void);
void video_set_ingame(int ingame);
void video_set_vsync(int on);
double video_take_conv_ms(void);
void video_set_timing(double emu, double conv, double draw, double wait, int vsync);
void *video_preview(void);              /* SDL_Texture* of the game with the picture settings */
void video_lang_changed(void);           /* drop cached translated labels */        /* screens follow cfg.drc only in a game */
int  video_screen_modes_ok(void);         /* 0 if TV / GamePad can't be split */
int  video_panel_hit(int x, int y);       /* control panel button at a touch, or -1 */
void video_panel_state(int slot, int ff, int paused, const char *game);
/* save the last game frame as PNG; width 0 = full size, else scaled */
int  video_save_frame(const char *path, int width);
void *video_open_font(int size);       /* TTF_Font* (system font) */

/* events: 0 when the app must quit (HOME Menu -> Close) */
int  pump_events(void);
/* system keyboard: begin, poll (1 = confirmed, -1 = cancelled, 0 = typing) */
void video_text_begin(void);
int  video_text_poll(char *buf, size_t n);
int  video_text_active(void);
int  video_text_shown(void);
int  video_text_typing(void);
void video_text_end(void);
extern volatile int wiiu_quit;

/* ---- audio (audio.c) ---- */
int  audio_init(double rate);
void audio_shutdown(void);
void audio_pause(int pause);
void audio_prime(void);                  /* a buffer of silence at the target level (start of a session) */
void audio_route(int tv, int drc);       /* which screens play the sound */
void audio_push(const int16_t *frames, size_t count);
size_t audio_queued_frames(void);
size_t audio_target_frames(void);
/* menu sounds */
enum { SFX_MOVE, SFX_OK, SFX_BACK, SFX_ERROR, SFX_INTRO, SFX_ACH, SFX_COUNT };
void sfx_prepare(void);
void sfx_play(int id);
void audio_music(int on);              /* the menu music on or off (fades) */
void audio_ach_chime(void);            /* the chime of an earned achievement, mixed over the game's sound */

/* ---- input (input.c) ---- */
enum {
	WIIU_BTN_A      = 1 << 0,
	WIIU_BTN_B      = 1 << 1,
	WIIU_BTN_X      = 1 << 2,
	WIIU_BTN_Y      = 1 << 3,
	WIIU_BTN_UP     = 1 << 4,
	WIIU_BTN_DOWN   = 1 << 5,
	WIIU_BTN_LEFT   = 1 << 6,
	WIIU_BTN_RIGHT  = 1 << 7,
	WIIU_BTN_L      = 1 << 8,
	WIIU_BTN_R      = 1 << 9,
	WIIU_BTN_ZL     = 1 << 10,
	WIIU_BTN_ZR     = 1 << 11,
	WIIU_BTN_PLUS   = 1 << 12,
	WIIU_BTN_MINUS  = 1 << 13,
	WIIU_BTN_STICKL = 1 << 14,
	WIIU_BTN_STICKR = 1 << 15,
	WIIU_BTN_TOUCH  = 1 << 16,
	WIIU_BTN_HOME   = 1 << 17,
};

/* Wii Remote (+ Nunchuk) buttons, as the player holds it: the d-pad names the
 * direction in the game whatever way the remote is held */
enum {
	WR_1, WR_2, WR_A, WR_B, WR_PLUS, WR_MINUS,
	WR_UP, WR_DOWN, WR_LEFT, WR_RIGHT,
	WR_C, WR_Z, WR_SUP, WR_SDOWN, WR_SLEFT, WR_SRIGHT,
	WR_COUNT
};
enum { PADKIND_GAMEPAD, PADKIND_PRO, PADKIND_CLASSIC, PADKIND_REMOTE, PADKIND_NUNCHUK };

typedef struct {
	int connected;
	int kind;                /* PADKIND_* */
	uint32_t wraw;           /* Wii Remote family: WR_* bits (1 << WR_x) */
	int ptr_valid;           /* Wii Remote pointing at the screen */
	float ptr_x, ptr_y;      /* menu pixels (1280x720) */
	int ir_valid;            /* in a light gun game: the remote sees the sensor bar */
	float ir_x, ir_y;        /* where it points, 1280x720 */
	uint32_t held;
	uint32_t pressed;
	float lx, ly, rx, ry;    /* -1..1, +y = up */
	int touch_x, touch_y;
	float gyro_x, gyro_y;     /* GamePad turn speed, 1.0 = 360 degrees per second */
	int battery;              /* GamePad battery as reported by VPAD (0..6) */
} wiiu_pad_state;

#define WIIU_MAX_PADS 5          /* 0 = GamePad, 1..4 = Pro/Classic/Remote */
void wiiu_input_init(void);
void wiiu_input_shutdown(void);
void wiiu_input_update(void);
const wiiu_pad_state *wiiu_input_get(int idx);
uint32_t wiiu_input_menu_pressed(void);
uint32_t wiiu_input_menu_held(void);
void wiiu_input_rumble(int idx, int on);
void wiiu_input_reset_hotkey(void);
void wiiu_input_sensor_bar(int mode);   /* 0 off, 1 GamePad, 2 TV */
void wiiu_input_gun(int on);             /* light gun game: the Wii Remote aims (sensor bar on) */
void wiiu_input_autosleep(int setting);   /* Wii Remote / Pro Controller inactivity timeout (cfg.padsleep) */
void wiiu_input_pointer_menu(int on);   /* the Wii Remote pointer works in the menu only */
void wiiu_home_button_ingame(int ingame);

/* ---- JIT (jit.c) ---- */
int  jit_available(void);

/* ---- emulator (main.c) ---- */
int  emu_load_game(const char *path);
void emu_background_save(void);          /* before the HOME Menu */
int  emu_ppf_active(void);
/* play time, by game key (file name without folder, extension, disc tag) */
long emu_playtime(const char *key, long long *lastPlayed);
void emu_playtime_reset(const char *key);
int  emu_widescreen_active(void);
int  wiiu_battery(void);                 /* GamePad battery 0..6, -1 unknown */
int  emu_load_game_disc(const char *m3u, int index, const char *disc_path);
void emu_unload_game(void);
int  emu_game_loaded(void);
const char *emu_game_path(void);
int  emu_recent_count(void);
const char *emu_recent(int i);   /* full path, newest first */
const char *emu_game_name(void);
void emu_reset(void);
int  emu_state_save(int slot);
int  emu_state_load(int slot);      /* slot -1 = automatic resume state */
int  emu_state_exists(int slot);
void emu_state_thumb(int slot, char *out, size_t n);
long long emu_state_time(int slot);   /* mtime, 0 = empty */
int  emu_screenshot(void);
int  emu_player_count(void);
int  emu_cheat_count(void);
int  emu_cheats_downloading(void);        /* 1 while the cheat file is being fetched */
void emu_cheats_poll(void);              /* load them once downloaded */
const char *emu_cheat_name(int i);
int  emu_cheat_enabled(int i);
void emu_cheat_toggle(int i);
int  emu_fav_is(const char *path);
void emu_fav_toggle(const char *path);
/* collections: named lists of games (by file name) */
int  emu_coll_count(void);
const char *emu_coll_name(int i);
int  emu_coll_has(const char *coll, const char *path);
void emu_coll_toggle(const char *coll, const char *path);
int  emu_disk_count(void);
int  emu_disk_index(void);
int  emu_disk_set(int index);
int  emu_disk_append(const char *path);
void emu_apply_settings(void);
void emu_save_memcards(void);

/* ---- updates from GitHub releases (update.c) ---- */
const char *app_version(void);
int  net_download(const char *url, const char *path);   /* 1 ok, -1 404, 0 failed */
void update_check_background(void);
const char *update_error(void);
void wlog(const char *fmt, ...);        /* log.txt */
void wlog_init(void);
void wlog_activity(const char *what);   /* kept for the next start if the app dies */
#ifdef WIIU_DEV
void wlog_checkpoint(void);              /* writes the lines held while a game runs (they stay held) */
#endif
void wlog_hold(int on);                 /* 1: log lines wait in memory (a game runs), 0: written now */
int  emu_running_now(void);             /* a game is running (frames in the last half second) */
void audio_take_stats(unsigned *underruns, unsigned *drops);
void wlog_exit(void);

/* RetroAchievements (ra.c): softcore, through rcheevos */
void ra_init(void);
void ra_shutdown(void);
void ra_login(const char *user, const char *pass);   /* the password is only used to get a token */
void ra_logout(void);
int  ra_logged_in(void);
const char *ra_user(void);
unsigned ra_score(void);
const char *ra_status(void);          /* "..." while working, an error text, or the user name */
int  ra_has_saved_login(void);
int  ra_game_state(void);             /* 0 none, 1 loading, 2 loaded, -1 not available for this game */
const char *ra_game_title(void);
void ra_poll(void);                   /* answers from the network, on the main thread */
void ra_game_begin(const char *path);
void ra_game_end(void);
void ra_frame(void);
void ra_reset(void);
typedef struct { char title[96]; char desc[240]; char progress[24]; char icon[192]; unsigned points, id; int unlocked; long long when; } ra_ach_t;   /* icon: the file on the card (may not be there yet); when: unlock time, the Wii U's local time (0 unknown) */
int  ra_achievements(ra_ach_t **out);   /* the loaded game's achievements (allocated: free it) */
void ra_game_summary(unsigned *unlocked, unsigned *total, unsigned *ptsUnlocked, unsigned *ptsTotal);
/* the player's progress in every PlayStation game (home screen): fetched in the background */
typedef struct { unsigned id, total, unlocked; char title[96]; char icon[192]; } ra_prog_t;
void ra_progress_fetch(void);
void ra_icon_needed(const char *path);   /* shown now but not on the card: downloaded next */
void *ra_icon_from_memory(const char *path);   /* an icon fetched while the game ran (SDL_Surface *), or NULL */
unsigned long ra_badges_size(void);  /* bytes the icon cache takes on the card */
void ra_badges_clear(void);          /* empties the icon cache (they are downloaded again when needed) */
void ra_icons_shown(void);          /* an achievements screen shows icons now: they are downloaded only then */
int  ra_progress_state(void);         /* 0 nothing asked, 1 loading, 2 ready, -1 failed */
const char *ra_progress_error(void);
int  ra_progress_get(const ra_prog_t **out);
int  ra_progress_busy(void);          /* a refresh is on its way */
int  ra_progress_version(void);       /* changes when the list or its names change */
void ra_game_ach_fetch(unsigned gameId);    /* one game's achievements and the player's unlocks (home screen) */
int  ra_game_ach_state(void);             /* 0 nothing, 1 loading, 2 ready, -1 failed */
int  ra_game_ach_get(ra_ach_t **out);     /* a copy (free it) */

extern volatile int app_exiting;       /* the app is closing: downloads stop, background threads leave */
int  net_perform(void *curl, int ownProgress);   /* curl_easy_perform that stops at once when the app closes */
void net_wait_idle(int maxMs);         /* wait (at most maxMs) for downloads in other threads to stop */

int usbfs_mount(void);       /* the FAT32 USB drives: the first is "usb:/", a second one "usb2:/" (returns how many are mounted) */
int usbfs_mounted(void);     /* how many USB drives are mounted (0 = none) */
int usbfs_count(void);
int usbfs_refresh(void);              /* drop unplugged drives, mount new ones; 1 when something changed (cheap: call when the list opens) */
int usbfs_drive_mounted(int drive);   /* drive 0 = "usb:", 1 = "usb2:" */
void usbfs_unmount(void);
const char *emu_load_error(void);      /* why the last game did not load */
void update_install_on_exit(void);   /* swap the file and restart when the app closes */
int update_pending(void);
int update_finish(void);             /* at exit: 1 = the new version is starting */
void update_cleanup(void);
const char *update_available(void);
int  update_check(char *tag, size_t tn, char *err, size_t en);
void wiiu_env_info(char *out, size_t n);   /* console and loader versions, for the log */
void update_cancel(void);          /* stop the running download */
double video_take_upd_ms(void);
void video_set_tex565(int on);       /* upload the 16-bit frame without converting it */
void video_set_halve(int on);        /* show every other line of a 640x480 frame */
int  video_game_width(void);
int  video_game_height(void);
const char *update_notes(void);     /* release text of the newest version found */   /* 1 newer, 0 current, -1 error */
int  update_start(void);
int  update_progress(float *frac);       /* 1 running, 2 installed, -1 failed */

/* ---- BIOS check (bios.c) ---- */
/* 1 known dump (region 1 USA, 2 Europe, 3 Japan, 0 other), 0 unknown, -1 not a BIOS */
int bios_identify(const char *path, char *model, size_t mn, char *version, size_t vn, int *region);

/* ---- memory cards (memcard.c) ---- */
#define MC_SIZE 131072
typedef struct {
	int first, blocks;           /* first block (1..15), blocks used */
	char fname[24];              /* name in the directory, e.g. BASLUS-00594... */
	char title[96];              /* title from the save, as ASCII */
	uint32_t icon[256];          /* 16x16 ARGB, 0 = transparent (the first frame) */
	int frames;                  /* 1..3 animation frames of the icon */
	uint32_t anim[3][256];       /* the frames */
	uint8_t chain[15];           /* the blocks of the save, in order (1..15) */
} mc_save_t;
int  mc_load(const char *path, uint8_t *card);
int  mc_save(const char *path, const uint8_t *card);
int  mc_list(const uint8_t *card, mc_save_t *out, int max);
int  mc_free_blocks(const uint8_t *card);
void mc_delete(uint8_t *card, int first);
void mc_format(uint8_t *card);
int  emu_memcard_path(char *out, size_t n);   /* 1 while a game is loaded */

/* ---- covers (covers.c) ---- */
int   covers_detect_id(const char *path, char *out);   /* out: "SCUS-94244" */
int   net_download_file(const char *url, const char *path, long maxBytes);   /* 1 done, 0 failed, -1 not found */
int   covers_net_ready(void);                          /* the Wii U is on the network */

/* game details (release date, genre, developer...) from libretro-database's PlayStation DAT */
typedef struct {
	int year, month, day, users;
	char genre[96], developer[96], publisher[96], description[1500];
} gamedb_t;
int gamedb_present(void);                              /* the file was downloaded */
int gamedb_start(void);                                /* starts the download (a thread) */
int gamedb_progress(float *frac);                      /* 1 running, 2 done, -1 failed, 3 cancelled; *frac 0..1 */
void gamedb_cancel(void);
int gamedb_lookup(const char *serial, gamedb_t *out);  /* serial like "SCUS-94488"; 1 when found */
void  covers_set_loaded_id(const char *path, const char *cdromId);
void  covers_request(const char *id);
int   covers_status(const char *id);   /* 2 have, 1 downloading, 0 none */
void *covers_texture(void *renderer, const char *id, int *w, int *h);
void  covers_shutdown(void);
int   covers_have(const char *id);
int   covers_missing(const char *id);
int   net_status(void);                 /* 1 online, 0 offline, -1 not known yet */
void  covers_flush(void);              /* after changing 2D / 3D */
/* custom covers, by game key (file name without extension / disc tag) */
int   covers_custom_id(const char *gameKey, char *out);   /* 1 if there is one; out = "@..." */
int   covers_set_custom(const char *gameKey, const char *image);
void  covers_remove_custom(const char *gameKey);
int   covers_normalise_id(const char *in, char *out);
void  covers_remember_id(const char *path, const char *id);
const char *emu_game_id(void);

/* ---- menu (menu.c) ---- */
int  menu_run(void);   /* 1 = play, 0 = quit */

/* ---- game bezels (gamebezel.c): bezels from The Bezel Project, one per game ---- */
void  gbezel_set_game(const char *path);       /* a game was loaded: find (and download) its bezel */
void *gbezel_get(void *renderer, int *x, int *y, int *w, int *h);   /* the bezel texture and the window for the picture (1280x720), NULL if none */

#ifdef __cplusplus
}
#endif
#endif

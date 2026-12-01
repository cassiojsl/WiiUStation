/*
 * WiiUStation - audio output (SDL2 -> Wii U AX), 16-bit stereo.
 * The emulator thread pushes samples into a ring buffer; the SDL audio
 * callback drains it.  main.c paces emulation on the fill level
 * ("audio sync"), which keeps sound smooth and speed exact.
 */
#include <SDL2/SDL.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "platform.h"
#ifdef __WIIU__
#include <sndcore2/device.h>
#endif
static void route_apply(void);

#define RING_FRAMES 16384            /* stereo frames, power of two */
static int16_t ring[RING_FRAMES * 2];
static volatile uint32_t rpos, wpos; /* in frames */
static int opened;
static double outRate = 48000.0, inRate = 44100.0;
static double resamplePos;
static int16_t lastL, lastR;

/* ---- menu sound effects: synthesised once, mixed into the output ---- */
#define SFX_RATE 48000
static int16_t *sfxData[SFX_COUNT];
static int sfxLen[SFX_COUNT];
static const int16_t *volatile sfxPlay;
static volatile int sfxPos, sfxEnd;

/* the achievement chime: its own buffer and position, mixed over the game's sound (which keeps playing) */
static int16_t *achData;
static int achLen;
static volatile int achPos, achEnd;

static volatile unsigned audUnder, audDrop;   /* game sound: ring ran dry / was full (for the log) */
static volatile Uint32 audLastPush;
static int audInUnder;

void audio_take_stats(unsigned *underruns, unsigned *drops)
{
	*underruns = audUnder;
	*drops = audDrop;
	audUnder = audDrop = 0;
}

static void music_mix(float *l, float *r);

static void callback(void *ud, Uint8 *stream, int len)
{
	int16_t *out = (int16_t *)stream;
	int frames = len / 4;
	(void)ud;
	for (int i = 0; i < frames; i++) {
		if (rpos != wpos) {
			uint32_t r = rpos & (RING_FRAMES - 1);
			lastL = ring[r * 2];
			lastR = ring[r * 2 + 1];
			rpos++;
			audInUnder = 0;
		} else if (!audInUnder && SDL_GetTicks() - audLastPush < 300) {
			audInUnder = 1;               /* a game is feeding the ring and it ran dry */
			audUnder++;
		}
		int l = lastL, r = lastR;
		if (achData && achPos < achEnd) {
			l += achData[achPos];
			r += achData[achPos];
			achPos++;
		}
		if (sfxPlay && sfxPos < sfxEnd) {
			l += sfxPlay[sfxPos];
			r += sfxPlay[sfxPos];
			sfxPos++;
		}
		{   /* the menu music (a few % of full scale) */
			float ml, mr;
			music_mix(&ml, &mr);
			l += (int)(ml * 32767.0f);
			r += (int)(mr * 32767.0f);
		}
		out[i * 2] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
		out[i * 2 + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
	}
}

/* styles of menu sound (cfg.menusfx): 1 classic, 2 soft, 3 retro 8-bit,
 * 4 crystal, 5 marimba, 6 click */
enum { ST_CLASSIC = 1, ST_SOFT, ST_RETRO, ST_CRYSTAL, ST_MARIMBA, ST_CLICK, ST_COUNT };

/* a sine table: the sounds are made from table lookups and running
 * products instead of sinf / expf per sample, so changing the style in
 * Settings is instant */
#define SINN 4096
static float sinTab[SINN];
static inline float tsin(float cycles)
{
	return sinTab[(int)(cycles * SINN) & (SINN - 1)];
}


/* ------------------------------------------------------------------------ */
/* menu music: a slow, warm, relaxing ambient piece, made here from sine    */
/* waves (no recording). It never loops: chords are picked one after the    */
/* other from a set of soft chords, each lasting a different time, every    */
/* note breathes on its own slow cycle and drifts in the stereo field, and  */
/* a quiet, flute-like voice glides between notes of the chord now and      */
/* then. A long, dark reverb spreads it. No bells, no noise. Quiet.         */
/* ------------------------------------------------------------------------ */
static volatile int musicTarget;       /* 1 = should play */
static float musicGain;                /* 0..1, faded */
static int musicWasOn;
enum { MU_CHORDS = 7, MU_NOTES = 5, MU_LAYERS = 4, MU_RV = 2500 };
static const int MU_CH[MU_CHORDS][MU_NOTES] = {      /* MIDI notes; soft, open chords around D minor / F major */
	{ 50, 57, 60, 64, 69 },     /* Dm9 (open) */
	{ 53, 57, 60, 64, 67 },     /* F maj9 */
	{ 46, 53, 57, 62, 65 },     /* Bb maj7 */
	{ 43, 50, 53, 58, 62 },     /* Gm7 */
	{ 48, 55, 60, 62, 64 },     /* C add9 */
	{ 45, 52, 55, 60, 64 },     /* Am7 */
	{ 50, 52, 57, 62, 64 },     /* D sus2 */
};
static float muFreq[128];
static struct {
	int on, spawned, chord;
	uint32_t t, att, hold, rel;
	float ph[MU_NOTES][2];             /* oscillator phases */
	float lfo[MU_NOTES], lfoInc[MU_NOTES];     /* each note's own slow breathing */
	float pan[MU_NOTES], panInc[MU_NOTES];     /* ... and its slow drift in the stereo field */
	float bass[2];
} muLay[MU_LAYERS];
static struct { int on; uint32_t t, len, rest; float f, tgt, ph, vibPh, pan; } muLead;
static int muPrevChord, muCurChord;
static uint32_t muRng;
static float muLfo, muVib;
/* a small stereo reverb: four combs and two all-passes per side (the classic layout) */
static const int RV_C[4] = { 1116, 1188, 1277, 1356 }, RV_A[2] = { 556, 441 };
static float rvComb[2][4][MU_RV], rvAp[2][2][MU_RV], rvLp[2][4];
static int rvCi[2][4], rvAi[2][2], rvCn[2][4], rvAn[2][2];

static uint32_t mu_rand(void)
{
	muRng = muRng * 1664525u + 1013904223u;
	return muRng >> 8;
}

static float mu_unit(void) { return (float)(mu_rand() % 1000) / 1000.0f; }

/* start the next chord as a new layer: it fades in while the old one fades out */
static void music_spawn(int chord)
{
	for (int i = 0; i < MU_LAYERS; i++) {
		if (muLay[i].on) continue;
		memset(&muLay[i], 0, sizeof(muLay[i]));
		muLay[i].on = 1;
		muLay[i].chord = chord;
		muLay[i].att = (uint32_t)(5.0 * outRate);
		muLay[i].hold = (uint32_t)((3.0 + 5.0 * mu_unit()) * outRate);
		muLay[i].rel = (uint32_t)(6.0 * outRate);
		for (int k = 0; k < MU_NOTES; k++) {
			muLay[i].lfo[k] = mu_unit();
			muLay[i].lfoInc[k] = 1.0f / ((9.0f + 12.0f * mu_unit()) * (float)outRate);    /* a breath every 9-21 s */
			muLay[i].pan[k] = mu_unit();
			muLay[i].panInc[k] = 1.0f / ((25.0f + 20.0f * mu_unit()) * (float)outRate);   /* a drift every 25-45 s */
		}
		muPrevChord = muCurChord;
		muCurChord = chord;
		return;
	}
}

static void music_reset(void)
{
	if (!sinTab[SINN / 4]) for (int i = 0; i < SINN; i++) sinTab[i] = sinf(6.2831853f * i / SINN);
	for (int n = 0; n < 128; n++) muFreq[n] = 440.0f * powf(2.0f, (n - 69) / 12.0f);
	memset(muLay, 0, sizeof(muLay));
	memset(&muLead, 0, sizeof(muLead));
	memset(rvComb, 0, sizeof(rvComb));
	memset(rvAp, 0, sizeof(rvAp));
	memset(rvLp, 0, sizeof(rvLp));
	muRng = SDL_GetTicks() * 2654435761u + 7;          /* a different piece every time */
	muLfo = muVib = 0;
	muPrevChord = muCurChord = 0;
	muLead.rest = (uint32_t)(8.0 * outRate);
	music_spawn((int)(mu_rand() % MU_CHORDS));
	for (int c = 0; c < 2; c++) {
		for (int i = 0; i < 4; i++) {
			int n = (int)(RV_C[i] * outRate / 44100.0 + 0.5) + c * 23;
			rvCn[c][i] = n < MU_RV ? n : MU_RV - 1;
			rvCi[c][i] = 0;
		}
		for (int i = 0; i < 2; i++) {
			int n = (int)(RV_A[i] * outRate / 44100.0 + 0.5) + c * 23;
			rvAn[c][i] = n < MU_RV ? n : MU_RV - 1;
			rvAi[c][i] = 0;
		}
	}
}

static float rv_side(int c, float in)
{
	float sum = 0;
	for (int i = 0; i < 4; i++) {
		float y = rvComb[c][i][rvCi[c][i]];
		rvLp[c][i] = y * 0.50f + rvLp[c][i] * 0.50f;            /* the highs fade first: a dark tail */
		rvComb[c][i][rvCi[c][i]] = in + rvLp[c][i] * 0.89f;
		if (++rvCi[c][i] >= rvCn[c][i]) rvCi[c][i] = 0;
		sum += y;
	}
	for (int i = 0; i < 2; i++) {
		float y = rvAp[c][i][rvAi[c][i]];
		rvAp[c][i][rvAi[c][i]] = sum + y * 0.5f;
		sum = y - sum;
		if (++rvAi[c][i] >= rvAn[c][i]) rvAi[c][i] = 0;
	}
	return sum * 0.25f;
}

/* the envelope of a layer: a smooth rise, a hold, a smooth fall (0 when over) */
static float mu_env(uint32_t t, uint32_t att, uint32_t hold, uint32_t rel)
{
	if (t < att) { float s = tsin(0.25f * (float)t / (float)att); return s * s; }
	if (t < att + hold) return 1.0f;
	if (t < att + hold + rel) { float s = tsin(0.25f * (float)(t - att - hold) / (float)rel); return 1.0f - s * s; }
	return -1.0f;
}

/* one stereo sample of the music (before the master volume), in -1..1 */
static void music_sample(float *outL, float *outR)
{
	const double rate = outRate;
	const float inv = 1.0f / (float)rate;
	float padL = 0, padR = 0;

	/* a slow, shallow vibrato for the pad */
	muLfo += 4.2f * inv; if (muLfo >= 1) muLfo -= 1;
	muVib = 1.0f + 0.0012f * tsin(muLfo);

	for (int i = 0; i < MU_LAYERS; i++) {
		if (!muLay[i].on) continue;
		float w = mu_env(muLay[i].t, muLay[i].att, muLay[i].hold, muLay[i].rel);
		if (w < 0) { muLay[i].on = 0; continue; }
		/* when this chord starts to fade, the next one is picked at random (never the same twice in a row) */
		if (!muLay[i].spawned && muLay[i].t >= muLay[i].att + muLay[i].hold) {
			int c;
			do c = (int)(mu_rand() % MU_CHORDS); while (c == muLay[i].chord || c == muPrevChord);
			muLay[i].spawned = 1;
			music_spawn(c);
		}
		/* the pad: hollow (odd overtones), two detuned voices per note */
		for (int k = 0; k < MU_NOTES; k++) {
			float f = muFreq[MU_CH[muLay[i].chord][k]] * muVib;
			muLay[i].ph[k][0] += f * 0.9982f * inv; if (muLay[i].ph[k][0] >= 1) muLay[i].ph[k][0] -= 1;
			muLay[i].ph[k][1] += f * 1.0018f * inv; if (muLay[i].ph[k][1] >= 1) muLay[i].ph[k][1] -= 1;
			float a = muLay[i].ph[k][0], b = muLay[i].ph[k][1];
			float o = tsin(a) + tsin(b) + 0.20f * (tsin(a * 3) + tsin(b * 3)) + 0.06f * (tsin(a * 5) + tsin(b * 5));
			muLay[i].lfo[k] += muLay[i].lfoInc[k]; if (muLay[i].lfo[k] >= 1) muLay[i].lfo[k] -= 1;
			muLay[i].pan[k] += muLay[i].panInc[k]; if (muLay[i].pan[k] >= 1) muLay[i].pan[k] -= 1;
			float breath = 0.72f + 0.28f * tsin(muLay[i].lfo[k]);          /* this note's own slow swell */
			float pan = 0.5f + 0.5f * tsin(muLay[i].pan[k]);               /* and its drift between left and right */
			float amp = (0.027f - 0.0018f * k) * w * breath;
			padL += o * amp * (1.0f - 0.55f * pan);
			padR += o * amp * (0.45f + 0.55f * pan);
		}
		/* the deep drone: the root and its fifth, two octaves down */
		float r1 = muFreq[MU_CH[muLay[i].chord][0] - 12], r2 = muFreq[MU_CH[muLay[i].chord][0] - 12 + 7];
		muLay[i].bass[0] += r1 * inv; if (muLay[i].bass[0] >= 1) muLay[i].bass[0] -= 1;
		muLay[i].bass[1] += r2 * inv; if (muLay[i].bass[1] >= 1) muLay[i].bass[1] -= 1;
		float bs = (tsin(muLay[i].bass[0]) * 0.080f + tsin(muLay[i].bass[1]) * 0.020f) * w;
		padL += bs;
		padR += bs;
		muLay[i].t++;
	}

	/* the voice: a quiet, flute-like tone that glides to a note of the chord, holds it, and rests */
	float vL = 0, vR = 0;
	if (!muLead.on) {
		if (muLead.rest > 0) muLead.rest--;
		else {
			int note = MU_CH[muCurChord][mu_rand() % MU_NOTES] + 12 * (1 + (int)(mu_rand() % 2));
			while (note > 84) note -= 12;
			muLead.on = 1;
			muLead.t = 0;
			muLead.len = (uint32_t)((9.0 + 6.0 * mu_unit()) * rate);
			muLead.tgt = muFreq[note];
			if (muLead.f < 50.0f) muLead.f = muLead.tgt;
			muLead.pan = 0.3f + 0.4f * mu_unit();
		}
	}
	if (muLead.on) {
		float e = mu_env(muLead.t, (uint32_t)(3.0 * rate), muLead.len, (uint32_t)(4.0 * rate));
		if (e < 0) { muLead.on = 0; muLead.rest = (uint32_t)((2.0 + 5.0 * mu_unit()) * rate); }
		else {
			muLead.f += (muLead.tgt - muLead.f) * (1.0f / (1.3f * (float)rate));      /* the glide */
			float vibDepth = 0.0022f * (muLead.t > 2.0 * rate ? 1.0f : (float)muLead.t / (2.0f * (float)rate));
			muLead.vibPh += 5.1f * inv; if (muLead.vibPh >= 1) muLead.vibPh -= 1;
			muLead.ph += muLead.f * (1.0f + vibDepth * tsin(muLead.vibPh)) * inv; if (muLead.ph >= 1) muLead.ph -= 1;
			float x = (tsin(muLead.ph) + 0.10f * tsin(muLead.ph * 3)) * e * 0.019f;
			vL = x * (1.0f - muLead.pan);
			vR = x * muLead.pan;
			muLead.t++;
		}
	}

	/* the reverb: a good part of the pad and most of the voice go through it, for a big, dark space */
	float rvL = rv_side(0, padL * 0.6f + vL * 1.0f), rvR = rv_side(1, padR * 0.6f + vR * 1.0f);
	*outL = padL + vL + rvL * 1.8f;
	*outR = padR + vR + rvR * 1.8f;
}

/* mixed into the sound device's callback: fades in and out, silent when off */
static void music_mix(float *l, float *r)
{
	const float step = 1.0f / (float)(1.5 * outRate);
	if (musicTarget && !musicWasOn) { music_reset(); musicWasOn = 1; }
	if (musicTarget) { if (musicGain < 1) musicGain += step; if (musicGain > 1) musicGain = 1; }
	else if (musicGain > 0) { musicGain -= step * 1.5f; if (musicGain < 0) musicGain = 0; }
	if (musicGain <= 0) { musicWasOn = musicTarget; *l = *r = 0; return; }
	float ml, mr;
	music_sample(&ml, &mr);
	const float vol = 0.30f * musicGain;       /* the master volume: low */
	*l = ml * vol;
	*r = mr * vol;
}

/* the menu music on or off (fades); opens the sound device if it is closed */
void audio_music(int on)
{
	on = on ? 1 : 0;
	if (on && !opened) audio_init(44100.0);
	musicTarget = on;
}

/* p: phase in cycles; wood: the fading factor of the marimba's overtone */
static float wave(int style, float p, float wood)
{
	switch (style) {
	case ST_SOFT:    return tsin(p) + 0.15f * tsin(2 * p);
	case ST_RETRO:   return (p - (int)p) < 0.5f ? 0.55f : -0.55f;                     /* square */
	case ST_CRYSTAL: return tsin(p) + 0.5f * tsin(2.76f * p) + 0.25f * tsin(5.4f * p); /* bell */
	case ST_MARIMBA: return tsin(p) + 0.35f * tsin(4.0f * p) * wood;                 /* wood */
	default:         return tsin(p) + 0.3f * tsin(2 * p) + 0.12f * tsin(3 * p);
	}
}

/* notes in Hz, one after another, each with an exponential fade */
static void synth(int id, int style, const float *notes, int nnotes, float noteSec, float decay, float vol)
{
	if (!sinTab[SINN / 4]) for (int i = 0; i < SINN; i++) sinTab[i] = sinf(6.2831853f * i / SINN);
	int per = (int)(noteSec * SFX_RATE), tail = (int)(decay * SFX_RATE);
	int len = per * (nnotes - 1) + tail;
	int16_t *d = calloc(len, sizeof(int16_t));
	if (!d) return;
	uint32_t seed = 12345;
	/* per-sample factors of the fades */
	const float kEnv = expf(-5.0f / decay / SFX_RATE), k60 = expf(-60.0f / SFX_RATE),
	            k900 = expf(-900.0f / SFX_RATE), k200 = expf(-200.0f / SFX_RATE);
	for (int n = 0; n < nnotes; n++) {
		int start = n * per;
		float env = 1, e60 = 1, e900 = 1, e200 = 1, p = 0, dp = notes[n] / SFX_RATE;
		for (int i = 0; start + i < len && i < tail; i++) {
			float v;
			if (style == ST_CLICK) {           /* filtered noise burst */
				seed = seed * 1103515245u + 12345u;
				v = ((int)(seed >> 16 & 0x7fff) - 16384) / 16384.0f * e900 + 0.4f * tsin(p) * e200;
			} else v = wave(style, p, e60);
			float a = env * (i < 96 ? i / 96.0f : 1.0f);
			int x = d[start + i] + (int)(v * a * vol * 9000.0f);
			d[start + i] = (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
			p += dp;
			if (p >= 1024.0f) p -= 1024.0f;    /* keep the float precise */
			env *= kEnv; e60 *= k60; e900 *= k900; e200 *= k200;
		}
	}
	sfxData[id] = d;
	sfxLen[id] = len;
}

static void sfx_build(void)
{
	static int builtFor = -1;
	int st = cfg.menusfx;
	if (st < ST_CLASSIC || st >= ST_COUNT) st = ST_SOFT;
	if (builtFor == st) return;
	/* stop what is playing before replacing the sounds */
	SDL_LockAudio();
	sfxPlay = NULL;
	SDL_UnlockAudio();
	for (int i = 0; i < SFX_COUNT; i++) { free(sfxData[i]); sfxData[i] = NULL; }
	builtFor = st;
	const float err[2] = { 311.1f, 293.7f };
	switch (st) {
	case ST_SOFT: {
		const float mv[1] = { 659.3f }, ok[2] = { 523.3f, 784.0f }, bk[2] = { 587.3f, 440.0f };
		synth(SFX_MOVE, st, mv, 1, 0, 0.06f, 0.30f);
		synth(SFX_OK, st, ok, 2, 0.06f, 0.14f, 0.40f);
		synth(SFX_BACK, st, bk, 2, 0.06f, 0.12f, 0.36f);
		break;
	}
	case ST_RETRO: {
		const float mv[1] = { 1046.5f }, ok[3] = { 784.0f, 1046.5f, 1568.0f }, bk[2] = { 784.0f, 523.3f };
		synth(SFX_MOVE, st, mv, 1, 0, 0.035f, 0.22f);
		synth(SFX_OK, st, ok, 3, 0.035f, 0.07f, 0.24f);
		synth(SFX_BACK, st, bk, 2, 0.04f, 0.07f, 0.22f);
		break;
	}
	case ST_CRYSTAL: {
		const float mv[1] = { 2093.0f }, ok[2] = { 1568.0f, 2093.0f }, bk[2] = { 1760.0f, 1318.5f };
		synth(SFX_MOVE, st, mv, 1, 0, 0.18f, 0.20f);
		synth(SFX_OK, st, ok, 2, 0.07f, 0.35f, 0.26f);
		synth(SFX_BACK, st, bk, 2, 0.07f, 0.30f, 0.24f);
		break;
	}
	case ST_MARIMBA: {
		const float mv[1] = { 784.0f }, ok[2] = { 659.3f, 987.8f }, bk[2] = { 880.0f, 587.3f };
		synth(SFX_MOVE, st, mv, 1, 0, 0.09f, 0.40f);
		synth(SFX_OK, st, ok, 2, 0.07f, 0.16f, 0.45f);
		synth(SFX_BACK, st, bk, 2, 0.07f, 0.14f, 0.42f);
		break;
	}
	case ST_CLICK: {
		const float mv[1] = { 3000.0f }, ok[2] = { 2400.0f, 3200.0f }, bk[2] = { 2600.0f, 1800.0f };
		synth(SFX_MOVE, st, mv, 1, 0, 0.02f, 0.35f);
		synth(SFX_OK, st, ok, 2, 0.03f, 0.03f, 0.40f);
		synth(SFX_BACK, st, bk, 2, 0.03f, 0.03f, 0.38f);
		break;
	}
	default: {
		const float mv[1] = { 1318.5f }, ok[2] = { 987.8f, 1318.5f }, bk[2] = { 1174.7f, 880.0f };
		synth(SFX_MOVE, st, mv, 1, 0, 0.05f, 0.35f);
		synth(SFX_OK, st, ok, 2, 0.05f, 0.12f, 0.45f);
		synth(SFX_BACK, st, bk, 2, 0.05f, 0.10f, 0.4f);
		break;
	}
	}
	synth(SFX_ERROR, st == ST_CLICK ? ST_CLASSIC : st, err, 2, 0.08f, 0.15f, 0.40f);
	/* the opening chime is made when it is played (intro_build) */
}

static void intro_build(void)
{
	const float intro[5] = { 523.3f, 659.3f, 784.0f, 1046.5f, 1568.0f };   /* C major, up */
	int st = cfg.menusfx;
	if (st < ST_CLASSIC || st >= ST_COUNT) st = ST_SOFT;
	if (!sfxData[SFX_INTRO])
		synth(SFX_INTRO, st == ST_CLICK || st == ST_RETRO ? ST_CLASSIC : st, intro, 5, 0.11f, 1.6f, 0.5f);
}

void sfx_play(int id)
{
	if (!cfg.menusfx || id < 0 || id >= SFX_COUNT) return;
	sfx_build();
	if (id == SFX_INTRO) intro_build();
	if (!sfxData[id]) return;
	if (!opened && audio_init(44100.0) < 0) return;
	SDL_LockAudio();
	rpos = wpos;                 /* drop what the game left in the buffer */
	sfxPlay = sfxData[id];
	sfxPos = 0;
	sfxEnd = sfxLen[id];
	SDL_UnlockAudio();
	SDL_PauseAudio(0);
}

/* an achievement was earned: a short rising bell, whatever the menu sounds are set to */
void audio_ach_chime(void)
{
	if (!achData) {
		const float notes[4] = { 784.0f, 1046.5f, 1318.5f, 1568.0f };   /* G, C, E, G: up */
		synth(SFX_ACH, ST_CRYSTAL, notes, 4, 0.085f, 0.9f, 0.38f);
		achData = sfxData[SFX_ACH];                  /* kept here: the menu sounds are rebuilt on their own */
		achLen = sfxLen[SFX_ACH];
		sfxData[SFX_ACH] = NULL;
		if (!achData) return;
	}
	if (!opened) return;
	SDL_LockAudio();
	achPos = 0;
	achEnd = achLen;
	SDL_UnlockAudio();
}

/* builds the sounds and opens the audio device ahead of time, so the first
 * sound (the opening chime) does not stall the animation */
void sfx_prepare(void)
{
	if (!cfg.menusfx) return;
	sfx_build();
	intro_build();
	if (!opened) audio_init(44100.0);
}

int audio_init(double rate)
{
	SDL_AudioSpec want, have;
	inRate = rate > 1000 ? rate : 44100.0;
	if (opened) { SDL_CloseAudio(); opened = 0; }
	SDL_InitSubSystem(SDL_INIT_AUDIO);
	memset(&want, 0, sizeof(want));
	want.freq = 48000;
	want.format = AUDIO_S16SYS;
	want.channels = 2;
	want.samples = 1024;
	want.callback = callback;
	if (SDL_OpenAudio(&want, &have) < 0) return -1;
	outRate = have.freq;
	route_apply();
	rpos = wpos = 0;
	resamplePos = 0;
	opened = 1;
	return 0;
}

/* which screens play the sound: during a game "GamePad only" mutes the TV
 * and "TV only" mutes the GamePad; everywhere else both play */
static int routeTv = 1, routeDrc = 1;

static void route_apply(void)
{
#ifdef __WIIU__
	AXSetDeviceVolume(AX_DEVICE_TYPE_TV, 0, routeTv ? 0x8000 : 0);
	AXSetDeviceVolume(AX_DEVICE_TYPE_DRC, 0, routeDrc ? 0x8000 : 0);
#endif
}

void audio_route(int tv, int drc)
{
	routeTv = tv;
	routeDrc = drc;
	if (opened) route_apply();
}

void audio_shutdown(void)
{
	if (opened) SDL_CloseAudio();
	opened = 0;
}

void audio_pause(int pause)
{
	if (opened) SDL_PauseAudio(pause);
}

/* Start of a game session (also after the menu): begin with a buffer of
 * silence at the target level.  An empty one made the core's auto frameskip
 * think the sound was about to run dry and skip frames (an fps dip). */
void audio_prime(void)
{
	size_t n;
	if (!opened) return;
	n = audio_target_frames();
	SDL_LockAudio();
	memset(ring, 0, sizeof(ring));
	rpos = 0;
	wpos = (uint32_t)n;
	resamplePos = 0;
	SDL_UnlockAudio();
}

/* Linear resampling from the core's rate (44.1 kHz) to the device rate. */
void audio_push(const int16_t *in, size_t count)
{
	double step = inRate / outRate;
	if (!opened || !cfg.audio) return;
	/* dynamic rate control: with vsync the screen sets the pace (60 Hz)
	 * while the game makes sound for 59.94 frames a second; stretch or
	 * squeeze the sound by up to 0.5% to keep the buffer level steady
	 * (no crackles, not audible as pitch) */
	{
		double target = (double)audio_target_frames();
		double fill = (double)(wpos - rpos);
		double d = (target - fill) / target;
		if (d > 1) d = 1;
		if (d < -1) d = -1;
		step *= 1.0 - 0.005 * d;
	}
	audLastPush = SDL_GetTicks();
	SDL_LockAudio();
	while (resamplePos < (double)count) {
		size_t i = (size_t)resamplePos;
		double f = resamplePos - i;
		size_t j = i + 1 < count ? i + 1 : i;
		if (wpos - rpos >= RING_FRAMES - 1) { audDrop++; break; }   /* full: drop */
		uint32_t w = wpos & (RING_FRAMES - 1);
		ring[w * 2]     = (int16_t)(in[i * 2] + (in[j * 2] - in[i * 2]) * f);
		ring[w * 2 + 1] = (int16_t)(in[i * 2 + 1] + (in[j * 2 + 1] - in[i * 2 + 1]) * f);
		wpos++;
		resamplePos += step;
	}
	resamplePos -= (double)count;
	SDL_UnlockAudio();
}

size_t audio_queued_frames(void)
{
	return (size_t)(wpos - rpos);
}

size_t audio_target_frames(void)
{
	/* about three video frames of audio + one device buffer */
	return (size_t)(outRate / 60.0 * 3) + 1024;
}

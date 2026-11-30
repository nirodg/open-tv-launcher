/* launcher/screen_music.c — the Music app, 1:1 port of APPT.music.
 * Home: "Albums" shelf (folders from the storage dirs, .mp3) + "Mixes for
 * you" shelf (a real shuffle mix). Album view: cover art, title/artist/N
 * songs, Play + Shuffle, numbered track list. Now Playing: art, progress,
 * OK pause, ◀ ▶ ±10 s, auto-advance through the play list.
 * Playback: audio-only decode via media.c (FFmpeg → swresample →
 * gw_audio), pumped on its own thread and paced by the device buffer. */
#define _GNU_SOURCE
#include "screen_music.h"
#include "drawui.h"
#include "sys.h"
#include "img.h"
#include "media.h"
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAXTRK 96
#define MAXALB 24
#define SEEK_STEP 10.0

typedef struct {
	char path[256];
	char title[96];
	char artist[64];
	int dur; /* seconds */
} MusTrack;

typedef struct {
	char title[96];
	char artist[64];
	int t0, tn;   /* track range into tracks[] */
	bool mix;
} MusAlbum;

static struct {
	int view; /* M_HOME / M_ALBUM / M_NOW */
	MusTrack tracks[MAXTRK];
	int ntrk;
	MusAlbum albums[MAXALB];
	int nalb;
	int cur;          /* album index (album view / playing) */
	int cur_j;        /* track index within the album */
	int plist[MAXTRK]; /* active play list: track indices */
	int pln, pli;
	bool scanned;
	Media *media;
	bool playing;
	double t0, base_pos;
	double end_t;
	float last_rd;
	int advance;
} ms;

enum { M_HOME, M_ALBUM, M_NOW };

static char time_buf[64];
static const char *fmt_t(int sec)
{
	int m = sec / 60, s = sec % 60;
	snprintf(time_buf, sizeof time_buf, "%d:%02d", m, s);
	return time_buf;
}

static double pos_now(void); /* below */

/* ── audio pump thread (UI stalls must never starve the sound card) ─────── */
static pthread_t pump_thr;
static pthread_mutex_t pump_mx = PTHREAD_MUTEX_INITIALIZER;
static volatile int pump_run;

static void *pump_main(void *arg)
{
	(void)arg;
	while (pump_run) {
		pthread_mutex_lock(&pump_mx);
		if (ms.media && ms.playing) {
			double pos = pos_now();
			if (!media_audio_pull(ms.media, pos)) {
				if (!ms.end_t)
					ms.end_t = gw_now();
				else if (gw_now() - ms.end_t > 1.5)
					ms.advance = 1;
			}
		}
		pthread_mutex_unlock(&pump_mx);
		usleep(15000);
	}
	return NULL;
}

static void pump_start(void)
{
	if (!pump_run) {
		pump_run = 1;
		pthread_create(&pump_thr, NULL, pump_main, NULL);
	}
}

/* ── scan the storage dirs, grouping .mp3 by folder = album ─────────────── */

static int alb_find(const char *name)
{
	for (int i = 0; i < ms.nalb; i++)
		if (!strcmp(ms.albums[i].title, name))
			return i;
	return -1;
}

static MusAlbum *alb_add(const char *name)
{
	if (ms.nalb >= MAXALB)
		return NULL;
	MusAlbum *a = &ms.albums[ms.nalb];
	snprintf(a->title, sizeof a->title, "%s", name);
	snprintf(a->artist, sizeof a->artist, "%s", name);
	a->t0 = ms.ntrk;
	a->tn = 0;
	a->mix = false;
	ms.nalb++;
	return a;
}

static void mus_scan_dir(const char *dir, const char *rootname)
{
	DIR *d = opendir(dir);
	if (!d)
		return;
	/* collect entries (folders first so ordering is stable) */
	char names[256][256];
	int nn = 0;
	struct dirent *de;
	while ((de = readdir(d)) && nn < 256)
		snprintf(names[nn++], sizeof names[nn], "%s", de->d_name);
	closedir(d);

	for (int i = 0; i < nn; i++) {
		const char *nm = names[i];
		if (nm[0] == '.')
			continue;
		size_t ln = strlen(nm);
		char full[288];
		snprintf(full, sizeof full, "%s/%s", dir, nm);
		struct stat st;
		if (stat(full, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			/* an album folder (one level deep only) */
			char sub[288];
			snprintf(sub, sizeof sub, "%s/%s", dir, nm);
			DIR *sd = opendir(sub);
			if (!sd)
				continue;
			char snames[256][256];
			int sn = 0;
			struct dirent *sde;
			while ((sde = readdir(sd)) && sn < 256)
				snprintf(snames[sn++], sizeof snames[sn],
					 "%s", sde->d_name);
			closedir(sd);
			MusAlbum *a = NULL;
			for (int j = 0; j < sn; j++) {
				const char *sm = snames[j];
				size_t sl = strlen(sm);
				if (sl < 5 ||
				    strcasecmp(sm + sl - 4, ".mp3") != 0)
					continue;
				if (ms.ntrk >= MAXTRK)
					break;
				if (!a) {
					a = alb_add(nm);
					if (!a)
						break;
				}
				MusTrack *t = &ms.tracks[ms.ntrk];
				snprintf(t->path, sizeof t->path, "%s/%s", sub, sm);
				char base[96];
				snprintf(base, sizeof base, "%.*s", (int)(sl - 4), sm);
				for (char *p = base; *p; p++)
					if (*p == '-' || *p == '_' || *p == '.')
						*p = ' ';
				media_meta(t->path, t->title, sizeof t->title,
					   t->artist, sizeof t->artist);
				if (!t->title[0])
					snprintf(t->title, sizeof t->title, "%s", base);
				if (!t->artist[0])
					snprintf(t->artist, sizeof t->artist, "%s", nm);
				t->dur = (int)media_probe_duration(t->path);
				if (t->dur <= 0)
					t->dur = 180;
				a->tn++;
				ms.ntrk++;
			}
		} else if (ln >= 5 && !strcasecmp(nm + ln - 4, ".mp3")) {
			/* loose track at the storage root → its own album */
			if (ms.ntrk >= MAXTRK)
				continue;
			int ai = alb_find(rootname);
			if (ai < 0) {
				if (ms.nalb >= MAXALB)
					continue;
				ai = ms.nalb;
				alb_add(rootname);
			}
			MusAlbum *a = &ms.albums[ai];
			MusTrack *t = &ms.tracks[ms.ntrk];
			snprintf(t->path, sizeof t->path, "%s", full);
			char base[96];
			snprintf(base, sizeof base, "%.*s", (int)(ln - 4), nm);
			for (char *p = base; *p; p++)
				if (*p == '-' || *p == '_' || *p == '.')
					*p = ' ';
			media_meta(t->path, t->title, sizeof t->title,
				   t->artist, sizeof t->artist);
			if (!t->title[0])
				snprintf(t->title, sizeof t->title, "%s", base);
			if (!t->artist[0])
				snprintf(t->artist, sizeof t->artist, "%s", rootname);
			t->dur = (int)media_probe_duration(t->path);
			if (t->dur <= 0)
				t->dur = 180;
			a->tn++;
			ms.ntrk++;
		}
	}
}

static void mus_scan(void)
{
	mus_scan_dir(otv_device_str("storage", "internal", "/media/internal"),
		     "Internal storage");
	mus_scan_dir(otv_device_str("storage", "external", "/media/external"),
		     "USB drive");
	/* the shuffle mix: every track, one "album" */
	if (ms.ntrk > 0 && ms.nalb < MAXALB) {
		MusAlbum *a = alb_add("Your mix");
		a->artist[0] = 0;
		snprintf(a->artist, sizeof a->artist, "All songs, shuffled");
		a->t0 = 0;
		a->tn = ms.ntrk;
		a->mix = true;
	}
}

/* ── playback ───────────────────────────────────────────────────────────── */

static double pos_now(void)
{
	return ms.base_pos + (ms.playing ? gw_now() - ms.t0 : 0);
}

static void stop_playback(void)
{
	pthread_mutex_lock(&pump_mx);
	media_audio_stop(ms.media);
	media_close(ms.media);
	ms.media = NULL;
	ms.playing = false;
	pthread_mutex_unlock(&pump_mx);
}

static void start_track(int ti, double from)
{
	if (ti < 0 || ti >= ms.ntrk)
		return;
	stop_playback();
	pthread_mutex_lock(&pump_mx);
	ms.media = media_open_audio(ms.tracks[ti].path);
	ms.base_pos = from;
	ms.t0 = gw_now();
	ms.playing = ms.media != NULL;
	ms.end_t = 0;
	ms.advance = 0;
	pthread_mutex_unlock(&pump_mx);
	ms.view = M_NOW;
	pump_start();
	if (!ms.media)
		toast("Can't play this file", "info");
	scene_refresh();
}

/* build the play list for an album (in order or shuffled) and start it */
static void play_album(int ai, int j, bool shuffle)
{
	if (ai < 0 || ai >= ms.nalb)
		return;
	MusAlbum *a = &ms.albums[ai];
	ms.pln = 0;
	for (int i = 0; i < a->tn; i++)
		ms.plist[ms.pln++] = a->t0 + i;
	if (shuffle) {
		/* Fisher-Yates */
		for (int i = ms.pln - 1; i > 0; i--) {
			int k = rand() % (i + 1);
			int t = ms.plist[i];
			ms.plist[i] = ms.plist[k];
			ms.plist[k] = t;
		}
		j = 0;
	}
	if (j < 0 || j >= ms.pln)
		j = 0;
	ms.pli = j;
	ms.cur = ai;
	ms.cur_j = j;
	start_track(ms.plist[j], 0);
}

static void toggle_pause(void)
{
	pthread_mutex_lock(&pump_mx);
	if (!ms.media) {
		pthread_mutex_unlock(&pump_mx);
		return;
	}
	if (ms.playing) {
		ms.base_pos = pos_now();
		ms.playing = false;
		media_audio_stop(ms.media);
	} else {
		ms.t0 = gw_now();
		ms.playing = true;
	}
	pthread_mutex_unlock(&pump_mx);
	scene_refresh();
}

static void seek_by(double dt)
{
	pthread_mutex_lock(&pump_mx);
	if (!ms.media) {
		pthread_mutex_unlock(&pump_mx);
		return;
	}
	double pos = pos_now() + dt;
	if (pos < 0)
		pos = 0;
	int ti = ms.plist[ms.pli];
	if (ms.tracks[ti].dur > 0 && pos > ms.tracks[ti].dur)
		pos = ms.tracks[ti].dur;
	ms.base_pos = pos;
	ms.t0 = gw_now();
	ms.end_t = 0;
	pthread_mutex_unlock(&pump_mx);
	scene_request_redraw();
}

/* ── acts (dispatch hook in act.c) ──────────────────────────────────────── */

bool music_act(const char *cmd, const char *arg)
{
	if (!cmd)
		return false;
	if (!strcmp(cmd, "mview")) {
		ms.cur = atoi(arg);
		ms.view = M_ALBUM;
		scene_refresh();
		return true;
	}
	if (!strcmp(cmd, "mplay")) {
		int ai = 0, j = 0;
		sscanf(arg, "%d:%d", &ai, &j);
		play_album(ai, j, false);
		return true;
	}
	if (!strcmp(cmd, "mshuf")) {
		play_album(atoi(arg), 0, true);
		toast("Shuffle on", "music");
		return true;
	}
	if (!strcmp(cmd, "mpause")) {
		toggle_pause();
		return true;
	}
	if (!strcmp(cmd, "mseekm")) {
		seek_by(-SEEK_STEP);
		return true;
	}
	if (!strcmp(cmd, "mseekp")) {
		seek_by(SEEK_STEP);
		return true;
	}
	return false;
}

/* ── drawing helpers ────────────────────────────────────────────────────── */

static const char *const PAL[] = { "red", "blue", "violet", "mint",
				   "sun", "slate", "rose", "sky" };

static int vhash(const char *s)
{
	int h = 7;
	while (*s)
		h = h * 31 + (unsigned char)*s++;
	return h < 0 ? -h : h;
}

/* mock art(): gradient tile + faint oversized glyph bottom-right */
static void mus_art(gw_surface *s, R r, float rad, const char *seed,
		    const char *glyph)
{
	gfx_rrect_g2(s, r, rad, app_grad(PAL[vhash(seed) % 8]));
	R outer;
	gfx_clip_get(&outer);
	gfx_clip(r);
	icon_draw(s, glyph, r.x + r.w * 0.78f, r.y + r.h * 0.78f,
		  r.w * 0.62f, (Col){ 255, 255, 255, 64 });
	gfx_clip(outer);
}

static void header_draw(gw_surface *s)
{
	gradmark_draw(s, rrect(96, 56, 44, 44), "music", app_grad("violet"));
	text_tl(f22, s, 96 + 44 + 14, 62, "Music", C_TEXT);
	const char *clk = clock_str();
	float w = text_w(f36, clk);
	text_tl(f36, s, OTV_W - 96 - w, 50, clk, C_TEXT);
}

static void card_draw(gw_surface *s, FNode *f, const MusAlbum *a)
{
	R art = rrect(f->r.x, f->r.y, 260, 260);
	mus_art(s, art, 20, a->title, a->mix ? "headphones" : "music");
	if (a->mix)
		text_c(f26, s, art.x + 130, art.y + 130, "Your mix", C_TEXT);
	draw_focus_ring(s, art, 20, f->fp,
			(Col){ 255, 255, 255, 255 }, 3);
	text_tl(f20, s, f->r.x, f->r.y + 260 + 20, a->title, C_TEXT);
	text_tl(f18, s, f->r.x, f->r.y + 260 + 20 + 32,
		a->artist, C_T2);
}

/* numbered track row (mock: numIcon + title + mmss) */
static void trow_draw(gw_surface *s, R r, float fp, int num, const MusTrack *t)
{
	row_focus(s, r, fp);
	char num_s[8];
	snprintf(num_s, sizeof num_s, "%d", num);
	text_tl(f18, s, r.x + 24, r.y + 38, num_s, C_T3);
	text_tl(f20, s, r.x + 24 + 44, r.y + 38, t->title, C_TEXT);
	float w = text_w(f18, fmt_t(t->dur));
	text_tl(f18, s, r.x + r.w - 24 - w, r.y + 38, fmt_t(t->dur), C_T2);
}

/* ── build / draw ───────────────────────────────────────────────────────── */

static void music_build(Layer *L, const char *param)
{
	(void)param;
	if (!ms.scanned) {
		mus_scan();
		ms.scanned = true;
	}

	if (ms.view == M_NOW) {
		lnode(L, rrect(300, 796, 1320, 92), "m-pause", "mpause", true);
		lnode(L, rrect(300, 924, 260, 72), "m-back", "mseekm", false);
		lnode(L, rrect(1360, 924, 260, 72), "m-fwd", "mseekp", false);
		return;
	}
	if (ms.view == M_ALBUM) {
		MusAlbum *a = &ms.albums[ms.cur];
		char act[24];
		snprintf(act, sizeof act, "mplay:%d:0", ms.cur);
		lnode(L, rrect(96, 726, 180, 76), "m-playb", act, true);
		snprintf(act, sizeof act, "mshuf:%d", ms.cur);
		lnode(L, rrect(96 + 180 + 16, 726, 200, 76), "m-shufb",
		      act, false);
		for (int j = 0; j < a->tn; j++) {
			snprintf(act, sizeof act, "mplay:%d:%d", ms.cur, j);
			lnode(L, rrect(600, 180 + j * 92, 1224, 92),
			      NULL, act, false);
		}
		return;
	}

	/* home: album cards (albums first, the mix shelf last) */
	int row = 0, x = 96;
	int mix_i = -1;
	for (int i = 0; i < ms.nalb; i++) {
		if (ms.albums[i].mix) {
			mix_i = i;
			continue;
		}
		char act[24];
		snprintf(act, sizeof act, "mview:%d", i);
		lnode(L, rrect(x + row * 292, 190, 260, 340), NULL, act,
		      i == 0);
		row++;
	}
	if (mix_i >= 0) {
		char act[24];
		snprintf(act, sizeof act, "mview:%d", mix_i);
		lnode(L, rrect(x, 680, 260, 340), NULL, act, false);
	}
}

static void home_draw(gw_surface *s, Layer *L, float now)
{
	(void)now;
	header_draw(s);
	/* Albums shelf */
	text_tl(f18, s, 96, 168, "ALBUMS", C_T3);
	int ni = 0, mix_i = -1;
	for (int i = 0; i < ms.nalb; i++)
		if (ms.albums[i].mix)
			mix_i = i;
		else if (ni < L->ncnt)
			card_draw(s, &L->n[ni++], &ms.albums[i]);
	/* Mixes shelf */
	text_tl(f18, s, 96, 658, "MIXES FOR YOU", C_T3);
	if (mix_i >= 0 && ni < L->ncnt)
		card_draw(s, &L->n[ni], &ms.albums[mix_i]);
	if (ms.nalb == 0)
		text_c(f20, s, OTV_W / 2, 480,
		       "No .mp3 files found in the storage folders", C_T3);
}

static void album_draw(gw_surface *s, Layer *L, float now)
{
	(void)now;
	header_draw(s);
	MusAlbum *a = &ms.albums[ms.cur];

	/* cover art + meta + actions (mock views.album) */
	R art = rrect(96, 170, 440, 440);
	mus_art(s, art, 40, a->title, a->mix ? "headphones" : "music");
	text_tl(F36, s, 96, 668, a->title, C_TEXT);
	char sub[128];
	snprintf(sub, sizeof sub, "%s · %d songs", a->artist, a->tn);
	text_tl(f22, s, 96, 712, sub, C_T2);
	/* the buttons were registered as nodes 0 (Play) and 1 (Shuffle) */
	if (L->ncnt >= 2) {
		btn_draw(s, &L->n[0], "Play", "play", 0);
		btn_draw(s, &L->n[1], "Shuffle", NULL, 2);
	}

	/* track list (numbered rows) */
	R region = rrect(600, 150, 1224, 860);
	gfx_clip(region);
	float oy = -(float)L->scroll_y;
	for (int j = 0; j < a->tn; j++) {
		int ni = 2 + j;
		if (ni >= L->ncnt)
			break;
		R rr = L->n[ni].r;
		rr.y += oy;
		if (rr.y + rr.h < region.y || rr.y > region.y + region.h)
			continue;
		trow_draw(s, rr, L->n[ni].fp, j + 1, &ms.tracks[a->t0 + j]);
	}
	gfx_clip_off();
}

static void now_draw(gw_surface *s, Layer *L, float now)
{
	(void)L;
	int ti = ms.plist[ms.pli];
	MusTrack *t = &ms.tracks[ti];
	MusAlbum *a = &ms.albums[ms.cur];
	double pos = pos_now();
	int dur = t->dur;

	R art = rrect(760, 150, 400, 400);
	mus_art(s, art, 40, t->title, a->mix ? "headphones" : "music");

	text_c(F24, s, OTV_W / 2, 640, t->title, C_TEXT);
	char sub[160];
	snprintf(sub, sizeof sub, "%s · %d of %d", t->artist,
		 ms.pli + 1, ms.pln);
	text_c(F18, s, OTV_W / 2, 680, sub, C_T2);

	R bar = rrect(440, 764, 1040, 8);
	int pct = dur > 0 ? (int)(pos * 100 / dur) : 0;
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	track_draw(s, bar, pct);
	text_tl(F18, s, 440, 788, fmt_t((int)pos), C_T2);
	char r[16];
	snprintf(r, sizeof r, "%s", fmt_t(dur));
	float w = text_w(F18, r);
	text_tl(F18, s, 1480 - w, 788, r, C_T2);

	text_c(F20, s, OTV_W / 2, 872, ms.playing ? "Playing" : "Paused",
	       ms.playing ? (Col){ 61, 214, 176, 255 } : C_T3);
	text_c(F18, s, OTV_W / 2, 1020,
	       "OK  pause/resume   ·   ◀ ▶  ±10 s   ·   Back  album", C_T3);
	(void)now;
}

static void music_draw(gw_surface *s, Layer *L, float now)
{
	if (ms.view == M_NOW)
		now_draw(s, L, now);
	else if (ms.view == M_ALBUM)
		album_draw(s, L, now);
	else
		home_draw(s, L, now);
}

static bool music_back(void)
{
	if (ms.view == M_NOW) {
		stop_playback();
		ms.view = M_ALBUM;
		scene_refresh();
		return true;
	}
	if (ms.view == M_ALBUM) {
		ms.view = M_HOME;
		scene_refresh();
		return true;
	}
	return false;
}

static void music_tick(float now)
{
	if (ms.view != M_NOW || !ms.playing)
		return;
	double pos = pos_now();
	int ti = ms.plist[ms.pli];
	if (ms.tracks[ti].dur > 0 && pos > ms.tracks[ti].dur + 2) {
		/* clock ran past the container: move on */
		if (ms.pli + 1 < ms.pln)
			start_track(ms.plist[++ms.pli], 0);
		else {
			ms.playing = false;
			scene_refresh();
		}
		return;
	}
	if (ms.advance) { /* the pump thread reached the end */
		ms.advance = 0;
		if (ms.pli + 1 < ms.pln) {
			ms.pli++;
			ms.cur_j = ms.pli;
			start_track(ms.plist[ms.pli], 0);
		} else {
			ms.playing = false;
			scene_refresh();
		}
		return;
	}
	if (now - ms.last_rd > 0.25) {
		ms.last_rd = now;
		scene_request_redraw();
	}
}

static bool music_key(gw_key k, bool down, float now)
{
	if (ms.view != M_NOW || !down)
		return false;
	if (k == GWK_OK) {
		toggle_pause();
		return true;
	}
	if (k == GWK_LEFT) {
		seek_by(-SEEK_STEP);
		return true;
	}
	if (k == GWK_RIGHT) {
		seek_by(SEEK_STEP);
		return true;
	}
	(void)now;
	return false;
}

const Screen music_screen = {
	"music", music_build, music_draw, music_back, music_tick, music_key,
};

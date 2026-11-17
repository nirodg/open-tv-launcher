/* launcher/screen_music.c — the Music app.
 * Track list (internal + USB storage, .mp3) → Now Playing: album-art tile,
 * progress, OK pause, ◀ ▶ ±10 s seek, Back returns to the list. Playback is
 * audio-only decode via media.c (FFmpeg → swresample → gw_audio), paced by
 * the device buffer; tracks auto-advance at the end of the file. */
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

#define MAXTRACKS 48
#define SEEK_STEP 10.0

typedef struct {
	char path[256];
	char title[96];
	int dur; /* seconds */
} MusClip;

static struct {
	int view; /* M_LIST / M_NOW */
	MusClip list[MAXTRACKS];
	int n, idx;
	bool scanned;
	Media *media;
	bool playing;
	double t0, base_pos;
	double end_t;      /* when pull reported EOF (auto-next countdown) */
	float last_rd;     /* redraw throttle while playing */
	int advance;       /* thread → UI: play the next track / stop */
} ms;

enum { M_LIST, M_NOW };

static double pos_now(void); /* defined in the playback section below */

/* ── audio pump thread ──────────────────────────────────────────────────────
 * The decode+write loop lives here so UI draw stalls can never starve the
 * sound card (underruns sound like a broken radio). The thread paces itself
 * on gw_audio_write blocking; the UI only reads the position for drawing. */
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
					ms.advance = 1; /* buffer tail done */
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

static char time_buf[64];
static const char *fmt_t(int sec)
{
	int m = sec / 60, s = sec % 60;
	snprintf(time_buf, sizeof time_buf, "%d:%02d", m, s);
	return time_buf;
}

/* ── scan the storage dirs for .mp3 ─────────────────────────────────────── */
static void mus_scan_dir(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d)
		return;
	struct dirent *de;
	while ((de = readdir(d)) && ms.n < MAXTRACKS) {
		const char *nm = de->d_name;
		size_t ln = strlen(nm);
		if (ln < 5 || strcasecmp(nm + ln - 4, ".mp3") != 0)
			continue;
		MusClip *c = &ms.list[ms.n];
		snprintf(c->path, sizeof c->path, "%s/%s", dir, nm);
		char base[96];
		snprintf(base, sizeof base, "%.*s", (int)(ln - 4), nm);
		for (char *p = base; *p; p++)
			if (*p == '-' || *p == '_' || *p == '.')
				*p = ' ';
		snprintf(c->title, sizeof c->title, "%s", base);
		int d = (int)media_probe_duration(c->path);
		c->dur = d > 0 ? d : 180;
		ms.n++;
	}
	closedir(d);
}

static void mus_scan(void)
{
	mus_scan_dir(otv_device_str("storage", "internal", "/media/internal"));
	mus_scan_dir(otv_device_str("storage", "external", "/media/external"));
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

static void start_track(int i, double from)
{
	if (i < 0 || i >= ms.n)
		return;
	stop_playback();
	pthread_mutex_lock(&pump_mx);
	ms.idx = i;
	ms.media = media_open_audio(ms.list[i].path);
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
		media_audio_stop(ms.media); /* silence the device immediately */
	} else {
		ms.t0 = gw_now();
		ms.playing = true; /* the pump re-opens the device */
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
	if (ms.list[ms.idx].dur > 0 && pos > ms.list[ms.idx].dur)
		pos = ms.list[ms.idx].dur;
	ms.base_pos = pos;
	ms.t0 = gw_now();
	ms.end_t = 0;
	/* media_audio_pull notices the jump and re-seeks the stream */
	pthread_mutex_unlock(&pump_mx);
	scene_request_redraw();
}

/* ── acts (dispatch hook in act.c) ──────────────────────────────────────── */

bool music_act(const char *cmd, const char *arg)
{
	if (!cmd)
		return false;
	if (!strcmp(cmd, "mpick")) {
		start_track(atoi(arg), 0);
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

/* ── screen ─────────────────────────────────────────────────────────────── */

static SRow rows[MAXTRACKS];
static char dur_s[MAXTRACKS][12];
static char act_s[MAXTRACKS][24];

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

	for (int i = 0; i < ms.n; i++) {
		MusClip *c = &ms.list[i];
		snprintf(dur_s[i], sizeof dur_s[i], "%s", fmt_t(c->dur));
		snprintf(act_s[i], sizeof act_s[i], "mpick:%d", i);
		rows[i] = (SRow){
			.t = "act", .k = "", .icon = "music",
			.title = c->title, .d = "MP3",
			.v = dur_s[i],
			.act = act_s[i],
		};
	}
	rows_build(L, rows, ms.n, 440, 220, 1040);
	lscroll_keep(L, rrect(440, 180, 1040, 720),
		     (int)rows_height(rows, ms.n, 1040));
}

static void now_draw(gw_surface *s, Layer *L, float now)
{
	(void)L;
	MusClip *c = &ms.list[ms.idx];
	double pos = pos_now();
	int dur = c->dur;

	/* album-art tile */
	R art = rrect(760, 176, 400, 400);
	gradmark_draw(s, art, "music", G_VIOLET);

	text_c(F24, s, OTV_W / 2, 668, c->title, C_TEXT);
	text_c(F18, s, OTV_W / 2, 708,
	       ms.list[ms.idx].path[0] ? "MB230 · internal storage" : "", C_T2);

	/* progress */
	R bar = rrect(440, 764, 1040, 8);
	int pct = dur > 0 ? (int)(pos * 100 / dur) : 0;
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	track_draw(s, bar, pct);
	text_tl(F18, s, 440, 788, fmt_t((int)pos), C_T2);
	{
		char r[16];
		snprintf(r, sizeof r, "%s", fmt_t(dur));
		text_tl(F18, s, 1480 - 60, 788, r, C_T2);
	}

	text_c(F20, s, OTV_W / 2, 872, ms.playing ? "Playing" : "Paused",
	       ms.playing ? (Col){ 61, 214, 176, 255 } : C_T3);
	text_c(F18, s, OTV_W / 2, 1020,
	       "OK  pause/resume   ·   ◀ ▶  ±10 s   ·   Back  list", C_T3);
	(void)now;
}

static void list_draw(gw_surface *s, Layer *L, float now)
{
	text_tl(F18, s, 440, 104, "LISTEN", C_T3);
	text_tl(F52, s, 440, 132, "Music", C_TEXT);
	R region = L->sreg;
	gfx_clip(region);
	float oy = -(float)L->scroll_y;
	for (int i = 0; i < ms.n && i < L->ncnt; i++) {
		R rr = L->n[i].r;
		rr.y += oy;
		if (rr.y + rr.h < region.y || rr.y > region.y + region.h)
			continue;
		row_draw(s, L, i, &rows[i], rr, now, i == ms.n - 1);
	}
	gfx_clip_off();
	if (ms.n == 0)
		text_c(F20, s, OTV_W / 2, 480,
		       "No .mp3 files found in the storage folders", C_T3);
}

static void music_draw(gw_surface *s, Layer *L, float now)
{
	if (ms.view == M_NOW)
		now_draw(s, L, now);
	else
		list_draw(s, L, now);
}

static bool music_back(void)
{
	if (ms.view == M_NOW) {
		stop_playback();
		ms.view = M_LIST;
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
	if (ms.list[ms.idx].dur > 0 && pos > ms.list[ms.idx].dur + 2) {
		/* clock ran past the container: move on */
		if (ms.idx + 1 < ms.n)
			start_track(ms.idx + 1, 0);
		else {
			ms.playing = false;
			scene_refresh();
		}
		return;
	}
	if (ms.advance) { /* the pump thread reached the end */
		ms.advance = 0;
		if (ms.idx + 1 < ms.n)
			start_track(ms.idx + 1, 0);
		else {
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

/* Open TV gateway — the device port layer.
 *
 * This is the only device-specific API in the OS. Everything above it
 * (launcher UI, settings services, later store/tv apps) stays device-agnostic.
 * Public API today: KMS/DRM display + evdev input (the five-interface plan:
 * EGL/GLES2, DRM planes, V4L2, ALSA, CEC/IR will be added here over time,
 * each behind the same narrow interface style).
 */
#ifndef GATEWAY_H
#define GATEWAY_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ── Display (KMS/DRM today; EGL/GLES2 backend lands behind this API) ── */
typedef struct gw_surface {
	int w, h;           /* pixels */
	int stride;         /* bytes per row */
	uint32_t *pix;      /* BGRX8888 (XRGB little-endian) */
} gw_surface;

int  gw_display_open(void);              /* 0 = ok; output is 1920×1080 */
void gw_display_close(void);
gw_surface *gw_display_fb(void);         /* surface to draw into (back buffer) */
void gw_display_present(void);           /* scanout */
void gw_display_damage(int x, int y, int w, int h); /* hint, may be ignored */
/* Full-screen tint the backend can apply for free while compositing (the
 * launcher's backlight/night-light/colour-temperature dim). Returns 1 when
 * the backend took it over — the CPU must then skip its own full-screen
 * alpha blend. Colours and alpha are 0..255. */
int gw_display_tint(int r, int g, int b, int a);

/* ── Input (evdev → the remote-key model; pointer for mouse/touch) ────── */
typedef enum {
	GWK_NONE = 0,
	GWK_UP, GWK_DOWN, GWK_LEFT, GWK_RIGHT,
	GWK_OK, GWK_BACK, GWK_HOME, GWK_MENU,
	GWK_VOLUP, GWK_VOLDOWN, GWK_MUTE,
	GWK_CHUP, GWK_CHDOWN,
} gw_key;

typedef struct {
	gw_key key;
	bool down;
	/* pointer event (mouse/touch): key is GWK_NONE. Move = !down (hover),
	 * click = down && !right, right-click = down && right (options). */
	bool pointer;
	bool right;
	int x, y;             /* 0..screen */
} gw_input_event;

int  gw_input_open(void);
void gw_input_close(void);
/* Waits up to timeout_ms; returns number of events stored (0 = timeout). */
int  gw_input_poll(gw_input_event *ev, int max, int timeout_ms);
/* Pointer helper for the engine: focus/click hit-testing uses the screen
 * size the display reported (defaults 1920×1080 on the host dev loop). */
void gw_input_screen_size(int *w, int *h);

/* ── Clock (monotonic, process-relative) ─────────────────────────────── */
float gw_now(void);                  /* seconds since process start */

/* ── Audio (S16LE interleaved PCM push; backend from device.conf [audio]).
 *    The UI decodes media audio to 48 kHz stereo S16 and pushes frames;
 *    a backend that cannot open returns non-zero from gw_audio_open and
 *    the player simply runs video-only. ────────────────────────────────── */
int  gw_audio_open(int rate, int channels);   /* 0 = ok, -1 = no audio */
int  gw_audio_write(const int16_t *pcm, int frames); /* 0 = ok */
void gw_audio_close(void);
int  gw_audio_volume_get(void);      /* 0..100, -1 = not supported */
void gw_audio_volume_set(int pct);   /* 0..100 (backend maps to the mixer) */
int  gw_audio_volume_gain(void);     /* software gain in effect (100 = none) */

/* ── Compressed offload (the Novatek audio DSP behind /dev/snd/comprC2D1).
 *    Feed whole compressed frames (MP3/AAC) and the DSP decodes them: no A7
 *    cycles, no swresample, exactly the path the stock player uses. Optional:
 *    a build/board without the node reports 0 from _enabled() and the caller
 *    keeps decoding in software. ────────────────────────────────────────── */
enum { GW_AUDIO_MP3 = 2 /* SND_AUDIOCODEC_MP3 */,
       GW_AUDIO_AAC = 6 /* SND_AUDIOCODEC_AAC */ };
int  gw_audio_offload_enabled(void);          /* config + node present */
int  gw_audio_offload_open(int codec, int rate, int channels, int bitrate);
int  gw_audio_offload_write(const void *buf, size_t n); /* bytes or -1 */
double gw_audio_offload_pos(void);            /* seconds decoded by DSP */
int  gw_audio_offload_pending(void);          /* bytes still queued */
int  gw_audio_offload_healthy(void);          /* 0 = stalled: fall back */
int  gw_audio_offload_active(void);           /* 1 while the DSP is held */
int  gw_audio_offload_reset(void);            /* flush + restart (seek) */
void gw_audio_offload_close(void);

/* ── Platform watchdog ──────────────────────────────────────────────────
 * Kick the platform WDT so the TV doesn't reset while we run. Backends with
 * no watchdog (host/guest) use the weak no-op in gateway/time.c; the MB230
 * gateway overrides it with a real STBC FreshWDT ioctl on /dev/video28. */
void gw_wdt_kick(void);

/* ── Host dev-iteration hooks (host-only backends implement these; the OS
 *    build links stubs from main.c — see gateway/hostdev/) ────────────── */
void host_tick(int ms);              /* advance the scripted-input clock */
void host_shot(const char *name);    /* dump current frame to name.argb */

/* ── Time (local) ─────────────────────────────────────────────────────── */
void gw_time_parts(int *h, int *m, int *s, int *wd, int *day, int *mon, int *year);
const char *gw_wd_name(int wd);      /* "Sunday" … */
const char *gw_mon_name(int mon);    /* "January" … */

/* monotonic seconds since process start (the engine's clock) */
float gw_now(void);

#include "gateway/device.h"

#endif /* GATEWAY_H */

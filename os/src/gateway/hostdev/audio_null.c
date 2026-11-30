/* gateway/hostdev/audio_null.c — no audio device on the host dev loop.
 * gw_audio_open returns -1 so the player runs video-only. */
#include "gateway/gateway.h"

int gw_audio_open(int rate, int channels)
{
	(void)rate;
	(void)channels;
	return -1;
}

int gw_audio_write(const int16_t *pcm, int frames)
{
	(void)pcm;
	(void)frames;
	return -1;
}

void gw_audio_close(void) {}

int gw_audio_volume_get(void) { return -1; }
void gw_audio_volume_set(int pct) { (void)pct; }
int gw_audio_volume_gain(void) { return 100; }

/* no DSP compressed offload on this backend: callers keep decoding */
int gw_audio_offload_enabled(void) { return 0; }
int gw_audio_offload_open(int codec, int rate, int channels, int bitrate)
{
	(void)codec;
	(void)rate;
	(void)channels;
	(void)bitrate;
	return -1;
}
int gw_audio_offload_write(const void *buf, size_t n)
{
	(void)buf;
	(void)n;
	return -1;
}
double gw_audio_offload_pos(void) { return 0; }
int gw_audio_offload_pending(void) { return 0; }
int gw_audio_offload_healthy(void) { return 0; }
int gw_audio_offload_active(void) { return 0; }
int gw_audio_offload_reset(void) { return -1; }
void gw_audio_offload_close(void) {}

/* gateway/guest/audio_null.c — QEMU guest has no sound wiring yet
 * (upstream Task 16 audio half): video-only for now. */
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

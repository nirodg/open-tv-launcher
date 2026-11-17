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

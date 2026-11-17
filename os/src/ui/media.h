/* ui/media.h — real playback via the FFmpeg libraries (LGPL).
 * Video decodes through media_frame(); audio-only files (the Music app)
 * play through media_audio_pull(), which streams 48 kHz stereo S16 to the
 * gateway audio backend and paces itself on the device buffer. */
#ifndef OTV_MEDIA_H
#define OTV_MEDIA_H
#include "ui.h"

/* Container duration probe (seconds, 0 on failure) — cheap, no decoder. */
double media_probe_duration(const char *path);

/* A decoding session. media_frame() returns XRGB8888 pixels for a
 * timestamp, seeking internally when the jump is backward or large. */
typedef struct Media Media;
Media *media_open(const char *path);
void media_close(Media *m);
const uint32_t *media_frame(Media *m, double ts); /* NULL while buffering */
int media_w(const Media *m);
int media_h(const Media *m);

/* Audio-only sessions (Music app). */
Media *media_open_audio(const char *path);
int media_audio_pull(Media *m, double pos);   /* 1 = more to come, 0 = end */
void media_audio_stop(Media *m);              /* drop the device, keep state */
double media_audio_pos(const Media *m);       /* last streamed position (s) */

/* ID3/container title+artist from the header (cheap: no decode). */
void media_meta(const char *path, char *title, size_t tsz,
		char *artist, size_t asz);

#endif /* OTV_MEDIA_H */

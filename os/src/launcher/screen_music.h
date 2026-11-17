/* launcher/screen_music.h — the Music app. */
#ifndef OTV_SCREEN_MUSIC_H
#define OTV_SCREEN_MUSIC_H
#include "ui.h"

extern const Screen music_screen;

/* returns true when the act was a music-app act (act.c dispatch hook) */
bool music_act(const char *cmd, const char *arg);

#endif /* OTV_SCREEN_MUSIC_H */

/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EARPORT_PLAYBACK_H
#define EARPORT_PLAYBACK_H

#include <stdbool.h>

typedef struct Playback Playback;
typedef void (*PlaybackStarted)(void *data);

/* Metadata only. No audio ports are opened. NULL if built without PipeWire. */
Playback *playback_new(PlaybackStarted started, void *data);
void playback_free(Playback *playback);
bool playback_active(Playback *playback);

#endif

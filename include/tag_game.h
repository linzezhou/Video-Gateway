#pragma once
#include "frame.h"

/* Initialize the detector and clue sender. */
int tag_game_open(const char *host,
                  unsigned short port,
                  uint32_t width,
                  uint32_t height);

/* Submit an occasional frame for recognition. */
void tag_game_submit(const frame_t *f);

/* Stop the detector and release resources. */
void tag_game_close(void);

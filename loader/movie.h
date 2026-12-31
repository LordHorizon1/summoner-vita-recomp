#pragma once
#include <stdint.h>
/* The host plays the entire movie synchronously. No Bink handle crosses into guest memory. */
int movie_play(const char *name);
int movie_begin(void);
void movie_present(const uint8_t *rgba);
void movie_end(void);
void movie_sound_start(void);
int movie_mix(int16_t *out, unsigned frames);

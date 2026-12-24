#pragma once
#include "cpu.h"
void sound_timers(CPU *c);           /* once a frame, on the game's thread */
void sound_report(unsigned frames);

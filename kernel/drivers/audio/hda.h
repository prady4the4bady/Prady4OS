/* kernel/drivers/audio/hda.h -- DDR-1241 §5.3: one HD Audio output stream over a
 * ring in memory. kernel/syscall/sys_audio.c fills the ring. */
#pragma once
#include <stdint.h>

#define HDA_PERIOD_FRAMES 480u                      /* 10 ms at 48 kHz */
#define HDA_PERIOD_BYTES  (HDA_PERIOD_FRAMES * 4u)
#define HDA_PERIODS       32u

void     hda_init(uint8_t bus, uint8_t dev, uint8_t func);
int16_t *hda_ring(void);        /* HDA_PERIODS periods, or 0: no card */
void     hda_run(int on);       /* the caller serialises these two */
unsigned hda_period(void);      /* the period that is playing */
int      audio_quiet(void);     /* sys_audio.c: all that programs wrote was played */

/* kernel/drivers/audio/hda_codec.h -- DDR-1241 §5.2: find the way from a codec's
 * output pins to its converters and open it. No hardware access of its own, so
 * tools/ci/hda_codec_test.c runs it on the host. */
#pragma once
#include <stdint.h>

/* Send a 20-bit verb to node nid. 0 and the answer in *r, or -1. */
typedef int (*hda_verb_fn)(void *ctx, uint8_t nid, uint32_t verb, uint32_t *r);

/* Converters get stream `tag`, first channel 0, and format `fmt`. How many pins
 * play now: 0 when the codec has none that can. */
int hda_codec_setup(hda_verb_fn verb, void *ctx, uint8_t tag, uint16_t fmt);

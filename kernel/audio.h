/* kernel/audio.h -- DDR-1241 §5.5: SYS_AUDIO's ops, for the kernel and programs.
 * Sound is 48,000 frames per second; a frame is two int16_t, left and right. */
#pragma once

#define AUDIO_OPEN   1          /* (0) -> handle | -EMFILE|-ENOSPC|-ENOMEM|-EPERM */
#define AUDIO_WRITE  2          /* (handle, ptr, bytes) -> bytes taken; sleeps while full */
#define AUDIO_VOLUME 3          /* (handle, left, right), 0..256 -> 0 */
#define AUDIO_DRAIN  4          /* (handle) -> 0 when all of it was played */
#define AUDIO_CLOSE  5          /* (handle) -> 0; drops what is not mixed yet */
#define AUDIO_MASTER 6          /* (0..256), sovereign -> the old one */
#define AUDIO_INFO   7          /* (struct audio_info *) -> 0 */

struct audio_info {
    unsigned int  rate, channels;
    unsigned int  free;         /* streams that nobody has open */
    unsigned int  master;
    unsigned long behind;       /* how often mixing was too late for the card */
};

/* APR to the audio DSP: core, AFE (speaker port), ADM (COPP), ASM (PCM stream) (q6.c). */
#ifndef Q6_H
#define Q6_H
#include <stdint.h>

#define APR_CHAN "apr_audio_svc"

void q6_start(void (*idle)(void));	/* want the APR channel; idle() runs while we wait (one ~5 ms slice) */
int q6_open(void);			/* the channel is up */
int q6_core_ready(unsigned tries);	/* 1 when AVCS says ready */
void q6_versions(void);			/* AVS build and each service's API version */
int q6_tone(unsigned secs, unsigned hz, int dbfs);	/* speaker port + stream, a tone; 0 = it played */
void q6_teardown(void);			/* undo whatever q6_tone has set up (safe to call twice) */

#endif

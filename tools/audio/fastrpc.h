/* fastrpc with the audio DSP over GLINK, and the listener for its static PDs (fastrpc.c). */
#ifndef FASTRPC_H
#define FASTRPC_H
#include <stdint.h>

int frpc_start(void);				/* buffers (needs dsp_smmu_init), want the channel */
int frpc_channel_open(void);
int frpc_attach(const char *name, uint32_t pd);	/* pd 0 root, 2 sensors; then serves its reverse calls */
void frpc_poll(void);				/* call from the main loop */
unsigned frpc_calls(void);			/* reverse calls served */

#endif

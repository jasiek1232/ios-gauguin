/* GLINK with the audio DSP over SMEM, polled, channels by name (adsp_link.c). */
#ifndef ADSP_LINK_H
#define ADSP_LINK_H
#include <stdint.h>

typedef void (*adsp_rx_t)(const uint8_t *data, uint32_t len);

extern int adsp_link_verbose;
uint64_t adsp_link_ms(void);
int adsp_link_init(void);			/* SMEM FIFOs, then our VERSION */
int adsp_link_want(const char *name, adsp_rx_t cb);	/* open it (now or when the DSP does) */
int adsp_link_is_open(const char *name);	/* both sides open and acked */
int adsp_link_poll(unsigned ms);		/* handle what arrived, for ms (0 = once) */
int adsp_link_send(const char *name, const void *data, uint32_t len);
void adsp_link_list(void);

#endif

/* QRTR with the audio DSP, pd-mapper and TFTP on it (qrtr_adsp.c). */
#ifndef QRTR_ADSP_H
#define QRTR_ADSP_H

int qrtr_adsp_start(void);	/* open IPCRTR; HELLO and our servers follow when the DSP says hello */
int qrtr_adsp_up(void);		/* the DSP's HELLO came */

#endif

/* QRTR with the audio DSP, pd-mapper and TFTP on it (qrtr_adsp.c). */
#ifndef QRTR_ADSP_H
#define QRTR_ADSP_H

int qrtr_adsp_start(void);	/* open IPCRTR; HELLO and our servers follow when the DSP says hello */
int qrtr_adsp_up(void);		/* the DSP's HELLO came */
int qrtr_servreg_ready(void);	/* the DSP's servreg notifier (0x42, instance 74) is known */
int qrtr_servreg_listen(const char *path);	/* register for a PD's state ("msm/adsp/audio_pd") */

#endif

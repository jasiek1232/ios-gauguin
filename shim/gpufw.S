/*
 * GMU firmware for PROBE=gpu (a619_gmu.bin from the phone's vendor
 * partition, research/vendor/... by default; never committed). Other
 * builds get an empty blob.
 */
	.section .rodata
	.balign 16
	.global gmu_fw
	.global gmu_fw_end
gmu_fw:
#ifdef GMU_FW_PATH
	.incbin GMU_FW_PATH
#endif
gmu_fw_end:

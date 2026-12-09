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

/*
 * 5d: the phone's CP microcode (a630_sqe.fw) and zap shader (a615_zap.mdt =
 * ELF header + hash segment, a615_zap.b02 = the loadable segment), same
 * source and same rule: embedded at build time, never committed.
 */
	.balign 16
	.global sqe_fw
	.global sqe_fw_end
sqe_fw:
#ifdef SQE_FW_PATH
	.incbin SQE_FW_PATH
#endif
sqe_fw_end:
	.balign 16
	.global zap_mdt
	.global zap_mdt_end
zap_mdt:
#ifdef ZAP_MDT_PATH
	.incbin ZAP_MDT_PATH
#endif
zap_mdt_end:
	.balign 16
	.global zap_b02
	.global zap_b02_end
zap_b02:
#ifdef ZAP_B02_PATH
	.incbin ZAP_B02_PATH
#endif
zap_b02_end:

# AP MBIST/MCHECK production test module. It is always compiled and linked;
# CONFIG_AP_MBIST_ENABLE only gates the bk_init() hook call and the
# 4 KB CP-SRAM stub window reserved by the SoC linker script.
list(APPEND incs
	ap_mbist
	ap_mbist/include
	)

list(APPEND srcs
	ap_mbist/ap_mbist.c
	ap_mbist/ap_mbist_payloads.c
	)

set(incs ${incs} PARENT_SCOPE)
set(srcs ${srcs} PARENT_SCOPE)

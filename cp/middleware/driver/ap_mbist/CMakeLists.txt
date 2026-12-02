# AP MBIST/MCHECK production test module. CONFIG_AP_MBIST_ENABLE gates both the
# sources and the bk_init() hook call plus the 4 KB CP-SRAM stub window reserved
# by the SoC linker script; a disabled module must not link its NSC gateway
# calls into an image whose secure side was built without CONFIG_AP_MBIST_NSC.
list(APPEND incs
	ap_mbist
	ap_mbist/include
	)

if(CONFIG_AP_MBIST_ENABLE)
	if(NOT CONFIG_SPE)
		# NSC veneer prototypes for the Secure-only MCHK and SYS_CFG windows.
		list(APPEND incs ${CMAKE_CURRENT_LIST_DIR}/../../../components/tfm/tfm/interface/include)
	endif()

	list(APPEND srcs
		ap_mbist/ap_mbist.c
		ap_mbist/ap_mbist_payloads.c
		)
endif()

set(incs ${incs} PARENT_SCOPE)
set(srcs ${srcs} PARENT_SCOPE)

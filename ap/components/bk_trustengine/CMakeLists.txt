set(incs)
set(srcs)

if (CONFIG_BK_GCM)
	list(APPEND srcs
		bk_gcm.c
		bk_gcm_pal.c

		dubhe_driver/src/common/dubhe_driver.c
		dubhe_driver/src/common/dubhe_event.c
		dubhe_driver/src/common/dubhe_intr_handler.c
		dubhe_driver/src/crypto/aead/dubhe_gcm.c
		dubhe_driver/src/crypto/mac/dubhe_ghash.c
		dubhe_driver/src/crypto/otp/dubhe_otp.c
		dubhe_driver/src/crypto/sca/dubhe_sca.c
		dubhe_driver/src/crypto/trng/dubhe_trng.c
		dubhe_driver/src/hal_pal/pal_log.c
		dubhe_driver/src/hal_pal/pal_mutex.c
		dubhe_driver/src/hal_pal/pal_preempt.c
		dubhe_driver/src/hal_pal/pal_semaphore.c
		dubhe_driver/src/hal_pal/pal_signal.c
		dubhe_driver/src/hal_pal/pal_string.c
		dubhe_driver/src/hal_pal/pal_time.c
	)

	list(APPEND incs
		dubhe_driver/inc
		dubhe_driver/inc/common
		dubhe_driver/inc/crypto
		spe/inc
		spe/inc/hal
		spe/inc/pal
	)
endif()

armino_component_register(SRCS "${srcs}"
	INCLUDE_DIRS "${incs}"
	PRIV_REQUIRES bk_common driver
)

if (CONFIG_BK_GCM)
	target_compile_definitions(${COMPONENT_LIB} PRIVATE
		DUBHE_SECURE
		ARM_CE_DUBHE_SCA
		ARM_CE_DUBHE_OTP
		ARM_CE_DUBHE_TRNG
		DUBHE_FOR_RUNTIME
	)
endif()

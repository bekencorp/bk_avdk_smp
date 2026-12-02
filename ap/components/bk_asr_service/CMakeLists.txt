set(incs)
set(srcs "")
set(priv_requires avdk_utils bk_common include wanson wanson_armino bk_tflite_micro)

if (CONFIG_ASR_SERVICE)
	list(APPEND srcs
		src/bk_asr.c
		src/bk_asr_service.c
	)

if (CONFIG_WANSON_ASR OR CONFIG_WANSON_ARMINO_ASR)
    set(incs wanson)
	list(APPEND incs
		wanson
	)
	list(APPEND srcs
		wanson/bk_wanson_asr_intf.c
	)
endif()

if (CONFIG_BEKEN_KWS)
    set(incs bk_kws)
	list(APPEND incs
		bk_kws
	)
	list(APPEND srcs
		bk_kws/bk_kws_asr_intf.c
	)
	list(APPEND priv_requires bk_cli webclient)
	if (CONFIG_WIFI_VNET_CONTROLLER)
		list(APPEND priv_requires bk_wifi)
	endif()

	# KWS model prebuilt lib ships next to the KWS interface (bk_kws/), in two
	# variants: libkws_model.a (built-in array) and libkws_model_vfs.a (from
	# udisk/VFS). Select the right one per project config so both internal and
	# released builds pick the correct variant (this component lives under
	# ap/components and is kept in the released SDK).
	if(CONFIG_SOC_BK7259)
		set(KWS_MODEL_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/bk_kws/bk7259")
	endif()

	if (CONFIG_BEKEN_KWS_MODEL_FROM_UDISK)
		set(KWS_MODEL_LIB_NAME "libkws_model_vfs.a")
		set(KWS_MODEL_LIB_DESC "VFS/file")
	else()
		set(KWS_MODEL_LIB_NAME "libkws_model.a")
		set(KWS_MODEL_LIB_DESC "built-in array")
	endif()

	# A project may carry its own copy of the model lib under
	# <project>/ap/bk_asr_service; when the matching variant is present there it
	# takes priority over the copy shipped with this component, so projects can
	# swap models without patching the SDK.
	armino_build_get_property(KWS_PROJECT_DIR PROJECT_DIR)
	if (KWS_PROJECT_DIR AND EXISTS "${KWS_PROJECT_DIR}/ap/bk_asr_service/${KWS_MODEL_LIB_NAME}")
		set(KWS_MODEL_LIB_DIR "${KWS_PROJECT_DIR}/ap/bk_asr_service")
		set(KWS_MODEL_LIB_DESC "${KWS_MODEL_LIB_DESC}, project override")
	endif()

	set(LIB_KWS_MODEL_FILE_PATH "${KWS_MODEL_LIB_DIR}/${KWS_MODEL_LIB_NAME}")
	message(STATUS "KWS model lib: ${LIB_KWS_MODEL_FILE_PATH} (${KWS_MODEL_LIB_DESC})")

endif()

endif()

if (CONFIG_ADK_OBS_UTIL)
	list(APPEND priv_requires audio_utils)
endif()

armino_component_register(
    SRCS "${srcs}"
	INCLUDE_DIRS "${incs}"
	PRIV_REQUIRES "${priv_requires}"
)

if (CONFIG_BEKEN_KWS AND LIB_KWS_MODEL_FILE_PATH AND EXISTS ${LIB_KWS_MODEL_FILE_PATH})
	get_filename_component(kws_model_lib_name ${LIB_KWS_MODEL_FILE_PATH} NAME)
	add_prebuilt_library(${kws_model_lib_name} "${LIB_KWS_MODEL_FILE_PATH}")
	target_link_libraries(${COMPONENT_LIB} INTERFACE ${kws_model_lib_name})
endif()

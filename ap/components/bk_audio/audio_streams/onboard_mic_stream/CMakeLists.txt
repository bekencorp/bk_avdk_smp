set(incs .)

set(srcs)

if (CONFIG_ADK_ONBOARD_MIC_STREAM)

if (CONFIG_ADK_ONBOARD_MIC_STREAM_V2)
    list(APPEND srcs
            v2.0/onboard_mic_stream_v2.c
        )
endif()

endif()

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}" PRIV_REQUIRES bk_common)
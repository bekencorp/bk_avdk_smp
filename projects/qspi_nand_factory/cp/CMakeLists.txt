set(incs .)
set(srcs cp_main.c)

if (CONFIG_VND_CAL)
if (CONFIG_OVERRIDE_VND_CAL)
    list(APPEND srcs
        vnd_cal.c
    )
endif()
endif()

# ---------------------------------------------------------------------------
# Factory NAND agent on the CP.
#
# The QSPI controller, external SPI-NAND protocol engine and the Dhara FTL are
# kept in the AP tree (they are also used by the production firmware on the AP).
# The factory CP image compiles those exact sources into this project component
# instead of duplicating them under cp/.  AP-only headers are added with
# -idirafter so they can never shadow a CP header with the same name.
# ---------------------------------------------------------------------------
set(AP_ROOT "${ARMINO_PATH}/../ap")

if (CONFIG_QSPI)
    list(APPEND srcs
        ${AP_ROOT}/middleware/driver/qspi/qspi_driver.c
        ${AP_ROOT}/middleware/soc/bk7259_ap/hal/qspi_hal.c
    )
    if (CONFIG_QSPI_STATIS)
        list(APPEND srcs
            ${AP_ROOT}/middleware/driver/qspi/qspi_statis.c
        )
    endif()
    # CP names the QSPI1 interrupt source INT_SRC_AP_QSPI1; it is only used
    # inside qspi_driver.c, so a per-component define keeps the AP source
    # untouched.
    add_compile_options(
        -DINT_SRC_QSPI1=INT_SRC_AP_QSPI1
        "SHELL:-idirafter ${AP_ROOT}/include"
        "SHELL:-idirafter ${AP_ROOT}/middleware/driver/qspi"
        "SHELL:-idirafter ${AP_ROOT}/middleware/soc/common/hal/include"
        "SHELL:-idirafter ${AP_ROOT}/middleware/soc/common/soc/include"
        "SHELL:-idirafter ${AP_ROOT}/middleware/soc/bk7259_ap/hal"
        "SHELL:-idirafter ${AP_ROOT}/middleware/soc/bk7259_ap/soc"
    )
endif()

if (CONFIG_QSPI_NAND_FLASH)
    list(APPEND srcs
        ${AP_ROOT}/components/bk_external_flash/qspi_flash/qspi_nand_flash.c
        ${AP_ROOT}/components/bk_external_flash/qspi_flash/qspi_nand_bbm.c
        ${AP_ROOT}/components/bk_external_flash/qspi_flash/nand/qspi_nand_gd5f05.c
    )
    add_compile_options(
        "SHELL:-idirafter ${AP_ROOT}/components/bk_external_flash/qspi_flash"
        "SHELL:-idirafter ${AP_ROOT}/components/bk_external_flash/qspi_flash/nand"
    )
endif()

if (CONFIG_DHARA_FTL)
    list(APPEND srcs
        ${AP_ROOT}/components/dhara/dhara/error.c
        ${AP_ROOT}/components/dhara/dhara/journal.c
        ${AP_ROOT}/components/dhara/dhara/map.c
        ${AP_ROOT}/components/dhara/dhara_nand_qspi.c
        ${AP_ROOT}/components/dhara/nand_ftl.c
    )
    add_compile_options(
        "SHELL:-idirafter ${AP_ROOT}/components/dhara"
        "SHELL:-idirafter ${AP_ROOT}/components/dhara/dhara"
    )
endif()

if (CONFIG_NAND_HOST_AGENT)
    list(APPEND srcs
        ${AP_ROOT}/components/dhara/nand_host_agent.c
        ${AP_ROOT}/components/dhara/nand_host_proto.c
    )
endif()

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}"
    PRIV_REQUIRES driver bk7259 bk_pm bk_common bk_log cmsis os_source)

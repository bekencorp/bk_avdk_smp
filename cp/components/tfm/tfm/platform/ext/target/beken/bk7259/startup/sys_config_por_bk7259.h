/*
 * Shared POR (power-on reset) threshold configuration for the BK7259 BL2 and
 * secure image reset handlers. Modeled on the BK7236N bootloader
 * sys_hal_set_por_detect() (gerrit 102040): raise the POR / vbat detect
 * thresholds so that, while VBAT is below the threshold, the chip is held
 * in reset and execution does not proceed at a marginal supply.
 *
 * The includer must define POR_SYS_REG_BASE (the system register base
 * address of its build environment) before including this file; it then
 * gets a file-local (static) sys_config_por().
 */
#ifndef SYS_CONFIG_POR_BK7259_H
#define SYS_CONFIG_POR_BK7259_H

#define POR_REG_WRITE(addr, val)  (*(volatile uint32_t *)(addr) = (uint32_t)(val))
#define POR_REG_READ(addr)        (*(volatile uint32_t *)(addr))

#define POR_SYS_ANASPI_FREQ_ADDR   (POR_SYS_REG_BASE + (0xbU << 2))
#define POR_SYS_ANAREG_STAT_ADDR   (POR_SYS_REG_BASE + (0x3aU << 2))
#define POR_SYS_ANAREGB_STAT_ADDR  (POR_SYS_REG_BASE + (0x3bU << 2))
#define POR_SYS_ANA_REG0_ADDR      (POR_SYS_REG_BASE + (0x40U << 2))
#define POR_SYS_ANA_REG9_ADDR      (POR_SYS_REG_BASE + (0x49U << 2))
#define POR_SYS_ANA_REG10_ADDR     (POR_SYS_REG_BASE + (0x4aU << 2))
#define POR_SYS_ANA_REG11_ADDR     (POR_SYS_REG_BASE + (0x4bU << 2))

/* sys reg 0x0b [0:5] anaspi_freq: analog SPI clock divider. */
#define POR_ANASPI_FREQ_MASK       (0x3FU)
/* 0x49[15] vporsel: 0:1.8V por, 1:2.8V por */
#define POR_REG9_VPORSEL_POS       (15U)
/* 0x4b[14:13] vbatdetsel<1:0>: vbat det select, 00:2.8V; ... 11:3.0V */
#define POR_REG11_VBATDETSEL_POS   (13U)
#define POR_REG11_VBATDETSEL_MASK  (0x3U)
/* 0x4a[9] spi_latch1v: spi latch control */
#define POR_REG10_SPI_LATCH1V_POS  (9U)

#define POR_VPORSEL_HIGH_REF_3V    (1U)
#define POR_VBATDETSEL_2V9         (0U)
#define POR_VBATDETSEL_2V96        (1U)

/* Same default values as sys_hal_early_init() / bl2_clock_analog_early_init(). */
#define POR_ANA_REG9_DEFAULT       (0x57E627E6U)
#define POR_ANA_REG10_DEFAULT      (0x786BC867U)
#define POR_ANA_REG11_DEFAULT      (0xC3DD4587U)

static void sys_config_por_delay(volatile uint32_t times)
{
    while (times--) {
    }
}

static void sys_config_por_analog_write(uint32_t addr, uint32_t value)
{
    uint32_t idx = (addr - POR_SYS_ANA_REG0_ADDR) >> 2;

    POR_REG_WRITE(addr, value);

    /* Wait for the analog SPI transfer to complete via sys reg 0x3a
     * (ANAREG_STAT) / 0x3b[31] (ANAREGB_STAT), same as the middleware
     * sys_ll_set_analog_reg_value(). */
    if (idx < 32U) {
        while (POR_REG_READ(POR_SYS_ANAREG_STAT_ADDR) & (1U << idx)) {
        }
    } else {
        while (POR_REG_READ(POR_SYS_ANAREGB_STAT_ADDR) & (1U << 31U)) {
        }
    }
}

static int sys_config_por(void)
{
    /* Already configured (e.g. latched by BL2, or analog state kept across
     * deepsleep wakeup): skip so the POR threshold is latched only once. */
    if (POR_REG_READ(POR_SYS_ANA_REG9_ADDR) & (1U << POR_REG9_VPORSEL_POS)) {
        return 1;
    }

    uint32_t ana_reg9  = POR_ANA_REG9_DEFAULT;
    uint32_t ana_reg10 = POR_ANA_REG10_DEFAULT;
    uint32_t ana_reg11 = POR_ANA_REG11_DEFAULT;

    /* Set the analog SPI clock divider to 2; keep it at 2 afterwards (no restore). */
    POR_REG_WRITE(POR_SYS_ANASPI_FREQ_ADDR,(POR_REG_READ(POR_SYS_ANASPI_FREQ_ADDR) & ~POR_ANASPI_FREQ_MASK) | 2U);
    sys_config_por_delay(100);

    /* 0x49[15] vporsel = 1: 2.8V por threshold. */
    ana_reg9 |= (POR_VPORSEL_HIGH_REF_3V << POR_REG9_VPORSEL_POS);
    /* 0x4b[14:13] vbatdetsel = 1: 2.96V vbat detect threshold. */
    ana_reg11 &= ~(POR_REG11_VBATDETSEL_MASK << POR_REG11_VBATDETSEL_POS);
    ana_reg11 |= (POR_VBATDETSEL_2V96 << POR_REG11_VBATDETSEL_POS);

    /* 0x4a[9] spi_latch1v = 1 while the POR thresholds are written. */
    ana_reg10 |= (1U << POR_REG10_SPI_LATCH1V_POS);
    sys_config_por_analog_write(POR_SYS_ANA_REG10_ADDR, ana_reg10);
    sys_config_por_analog_write(POR_SYS_ANA_REG9_ADDR, ana_reg9);
    sys_config_por_analog_write(POR_SYS_ANA_REG11_ADDR, ana_reg11);
    /* spi_latch1v 1 -> 0 latches the new POR thresholds in the analog block. */
    ana_reg10 &= ~(1U << POR_REG10_SPI_LATCH1V_POS);
    sys_config_por_analog_write(POR_SYS_ANA_REG10_ADDR, ana_reg10);
    sys_config_por_delay(1000);

    return 0;
}

#endif /* SYS_CONFIG_POR_BK7259_H */

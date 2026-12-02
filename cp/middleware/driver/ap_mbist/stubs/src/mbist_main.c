#include <stdint.h>

#include "mbist_regs.h"

#if CPU_ID == 3
#define REG_PWR_UP        REG32(0x4C220004u)
#define REG_PHY_TST_CTRL0 REG32(0x4C2200B4u)
#define REG_PHY_TST_CTRL1 REG32(0x4C2200B8u)
#define REG_PHY_RSTZ      REG32(0x4C2200A0u)
#define REG_PHY_STATUS    REG32(0x4C2200B0u)
#define REG_LPCLK_CTRL    REG32(0x4C220094u)

#define MEM_ACTIVE_GENERAL0 AP_SYS_CFG(0x26u)
#define MEM_ACTIVE_GENERAL1 AP_SYS_CFG(0x27u)
#define MEM_ACTIVE_BEGIN(step) do { MEM_ACTIVE_GENERAL0 = (uint32_t)(step); } while (0)
#define MEM_ACTIVE_END(step)   do { MEM_ACTIVE_GENERAL1 = (uint32_t)(step); } while (0)

static void dsi_dphy_wr_ctrl(uint8_t test_code, uint8_t test_wr)
{
    REG_PHY_TST_CTRL1 = (uint32_t)test_code + (0x100u << 8);
    REG_PHY_TST_CTRL0 = 0x2u;
    REG_PHY_TST_CTRL0 = 0x0u;
    REG_PHY_TST_CTRL1 = (uint32_t)test_wr;
    REG_PHY_TST_CTRL0 = 0x2u;
    REG_PHY_TST_CTRL0 = 0x0u;
}

static void memory_active_ap(void)
{
    MEM_ACTIVE_BEGIN(1);
    AP_SYS_CFG(0x0Au) = 0xFFFFFFFFu;
    AP_MCHK(0x02u) = 0x7u;
    MEM_ACTIVE_END(1);

    MEM_ACTIVE_BEGIN(2);
    /* Pulse NPU soft-reset (SYS_CFG[0x6] npu_sw_rstn) so ISP/NPU SRAM
     * re-samples EMA after each AP CPU restart. Write 0 then 3. */
    AP_SYS_CFG(0x06u) = 0u;
    AP_SYS_CFG(0x06u) = 3u;
    MEM_ACTIVE_END(2);

    MEM_ACTIVE_BEGIN(3);
    AP_SYS_CFG(0x0Eu) |= (0x1u << 17);
    AP_SYS_CFG(0x0Eu) &= ~(0x1u << 17);
    dsi_dphy_wr_ctrl(0x44u, 0x8Au);
    dsi_dphy_wr_ctrl(0x17u, 0x05u);
    dsi_dphy_wr_ctrl(0x18u, 0x83u);
    dsi_dphy_wr_ctrl(0x18u, 0x1Bu);
    dsi_dphy_wr_ctrl(0x19u, 0x30u);
    REG_PWR_UP = 0x7u;
    REG_PWR_UP = 0xFu;
    REG_PHY_RSTZ = 0xFu;
    MEM_ACTIVE_END(3);

    MEM_ACTIVE_BEGIN(4);
    REG32(0x48020008u) = 0x3u;
    REG32(0x48030008u) = 0x3u;
    MEM_ACTIVE_END(4);

    MEM_ACTIVE_BEGIN(5);
    REG32(0x48040708u) = 0x3u;
    REG32(0x48050708u) = 0x3u;
    REG32(0x4804002Cu) = 0x1u;
    REG32(0x4805002Cu) = 0x1u;
    MEM_ACTIVE_END(5);

    MEM_ACTIVE_BEGIN(6);
    REG32(0x48060008u) = 0x3u;
    REG32(0x48070008u) = 0x3u;
    MEM_ACTIVE_END(6);

    MEM_ACTIVE_BEGIN(7);
    REG32(0x48082008u) = 0x3u;
    MEM_ACTIVE_END(7);

    MEM_ACTIVE_BEGIN(8);
    REG32(0x48092288u) = 0x3u;
    REG32(0x480922A8u) = 0x1u;
    MEM_ACTIVE_END(8);

    MEM_ACTIVE_BEGIN(9);
    REG32(0x480A0714u) |= (0x1u << 14);
    MEM_ACTIVE_END(9);

    MEM_ACTIVE_BEGIN(10);
    REG32(0x48110008u) = 0x3u;
    MEM_ACTIVE_END(10);

    MEM_ACTIVE_BEGIN(11);
    REG32(0x4C040010u) = 0x1FFFu;
    REG32(0x4C040400u) |= (0x3u << 1);
    AP_SYS_CFG(0x26u) = REG32(0x4C042114u);
    REG32(0x4C040014u) = 0x1u;
    MEM_ACTIVE_END(11);

    MEM_ACTIVE_BEGIN(12);
    REG32(0x4C10000Cu) &= 0x03FFFFFFu;
    MEM_ACTIVE_END(12);

    MEM_ACTIVE_BEGIN(13);
    REG32(0x4C210008u) &= ~(0x1u << 10);
    REG32(0x4C2100F4u) &= ~(0x1u << 8);
    MEM_ACTIVE_END(13);

    MEM_ACTIVE_BEGIN(14);
    REG32(0x4C280000u) = (1u << 10);
    REG32(0x4C280100u) = (1u << 2) | (1u << 1);
    REG32(0x4C280104u) = (1u << 11) | (1u << 9) | (1u << 8) |
                         (1u << 2) | (1u << 0);
    MEM_ACTIVE_END(14);

    MEM_ACTIVE_BEGIN(15);
    REG32(0x4C2C241Cu) = (1u << 15) | (1u << 10) | (1u << 5) | (1u << 0);
    REG32(0x4C2C2420u) = 0xFu;
    REG32(0x4C2D602Cu) = (1u << 13) | (1u << 12) | (1u << 10) |
                         (1u << 8) | (1u << 6) | (1u << 4) |
                         (1u << 2) | (1u << 0);
    REG32(0x4C2C24BCu) = 2u;
    REG32(0x4C2D6044u) = 2u;
    MEM_ACTIVE_END(15);

    MEM_ACTIVE_BEGIN(16);
    REG32(0x48200010u) = 0x28180000u;
    REG32(0x48200008u) |= 0x1u;
    REG32(0x48200008u) &= ~0x1u;
    MEM_ACTIVE_END(16);

    mbist_dsb();

    MEM_ACTIVE_BEGIN(17);
    while ((REG_PHY_STATUS & 0x1u) == 0u) {
    }
    MEM_ACTIVE_END(17);

    MEM_ACTIVE_BEGIN(18);
    while ((REG_PHY_STATUS & 0x4u) == 0u) {
    }
    REG_LPCLK_CTRL = 0x3u;
    MEM_ACTIVE_END(18);
}
#endif

int mbist_main(void)
{
#if CPU_ID == 3
    memory_active_ap();
#endif

    MBIST_STATUS_REG = MBIST_DONE_MAGIC;
    mbist_dsb();
    return 0;
}

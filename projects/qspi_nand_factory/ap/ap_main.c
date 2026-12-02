#include "bk_private/bk_init.h"
#include <components/system.h>

/*
 * Factory AP image.
 *
 * The factory CP image owns UART0 and the external QSPI SPI-NAND (agent, FTL
 * and the QSPI controller all run on the CP). The AP is started only to keep
 * the AP power domain alive, which is where the QSPI controller lives, so
 * there is nothing to initialise here.
 *
 * The console is muted before bk_init(): its boot logs used to contain "OK"
 * tokens (AT/BLE init), and the host's "nand_agent" handshake searches the UART
 * stream for "OK". Keeping the AP silent makes that handshake deterministic.
 */
int main(void)
{
    bk_set_printf_enable(0);

    bk_init();

    return 0;
}

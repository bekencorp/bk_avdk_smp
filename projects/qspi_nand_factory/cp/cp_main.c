#include "bk_private/bk_init.h"
#include <components/system.h>
#include <os/os.h>
#include <components/shell_task.h>
#include <modules/pm.h>
#include <driver/pwr_clk.h>

extern void rtos_set_user_app_entry(beken_thread_function_t entry);

#if CONFIG_NAND_HOST_AGENT
#include "nand_host_agent.h"

#define NAND_PREP_TASK_PRIO         BEKEN_DEFAULT_WORKER_PRIORITY
#define NAND_PREP_TASK_STACK_SIZE   (16 * 1024)
#define NAND_PREP_TASK_NAME         "nand_agent_prep"

static beken_thread_t s_nand_prep_thread = NULL;

static void nand_agent_prep_task(void *arg)
{
    bk_err_t ret;

    (void)arg;

    /* QSPI probe + Dhara journal scan need this 16KB stack, not the small
     * shell/CLI tasks. In the wipe image this also erases the FTL partition
     * before the host can open a session. */
    if (bk_nand_host_agent_init() != 0) {
        /* Keep s_boot_ready false: the CLI answers BUSY so the host retries
         * instead of issuing a 0xBB handshake nobody is polling for. */
        BK_LOGE(NULL, "nand_agent: agent init failed\r\n");
        s_nand_prep_thread = NULL;
        rtos_delete_thread(NULL);
        return;
    }
    ret = bk_nand_host_agent_prepare();
    if (ret == BK_OK) {
        bk_nand_host_agent_ready();
    } else {
        BK_LOGE(NULL, "nand_agent: FTL prepare failed: %d\r\n", ret);
    }

    s_nand_prep_thread = NULL;
    rtos_delete_thread(NULL);
}
#endif

void user_app_main(void) {
    bk_start_ap_system();

#if CONFIG_NAND_HOST_AGENT
    /* QSPI lives in the AP power domain: bring the AP up first, then let the
     * FTL come up from a task with enough stack for the QSPI probe and the
     * Dhara journal scan. The 'nand_agent' command answers BUSY until ready.
     * Pin to CPU0: the CP is SMP with per-core D-cache and no coherency, so
     * the FTL context must be built and consumed on one core (the session
     * task is pinned to CPU0 in the agent too). */
    if (rtos_core0_create_thread(&s_nand_prep_thread,
                           NAND_PREP_TASK_PRIO,
                           NAND_PREP_TASK_NAME,
                           (beken_thread_function_t)nand_agent_prep_task,
                           NAND_PREP_TASK_STACK_SIZE,
                           NULL) != BK_OK) {
        BK_LOGE(NULL, "nand_agent: create prep task failed\r\n");
    }
#endif
}

int main(void)
{
    rtos_set_user_app_entry((beken_thread_function_t)user_app_main);
    bk_init();

    return 0;
}
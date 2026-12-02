#include <stdint.h>
#include <os/mem.h>
#include <os/str.h>
#include <os/os.h>
#include <components/log.h>
#include "hal_hci_recovery.h"
#include "hal_hci_internal.h"
#include "hci_parse.h"

#define LOG_TAG "hcirecov"
#define LOG_LEVEL LOG_LEVEL_INFO

#define SECONDARY_RECOVERY_MAX_LINKS     8
#define SECONDARY_RECOVERY_MAX_ATTEMPTS  3
#define SECONDARY_RECOVERY_RETRY_DELAY_MS 200
#define SECONDARY_CFG_MAX_PARAM_LEN      255
#define SECONDARY_LINK_SUPV_TO_DEFAULT   0x7D00

typedef enum
{
    SECONDARY_CTRL_READY = 0,
    SECONDARY_CTRL_BSC_RESET,
    SECONDARY_CTRL_HCI_RECOVERY,
    SECONDARY_CTRL_HOST_CLEANUP,
    SECONDARY_CTRL_RETRY_WAIT,
    SECONDARY_CTRL_FAILED,
} secondary_ctrl_state_t;

typedef enum
{
    SECONDARY_RECOVERY_MSG_START = 1,
    SECONDARY_RECOVERY_MSG_EXIT,
} secondary_recovery_msg_type_t;

typedef struct
{
    uint8_t type;
    uint8_t error_code;
} secondary_recovery_msg_t;

typedef struct
{
    uint16_t handle;
    uint16_t tx_pending;
    uint16_t supervision_timeout;
    uint8_t link_type;
    uint8_t valid;
    uint8_t bd_addr[6];
} secondary_link_t;

typedef enum
{
    SECONDARY_CFG_EVENT_MASK = 0,
    SECONDARY_CFG_EVENT_MASK_PAGE_2,
    SECONDARY_CFG_EVENT_FILTER,
    SECONDARY_CFG_DEFAULT_LINK_POLICY,
    SECONDARY_CFG_SIMPLE_PAIRING_MODE,
    SECONDARY_CFG_LOCAL_NAME,
    SECONDARY_CFG_EXTENDED_INQUIRY_RESPONSE,
    SECONDARY_CFG_CLASS_OF_DEVICE,
    SECONDARY_CFG_CURRENT_IAC,
    SECONDARY_CFG_PAGE_TIMEOUT,
    SECONDARY_CFG_HOST_BUFFER_SIZE,
    SECONDARY_CFG_CTRL_TO_HOST_FLOW_CTRL,
    SECONDARY_CFG_PAGE_SCAN_ACTIVITY,
    SECONDARY_CFG_INQ_SCAN_ACTIVITY,
    SECONDARY_CFG_INQ_MODE,
    SECONDARY_CFG_INQ_SCAN_TYPE,
    SECONDARY_CFG_PAGE_SCAN_TYPE,
    SECONDARY_CFG_CONNECTION_ACCEPT_TIMEOUT,
    SECONDARY_CFG_AUTHENTICATION_ENABLE,
    SECONDARY_CFG_VOICE_SETTING,
    SECONDARY_CFG_SYNC_FLOW_CTRL_ENABLE,
    SECONDARY_CFG_AFH_HOST_CHANNEL_CLASS,
    SECONDARY_CFG_AFH_CHANNEL_ASSESSMENT_MODE,
    SECONDARY_CFG_INQUIRY_TX_POWER_LEVEL,
    SECONDARY_CFG_DEFAULT_ERRONEOUS_DATA_REPORTING,
    SECONDARY_CFG_FLOW_CONTROL_MODE,
    SECONDARY_CFG_LE_HOST_SUPPORT,
    SECONDARY_CFG_SECURE_CONNECTIONS_HOST_SUPPORT,
    SECONDARY_CFG_EXTENDED_PAGE_TIMEOUT,
    SECONDARY_CFG_EXTENDED_INQUIRY_LENGTH,
    SECONDARY_CFG_SCAN_ENABLE,
    SECONDARY_CFG_COUNT,
} secondary_cfg_index_t;

typedef struct
{
    uint16_t opcode;
    uint8_t len;
    uint8_t valid;
    uint8_t param[SECONDARY_CFG_MAX_PARAM_LEN];
} secondary_cfg_t;

typedef struct
{
    volatile secondary_ctrl_state_t state;
    uint8_t initialized;
    uint8_t error_code;
    uint32_t generation;
    beken_thread_t thread;
    beken_queue_t queue;
    beken_mutex_t lock;
    secondary_link_t links[SECONDARY_RECOVERY_MAX_LINKS];
    secondary_cfg_t cfg[SECONDARY_CFG_COUNT];
    secondary_cfg_t *event_filters;
    uint32_t event_filter_count;
    uint32_t event_filter_capacity;
    secondary_cfg_t pending_cfg;
    uint8_t pending_cfg_valid;
    uint16_t pending_supervision_handle;
    uint16_t pending_supervision_timeout;
    uint8_t pending_supervision_valid;
    hal_hci_recovery_ops_t ops;
    bk_bluetooth_secondary_callback_t *secondary_cb;
} secondary_recovery_env_t;

static secondary_recovery_env_t s_secondary_recovery;

static secondary_link_t *hal_hci_recovery_find_link_locked(uint16_t handle);

static uint8_t hal_hci_recovery_is_synchronous_link(uint8_t link_type)
{
    return link_type == 0 || link_type == 2;
}

/* Caller must hold s_secondary_recovery.lock. */
static secondary_link_t *hal_hci_recovery_find_acl_by_addr_locked(const uint8_t *bd_addr)
{
    for (uint32_t i = 0; i < SECONDARY_RECOVERY_MAX_LINKS; i++)
    {
        secondary_link_t *link = &s_secondary_recovery.links[i];

        if (link->valid && link->link_type == 1 &&
                !os_memcmp(link->bd_addr, bd_addr, sizeof(link->bd_addr)))
        {
            return link;
        }
    }

    return NULL;
}

/* Caller must hold s_secondary_recovery.lock. */
static void hal_hci_recovery_set_supervision_timeout_locked(secondary_link_t *link,
        uint16_t supervision_timeout)
{
    link->supervision_timeout = supervision_timeout;

    if (link->link_type != 1)
    {
        return;
    }

    for (uint32_t i = 0; i < SECONDARY_RECOVERY_MAX_LINKS; i++)
    {
        secondary_link_t *sync_link = &s_secondary_recovery.links[i];

        if (sync_link->valid && hal_hci_recovery_is_synchronous_link(sync_link->link_type) &&
                !os_memcmp(sync_link->bd_addr, link->bd_addr, sizeof(link->bd_addr)))
        {
            sync_link->supervision_timeout = supervision_timeout;
        }
    }
}

uint8_t hal_hci_recovery_active(void)
{
    return s_secondary_recovery.initialized && s_secondary_recovery.state != SECONDARY_CTRL_READY;
}

static const uint16_t s_secondary_cfg_opcodes[SECONDARY_CFG_COUNT] =
{
    [SECONDARY_CFG_EVENT_MASK] = APP_HCI_SET_EVT_MASK_CMD_OPCODE,
    [SECONDARY_CFG_EVENT_MASK_PAGE_2] = APP_HCI_SET_EVT_MASK_PAGE_2_CMD_OPCODE,
    [SECONDARY_CFG_EVENT_FILTER] = APP_HCI_SET_EVT_FILTER_CMD_OPCODE,
    [SECONDARY_CFG_DEFAULT_LINK_POLICY] = APP_HCI_WR_DFT_LINK_POL_STG_CMD_OPCODE,
    [SECONDARY_CFG_SIMPLE_PAIRING_MODE] = APP_HCI_WR_SP_MODE_CMD_OPCODE,
    [SECONDARY_CFG_LOCAL_NAME] = APP_HCI_WR_LOCAL_NAME_CMD_OPCODE,
    [SECONDARY_CFG_EXTENDED_INQUIRY_RESPONSE] = APP_HCI_WR_EXT_INQ_RSP_CMD_OPCODE,
    [SECONDARY_CFG_CLASS_OF_DEVICE] = APP_HCI_WR_CLASS_OF_DEV_CMD_OPCODE,
    [SECONDARY_CFG_CURRENT_IAC] = APP_HCI_WR_CURR_IAC_LAP_CMD_OPCODE,
    [SECONDARY_CFG_PAGE_TIMEOUT] = APP_HCI_WR_PAGE_TO_CMD_OPCODE,
    [SECONDARY_CFG_HOST_BUFFER_SIZE] = APP_HCI_HOST_BUF_SIZE_CMD_OPCODE,
    [SECONDARY_CFG_CTRL_TO_HOST_FLOW_CTRL] = APP_HCI_SET_CTRL_TO_HOST_FLOW_CTRL_CMD_OPCODE,
    [SECONDARY_CFG_PAGE_SCAN_ACTIVITY] = APP_HCI_WR_PAGE_SCAN_ACT_CMD_OPCODE,
    [SECONDARY_CFG_INQ_SCAN_ACTIVITY] = APP_HCI_WR_INQ_SCAN_ACT_CMD_OPCODE,
    [SECONDARY_CFG_INQ_MODE] = APP_HCI_WR_INQ_MODE_CMD_OPCODE,
    [SECONDARY_CFG_INQ_SCAN_TYPE] = APP_HCI_WR_INQ_SCAN_TYPE_CMD_OPCODE,
    [SECONDARY_CFG_PAGE_SCAN_TYPE] = APP_HCI_WR_PAGE_SCAN_TYPE_CMD_OPCODE,
    [SECONDARY_CFG_CONNECTION_ACCEPT_TIMEOUT] = APP_HCI_WR_CON_ACCEPT_TO_CMD_OPCODE,
    [SECONDARY_CFG_AUTHENTICATION_ENABLE] = APP_HCI_WR_AUTH_EN_CMD_OPCODE,
    [SECONDARY_CFG_VOICE_SETTING] = APP_HCI_WR_VOICE_STG_CMD_OPCODE,
    [SECONDARY_CFG_SYNC_FLOW_CTRL_ENABLE] = APP_HCI_WR_SYNC_FLOW_CTRL_EN_CMD_OPCODE,
    [SECONDARY_CFG_AFH_HOST_CHANNEL_CLASS] = APP_HCI_SET_AFH_HOST_CH_CLASS_CMD_OPCODE,
    [SECONDARY_CFG_AFH_CHANNEL_ASSESSMENT_MODE] = APP_HCI_WR_AFH_CH_ASSESS_MODE_CMD_OPCODE,
    [SECONDARY_CFG_INQUIRY_TX_POWER_LEVEL] = APP_HCI_WR_INQ_TX_PWR_LVL_CMD_OPCODE,
    [SECONDARY_CFG_DEFAULT_ERRONEOUS_DATA_REPORTING] = APP_HCI_WR_DFT_ERR_DATA_REP_CMD_OPCODE,
    [SECONDARY_CFG_FLOW_CONTROL_MODE] = APP_HCI_WR_FLOW_CNTL_MODE_CMD_OPCODE,
    [SECONDARY_CFG_LE_HOST_SUPPORT] = APP_HCI_WR_LE_HOST_SUPP_CMD_OPCODE,
    [SECONDARY_CFG_SECURE_CONNECTIONS_HOST_SUPPORT] = APP_HCI_WR_SEC_CON_HOST_SUPP_CMD_OPCODE,
    [SECONDARY_CFG_EXTENDED_PAGE_TIMEOUT] = APP_HCI_WR_EXT_PAGE_TO_CMD_OPCODE,
    [SECONDARY_CFG_EXTENDED_INQUIRY_LENGTH] = APP_HCI_WR_EXT_INQ_LEN_CMD_OPCODE,
    [SECONDARY_CFG_SCAN_ENABLE] = APP_HCI_WR_SCAN_EN_CMD_OPCODE,
};

static int hal_hci_recovery_cfg_index(uint16_t opcode)
{
    for (uint32_t i = 0; i < SECONDARY_CFG_COUNT; i++)
    {
        if (s_secondary_cfg_opcodes[i] == opcode)
        {
            return i;
        }
    }

    return -1;
}

/* Caller must hold s_secondary_recovery.lock. */
static void hal_hci_recovery_clear_event_filters_locked(void)
{
    if (s_secondary_recovery.event_filters)
    {
        os_free(s_secondary_recovery.event_filters);
    }

    s_secondary_recovery.event_filters = NULL;
    s_secondary_recovery.event_filter_count = 0;
    s_secondary_recovery.event_filter_capacity = 0;
}

/* Caller must hold s_secondary_recovery.lock. */
static int32_t hal_hci_recovery_append_event_filter_locked(void)
{
    if (s_secondary_recovery.event_filter_count == s_secondary_recovery.event_filter_capacity)
    {
        uint32_t capacity = s_secondary_recovery.event_filter_capacity ?
                            s_secondary_recovery.event_filter_capacity * 2 : 4;
        secondary_cfg_t *filters = os_malloc(capacity * sizeof(*filters));

        if (!filters)
        {
            return -1;
        }

        if (s_secondary_recovery.event_filter_count)
        {
            os_memcpy(filters, s_secondary_recovery.event_filters,
                      s_secondary_recovery.event_filter_count * sizeof(*filters));
        }

        if (s_secondary_recovery.event_filters)
        {
            os_free(s_secondary_recovery.event_filters);
        }

        s_secondary_recovery.event_filters = filters;
        s_secondary_recovery.event_filter_capacity = capacity;
    }

    s_secondary_recovery.event_filters[s_secondary_recovery.event_filter_count++] =
        s_secondary_recovery.pending_cfg;
    return 0;
}

void hal_hci_recovery_cache_candidate(uint16_t opcode, const uint8_t *param, uint8_t param_len)
{
    int index = hal_hci_recovery_cfg_index(opcode);

    if (opcode == APP_HCI_WR_LINK_SUPV_TO_CMD_OPCODE)
    {
        if (!s_secondary_recovery.lock || hal_hci_recovery_active() || param_len != 4)
        {
            return;
        }

        rtos_lock_mutex(&s_secondary_recovery.lock);
        s_secondary_recovery.pending_supervision_handle =
            ((uint16_t)param[1] << 8 | param[0]) & 0x0fff;
        s_secondary_recovery.pending_supervision_timeout = (uint16_t)param[3] << 8 | param[2];
        s_secondary_recovery.pending_supervision_valid = 1;
        rtos_unlock_mutex(&s_secondary_recovery.lock);
        return;
    }

    if (!s_secondary_recovery.lock || index < 0 || hal_hci_recovery_active())
    {
        return;
    }

    rtos_lock_mutex(&s_secondary_recovery.lock);
    s_secondary_recovery.pending_cfg.opcode = opcode;
    s_secondary_recovery.pending_cfg.len = param_len;
    s_secondary_recovery.pending_cfg.valid = 1;

    if (param_len)
    {
        os_memcpy(s_secondary_recovery.pending_cfg.param, param, param_len);
    }

    s_secondary_recovery.pending_cfg_valid = 1;
    rtos_unlock_mutex(&s_secondary_recovery.lock);
}

void hal_hci_recovery_cache_complete(uint16_t opcode, uint8_t status)
{
    int index = hal_hci_recovery_cfg_index(opcode);

    if (opcode == APP_HCI_WR_LINK_SUPV_TO_CMD_OPCODE)
    {
        if (!s_secondary_recovery.lock)
        {
            return;
        }

        rtos_lock_mutex(&s_secondary_recovery.lock);

        if (s_secondary_recovery.pending_supervision_valid)
        {
            if (!status)
            {
                secondary_link_t *link = hal_hci_recovery_find_link_locked(
                                             s_secondary_recovery.pending_supervision_handle);

                if (link)
                {
                    hal_hci_recovery_set_supervision_timeout_locked(
                        link, s_secondary_recovery.pending_supervision_timeout);
                }
                else
                {
                    LOGW("supervision timeout link 0x%x not found",
                         s_secondary_recovery.pending_supervision_handle);
                }
            }

            s_secondary_recovery.pending_supervision_valid = 0;
        }

        rtos_unlock_mutex(&s_secondary_recovery.lock);
        return;
    }

    if (!s_secondary_recovery.lock || index < 0)
    {
        return;
    }

    rtos_lock_mutex(&s_secondary_recovery.lock);

    if (s_secondary_recovery.pending_cfg_valid &&
            s_secondary_recovery.pending_cfg.opcode == opcode)
    {
        if (!status)
        {
            if (opcode == APP_HCI_SET_EVT_FILTER_CMD_OPCODE)
            {
                uint8_t clear = s_secondary_recovery.pending_cfg.len == 1 &&
                                s_secondary_recovery.pending_cfg.param[0] == 0;

                if (clear)
                {
                    hal_hci_recovery_clear_event_filters_locked();
                }
                else if (hal_hci_recovery_append_event_filter_locked())
                {
                    LOGE("alloc event filter cache err");
                    goto cache_done;
                }

                // #region debug-point A:event-filter-cache
                LOGD("event filter cache slot %u clear %u",
                     s_secondary_recovery.event_filter_count ?
                     s_secondary_recovery.event_filter_count - 1 : 0, clear);
                // #endregion
            }
            else
            {
                s_secondary_recovery.cfg[index] = s_secondary_recovery.pending_cfg;
            }
        }

cache_done:
        s_secondary_recovery.pending_cfg_valid = 0;
        s_secondary_recovery.pending_cfg.valid = 0;
    }

    rtos_unlock_mutex(&s_secondary_recovery.lock);
}

static int32_t hal_hci_recovery_restore_event_filters(uint32_t *restored)
{
    uint32_t count;

    rtos_lock_mutex(&s_secondary_recovery.lock);
    count = s_secondary_recovery.event_filter_count;
    rtos_unlock_mutex(&s_secondary_recovery.lock);

    for (uint32_t i = 0; i < count; i++)
    {
        secondary_cfg_t cfg;
        int32_t ret;

        rtos_lock_mutex(&s_secondary_recovery.lock);
        cfg = s_secondary_recovery.event_filters[i];
        rtos_unlock_mutex(&s_secondary_recovery.lock);

        LOGI("restore HCI event filter %u/%u, param len %u", i + 1, count, cfg.len);
        ret = s_secondary_recovery.ops.send_cmd_sync(cfg.opcode, cfg.param, cfg.len);

        if (ret)
        {
            LOGE("restore event filter %u err %d", i, ret);
            return ret;
        }

        (*restored)++;
    }

    return 0;
}

static int32_t hal_hci_recovery_restore_cfg(void)
{
    int32_t ret = 0;
    uint32_t restored = 0;

    LOGI("restore standard HCI reset");
    ret = s_secondary_recovery.ops.send_cmd_sync(APP_HCI_RESET_CMD_OPCODE, NULL, 0);

    if (ret)
    {
        LOGE("restore HCI reset err %d", ret);
        return ret;
    }

    for (uint32_t i = 0; i < SECONDARY_CFG_COUNT; i++)
    {
        secondary_cfg_t cfg;

        if (i == SECONDARY_CFG_EVENT_FILTER)
        {
            ret = hal_hci_recovery_restore_event_filters(&restored);

            if (ret)
            {
                return ret;
            }

            continue;
        }

        rtos_lock_mutex(&s_secondary_recovery.lock);
        cfg = s_secondary_recovery.cfg[i];
        rtos_unlock_mutex(&s_secondary_recovery.lock);

        if (!cfg.valid)
        {
            continue;
        }

        LOGI("restore HCI command 0x%04x, param len %u", cfg.opcode, cfg.len);

        // #region debug-point C:restore-parameters
        LOGD("restore op 0x%04x params=%02x%02x%02x%02x%02x%02x%02x%02x",
             cfg.opcode,
             cfg.len > 0 ? cfg.param[0] : 0, cfg.len > 1 ? cfg.param[1] : 0,
             cfg.len > 2 ? cfg.param[2] : 0, cfg.len > 3 ? cfg.param[3] : 0,
             cfg.len > 4 ? cfg.param[4] : 0, cfg.len > 5 ? cfg.param[5] : 0,
             cfg.len > 6 ? cfg.param[6] : 0, cfg.len > 7 ? cfg.param[7] : 0);
        // #endregion

        ret = s_secondary_recovery.ops.send_cmd_sync(cfg.opcode, cfg.param, cfg.len);

        if (ret)
        {
            LOGE("restore command 0x%04x err %d", cfg.opcode, ret);
            return ret;
        }

        restored++;
    }

    LOGI("HCI persistent config restore done, count %u", restored);
    return 0;
}

static uint8_t hal_hci_recovery_secondary_handle(uint16_t handle)
{
    handle &= 0x0fff;

    return s_secondary_recovery.secondary_cb &&
           handle >= s_secondary_recovery.secondary_cb->acl_handle_threshold_min &&
           handle <= s_secondary_recovery.secondary_cb->acl_handle_threshold_max;
}

/* Caller must hold s_secondary_recovery.lock. */
static secondary_link_t *hal_hci_recovery_find_link_locked(uint16_t handle)
{
    handle &= 0x0fff;

    for (uint32_t i = 0; i < SECONDARY_RECOVERY_MAX_LINKS; i++)
    {
        if (s_secondary_recovery.links[i].valid &&
                s_secondary_recovery.links[i].handle == handle)
        {
            return &s_secondary_recovery.links[i];
        }
    }

    return NULL;
}

static uint16_t hal_hci_recovery_max_supervision_timeout(void)
{
    uint16_t max_timeout = 0;

    rtos_lock_mutex(&s_secondary_recovery.lock);

    for (uint32_t i = 0; i < SECONDARY_RECOVERY_MAX_LINKS; i++)
    {
        if (s_secondary_recovery.links[i].valid &&
                s_secondary_recovery.links[i].supervision_timeout > max_timeout)
        {
            max_timeout = s_secondary_recovery.links[i].supervision_timeout;
        }
    }

    rtos_unlock_mutex(&s_secondary_recovery.lock);
    return max_timeout;
}

/* Caller must hold s_secondary_recovery.lock. */
static secondary_link_t *hal_hci_recovery_get_link_locked(uint16_t handle, uint8_t link_type,
        const uint8_t *bd_addr)
{
    secondary_link_t *link = hal_hci_recovery_find_link_locked(handle);

    if (link)
    {
        if (bd_addr)
        {
            os_memcpy(link->bd_addr, bd_addr, sizeof(link->bd_addr));
        }

        return link;
    }

    for (uint32_t i = 0; i < SECONDARY_RECOVERY_MAX_LINKS; i++)
    {
        if (!s_secondary_recovery.links[i].valid)
        {
            link = &s_secondary_recovery.links[i];
            os_memset(link, 0, sizeof(*link));
            link->handle = handle & 0x0fff;
            link->link_type = link_type;
            link->supervision_timeout = link_type == 1 ? SECONDARY_LINK_SUPV_TO_DEFAULT : 0;

            if (bd_addr)
            {
                os_memcpy(link->bd_addr, bd_addr, sizeof(link->bd_addr));
            }

            link->valid = 1;
            return link;
        }
    }

    LOGE("secondary link table full, handle 0x%x", handle);
    return NULL;
}

void hal_hci_recovery_track_event(uint8_t evt, const uint8_t *buff, uint16_t input_len)
{
    uint16_t handle;
    secondary_link_t *link;

    if (!s_secondary_recovery.lock || input_len < 3 || input_len < (uint16_t)buff[1] + 3)
    {
        return;
    }

    rtos_lock_mutex(&s_secondary_recovery.lock);

    switch (evt)
    {
    case 0x03: /* Connection Complete */
        if (buff[1] >= 11 && !buff[2])
        {
            handle = ((uint16_t)buff[4] << 8 | buff[3]) & 0x0fff;

            if (hal_hci_recovery_secondary_handle(handle))
            {
                hal_hci_recovery_get_link_locked(handle, buff[11], buff + 5);
            }
        }
        break;

    case 0x2c: /* Synchronous Connection Complete */
    case 0x3d: /* Enhanced Synchronous Connection Complete */
        if (buff[1] >= 12 && !buff[2])
        {
            handle = ((uint16_t)buff[4] << 8 | buff[3]) & 0x0fff;

            if (hal_hci_recovery_secondary_handle(handle))
            {
                link = hal_hci_recovery_get_link_locked(handle, buff[11], buff + 5);

                if (link)
                {
                    secondary_link_t *acl = hal_hci_recovery_find_acl_by_addr_locked(link->bd_addr);

                    if (acl)
                    {
                        link->supervision_timeout = acl->supervision_timeout;
                        LOGI("synchronous link 0x%04x inherit ACL 0x%04x supervision timeout 0x%04x",
                             handle, acl->handle, acl->supervision_timeout);
                    }
                }
            }
        }
        break;

    case 0x38: /* Link Supervision Timeout Changed */
        if (buff[1] >= 4)
        {
            handle = ((uint16_t)buff[3] << 8 | buff[2]) & 0x0fff;
            link = hal_hci_recovery_find_link_locked(handle);
            LOGI("supervision evt handle 0x%04x timeout 0x%04x found %u", handle,
                 (uint16_t)buff[5] << 8 | buff[4], !!link);

            if (link)
            {
                hal_hci_recovery_set_supervision_timeout_locked(
                    link, (uint16_t)buff[5] << 8 | buff[4]);
            }
        }
        break;

    case 0x05: /* Disconnection Complete */
        if (buff[1] >= 4 && !buff[2])
        {
            handle = ((uint16_t)buff[4] << 8 | buff[3]) & 0x0fff;
            link = hal_hci_recovery_find_link_locked(handle);

            if (link)
            {
                os_memset(link, 0, sizeof(*link));
            }
        }
        break;

    case 0x13: /* Number Of Completed Packets */
        if (buff[1] >= 1 && buff[1] >= (uint16_t)(1 + 4 * buff[2]))
        {
            for (uint32_t i = 0; i < buff[2]; i++)
            {
                const uint8_t *entry = buff + 3 + 4 * i;
                uint16_t completed;

                handle = ((uint16_t)entry[1] << 8 | entry[0]) & 0x0fff;
                completed = (uint16_t)entry[3] << 8 | entry[2];
                link = hal_hci_recovery_find_link_locked(handle);

                if (link)
                {
                    if (completed > link->tx_pending)
                    {
                        LOGW("completed %u exceeds pending %u, handle 0x%x",
                             completed, link->tx_pending, handle);
                        link->tx_pending = 0;
                    }
                    else
                    {
                        link->tx_pending -= completed;
                    }
                }
            }
        }
        break;

    default:
        break;
    }

    rtos_unlock_mutex(&s_secondary_recovery.lock);
}

void hal_hci_recovery_acl_tx(uint16_t handle)
{
    secondary_link_t *link;

    if (!s_secondary_recovery.lock || !hal_hci_recovery_secondary_handle(handle))
    {
        return;
    }

    rtos_lock_mutex(&s_secondary_recovery.lock);
    link = hal_hci_recovery_find_link_locked(handle);

    if (!link &&
            (s_secondary_recovery.state == SECONDARY_CTRL_HOST_CLEANUP ||
             s_secondary_recovery.state == SECONDARY_CTRL_FAILED))
    {
        rtos_unlock_mutex(&s_secondary_recovery.lock);
        return;
    }

    if (!link)
    {
        link = hal_hci_recovery_get_link_locked(handle, 1, NULL);
    }

    if (link)
    {
        if (link->tx_pending != UINT16_MAX)
        {
            link->tx_pending++;
        }
        else
        {
            LOGE("ACL pending overflow, handle 0x%x", handle);
        }
    }

    rtos_unlock_mutex(&s_secondary_recovery.lock);
}

static void hal_hci_recovery_host_cleanup(void)
{
    rtos_lock_mutex(&s_secondary_recovery.lock);
    s_secondary_recovery.ops.lock_pending_cmds();

    /* Report synchronous links first so the ACL cleanup does not free the
     * device instance before the Host delivers the audio disconnect event. */
    for (uint32_t report_acl = 0; report_acl <= 1; report_acl++)
    {
        for (uint32_t i = 0; i < SECONDARY_RECOVERY_MAX_LINKS; i++)
        {
            secondary_link_t *link = &s_secondary_recovery.links[i];
            uint8_t is_acl = link->link_type == 1;

            if (!link->valid || is_acl != report_acl)
            {
                continue;
            }

            LOGI("cleanup secondary link 0x%x, type %u, pending %u",
                 link->handle, link->link_type, link->tx_pending);
            s_secondary_recovery.ops.report_link_cleanup(link->handle, link->link_type, link->tx_pending);
            os_memset(link, 0, sizeof(*link));
        }
    }

    s_secondary_recovery.ops.unlock_pending_cmds();
    rtos_unlock_mutex(&s_secondary_recovery.lock);
    LOGI("secondary Host cleanup done");
}

void hal_hci_recovery_request(uint8_t error_code)
{
    secondary_recovery_msg_t msg =
    {
        .type = SECONDARY_RECOVERY_MSG_START,
        .error_code = error_code,
    };

    if (!s_secondary_recovery.initialized)
    {
        LOGE("recovery not ready, hardware error 0x%x", error_code);
        return;
    }

    if (s_secondary_recovery.state != SECONDARY_CTRL_READY)
    {
        LOGW("recovery already active, state %d, error 0x%x",
             s_secondary_recovery.state, error_code);
        s_secondary_recovery.error_code = error_code;
        return;
    }

    s_secondary_recovery.error_code = error_code;
    s_secondary_recovery.generation++;
    s_secondary_recovery.state = SECONDARY_CTRL_BSC_RESET;
    s_secondary_recovery.ops.cancel_cmd_sync();

    rtos_lock_mutex(&s_secondary_recovery.lock);
    s_secondary_recovery.pending_cfg_valid = 0;
    s_secondary_recovery.pending_cfg.valid = 0;
    s_secondary_recovery.pending_supervision_valid = 0;
    rtos_unlock_mutex(&s_secondary_recovery.lock);

    s_secondary_recovery.ops.mark_pending_cmds();

    if (rtos_push_to_queue(&s_secondary_recovery.queue, &msg, 0))
    {
        LOGE("failed to schedule secondary recovery");
        s_secondary_recovery.state = SECONDARY_CTRL_HOST_CLEANUP;
        hal_hci_recovery_host_cleanup();
        s_secondary_recovery.state = SECONDARY_CTRL_FAILED;
        BK_ASSERT_EX(0, "failed to schedule secondary recovery, error 0x%x\n", error_code);
        return;
    }

    LOGW("secondary recovery scheduled, error 0x%x, generation %u",
         error_code, s_secondary_recovery.generation);
}

static void hal_hci_recovery_task(void *arg)
{
    secondary_recovery_msg_t msg;

    (void)arg;

    while (1)
    {
        uint8_t recovered = 0;
        uint8_t parser_ready = 1;
        int32_t ret = 0;

        if (rtos_pop_from_queue(&s_secondary_recovery.queue, &msg, BEKEN_WAIT_FOREVER))
        {
            continue;
        }

        if (msg.type == SECONDARY_RECOVERY_MSG_EXIT)
        {
            break;
        }

        LOGW("secondary recovery task start, error 0x%x, generation %u",
             msg.error_code, s_secondary_recovery.generation);

        for (uint32_t attempt = 0; attempt < SECONDARY_RECOVERY_MAX_ATTEMPTS; attempt++)
        {
            LOGI("BSC_RESET start, attempt %u/%u",
                 attempt + 1, SECONDARY_RECOVERY_MAX_ATTEMPTS);
            s_secondary_recovery.state = SECONDARY_CTRL_BSC_RESET;
            s_secondary_recovery.ops.cancel_cmd_sync();

            if (parser_ready)
            {
                hci_parser_get_interface()->deinit();
                parser_ready = 0;
            }

            ret = 0;

            if (s_secondary_recovery.secondary_cb && s_secondary_recovery.secondary_cb->deinit)
            {
                ret = s_secondary_recovery.secondary_cb->deinit();
            }

            if (s_secondary_recovery.secondary_cb && s_secondary_recovery.secondary_cb->init)
            {
                int32_t init_ret = s_secondary_recovery.secondary_cb->init(s_secondary_recovery.ops.secondary_report);

                if (init_ret)
                {
                    ret = init_ret;
                }
            }
            else
            {
                ret = -1;
            }

            if (ret)
            {
                LOGE("BSC reset attempt %u failed %d", attempt + 1, ret);
                goto retry;
            }

            {
                uint16_t supervision_timeout = hal_hci_recovery_max_supervision_timeout();

                if (supervision_timeout)
                {
                    uint32_t delay_ms = ((uint32_t)supervision_timeout * 625u + 999u) / 1000u;

                    LOGI("wait max link supervision timeout 0x%x after BSC reset, %u ms",
                         supervision_timeout, delay_ms);
                    rtos_delay_milliseconds(delay_ms);
                }
            }

            LOGI("BSC reset done, reinitialize parser");
            s_secondary_recovery.state = SECONDARY_CTRL_HCI_RECOVERY;
            ret = hci_parser_get_interface()->init((hci_parser_callbacks_t *)s_secondary_recovery.ops.parser_cb);

            if (ret)
            {
                LOGE("parser recovery init err %d", ret);
                goto retry;
            }

            parser_ready = 1;
            LOGI("parser reinitialize done");

#if CONFIG_BLUETOOTH_HOST_ENABLE_H5
            {
                const uint8_t enable_h5 = 1;
                ret = s_secondary_recovery.ops.send_cmd_sync(APP_HCI_VENDOR_H5_INIT_CMD_OPCODE,
                                                             &enable_h5, sizeof(enable_h5));
            }

            if (ret)
            {
                LOGE("H5 vendor enable recovery err %d", ret);
                goto retry;
            }

            ret = hci_parser_get_interface()->set_h5_enable(1);

            if (ret)
            {
                LOGE("H5 negotiation recovery err %d", ret);
                goto retry;
            }

            LOGI("H5 transport ready");
#else
            LOGI("H4 transport ready, skip H5 negotiation");
#endif

            ret = hal_hci_recovery_restore_cfg();

            if (ret)
            {
                LOGE("HCI persistent config recovery err %d", ret);
                goto retry;
            }

            recovered = 1;
            LOGI("secondary HCI recovery succeeded on attempt %u", attempt + 1);
            break;

retry:
            s_secondary_recovery.state = SECONDARY_CTRL_RETRY_WAIT;
            LOGW("recovery attempt %u/%u failed %d, backoff %u ms",
                 attempt + 1, SECONDARY_RECOVERY_MAX_ATTEMPTS, ret,
                 SECONDARY_RECOVERY_RETRY_DELAY_MS * (attempt + 1));
            rtos_delay_milliseconds(SECONDARY_RECOVERY_RETRY_DELAY_MS * (attempt + 1));
        }

        s_secondary_recovery.state = SECONDARY_CTRL_HOST_CLEANUP;
        hal_hci_recovery_host_cleanup();
        /* Allow the Host to consume completed/disconnect events before accepting
         * traffic on newly established secondary links. */
        rtos_delay_milliseconds(20);

        if (recovered)
        {
            s_secondary_recovery.state = SECONDARY_CTRL_READY;
            LOGI("secondary controller is READY");
        }
        else
        {
            s_secondary_recovery.state = SECONDARY_CTRL_FAILED;
            LOGE("secondary recovery failed permanently");
            BK_ASSERT_EX(0, "secondary recovery failed, error 0x%x\n", s_secondary_recovery.error_code);
        }
    }

    rtos_delete_thread(NULL);
}

int32_t hal_hci_recovery_init(const hal_hci_recovery_ops_t *ops,
                              bk_bluetooth_secondary_callback_t *secondary_cb)
{
    int32_t ret;

    os_memset(&s_secondary_recovery, 0, sizeof(s_secondary_recovery));
    s_secondary_recovery.state = SECONDARY_CTRL_READY;
    s_secondary_recovery.ops = *ops;
    s_secondary_recovery.secondary_cb = secondary_cb;

    ret = rtos_init_mutex(&s_secondary_recovery.lock);

    if (ret)
    {
        LOGE("init recovery mutex err %d", ret);
        return -1;
    }

    ret = rtos_init_queue(&s_secondary_recovery.queue,
                          "secondary_recovery",
                          sizeof(secondary_recovery_msg_t),
                          4);

    if (ret)
    {
        rtos_deinit_mutex(&s_secondary_recovery.lock);
        s_secondary_recovery.lock = NULL;
        LOGE("init recovery queue err %d", ret);
        return -1;
    }

    ret = rtos_create_thread(&s_secondary_recovery.thread,
                             BEKEN_DEFAULT_WORKER_PRIORITY,
                             "secondary_recovery",
                             (beken_thread_function_t)hal_hci_recovery_task,
                             4096,
                             NULL);

    if (ret)
    {
        rtos_deinit_queue(&s_secondary_recovery.queue);
        s_secondary_recovery.queue = NULL;
        rtos_deinit_mutex(&s_secondary_recovery.lock);
        s_secondary_recovery.lock = NULL;
        LOGE("create recovery task err %d", ret);
        return -1;
    }

    s_secondary_recovery.initialized = 1;
    LOGI("secondary recovery task ready");
    return 0;
}

void hal_hci_recovery_deinit(void)
{
    secondary_recovery_msg_t msg = {.type = SECONDARY_RECOVERY_MSG_EXIT};

    if (!s_secondary_recovery.initialized)
    {
        return;
    }

    s_secondary_recovery.state = SECONDARY_CTRL_FAILED;
    s_secondary_recovery.ops.cancel_cmd_sync();

    if (s_secondary_recovery.queue)
    {
        rtos_push_to_queue(&s_secondary_recovery.queue, &msg, BEKEN_WAIT_FOREVER);
    }

    if (s_secondary_recovery.thread)
    {
        rtos_thread_join(&s_secondary_recovery.thread);
        s_secondary_recovery.thread = NULL;
    }

    if (s_secondary_recovery.queue)
    {
        rtos_deinit_queue(&s_secondary_recovery.queue);
        s_secondary_recovery.queue = NULL;
    }

    if (s_secondary_recovery.lock)
    {
        rtos_lock_mutex(&s_secondary_recovery.lock);
        hal_hci_recovery_clear_event_filters_locked();
        rtos_unlock_mutex(&s_secondary_recovery.lock);
        rtos_deinit_mutex(&s_secondary_recovery.lock);
        s_secondary_recovery.lock = NULL;
    }

    s_secondary_recovery.initialized = 0;
}

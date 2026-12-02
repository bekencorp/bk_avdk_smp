#include <stdint.h>
#include <string.h>
#include "hal_hci_core.h"
#include <os/mem.h>
#include <os/str.h>
#include "components/bluetooth/bk_ble_types.h"
#include "components/bluetooth/bk_ble.h"
#include "components/bluetooth/bk_dm_bluetooth.h"
#include "bt_ipc_core.h"
#include "hci_distinguish.h"
#include "hal_hci_internal.h"
#include "hci_parse.h"
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
#include "hal_hci_recovery.h"
#endif

#define LOG_TAG "hcidrv"
#define LOG_LEVEL LOG_LEVEL_INFO

enum
{
    MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE,
    MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL,
    MULTI_CONTROLLER_MODE_PRI_BLE_SEC_BT,
    MULTI_CONTROLLER_MODE_PRI_BT_SEC_BLE,
    MULTI_CONTROLLER_MODE_COUNT,
};

enum
{
    MULTI_CONTROLLER_DIR_PRI,
    MULTI_CONTROLLER_DIR_SEC,
    MULTI_CONTROLLER_DIR_ALL,
    MULTI_CONTROLLER_DIR_NOT_SURE,
    MULTI_CONTROLLER_DIR_COUNT,
};

enum
{
    MULTI_CONTROLLER_VOTE_START = 0,
    MULTI_CONTROLLER_VOTE_PRI = MULTI_CONTROLLER_VOTE_START,
    MULTI_CONTROLLER_VOTE_SEC,

    MULTI_CONTROLLER_VOTE_END,
};

typedef struct
{
    uint16_t opcode;
    uint8_t vote;
    uint8_t ret_status;
} multi_ct_cmd_t;

#define MULTI_CONTROLLER_CMD_QUEUE_SIZE 20
#define SECONDARY_HCI_CMD_TIMEOUT_MS     3000

#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
#define SECONDARY_HCI_STATUS_HARDWARE_FAILURE 0x03
#define SECONDARY_HCI_DISCONNECT_TIMEOUT      0x08

static int32_t hci_evt_secondary_report(uint8_t *data, uint32_t len);
static void hal_hci_recovery_cmd_complete_locked(uint16_t opcode, uint8_t status);
static void hal_hci_recovery_mark_pending_cmds(void);
static void hal_hci_recovery_lock_pending_cmds(void);
static void hal_hci_recovery_unlock_pending_cmds(void);
static void hal_hci_recovery_report_link_cleanup(uint16_t handle, uint8_t link_type, uint16_t tx_pending);
#endif

static void notify_parse_packet_ready_ext_cb(void *input_data, uint16_t input_len);
static void notify_encode_packet_ready_cb(void *data, uint16_t len);

static const hci_parser_callbacks_t s_hci_parser_cb =
{
    .notify_parse_packet_ready_ext_cb = notify_parse_packet_ready_ext_cb,
    .notify_encode_packet_ready_cb = notify_encode_packet_ready_cb,
};

static beken_semaphore_t s_secondary_cmd_sem = NULL;
static volatile uint16_t s_secondary_sync_opcode;
static volatile uint8_t s_secondary_sync_status;

static const uint8_t s_controller_mode =
#if CONFIG_BLUETOOTH_MULTI_CONTROLLER

    #if CONFIG_BLUETOOTH_MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE
        MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE
    #elif CONFIG_BLUETOOTH_MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL
        MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL
    #elif CONFIG_BLUETOOTH_MULTI_CONTROLLER_MODE_PRI_BLE_SEC_BT
        MULTI_CONTROLLER_MODE_PRI_BLE_SEC_BT
    #elif CONFIG_BLUETOOTH_MULTI_CONTROLLER_MODE_PRI_BT_SEC_BLE
        MULTI_CONTROLLER_MODE_PRI_BT_SEC_BLE
    #endif

#else
    MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE
    //MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL
#endif
    ;

static bk_bluetooth_secondary_callback_t *s_secondary_cb;
static beken_queue_t s_multi_controller_cmd_queue = NULL;
static beken_mutex_t s_multi_controller_mutex = NULL;
static beken_mutex_t s_secondary_tx_mutex = NULL;

static uint8_t hal_hci_arb_cmd_dir(uint8_t current_controller_mode, uint16_t opcode)
{
    static const uint8_t s_cmd_dir_map[MULTI_CONTROLLER_MODE_COUNT][HCI_CMD_TYPE_COUNT] =
    {
        [MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE] = {MULTI_CONTROLLER_DIR_PRI, MULTI_CONTROLLER_DIR_PRI, MULTI_CONTROLLER_DIR_PRI, MULTI_CONTROLLER_DIR_NOT_SURE, MULTI_CONTROLLER_DIR_PRI},
        [MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL] = {MULTI_CONTROLLER_DIR_SEC, MULTI_CONTROLLER_DIR_SEC, MULTI_CONTROLLER_DIR_SEC, MULTI_CONTROLLER_DIR_NOT_SURE, MULTI_CONTROLLER_DIR_PRI},
        [MULTI_CONTROLLER_MODE_PRI_BLE_SEC_BT] = {MULTI_CONTROLLER_DIR_SEC, MULTI_CONTROLLER_DIR_PRI, MULTI_CONTROLLER_DIR_ALL, MULTI_CONTROLLER_DIR_NOT_SURE, MULTI_CONTROLLER_DIR_PRI},
        [MULTI_CONTROLLER_MODE_PRI_BT_SEC_BLE] = {MULTI_CONTROLLER_DIR_PRI, MULTI_CONTROLLER_DIR_SEC, MULTI_CONTROLLER_DIR_ALL, MULTI_CONTROLLER_DIR_NOT_SURE, MULTI_CONTROLLER_DIR_PRI},
    };

    return s_cmd_dir_map[current_controller_mode][hci_cmd_get_type(opcode)];
}

static ble_err_t hal_hci_driver_send_to_host_ext(uint8_t from, uint8_t *input_buf, uint16_t input_len)
{
    int32_t ret = 0;
    uint8_t type = input_buf[0];
    uint8_t *buf = input_buf + 1;

    multi_ct_cmd_t msg = {0};
    uint8_t need_rep = 0;

    LOGV("from %d hci type %d len %d data %02x%02x%02x%02x%02x%02x", from, type, input_len,
         input_buf[1],
         input_buf[2],
         input_buf[3],
         input_buf[4],
         input_buf[5],
         input_buf[6]);

    switch (type)
    {
    case DATA_TYPE_ACL:
    case DATA_TYPE_SCO:
    case DATA_TYPE_ISO:
        need_rep = 1;
        goto end;
        break;
    }

    event_hdr_t *event_hdr = (event_hdr_t *)buf;

    if (s_controller_mode == MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE ||
            s_controller_mode == MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL)
    {
        need_rep = 1;
        goto end;
    }

    rtos_lock_mutex(&s_multi_controller_mutex);
    ret = rtos_pop_from_queue(&s_multi_controller_cmd_queue, &msg, 0);

    if (ret)
    {
        rtos_unlock_mutex(&s_multi_controller_mutex);
        need_rep = 1;
        goto end;
    }

    uint16_t opcode = 0;
    uint8_t status = 0;
    uint8_t status_pos = 0;

    if (event_hdr->event_code == 0xe) //cmd compl
    {
        status_pos = 5;
        opcode = (((uint16_t)buf[4]) << 8 | buf[3]);
        status = buf[status_pos];
    }
    else if (event_hdr->event_code == 0xf) //cmd status
    {
        status_pos = 2;
        opcode = (((uint16_t)buf[5]) << 8 | buf[4]);
        status = buf[status_pos];
    }

    if (status)
    {
        LOGW("evt 0x%x op 0x%04x status 0x%x from %d dir %d type %d !!!", event_hdr->event_code, opcode, status, from,
             hal_hci_arb_cmd_dir(s_controller_mode, opcode), hci_cmd_get_type(opcode));
    }

    if (msg.opcode == opcode)
    {
        msg.ret_status |= status;
        msg.vote |= (1 << from);

        // #region debug-point D:command-vote
        LOGD("cmd vote op 0x%04x from %u vote 0x%02x status 0x%02x",
             opcode, from, msg.vote, msg.ret_status);
        // #endregion

        uint8_t all_vote_mask = 0;

        for (uint32_t i = MULTI_CONTROLLER_VOTE_START; i < MULTI_CONTROLLER_VOTE_END; i++)
        {
            all_vote_mask |= (1 << i);
        }

        if (all_vote_mask != msg.vote)
        {
            ret = rtos_push_to_queue_front(&s_multi_controller_cmd_queue, &msg, BEKEN_WAIT_FOREVER);

            if (ret)
            {
                LOGE("push to queue front err !!!");
                BK_ASSERT(0);
            }

            LOGD("prevent report because not full, op 0x%04x from %d status 0x%x", opcode, from, status);
        }
        else
        {
            buf[status_pos] = msg.ret_status;
            need_rep = 1;
            LOGD("report because full, op 0x%04x status 0x%x", opcode, msg.ret_status);
        }
    }

    rtos_unlock_mutex(&s_multi_controller_mutex);

end:;

    if (need_rep)
    {
        if (s_multi_controller_mutex)
        {
            rtos_lock_mutex(&s_multi_controller_mutex);
            bk_dual_hci_send_to_host(input_buf, input_len);
            rtos_unlock_mutex(&s_multi_controller_mutex);
        }
        else
        {
            bk_dual_hci_send_to_host(input_buf, input_len);
        }
    }

    return 0;
}

static ble_err_t hci_to_secondary_controller(uint8_t *buf, uint16_t len)
{
    int32_t ret = HCI_PARSER_ENCODE_RET_NO_NEED;

    if (hci_parser_get_interface()->do_encode)
    {
        ret = hci_parser_get_interface()->do_encode(buf, len);

        if (HCI_PARSER_ENCODE_RET_NO_NEED == ret)
        {
            if (s_secondary_cb && s_secondary_cb->send)
            {
                LOGV("dir send len %d", len);
                ret = s_secondary_cb->send(buf, len);
            }
        }
        else if (ret == HCI_PARSER_ENCODE_RET_PENDING)
        {
            LOGV("encode len %d", len);
        }
        else if (ret == HCI_PARSER_ENCODE_RET_ERROR)
        {
            LOGE("do encode err");
            ret = -1;
        }
    }
    else
    {
        if (s_secondary_cb && s_secondary_cb->send)
        {
            ret = s_secondary_cb->send(buf, len);
        }
    }

    // #region debug-point B:secondary-send
    if (buf && buf[0] == DATA_TYPE_COMMAND && len >= 3)
    {
        LOGD("secondary tx op 0x%04x len %u ret %d cb %u",
             (uint16_t)buf[1] | ((uint16_t)buf[2] << 8), len, ret,
             !!(s_secondary_cb && s_secondary_cb->send));
    }
    // #endregion

    return ret;
}

static ble_err_t hci_to_secondary_controller_with_type(uint8_t type, uint8_t *intput_buf, uint16_t input_len)
{
    int32_t ret = 0;
    uint8_t *buf = NULL;
    uint16_t len = input_len + 1;

    if (s_secondary_tx_mutex)
    {
        rtos_lock_mutex(&s_secondary_tx_mutex);
    }

    buf = os_malloc(len);

    if (!buf)
    {
        LOGE("alloc buff err type %d len %d", type, len);
        if (s_secondary_tx_mutex)
        {
            rtos_unlock_mutex(&s_secondary_tx_mutex);
        }
        return -1;
    }

    buf[0] = type;
    os_memcpy(buf + 1, intput_buf, input_len);
    ret = hci_to_secondary_controller(buf, len);
    os_free(buf);
    buf = NULL;
    if (s_secondary_tx_mutex)
    {
        rtos_unlock_mutex(&s_secondary_tx_mutex);
    }

    if (ret == HCI_PARSER_ENCODE_RET_PENDING)
    {
        ret = 0;
    }
    else if (ret == HCI_PARSER_ENCODE_RET_ERROR)
    {
        ret = -1;
    }

    return ret;
}

/* Test only: send one HCI packet directly to the secondary controller. */
int hal_hci_test_send_to_secondary(uint8_t type, uint8_t *data, uint16_t len)
{
    if (!data || !len)
    {
        return -1;
    }

    if(type == DATA_TYPE_COMMAND)
    {
        LOGI("send cmd 0x%x len %d", (uint16_t)(data[1] << 8 | data[0]), data[2]);
    }

    return hci_to_secondary_controller_with_type(type, data, len);
}

static int32_t hal_hci_secondary_cmd_sync(uint16_t opcode, const uint8_t *param, uint8_t param_len)
{
    uint8_t cmd[3 + UINT8_MAX];
    int32_t ret;

    if (!s_secondary_cmd_sem)
    {
        return -1;
    }

    cmd[0] = opcode & 0xff;
    cmd[1] = (opcode >> 8) & 0xff;
    cmd[2] = param_len;

    if (param_len)
    {
        os_memcpy(cmd + 3, param, param_len);
    }

    while (rtos_get_semaphore_count(&s_secondary_cmd_sem) > 0)
    {
        rtos_get_semaphore(&s_secondary_cmd_sem, 0);
    }

    s_secondary_sync_status = 0xff;
    s_secondary_sync_opcode = opcode;

    ret = hci_to_secondary_controller_with_type(DATA_TYPE_COMMAND, cmd, 3 + param_len);

    if (ret)
    {
        s_secondary_sync_opcode = 0;
        LOGE("send sync command 0x%04x err %d", opcode, ret);
        return ret;
    }

    ret = rtos_get_semaphore(&s_secondary_cmd_sem, SECONDARY_HCI_CMD_TIMEOUT_MS);
    s_secondary_sync_opcode = 0;

    if (ret)
    {
        LOGE("wait command 0x%04x complete timeout %d", opcode, ret);
        return -1;
    }

    if (s_secondary_sync_status)
    {
        LOGE("command 0x%04x failed, status 0x%x", opcode, s_secondary_sync_status);
        return -1;
    }

    return 0;
}

#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
static void hal_hci_recovery_cancel_cmd_sync(void)
{
    s_secondary_sync_opcode = 0;
}

static const hal_hci_recovery_ops_t s_secondary_recovery_ops =
{
    .send_cmd_sync = hal_hci_secondary_cmd_sync,
    .cancel_cmd_sync = hal_hci_recovery_cancel_cmd_sync,
    .parser_cb = &s_hci_parser_cb,
    .secondary_report = hci_evt_secondary_report,
    .mark_pending_cmds = hal_hci_recovery_mark_pending_cmds,
    .lock_pending_cmds = hal_hci_recovery_lock_pending_cmds,
    .unlock_pending_cmds = hal_hci_recovery_unlock_pending_cmds,
    .report_link_cleanup = hal_hci_recovery_report_link_cleanup,
};

/* Caller must hold s_multi_controller_mutex. */
static void hal_hci_recovery_cmd_complete_locked(uint16_t opcode, uint8_t status)
{
    uint8_t evt[] =
    {
        DATA_TYPE_EVENT, 0x0e, 0x04, 0x01,
        opcode & 0xff, (opcode >> 8) & 0xff, status
    };

    bk_dual_hci_send_to_host(evt, sizeof(evt));
}

static void hal_hci_recovery_mark_pending_cmds(void)
{
    multi_ct_cmd_t pending[MULTI_CONTROLLER_CMD_QUEUE_SIZE];
    uint8_t pending_count = 0;
    const uint8_t all_vote = (1 << MULTI_CONTROLLER_VOTE_PRI) | (1 << MULTI_CONTROLLER_VOTE_SEC);

    rtos_lock_mutex(&s_multi_controller_mutex);

    while (pending_count < MULTI_CONTROLLER_CMD_QUEUE_SIZE &&
            !rtos_pop_from_queue(&s_multi_controller_cmd_queue, &pending[pending_count], 0))
    {
        pending_count++;
    }

    for (uint32_t i = 0; i < pending_count; i++)
    {
        multi_ct_cmd_t *msg = &pending[i];
        LOGW("close pending DIR_ALL command 0x%04x, vote 0x%x, status 0x%x",
             msg->opcode, msg->vote, msg->ret_status);
        msg->ret_status |= SECONDARY_HCI_STATUS_HARDWARE_FAILURE;
        msg->vote |= 1 << MULTI_CONTROLLER_VOTE_SEC;

        if (msg->vote == all_vote)
        {
            hal_hci_recovery_cmd_complete_locked(msg->opcode, msg->ret_status);
        }
        else if (rtos_push_to_queue(&s_multi_controller_cmd_queue, msg, 0))
        {
            LOGE("requeue pending command 0x%04x failed", msg->opcode);
            hal_hci_recovery_cmd_complete_locked(msg->opcode, msg->ret_status);
        }
    }

    rtos_unlock_mutex(&s_multi_controller_mutex);
}

static void hal_hci_recovery_lock_pending_cmds(void)
{
    rtos_lock_mutex(&s_multi_controller_mutex);
}

static void hal_hci_recovery_unlock_pending_cmds(void)
{
    rtos_unlock_mutex(&s_multi_controller_mutex);
}

/* Caller must hold s_multi_controller_mutex. */
static void hal_hci_recovery_report_link_cleanup(uint16_t handle, uint8_t link_type, uint16_t tx_pending)
{
    uint8_t disconnect_evt[] =
    {
        DATA_TYPE_EVENT, 0x05, 0x04, 0x00,
        handle & 0xff, (handle >> 8) & 0xff,
        SECONDARY_HCI_DISCONNECT_TIMEOUT
    };

    if (link_type == 1 && tx_pending)
    {
        uint8_t completed_evt[] =
        {
            DATA_TYPE_EVENT, 0x13, 0x05, 0x01,
            handle & 0xff, (handle >> 8) & 0xff,
            tx_pending & 0xff, (tx_pending >> 8) & 0xff
        };

        bk_dual_hci_send_to_host(completed_evt, sizeof(completed_evt));
    }

    bk_dual_hci_send_to_host(disconnect_evt, sizeof(disconnect_evt));
}

#endif

#if (CONFIG_BT || CONFIG_BLE_LE_AUDIO)
static bt_err_t dual_hci_data_to_cp_cb(uint8_t type, uint8_t *buf, uint16_t len)
{
    // switch (type)
    // {
    // case DATA_TYPE_COMMAND:
    // {
    //     cmd_hdr_t *cmd_hdr = (cmd_hdr_t *)buf;
    //     bt_ipc_hci_send_cmd(cmd_hdr->opcode, cmd_hdr->param, cmd_hdr->param_len);
    // }
    // break;

    // case DATA_TYPE_ACL:
    // {
    //     acl_hdr_t *acl_hdr = (acl_hdr_t *)buf;
    //     bt_ipc_hci_send_acl_data(acl_hdr->hdl_flags, acl_hdr->param, acl_hdr->datalen);
    // }
    // break;

    // case DATA_TYPE_SCO:
    // {
    //     sco_hdr_t *sco_hdr = (sco_hdr_t *)buf;
    //     bt_ipc_hci_send_sco_data(sco_hdr->conhdl_psf, sco_hdr->param, sco_hdr->datalen);
    // }
    // break;

    // default:
    //     LOGW("unknown type (%d)", type);
    //     break;
    // }

    //buff--;
    int32_t ret = 0;
    //LOGD("type %d len %d %d", type, len);

#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
    if (hal_hci_recovery_active())
    {
        if (type == DATA_TYPE_ACL || type == DATA_TYPE_SCO || type == DATA_TYPE_ISO)
        {
            return 0;
        }

        /* Recovery runs below the Host. Block Host commands until the
         * secondary transport and persistent commands are ready again. */
        while (hal_hci_recovery_active())
        {
            rtos_delay_milliseconds(10);
        }
    }
#endif

    switch (type)
    {
    case DATA_TYPE_COMMAND:
    {
        cmd_hdr_t *cmd_hdr = (cmd_hdr_t *)buf;
        uint16_t opcode = cmd_hdr->opcode; //(((uint16_t)buf[2]) << 8 | buf[1]);
        uint8_t dir = hal_hci_arb_cmd_dir(s_controller_mode, opcode);

        LOGV("type %d len %d %d", type, len, cmd_hdr->param_len);

        // #region debug-point A:host-command
        LOGD("host cmd op 0x%04x dir %u len %u params=%02x%02x%02x%02x%02x%02x%02x%02x",
             opcode, dir, cmd_hdr->param_len,
             cmd_hdr->param_len > 0 ? cmd_hdr->param[0] : 0,
             cmd_hdr->param_len > 1 ? cmd_hdr->param[1] : 0,
             cmd_hdr->param_len > 2 ? cmd_hdr->param[2] : 0,
             cmd_hdr->param_len > 3 ? cmd_hdr->param[3] : 0,
             cmd_hdr->param_len > 4 ? cmd_hdr->param[4] : 0,
             cmd_hdr->param_len > 5 ? cmd_hdr->param[5] : 0,
             cmd_hdr->param_len > 6 ? cmd_hdr->param[6] : 0,
             cmd_hdr->param_len > 7 ? cmd_hdr->param[7] : 0);
        // #endregion

        switch (dir)
        {
        case MULTI_CONTROLLER_DIR_PRI:
            bt_ipc_hci_send_cmd(cmd_hdr->opcode, cmd_hdr->param, cmd_hdr->param_len);
            break;

        case MULTI_CONTROLLER_DIR_SEC:
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
            hal_hci_recovery_cache_candidate(opcode, cmd_hdr->param, cmd_hdr->param_len);
#endif
            ret = hci_to_secondary_controller_with_type(type, buf, len);
            break;

        case MULTI_CONTROLLER_DIR_ALL:
        {
            multi_ct_cmd_t msg = {0};
            msg.opcode = opcode;
            msg.vote = 0;

            ret = rtos_push_to_queue(&s_multi_controller_cmd_queue, &msg, BEKEN_WAIT_FOREVER);

            if (ret)
            {
                LOGE("push to queue err 0x%04x", opcode);
                BK_ASSERT(0);
            }

            bt_ipc_hci_send_cmd(cmd_hdr->opcode, cmd_hdr->param, cmd_hdr->param_len);
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
            hal_hci_recovery_cache_candidate(opcode, cmd_hdr->param, cmd_hdr->param_len);
#endif
            ret = hci_to_secondary_controller_with_type(type, buf, len);
        }
        break;

        case MULTI_CONTROLLER_DIR_NOT_SURE:
            if (opcode == APP_HCI_DISCONNECT_CMD_OPCODE
                    || opcode == APP_HCI_VENDOR_SET_ACL_PRIORITY_CMD_OPCODE
                    || opcode == APP_HCI_RD_FAIL_CONTACT_CNT_CMD_OPCODE
                    || opcode == APP_HCI_RST_FAIL_CONTACT_CNT_CMD_OPCODE
                    || opcode == APP_HCI_RD_LINK_QUAL_CMD_OPCODE
                    || opcode == APP_HCI_RD_RSSI_CMD_OPCODE
                    || opcode == APP_HCI_RD_AFH_CH_MAP_CMD_OPCODE
                    || opcode == APP_HCI_RD_CLK_CMD_OPCODE
                    || opcode == APP_HCI_RD_ENC_KEY_SIZE_CMD_OPCODE)
            {
                uint8_t *tmp_buff = buf - 1;
                uint16_t acl_handle = (((uint16_t)tmp_buff[5]) << 8 | tmp_buff[4]) & 0x0fff;

                if (s_secondary_cb && s_secondary_cb->send &&
                        acl_handle >= s_secondary_cb->acl_handle_threshold_min && acl_handle <= s_secondary_cb->acl_handle_threshold_max)
                {
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
                    hal_hci_recovery_cache_candidate(opcode, cmd_hdr->param, cmd_hdr->param_len);
#endif
                    ret = hci_to_secondary_controller_with_type(type, buf, len);
                }
                else
                {
                    bt_ipc_hci_send_cmd(cmd_hdr->opcode, cmd_hdr->param, cmd_hdr->param_len);
                }
            }
            else
            {
                LOGE("unknow how to send op 0x%x dir %d type %d !!!", opcode, dir, hci_cmd_get_type(opcode));
            }

            break;
        }
    }
    break;

    case DATA_TYPE_ACL:
    {
        acl_hdr_t *acl_hdr = (acl_hdr_t *)buf;

        LOGV("type %d len %d %d", type, len, acl_hdr->datalen);

        switch (s_controller_mode)
        {
        case MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE:
            bt_ipc_hci_send_acl_data(acl_hdr->hdl_flags, acl_hdr->param, acl_hdr->datalen);
            break;

        case MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL:
        {
            uint16_t acl_handle = acl_hdr->hdl_flags & 0x0fff;
            ret = hci_to_secondary_controller_with_type(type, buf, len);
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
            if (!ret)
            {
                hal_hci_recovery_acl_tx(acl_handle);
            }
#endif
        }
        break;

        case MULTI_CONTROLLER_MODE_PRI_BLE_SEC_BT:
        case MULTI_CONTROLLER_MODE_PRI_BT_SEC_BLE:
        {
            uint8_t *tmp_buff = buf - 1;
            uint16_t acl_handle = (((uint16_t)tmp_buff[2]) << 8 | tmp_buff[1]) & 0x0fff;

            if (s_secondary_cb && s_secondary_cb->send &&
                    acl_handle >= s_secondary_cb->acl_handle_threshold_min && acl_handle <= s_secondary_cb->acl_handle_threshold_max)
            {
                ret = hci_to_secondary_controller_with_type(type, buf, len);
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
                if (!ret)
                {
                    hal_hci_recovery_acl_tx(acl_handle);
                }
#endif
            }
            else
            {
                bt_ipc_hci_send_acl_data(acl_hdr->hdl_flags, acl_hdr->param, acl_hdr->datalen);
            }
        }
        break;
        }
    }
    break;

    case DATA_TYPE_SCO:
    {
        sco_hdr_t *sco_hdr = (sco_hdr_t *)buf;

        LOGV("type %d len %d %d", type, len, sco_hdr->datalen);

        switch (s_controller_mode)
        {
        case MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE:
        case MULTI_CONTROLLER_MODE_PRI_BT_SEC_BLE:
            bt_ipc_hci_send_sco_data(sco_hdr->conhdl_psf, sco_hdr->param, sco_hdr->datalen);
            break;

        case MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL:
        case MULTI_CONTROLLER_MODE_PRI_BLE_SEC_BT:
            ret = hci_to_secondary_controller_with_type(type, buf, len);
            break;
        }
    }
    break;

    case DATA_TYPE_ISO:
    {
        // ISO data (host -> controller) for BIS/CIS TX, e.g. Auracast source.
        // ISO belongs to the BLE controller, so forward it to the primary
        // controller over IPC (AP -> CP), mirroring the ACL path.
        iso_hdr_t *iso_hdr = (iso_hdr_t *)buf;
        // ISO_Data_Load_Length is the lower 14 bits; upper 2 bits are RFU.
        uint16_t iso_load_len = iso_hdr->datalen & 0x3FFF;

        LOGV("type %d len %d %d", type, len, iso_load_len);

        switch (s_controller_mode)
        {
        case MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL:
            ret = hci_to_secondary_controller_with_type(type, buf, len);
            break;

        default:
            bt_ipc_hci_send_iso_data(iso_hdr->hdl_flags, iso_hdr->param, iso_load_len);
            break;
        }
    }
    break;

    default:
        LOGE("unknown type (0x%x)", type);
        break;
    }

    if (ret)
    {
        LOGE("send to controller err %d", ret);
    }

    return ret;
}

#else

static ble_err_t ble_hci_data_to_cp_cb(uint8_t *buf, uint16_t len)
{
    uint8_t type = buf[0];

    switch (type)
    {
    case DATA_TYPE_COMMAND:
    {
        cmd_hdr_t *cmd_hdr = (cmd_hdr_t *)(buf + 1);
        bt_ipc_hci_send_cmd(cmd_hdr->opcode, cmd_hdr->param, cmd_hdr->param_len);
    }
    break;

    case DATA_TYPE_ACL:
    {
        acl_hdr_t *acl_hdr = (acl_hdr_t *)(buf + 1);
        bt_ipc_hci_send_acl_data(acl_hdr->hdl_flags, acl_hdr->param, acl_hdr->datalen);
    }
    break;

    default:
        LOGW("unknown type (%d)", type);
        break;
    }

    return 0;
}
#endif

static void hal_hci_driver_send_to_host(uint8_t *buf, uint16_t len)
{
    //LOGD("%s, type %d,len %d",__func__, buf[0],len);
#if (CONFIG_BT || CONFIG_BLE_LE_AUDIO)
    hal_hci_driver_send_to_host_ext(MULTI_CONTROLLER_VOTE_PRI, buf, len);
#else
    bk_ble_hci_send_to_host(buf, len);
#endif
}


static int32_t hci_evt_secondary_report(uint8_t *data, uint32_t len)
{
    switch (s_controller_mode)
    {
    case MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE:
        LOGE("can't recv evt in mode MULTI_CONTROLLER_MODE_PRI_ALL_SEC_NONE");
        return 0;
        break;

    case MULTI_CONTROLLER_MODE_PRI_NONE_SEC_ALL:

        break;

    case MULTI_CONTROLLER_MODE_PRI_BLE_SEC_BT:
    case MULTI_CONTROLLER_MODE_PRI_BT_SEC_BLE:
    {

    }
    break;
    }

    hci_parser_get_interface()->do_parse(data, len);

    return 0;
}

// static void notify_parse_packet_ready_cb(uint8_t type, void *data, uint16_t len)
// {

// }

static void notify_parse_packet_ready_ext_cb(void *input_data, uint16_t input_len)
{
    uint8_t *buff;
    uint8_t type;

    if (!input_data || input_len < 2)
    {
        LOGE("invalid secondary packet, len %u", input_len);
        return;
    }

    buff = ((uint8_t *)input_data) + 1;
    type = ((uint8_t *)input_data)[0];

    switch (type)
    {
    case DATA_TYPE_ACL:
    case DATA_TYPE_SCO:
    case DATA_TYPE_ISO:
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
        if (hal_hci_recovery_active())
        {
            return;
        }
#endif
        hal_hci_driver_send_to_host_ext(MULTI_CONTROLLER_VOTE_SEC, input_data, input_len);
        break;

    case DATA_TYPE_EVENT:
    {
        uint8_t evt = buff[0];

        if (input_len < 3 || input_len < (uint16_t)buff[1] + 3)
        {
            LOGE("truncated event 0x%x, len %u", evt, input_len);
            return;
        }

        switch (evt)
        {
        // #region debug-point E:link-events
        case 0x03: /* Connection Complete */
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
            if (buff[1] >= 11)
            {
                LOGD("conn complete status 0x%02x handle 0x%04x link %u active %u",
                     buff[2], (uint16_t)buff[3] | ((uint16_t)buff[4] << 8),
                     buff[11], hal_hci_recovery_active());
            }
#endif
            break;

        case 0x05: /* Disconnection Complete */
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
            if (buff[1] >= 4)
            {
                LOGD("disconnect complete status 0x%02x handle 0x%04x reason 0x%02x active %u",
                     buff[2], (uint16_t)buff[3] | ((uint16_t)buff[4] << 8),
                     buff[5], hal_hci_recovery_active());
            }
#endif
            break;
        // #endregion

        case 0x10: /* Hardware Error */
        {
            uint8_t error_code;

            if (buff[1] < 1)
            {
                LOGE("invalid hardware error event");
                return;
            }

            error_code = buff[2];

            if (error_code == 0x8)
            {
                LOGV("ignore hardware err 0x8");
                return;
            }

            LOGE("secondary controller hardware err 0x%x !!!", error_code);
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
            hal_hci_recovery_request(error_code);
            return;
#else
            BK_ASSERT_EX(0, "%s secondary controller hardware err 0x%x !!!\n", __func__, error_code);
#endif
        }
        break;

        case 0x0e:
        {
            if (buff[1] >= 4)
            {
                uint16_t op = ((uint16_t)buff[4] << 8 | buff[3]);
                uint8_t status = buff[5];

                // #region debug-point D:command-complete
                LOGD("cmd complete op 0x%04x status 0x%02x ncmd %u sync 0x%04x",
                     op, status, buff[2], s_secondary_sync_opcode);
                // #endregion

                if (s_secondary_sync_opcode && s_secondary_sync_opcode == op)
                {
                    s_secondary_sync_status = status;
                    s_secondary_sync_opcode = 0;

                    if (s_secondary_cmd_sem && rtos_set_semaphore(&s_secondary_cmd_sem))
                    {
                        LOGE("set sync command sem err");
                    }

                    return;
                }

#if CONFIG_BLUETOOTH_HOST_ENABLE_H5
                if (op == APP_HCI_VENDOR_H5_INIT_CMD_OPCODE)
                {
                    LOGW("unexpected H5 enable complete, status 0x%x", status);
                    return;
                }
#endif

#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
                hal_hci_recovery_cache_complete(op, status);
#endif
            }
        }
        break;

        // #region debug-point D:command-status
        case 0x0f:
            if (buff[1] >= 4)
            {
                LOGD("cmd status op 0x%04x status 0x%02x ncmd %u",
                     (uint16_t)buff[4] | ((uint16_t)buff[5] << 8), buff[2], buff[3]);
            }
            break;
        // #endregion
        }

#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
        if (hal_hci_recovery_active())
        {
            return;
        }

        hal_hci_recovery_track_event(evt, buff, input_len);
#endif
        hal_hci_driver_send_to_host_ext(MULTI_CONTROLLER_VOTE_SEC, input_data, input_len);
    }
    break;

    default:
        LOGE("unknow type 0x%x", type);
        break;
    }
}

static void notify_encode_packet_ready_cb(void *data, uint16_t len)
{
    if (s_secondary_cb && s_secondary_cb->send)
    {
        //LOGD("send len %d", len);
        s_secondary_cb->send(data, len);
    }
}

int hal_hci_driver_secondary_controller_init(bk_bluetooth_secondary_callback_t *cb)
{
    int32_t ret = 0;

    ret = rtos_init_queue(&s_multi_controller_cmd_queue,
                          "multi_controller_cmd_queue",
                          sizeof(multi_ct_cmd_t),
                          MULTI_CONTROLLER_CMD_QUEUE_SIZE);

    if (ret)
    {
        LOGE("init queue err !!!");
        return -1;
    }

    ret = rtos_init_mutex(&s_multi_controller_mutex);

    if (ret)
    {
        LOGE("init mutex err !!!");
        return -1;
    }

    ret = rtos_init_mutex(&s_secondary_tx_mutex);

    if (ret)
    {
        LOGE("init secondary tx mutex err %d", ret);
        return -1;
    }

    if (cb->init(hci_evt_secondary_report))
    {
        LOGE("init err !!!");
        return -1;
    }

    ret = hci_parser_get_interface()->init((hci_parser_callbacks_t *)&s_hci_parser_cb);

    if (ret)
    {
        LOGE("hci parser init err");
        return -1;
    }

    s_secondary_cb = cb;

#if CONFIG_BLUETOOTH_HOST_ENABLE_H5 || CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
    if (!s_secondary_cmd_sem)
    {
        ret = rtos_init_semaphore(&s_secondary_cmd_sem, 1);

        if (ret)
        {
            LOGE("init secondary command sem err %d", ret);
            return -1;
        }
    }
#endif

#if CONFIG_BLUETOOTH_HOST_ENABLE_H5
    {
        const uint8_t enable_h5 = 1;
        ret = hal_hci_secondary_cmd_sync(APP_HCI_VENDOR_H5_INIT_CMD_OPCODE,
                                         &enable_h5, sizeof(enable_h5));
    }

    if (ret)
    {
        LOGE("enable vendor H5 err %d", ret);
        return -1;
    }

    if (hci_parser_get_interface()->set_h5_enable(1))
    {
        LOGE("enable h5 err");
        return -1;
    }

#if !CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
    rtos_deinit_semaphore(&s_secondary_cmd_sem);
    s_secondary_cmd_sem = NULL;
#endif
#endif

#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
    ret = hal_hci_recovery_init(&s_secondary_recovery_ops, cb);

    if (ret)
    {
        LOGE("init secondary recovery err %d", ret);
        return -1;
    }
#endif

    return 0;
}

int hal_hci_driver_secondary_controller_deinit(void)
{
#if CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
    hal_hci_recovery_deinit();
#endif

    hci_parser_get_interface()->deinit();

#if CONFIG_BLUETOOTH_HOST_ENABLE_H5 || CONFIG_BLUETOOTH_SECONDARY_CONTROLLER_RECOVERY
    s_secondary_sync_opcode = 0;

    if (s_secondary_cmd_sem)
    {
        rtos_deinit_semaphore(&s_secondary_cmd_sem);
        s_secondary_cmd_sem = NULL;
    }
#endif

    if (s_secondary_cb && s_secondary_cb->deinit)
    {
        s_secondary_cb->deinit();
    }

    s_secondary_cb = NULL;

    rtos_deinit_queue(&s_multi_controller_cmd_queue);
    s_multi_controller_cmd_queue = NULL;

    rtos_deinit_mutex(&s_multi_controller_mutex);
    s_multi_controller_mutex = NULL;

    rtos_deinit_mutex(&s_secondary_tx_mutex);
    s_secondary_tx_mutex = NULL;

    return 0;
}

int hal_hci_driver_open(void)
{
    int ret;
#if (CONFIG_BT || CONFIG_BLE_LE_AUDIO)
    ret = bk_dual_host_register_hci_callback(dual_hci_data_to_cp_cb);
#else
    ret = bk_ble_host_register_hci_callback(ble_hci_data_to_cp_cb);
#endif
    bt_ipc_register_hci_send_callback(hal_hci_driver_send_to_host);
    return ret;
}

int hal_hci_driver_close(void)
{
    int ret;

    bt_ipc_register_hci_send_callback(NULL);
#if (CONFIG_BT || CONFIG_BLE_LE_AUDIO)
    ret = bk_dual_host_register_hci_callback(NULL);
#else
    ret = bk_ble_host_register_hci_callback(NULL);
#endif
    return ret;
}

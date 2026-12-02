#pragma once

#include <stdint.h>
#include "components/bluetooth/bk_dm_bluetooth.h"
#include "hci_parse.h"

typedef struct
{
    int32_t (*send_cmd_sync)(uint16_t opcode, const uint8_t *param, uint8_t param_len);
    void (*cancel_cmd_sync)(void);
    const hci_parser_callbacks_t *parser_cb;
    int32_t (*secondary_report)(uint8_t *data, uint32_t len);
    void (*mark_pending_cmds)(void);
    void (*lock_pending_cmds)(void);
    void (*unlock_pending_cmds)(void);
    void (*report_link_cleanup)(uint16_t handle, uint8_t link_type, uint16_t tx_pending);
} hal_hci_recovery_ops_t;

uint8_t hal_hci_recovery_active(void);
void hal_hci_recovery_cache_candidate(uint16_t opcode, const uint8_t *param, uint8_t param_len);
void hal_hci_recovery_cache_complete(uint16_t opcode, uint8_t status);
void hal_hci_recovery_track_event(uint8_t evt, const uint8_t *buff, uint16_t input_len);
void hal_hci_recovery_acl_tx(uint16_t handle);
void hal_hci_recovery_request(uint8_t error_code);
int32_t hal_hci_recovery_init(const hal_hci_recovery_ops_t *ops,
                              bk_bluetooth_secondary_callback_t *secondary_cb);
void hal_hci_recovery_deinit(void);

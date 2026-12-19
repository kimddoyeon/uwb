#pragma once
#ifndef UWB_H
#define UWB_H

#include "dw3000.h"

#define NUM_NODES 9
#define UWB_RST 27
#define UWB_IRQ 34
#define UWB_SS 4

#define TAG_NONE 0x00
#define TAG_FIREFIGHTER_C 0x01
#define TAG_FIREFIGHTER_D 0x02
#define TAG_FIREFIGHTER_E 0x03
#define TAG_FIREFIGHTER_F 0x04
#define TAG_FIREFIGHTER_G 0x05
#define TAG_FIREFIGHTER_H 0x06
#define TAG_FIREFIGHTER_I 0x07

#define U0 0
#define U1 10
#define U2 14
#define U3 18
#define U4 22
#define U5 26
#define U6 30
#define U7 34
#define U8 38
#define U9 42
#define BROADCAST_UID 0xFF

#define NODE_A_UID U1
#define NODE_B_UID U2
#define NODE_C_UID U3
#define NODE_D_UID U4
#define NODE_E_UID U5
#define NODE_F_UID U6
#define NODE_G_UID U7
#define NODE_H_UID U8
#define NODE_I_UID U9

// B is always the final collector. C is the fixed gateway and is available
// only after completing a direct SS-TWR exchange with B in the current scan.
#define FIXED_GATEWAY_UID NODE_C_UID
#define MAX_GATEWAY_CANDIDATES 1

#ifdef MAIN_U1
#define APP_NAME "UWB DW3000 A EXTERNAL DRONE"
#define ROLE_LABEL "A"
#define ROLE_NAME "external_drone_worker"
#define TAG_ID TAG_NONE
#define UID NODE_A_UID
#elif defined(MAIN_U2)
#define APP_NAME "UWB DW3000 B POLLING MASTER"
#define ROLE_LABEL "B"
#define ROLE_NAME "internal_drone_polling_master"
#define TAG_ID TAG_NONE
#define UID NODE_B_UID
#define POLLING_MASTER
#define COLLECTOR_NODE
#elif defined(MAIN_U3)
#define APP_NAME "UWB DW3000 C FIREFIGHTER"
#define ROLE_LABEL "C"
#define ROLE_NAME "firefighter_worker"
#define TAG_ID TAG_FIREFIGHTER_C
#define UID NODE_C_UID
#elif defined(MAIN_U4)
#define APP_NAME "UWB DW3000 D FIREFIGHTER"
#define ROLE_LABEL "D"
#define ROLE_NAME "firefighter_worker"
#define TAG_ID TAG_FIREFIGHTER_D
#define UID NODE_D_UID
#elif defined(MAIN_U5)
#define APP_NAME "UWB DW3000 E FIREFIGHTER"
#define ROLE_LABEL "E"
#define ROLE_NAME "firefighter_worker"
#define TAG_ID TAG_FIREFIGHTER_E
#define UID NODE_E_UID
#elif defined(MAIN_U6)
#ifdef USE_DYNAMIC_GATEWAY
// F is fixed on the floor. Keep its original radio worker ID and tag.
#define APP_NAME "UWB DW3000 F FIXED ANCHOR"
#else
#define APP_NAME "UWB DW3000 F FIREFIGHTER"
#endif
#define ROLE_LABEL "F"
#define ROLE_NAME "firefighter_worker"
#define TAG_ID TAG_FIREFIGHTER_F
#define UID NODE_F_UID
#elif defined(MAIN_U7)
#define APP_NAME "UWB DW3000 G FIREFIGHTER"
#define ROLE_LABEL "G"
#define ROLE_NAME "firefighter_worker"
#define TAG_ID TAG_FIREFIGHTER_G
#define UID NODE_G_UID
#elif defined(MAIN_U8)
#define APP_NAME "UWB DW3000 H FIREFIGHTER"
#define ROLE_LABEL "H"
#define ROLE_NAME "firefighter_worker"
#define TAG_ID TAG_FIREFIGHTER_H
#define UID NODE_H_UID
#elif defined(MAIN_U9)
#define APP_NAME "UWB DW3000 I FIREFIGHTER"
#define ROLE_LABEL "I"
#define ROLE_NAME "firefighter_worker"
#define TAG_ID TAG_FIREFIGHTER_I
#define UID NODE_I_UID
#else
#define APP_NAME "UWB DW3000 UNKNOWN"
#define ROLE_LABEL "?"
#define ROLE_NAME "unknown"
#define TAG_ID TAG_NONE
#define UID U0
#endif

#define TX_ANT_DLY 16385
#define RX_ANT_DLY 16385

#define FUNC_CODE_RANGE_CMD 0xE0
#define FUNC_CODE_RANGE_POLL 0xE1
#define FUNC_CODE_RANGE_RESP 0xE2
#define FUNC_CODE_RANGE_REPORT 0xE3
#define FUNC_CODE_GATEWAY_CMD 0xE4
#define FUNC_CODE_RESET 0xEF

#define MSG_LEN 64
#define BUF_LEN MSG_LEN
#define MSG_SN_IDX 2
#define MSG_DID_IDX 5
#define MSG_SID_IDX 7
#define MSG_FUNC_IDX 9
#define MSG_PAIR_IDX 10
#define MSG_FROM_UID_IDX 11
#define MSG_TO_UID_IDX 12
#define MSG_STATUS_IDX 13
#define MSG_DISTANCE_CM_IDX 14
#define RESP_MSG_POLL_RX_TS_IDX 16
#define RESP_MSG_RESP_TX_TS_IDX 20
#define MSG_RX_POWER_CDBM_IDX 24
#define MSG_FP_POWER_CDBM_IDX 26
#define MSG_REQUEST_ID_IDX 28
#define MSG_MEASURER_UID_IDX 29
#define MSG_CIR_FP_INDEX_IDX 30
#define MSG_CIR_DATA_IDX 32
#define CIR_SAMPLE_COUNT 4
#define CIR_SAMPLE_BYTES 6
#define CIR_DATA_BYTES (CIR_SAMPLE_COUNT * CIR_SAMPLE_BYTES)
#define CIR_FP_INDEX_INVALID 0xFFFFU

#define REPORT_STATUS_OK 0
#define REPORT_STATUS_NO_RESPONSE 1
#define REPORT_STATUS_LOCAL_ERROR 2
#define REPORT_STATUS_INVALID_RANGE 3
#define REPORT_INVALID_CM 0xFFFF

#define PAIR_COUNT (NUM_NODES * (NUM_NODES - 1) / 2)
using PairMask = uint64_t;
static_assert(PAIR_COUNT <= 64, "PairMask cannot hold all distance pairs");
#define PAIR_AB_INDEX 0
#define PAIR_BD_INDEX 2
#define PAIR_BF_INDEX 4
#define PAIR_CD_INDEX 5
#define PAIR_DE_INDEX 6
#define PAIR_EF_INDEX 7
#define PAIR_CE_INDEX 8
#define PAIR_DF_INDEX 10
#define PAIR_AC_INDEX 11
#define PAIR_AD_INDEX 12
#define PAIR_AE_INDEX 13

#define ENABLE_DETERMINISTIC_WALL_RECOVERY 1
#define COLLECTOR_PRINT_INTERVAL_MS 1000UL // Legacy fixed-gateway variant only.
// Dynamic gateway: maximum cycle budget, not a minimum print interval.
// Reserve UART time for the table + Original_DIST + GATEWAY + CIR at 115200 baud.
// Direct ranging is short, but a gateway can wait for two remote endpoints.
// Reserve a complete gateway transaction before starting it: abandoning it
// early leaves a worker busy and can falsely blacklist a healthy gateway.
#define COLLECTOR_DIRECT_PAIR_BUDGET_MS 50UL
#define COLLECTOR_GATEWAY_REQUEST_BUDGET_MS (TX_DONE_TIMEOUT_MS + GATEWAY_REPORT_WAIT_MS)
#define COLLECTOR_GATEWAY_PAIR_BUDGET_MS (COLLECTOR_GATEWAY_REQUEST_BUDGET_MS + POLLING_PAIR_GAP_MS)
// Keep all nine wire IDs and 36 mask bits. Physical A is out of service.
#ifdef USE_DYNAMIC_GATEWAY
#define ACTIVE_NODE_COUNT (NUM_NODES - 1)
#else
#define ACTIVE_NODE_COUNT NUM_NODES
#endif
#define ACTIVE_PAIR_COUNT (ACTIVE_NODE_COUNT * (ACTIVE_NODE_COUNT - 1) / 2)
#define COLLECTOR_DIRECT_PAIR_COUNT (ACTIVE_NODE_COUNT - 1)
#define COLLECTOR_GATEWAY_PAIR_COUNT (ACTIVE_PAIR_COUNT - COLLECTOR_DIRECT_PAIR_COUNT)
#ifdef USE_DYNAMIC_GATEWAY
// B/F links are probed twice, all other links once. UART time belongs
// outside each RF block so a partial line never consumes a gateway slot.
#define ANCHOR_GATEWAY_PAIR_COUNT (ACTIVE_NODE_COUNT - 2)
#define ANCHOR_PAIR_COUNT (COLLECTOR_DIRECT_PAIR_COUNT + ANCHOR_GATEWAY_PAIR_COUNT)
#define PEER_PAIR_COUNT (ACTIVE_PAIR_COUNT - ANCHOR_PAIR_COUNT)
#define ANCHOR_BUDGET_MS (COLLECTOR_DIRECT_PAIR_COUNT * COLLECTOR_DIRECT_PAIR_BUDGET_MS + \
                          ANCHOR_GATEWAY_PAIR_COUNT * COLLECTOR_GATEWAY_PAIR_BUDGET_MS)
#define COLLECTOR_SCAN_BUDGET_MS (2 * ANCHOR_BUDGET_MS + PEER_PAIR_COUNT * COLLECTOR_GATEWAY_PAIR_BUDGET_MS)
#define COLLECTOR_SERIAL_RESERVE_MS (900UL + 3 * 250UL)
#else
#define COLLECTOR_SCAN_BUDGET_MS \
    (COLLECTOR_DIRECT_PAIR_COUNT * COLLECTOR_DIRECT_PAIR_BUDGET_MS + \
     COLLECTOR_GATEWAY_PAIR_COUNT * COLLECTOR_GATEWAY_PAIR_BUDGET_MS)
#define COLLECTOR_SERIAL_RESERVE_MS 900UL
#endif
#define COLLECTOR_MAX_CYCLE_MS (COLLECTOR_SCAN_BUDGET_MS + COLLECTOR_SERIAL_RESERVE_MS)
#define MAX_DISTANCE_AGE_MS (3UL * COLLECTOR_MAX_CYCLE_MS)

#define POLLING_PAIR_GAP_MS 10UL
#define POLLING_DIRECTION_RETRY_GAP_MS 5UL
#define POLLING_REPORT_WAIT_MS 120UL
#define GATEWAY_REPORT_WAIT_MS 450UL
#define POLLING_WORKER_RX_WINDOW_MS 100UL
#define POLLING_WORKER_SETTLE_MS 5UL
#define TX_DONE_TIMEOUT_MS 20UL

#define POLL_TX_TO_RESP_RX_DLY_UUS 300
#define POLL_RX_TO_RESP_TX_DLY_UUS 900
#define RESP_RX_TIMEOUT_UUS 3000
#define MAX_VALID_DISTANCE_M 200.0f

extern dwt_config_t config;

extern uint8_t tx_msg[], rx_msg[];
extern uint8_t frame_seq_nb;
extern uint8_t cycle_seq_nb;
extern uint32_t status_reg;
extern int ret;

extern float latest_distances[PAIR_COUNT];
extern float latest_rx_power_dbm[PAIR_COUNT];
extern float latest_fp_power_dbm[PAIR_COUNT];
extern bool latest_distance_valid[PAIR_COUNT];
extern bool latest_distance_recovered[PAIR_COUNT];
extern uint8_t latest_distance_seq[PAIR_COUNT];
extern unsigned long latest_distance_ms[PAIR_COUNT];

void start_uwb();
void polling_master();
void polling_node();

void initiator();
void responder();

#endif

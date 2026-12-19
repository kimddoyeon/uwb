// Dynamic multi-gateway variant of dm_sstwr/uwb.cpp.
//
// B is still the only collector, but no node is hardwired as the gateway.
// Nodes heard in this scan and remembered successful routes are candidates.
// Each B-less pair picks its own gateway within a bounded scan budget.
// Nothing in this file reads FIXED_GATEWAY_UID or MAX_GATEWAY_CANDIDATES.
//
// SS-TWR ranging, RANGE_POLL/RANGE_RESP, the distance formula, RX/FP power
// reads, and the report frame layout are carried over verbatim. Geometric
// wall-link recovery is deliberately absent: a pair that fails to measure
// reports NaN. The recovered_mask/latest_distance_recovered plumbing is kept so
// the serial format stays unchanged; both simply stay zero.
//
// BUILD: this file defines the same symbols as dm_sstwr/uwb.cpp, so exactly one
// of the two may be compiled. Enable it per env in platformio.ini:
//     build_src_filter = +<dm_sstwr/*.cpp> +<dm_sstwr/*.h> -<dm_sstwr/uwb.cpp>
//     build_flags = -DMAIN_U2 -DUSE_DYNAMIC_GATEWAY
#include "dm_sstwr/uwb.h"
#include "dm_sstwr/topology.h"
#include "dm_sstwr/monitor_table.h"
#include "dw3000.h"

#ifdef USE_DYNAMIC_GATEWAY

static_assert(MSG_CIR_DATA_IDX + CIR_DATA_BYTES <= MSG_LEN - 2,
              "CIR report payload overlaps the radio frame check sequence");

dwt_config_t config = {
    5,            /* Channel number. */
    DWT_PLEN_128, /* Preamble length. Used in TX only. */
    DWT_PAC8,     /* Preamble acquisition chunk size. Used in RX only. */
    9,            /* TX preamble code. Used in TX only. */
    9,            /* RX preamble code. Used in RX only. */
    1,            /* Non-standard 8 symbol SFD. */
    DWT_BR_6M8,       /* Data rate. */
    DWT_PHRMODE_STD,  /* PHY header mode. */
    DWT_PHRRATE_STD,  /* PHY header rate. */
    (129 + 8 - 8),    /* SFD timeout. */
    DWT_STS_MODE_OFF, /* STS disabled. */
    DWT_STS_LEN_64,
    DWT_PDOA_M0
};
extern dwt_txconfig_t txconfig_options;

uint8_t tx_msg[MSG_LEN] = {0x41, 0x88, 0, 0xCA, 0xDE,
                           0,    0,    UID, 0, FUNC_CODE_RANGE_CMD};
uint8_t rx_msg[MSG_LEN];

uint8_t frame_seq_nb = 0;
uint8_t cycle_seq_nb = 0;
uint32_t status_reg = 0;
int ret = 0;

float latest_distances[PAIR_COUNT];
float latest_rx_power_dbm[PAIR_COUNT];
float latest_fp_power_dbm[PAIR_COUNT];
bool latest_distance_valid[PAIR_COUNT];
bool latest_distance_recovered[PAIR_COUNT];
uint8_t latest_distance_seq[PAIR_COUNT];
unsigned long latest_distance_ms[PAIR_COUNT];

// Four raw I/Q samples from the Ipatov accumulator, starting two samples
// before the integer part of the first-path index. Keep the diagnostic from
// the device that actually measured the pair, including through a gateway.
struct CirWindow {
    bool valid;
    uint16_t fp_index_q10_6;
    uint8_t iq[CIR_DATA_BYTES];
};
static CirWindow current_cir;
static CirWindow latest_cir[PAIR_COUNT];
static uint8_t latest_cir_measurer_uid[PAIR_COUNT];

static void clear_cir_window(CirWindow *window) {
    window->valid = false;
    window->fp_index_q10_6 = CIR_FP_INDEX_INVALID;
}

static bool cir_fp_index_valid(uint16_t fp_index) {
    // The 64 MHz Ipatov accumulator contains 1016 complex samples.
    const uint16_t sample = fp_index >> 6;
    const uint16_t start = sample >= 2 ? sample - 2 : 0;
    return fp_index != 0 && fp_index != CIR_FP_INDEX_INVALID &&
           start + CIR_SAMPLE_COUNT <= 1016;
}

static void read_cir_window(CirWindow *window) {
    clear_cir_window(window);
    if ((dwt_read16bitoffsetreg(IP_DIAG_12_ID, 0) & 0x0FFFU) == 0) {
        return;
    }
    const uint16_t fp_index = dwt_read16bitoffsetreg(IP_DIAG_8_ID, 0);
    if (!cir_fp_index_valid(fp_index)) {
        return;
    }
    const uint16_t sample = fp_index >> 6;
    const uint16_t start = sample >= 2 ? sample - 2 : 0;
    uint8_t raw[CIR_DATA_BYTES + 1];
    dwt_readaccdata(raw, sizeof(raw), start);
    // The first byte returned by dwt_readaccdata() is a dummy byte.
    for (uint8_t i = 0; i < CIR_DATA_BYTES; ++i) {
        window->iq[i] = raw[i + 1];
    }
    window->fp_index_q10_6 = fp_index;
    window->valid = true;
}

// Only active nodes other than the collector B can relay.
#define GATEWAY_CANDIDATE_SLOTS (ACTIVE_NODE_COUNT - 1)

// Try alternative gateways only while this pair's share of the scan remains.
#define MAX_GATEWAY_ATTEMPTS_PER_PAIR GATEWAY_CANDIDATE_SLOTS

// Consecutive silent gateway requests before a candidate is dropped for the
// rest of the scan. Above 1 so a single collision cannot blacklist a good node.
#define GATEWAY_MISS_LIMIT 2

// Per-pair candidate ordering. Distance to B breaks ties inside a tier; RSSI is
// never consulted.
//
// PROVEN outranks even ENDPOINT. If an endpoint could have measured the pair it
// would already have been tried first last scan and would itself be the proven
// gateway, so a proven non-endpoint means the endpoint route was the one that
// failed. Nodes acting as gateways move slowly relative to a scan, which is
// what makes last scan's assignment a better predictor than any static tier.
//
// This only reorders the candidates for a pair -- every pair is still attempted
// every scan, and no pair is ever skipped. That matters because a skipped pair
// would silently turn into a nan that says nothing about the geometry.
#define GATEWAY_TIER_PROVEN 0    /* measured this exact pair in the previous scan */
#define GATEWAY_TIER_ENDPOINT 1  /* gateway is one of the pair's two nodes */
#define GATEWAY_TIER_LINKED 2    /* gateway measured an endpoint this scan */
#define GATEWAY_TIER_REACHABLE 3 /* any other node B can reach */

// 0: nothing is printed per pair. The scan's gateway assignment goes out as a
//    single GATEWAY line next to Original_DIST. Failures are not lost --
//    Original_DIST already carries nan plus last_no_response_mask for them.
// 1: the full per-attempt trace as well -- candidate list, SELECT/RETRY/
//    SUCCESS/FAIL and candidate drops, one line each. Useful when a pair keeps
//    failing and the question is which candidates were tried in what order.
#define GATEWAY_DEBUG_VERBOSE 0

// Worker-side RX/TX trace. 0 keeps the workers silent, which is the normal
// setting.
//
// A worker that never shows up in B's table gives nothing away on its own
// serial port: polling_node() prints only the setup banner, so "this radio is
// dead" and "this radio is fine but B cannot hear it" look identical. Set this
// to 1 on the suspect node and reflash just that node; it then prints one
// RX_SUM line per second that tells the cases apart:
//     rx=0                nothing is heard at all -- RF path, antenna, or the
//                         node is out of range of every transmitter
//     rx>0, poll=0        the mesh is audible but no poll is addressed here,
//                         so B's polls are the half that is not arriving
//     poll>0, late>0      polled, but the delayed RESP missed its TX slot;
//                         raise POLL_RX_TO_RESP_TX_DLY_UUS
//     poll>0, txfail>0    the RESP was started and never left the radio
//     poll>0, ok>0        this node answers -- the loss is on B's side
// src= counts frames per transmitting node, so a node that hears some peers
// but not others is visible without touching B.
#define WORKER_DEBUG_RX 1

#if WORKER_DEBUG_RX
static unsigned long worker_rx_frames = 0;
static unsigned long worker_rx_for_me = 0;
static unsigned long worker_rx_polls = 0;
static unsigned long worker_resp_ok = 0;
static unsigned long worker_resp_late = 0;
static unsigned long worker_resp_txfail = 0;
static unsigned long worker_rx_from[NUM_NODES] = {0};
static unsigned long last_worker_summary_millis = 0;
#endif

// Experiment clock. millis() keeps counting from power-on, so a monitor session
// attached to a board that has been running for a while starts at an arbitrary
// number of minutes -- TIME read as an uptime, not as a run length. Everything
// printed as TIME is measured from this anchor instead, so it is 0 at the start
// of the experiment and reads as the elapsed run time when the monitor is
// closed.
//
// The anchor is set in start_uwb(), which is already correct for
// `pio run -t upload -t monitor`: uploading resets the board, so the monitor
// opens on a fresh clock. Attaching a monitor to an already-running board
// cannot be detected over a plain UART, so any byte arriving on the serial port
// re-zeroes the clock -- pressing Enter once in the monitor starts a new
// experiment without reflashing or power-cycling.
static unsigned long session_start_ms = 0;

static bool collector_budget_active = false;
static unsigned long collector_block_deadline_ms = 0;
static unsigned long collector_pair_deadline_ms = 0;
static uint8_t block_index = 0;
static uint8_t polling_pair_index = 0;
static uint8_t next_request_id = 1;
static uint8_t current_cycle_mask_seq = 0;
static PairMask current_cycle_measured_mask = 0;
static PairMask current_cycle_no_response_mask = 0;
static PairMask current_cycle_recovered_mask = 0;
// Pairs that actually got at least one ranging attempt this scan. A gateway-
// routed pair with an empty candidate list is never asked at all, and without
// this it reports the same nan + NO_RESPONSE as a pair that was asked and could
// not be reached. The two mean opposite things to anything learning from the
// log: the first says nothing about the pair, the second says the endpoints
// could not hear each other.
static PairMask current_cycle_attempted_mask = 0;
static uint8_t last_completed_cycle_seq = 0;
static PairMask last_completed_measured_mask = 0;
static PairMask last_completed_no_response_mask = 0;
static PairMask last_completed_recovered_mask = 0;
static PairMask last_completed_attempted_mask = 0;

// Which gateway ended up measuring each pair this scan. U0 means "no gateway":
// either a B-endpoint pair, or every candidate failed. Printed once per scan as
// a single GATEWAY line instead of one line per pair.
static uint8_t pair_gateway_uid[PAIR_COUNT];
static uint8_t last_completed_pair_gateway_uid[PAIR_COUNT];
// Keep the last successful route even if a later scan runs out of time.
static uint8_t preferred_pair_gateway_uid[PAIR_COUNT];

// Gateway bookkeeping, rebuilt from scratch every scan so a node that moves out
// of B's range stops being used without any RSSI threshold.
static bool gateway_candidate_reachable[NUM_NODES];
static float gateway_candidate_distance_m[NUM_NODES];
static uint8_t gateway_candidate_miss_count[NUM_NODES];

// Set by wait_for_report(): true once a report frame from the expected reporter
// arrived, whatever status it carried. Read only by the gateway retry loop,
// immediately after request_pair_via_gateway() returns, to tell "gateway is
// silent" apart from "gateway answered but could not reach the pair".
static bool last_report_reporter_responded = false;
// A shortened collector deadline or local TX error is not gateway silence.
static bool last_report_wait_exhausted = false;

static bool time_before(unsigned long now, unsigned long deadline) {
    return (long)(now - deadline) < 0;
}

static unsigned long radio_deadline(unsigned long timeout_ms) {
    unsigned long deadline = millis() + timeout_ms;
    if (collector_budget_active &&
        time_before(collector_pair_deadline_ms, deadline)) {
        deadline = collector_pair_deadline_ms;
    }
    return deadline;
}

static bool collector_has_time() {
    return !collector_budget_active ||
           time_before(millis(), collector_pair_deadline_ms);
}

static bool collector_has_time_for(unsigned long duration_ms) {
    if (!collector_budget_active) {
        return true;
    }
    const unsigned long now = millis();
    return time_before(now, collector_pair_deadline_ms) &&
           collector_pair_deadline_ms - now >= duration_ms;
}

static void budgeted_delay(unsigned long delay_ms) {
    if (collector_budget_active) {
        const unsigned long now = millis();
        if (!time_before(now, collector_pair_deadline_ms)) {
            return;
        }
        const unsigned long remaining = collector_pair_deadline_ms - now;
        if (delay_ms > remaining) {
            delay_ms = remaining;
        }
    }
    delay(delay_ms);
}

static unsigned long session_ms() {
    return millis() - session_start_ms;
}

// Called once per loop, outside the RX/TX path, so draining the input buffer can
// never delay a response slot.
static void poll_session_reset() {
    if (!Serial.available()) {
        return;
    }
    while (Serial.available()) {
        Serial.read();
    }

    session_start_ms = millis();
    Serial.println("SESSION,t_ms=0,event=RESET");
}

// hh:mm:ss.mmm for reading, then the raw elapsed milliseconds so the field
// stays greppable and diffable.
static void print_session_clock(unsigned long elapsed_ms) {
    const unsigned long total_seconds = elapsed_ms / 1000UL;
    char buf[32];
    snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu.%03lu (%lu ms)",
             total_seconds / 3600UL, (total_seconds / 60UL) % 60UL,
             total_seconds % 60UL, elapsed_ms % 1000UL, elapsed_ms);
    Serial.print(buf);
}

static int node_index_from_uid(uint8_t uid) {
    for (int i = 0; i < NUM_NODES; ++i) {
        if (node_uid[i] == uid) {
            return i;
        }
    }
    return -1;
}

static const char *node_label_from_uid(uint8_t uid) {
    const int node_index = node_index_from_uid(uid);
    return node_index >= 0 ? node_label[node_index] : "?";
}

// Counting only. Nothing is printed from inside the RX/TX path: a Serial write
// there costs hundreds of microseconds and would itself push the delayed RESP
// past its slot, turning the trace into the fault it is meant to find.
static void worker_debug_note_frame(const uint8_t *frame) {
#if WORKER_DEBUG_RX
    ++worker_rx_frames;
    const int source_index = node_index_from_uid(frame[MSG_SID_IDX]);
    if (source_index >= 0) {
        ++worker_rx_from[source_index];
    }
    if (frame[MSG_DID_IDX] == UID) {
        ++worker_rx_for_me;
    }
#else
    (void)frame;
#endif
}

static void worker_debug_note_poll() {
#if WORKER_DEBUG_RX
    ++worker_rx_polls;
#endif
}

static void worker_debug_note_response(bool started, bool sent) {
#if WORKER_DEBUG_RX
    if (!started) {
        // dwt_starttx() rejected the delayed time, i.e. the slot had already
        // passed by the time the frame was staged.
        ++worker_resp_late;
    } else if (!sent) {
        ++worker_resp_txfail;
    } else {
        ++worker_resp_ok;
    }
#else
    (void)started;
    (void)sent;
#endif
}

static int find_pair_index(uint8_t uid_a, uint8_t uid_b) {
    for (int i = 0; i < PAIR_COUNT; ++i) {
        if ((pair_from[i] == uid_a && pair_to[i] == uid_b) ||
            (pair_from[i] == uid_b && pair_to[i] == uid_a)) {
            return i;
        }
    }
    return -1;
}

static bool pair_contains_uid(uint8_t pair_index, uint8_t uid) {
    if (pair_index >= PAIR_COUNT) {
        return false;
    }
    return pair_from[pair_index] == uid || pair_to[pair_index] == uid;
}

static uint8_t other_pair_endpoint(uint8_t pair_index, uint8_t endpoint_uid) {
    if (pair_index >= PAIR_COUNT) {
        return U0;
    }
    if (pair_from[pair_index] == endpoint_uid) {
        return pair_to[pair_index];
    }
    if (pair_to[pair_index] == endpoint_uid) {
        return pair_from[pair_index];
    }
    return U0;
}

static bool is_gateway_routed_pair(uint8_t pair_index) {
    return active_pair(pair_index) &&
           !pair_contains_uid(pair_index, NODE_B_UID);
}

static void reset_gateway_candidates() {
    for (int i = 0; i < NUM_NODES; ++i) {
        gateway_candidate_reachable[i] = false;
        gateway_candidate_distance_m[i] = NAN;
        gateway_candidate_miss_count[i] = 0;
    }
}

// All active B links are probed before the first gateway-routed pair.
static void mark_gateway_candidate(uint8_t pair_index, float meters) {
    if (UID != NODE_B_UID || !active_pair(pair_index) ||
        !pair_contains_uid(pair_index, NODE_B_UID)) {
        return;
    }

    const uint8_t candidate_uid =
        other_pair_endpoint(pair_index, NODE_B_UID);
    const int candidate_index = node_index_from_uid(candidate_uid);
    if (candidate_index < 0 || candidate_uid == NODE_B_UID) {
        return;
    }

    gateway_candidate_reachable[candidate_index] = true;
    gateway_candidate_miss_count[candidate_index] = 0;
    // An unusable distance still leaves the node eligible; it just loses the
    // distance tiebreak.
    gateway_candidate_distance_m[candidate_index] =
        isfinite(meters) && meters > 0.0f ? meters : NAN;
}

// A completed request/response is proof of a usable B link on its own, even
// when the direct B<->gateway range failed or was never measured.
static void mark_gateway_responded(uint8_t gateway_uid) {
    const int index = node_index_from_uid(gateway_uid);
    if (index < 0 || gateway_uid == NODE_B_UID) {
        return;
    }
    gateway_candidate_reachable[index] = true;
    gateway_candidate_miss_count[index] = 0;
}

static void drop_gateway_candidate(uint8_t gateway_uid) {
    const int index = node_index_from_uid(gateway_uid);
    if (index < 0 || gateway_uid == NODE_B_UID) {
        return;
    }
    if (gateway_candidate_miss_count[index] < 0xFF) {
        ++gateway_candidate_miss_count[index];
    }
    if (gateway_candidate_miss_count[index] < GATEWAY_MISS_LIMIT) {
        return;
    }

    // Silent for GATEWAY_MISS_LIMIT requests in a row: stop paying its timeout
    // on every remaining pair of this scan.
    gateway_candidate_reachable[index] = false;
#if GATEWAY_DEBUG_VERBOSE
    Serial.print("GATEWAY_DROP,gateway=");
    Serial.print(node_label_from_uid(gateway_uid));
    Serial.print(",misses=");
    Serial.println(gateway_candidate_miss_count[index]);
#endif
}

// Only a real UWB measurement from this scan proves two nodes can talk. A
// geometry-recovered distance says nothing about the radio link, and a stale
// one says nothing about the current layout.
static bool has_confirmed_link_this_scan(uint8_t uid_a, uint8_t uid_b) {
    const int link_pair = find_pair_index(uid_a, uid_b);
    if (link_pair < 0) {
        return false;
    }
    return (current_cycle_measured_mask & pair_bit((uint8_t)link_pair)) != 0 &&
           latest_distance_valid[link_pair] &&
           !latest_distance_recovered[link_pair] &&
           latest_distance_seq[link_pair] == current_cycle_mask_seq;
}

struct GatewayCandidate {
    uint8_t uid;
    float distance_to_b_m;
    uint8_t tier;
};

static bool gateway_candidate_precedes(const GatewayCandidate &a,
                                       const GatewayCandidate &b) {
    if (a.tier != b.tier) {
        return a.tier < b.tier;
    }

    // A missing distance never outranks a known one, but it also never
    // disqualifies a candidate.
    const bool a_known = isfinite(a.distance_to_b_m);
    const bool b_known = isfinite(b.distance_to_b_m);
    if (a_known != b_known) {
        return a_known;
    }
    if (a_known && a.distance_to_b_m != b.distance_to_b_m) {
        return a.distance_to_b_m < b.distance_to_b_m;
    }
    // Keep the order deterministic when distances tie or are both missing.
    return a.uid < b.uid;
}

static uint8_t build_gateway_candidates(
    uint8_t pair_index,
    GatewayCandidate candidates[GATEWAY_CANDIDATE_SLOTS]) {
    if (pair_index >= PAIR_COUNT) {
        return 0;
    }

    const uint8_t proven_uid = preferred_pair_gateway_uid[pair_index];

    uint8_t count = 0;
    for (int i = 0; i < NUM_NODES; ++i) {
        const uint8_t uid = node_uid[i];
        if (uid == NODE_B_UID || uid == NODE_A_UID) {
            continue;
        }

        // A gateway that previously measured this pair is kept even when B's own
        // exchange with it failed this scan. Otherwise one marginal B<->gateway
        // link drops a working relay out of the candidate list, and the pair
        // reports nan for a reason that has nothing to do with its endpoints.
        //
        // The miss limit still applies. A node that relayed several pairs last
        // scan and has since gone away is proven for every one of them, so
        // without this guard it would be retried first on each, paying a full
        // GATEWAY_REPORT_WAIT_MS every time -- the timeout storm the miss limit
        // exists to stop. Being proven buys a node the benefit of the doubt on
        // one bad B exchange, not immunity from having left.
        const bool proven =
            (uid == proven_uid) &&
            gateway_candidate_miss_count[i] < GATEWAY_MISS_LIMIT;
        if (!gateway_candidate_reachable[i] && !proven) {
            continue;
        }

        uint8_t tier = GATEWAY_TIER_REACHABLE;
        if (proven) {
            tier = GATEWAY_TIER_PROVEN;
        } else if (pair_contains_uid(pair_index, uid)) {
            tier = GATEWAY_TIER_ENDPOINT;
        } else if (has_confirmed_link_this_scan(uid, pair_from[pair_index]) ||
                   has_confirmed_link_this_scan(uid, pair_to[pair_index])) {
            tier = GATEWAY_TIER_LINKED;
        }

        candidates[count].uid = uid;
        candidates[count].distance_to_b_m = gateway_candidate_distance_m[i];
        candidates[count].tier = tier;
        ++count;
    }

    for (uint8_t i = 1; i < count; ++i) {
        const GatewayCandidate key = candidates[i];
        int j = (int)i - 1;
        while (j >= 0 && gateway_candidate_precedes(key, candidates[j])) {
            candidates[j + 1] = candidates[j];
            --j;
        }
        candidates[j + 1] = key;
    }
    return count;
}

static uint8_t allocate_request_id() {
    const uint8_t request_id = next_request_id;
    ++next_request_id;
    if (next_request_id == 0) {
        next_request_id = 1;
    }
    return request_id;
}

static uint8_t combine_failed_status(uint8_t first_status,
                                     uint8_t second_status) {
    if (first_status == REPORT_STATUS_NO_RESPONSE ||
        second_status == REPORT_STATUS_NO_RESPONSE) {
        return REPORT_STATUS_NO_RESPONSE;
    }
    if (first_status == REPORT_STATUS_INVALID_RANGE ||
        second_status == REPORT_STATUS_INVALID_RANGE) {
        return REPORT_STATUS_INVALID_RANGE;
    }
    return REPORT_STATUS_LOCAL_ERROR;
}

static bool frame_is_for_me(const uint8_t *frame) {
    return frame[MSG_DID_IDX] == UID || frame[MSG_DID_IDX] == BROADCAST_UID;
}

static bool frame_header_ok(const uint8_t *frame) {
    return frame[0] == 0x41 && frame[1] == 0x88 &&
           frame[3] == 0xCA && frame[4] == 0xDE;
}

static bool is_completed_scan_distance(uint8_t pair_index) {
    if (pair_index >= PAIR_COUNT ||
        !latest_distance_valid[pair_index] ||
        latest_distance_seq[pair_index] != last_completed_cycle_seq) {
        return false;
    }
    const PairMask pair_mask = pair_bit(pair_index);
    return ((last_completed_measured_mask |
             last_completed_recovered_mask) & pair_mask) != 0;
}

static uint16_t distance_to_cm(float meters) {
    if (!(meters >= 0.0f) || meters > MAX_VALID_DISTANCE_M) {
        return REPORT_INVALID_CM;
    }

    float cm = meters * 100.0f;
    if (cm >= (float)REPORT_INVALID_CM) {
        return REPORT_INVALID_CM - 1;
    }
    return (uint16_t)(cm + 0.5f);
}

static uint16_t read_u16_le(const uint8_t *buf) {
    return (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
}

static void write_u16_le(uint8_t *buf, uint16_t value) {
    buf[0] = (uint8_t)(value & 0xFF);
    buf[1] = (uint8_t)(value >> 8);
}

static int16_t read_i16_le(const uint8_t *buf) {
    return (int16_t)read_u16_le(buf);
}

static void write_i16_le(uint8_t *buf, int16_t value) {
    write_u16_le(buf, (uint16_t)value);
}

static void read_signal_power_dbm(float *rx_power_dbm,
                                  float *fp_power_dbm) {
    static const uint32_t DGC_DBG_REGISTER_ID = 0x30060UL;
    static const double IPATOV_PRF_64_CONSTANT_DB = 121.7;
    static const double FIRST_PATH_AMPLITUDE_SCALE = 4.0;

    *rx_power_dbm = NAN;
    *fp_power_dbm = NAN;

    // Only read the Ipatov fields used by the two power formulas.  The
    // generic dwt_readdiagnostics() call reads a 216-byte diagnostics block,
    // which unnecessarily keeps a successful ranging/report path waiting.
    const uint16_t accumulation_count =
        dwt_read16bitoffsetreg(IP_DIAG_12_ID, 0) & 0x0FFFU;
    const double n = (double)accumulation_count;
    if (n <= 0.0) {
        return;
    }

    double dgc_correction_db = 0.0;
    const bool dgc_enabled =
        (dwt_read8bitoffsetreg(DGC_CFG_ID, 0) &
         DGC_CFG_RX_TUNE_EN_BIT_MASK) != 0;
    if (dgc_enabled) {
        const uint8_t dgc_decision =
            (uint8_t)((dwt_read8bitoffsetreg(DGC_DBG_REGISTER_ID, 3) >> 4) &
                      0x07U);
        dgc_correction_db = 6.0 * (double)dgc_decision;
    }

    const double power =
        (double)(dwt_read32bitreg(IP_DIAG_1_ID) & 0x0001FFFFUL);
    if (power > 0.0) {
        // DW3000 RX_POWER, 64 MHz Ipatov preamble (User Manual 4.7.2).
        *rx_power_dbm = (float)(
            10.0 * log10(power * 2097152.0 / (n * n)) +
            dgc_correction_db - IPATOV_PRF_64_CONSTANT_DB);
    }

    // F1/F2/F3 contain two fractional bits, so raw amplitudes are / 4.
    const double f1 =
        (double)(dwt_read32bitreg(IP_DIAG_2_ID) & 0x003FFFFFUL) /
        FIRST_PATH_AMPLITUDE_SCALE;
    const double f2 =
        (double)(dwt_read32bitreg(IP_DIAG_3_ID) & 0x003FFFFFUL) /
        FIRST_PATH_AMPLITUDE_SCALE;
    const double f3 =
        (double)(dwt_read32bitreg(IP_DIAG_4_ID) & 0x003FFFFFUL) /
        FIRST_PATH_AMPLITUDE_SCALE;
    const double fp_power = f1 * f1 + f2 * f2 + f3 * f3;
    if (fp_power > 0.0) {
        // DW3000 FP_POWER, 64 MHz Ipatov preamble (User Manual 4.7.1).
        *fp_power_dbm = (float)(10.0 * log10(fp_power / (n * n)) +
                                      dgc_correction_db -
                                      IPATOV_PRF_64_CONSTANT_DB);
    }
}

static void clear_radio_status() {
    dwt_write32bitreg(SYS_STATUS_ID,
                      SYS_STATUS_TXFRS_BIT_MASK | SYS_STATUS_RXFCG_BIT_MASK |
                          SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
}

static void clear_buffer(uint8_t *buf, int len) {
    for (int i = 0; i < len; ++i) {
        buf[i] = 0;
    }
}

static void prepare_frame(uint8_t func, uint8_t dest_uid) {
    clear_buffer(tx_msg, MSG_LEN);
    tx_msg[0] = 0x41;
    tx_msg[1] = 0x88;
    tx_msg[MSG_SN_IDX] = frame_seq_nb;
    tx_msg[3] = 0xCA;
    tx_msg[4] = 0xDE;
    tx_msg[MSG_DID_IDX] = dest_uid;
    tx_msg[MSG_DID_IDX + 1] = 0;
    tx_msg[MSG_SID_IDX] = UID;
    tx_msg[MSG_SID_IDX + 1] = 0;
    tx_msg[MSG_FUNC_IDX] = func;
}

static uint16_t read_rx_frame(uint8_t *buf) {
    clear_buffer(buf, MSG_LEN);
    uint16_t frame_len = (uint16_t)(dwt_read32bitreg(RX_FINFO_ID) & RXFLEN_MASK);
    if (frame_len > MSG_LEN) {
        frame_len = MSG_LEN;
    }
    dwt_readrxdata(buf, frame_len, 0);
    return frame_len;
}

static bool wait_for_tx_done() {
    const unsigned long deadline_ms = radio_deadline(TX_DONE_TIMEOUT_MS);

    while (time_before(millis(), deadline_ms)) {
        status_reg = dwt_read32bitreg(SYS_STATUS_ID);

        if (status_reg & SYS_STATUS_TXFRS_BIT_MASK) {
            dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_TXFRS_BIT_MASK);
            return true;
        }

        if (status_reg & (SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR)) {
            dwt_write32bitreg(SYS_STATUS_ID,
                              SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
            return false;
        }

        yield();
    }

    dwt_forcetrxoff();
    clear_radio_status();
    return false;
}

static bool transmit_current_frame(bool ranging_frame) {
    if (!collector_has_time()) {
        return false;
    }
    clear_radio_status();
    tx_msg[MSG_SN_IDX] = frame_seq_nb;
    dwt_writetxdata((uint16_t)MSG_LEN, tx_msg, 0);
    dwt_writetxfctrl((uint16_t)MSG_LEN, 0, ranging_frame ? 1 : 0);

    ret = dwt_starttx(DWT_START_TX_IMMEDIATE);
    if (ret != DWT_SUCCESS) {
        dwt_forcetrxoff();
        clear_radio_status();
        return false;
    }

    const bool ok = wait_for_tx_done();
    ++frame_seq_nb;
    return ok;
}

static bool receive_frame(unsigned long timeout_ms, uint64_t *rx_timestamp) {
    const unsigned long deadline_ms = millis() + timeout_ms;
    clear_radio_status();
    dwt_rxenable(DWT_START_RX_IMMEDIATE);

    while (time_before(millis(), deadline_ms)) {
        status_reg = dwt_read32bitreg(SYS_STATUS_ID);

        if (status_reg & SYS_STATUS_RXFCG_BIT_MASK) {
            dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_RXFCG_BIT_MASK);
            read_rx_frame(rx_msg);
            *rx_timestamp = get_rx_timestamp_u64();
            dwt_forcetrxoff();
            return true;
        }

        if (status_reg & (SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR)) {
            dwt_write32bitreg(SYS_STATUS_ID,
                              SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
            dwt_rxenable(DWT_START_RX_IMMEDIATE);
        }

        yield();
    }

    dwt_forcetrxoff();
    clear_radio_status();
    return false;
}

static bool store_distance(uint8_t pair_index, float meters,
                           float rx_power_dbm, float fp_power_dbm,
                           uint8_t seq, bool recovered) {
    if (pair_index >= PAIR_COUNT) {
        return false;
    }
    if (!isfinite(meters) || meters <= 0.0f ||
        meters > MAX_VALID_DISTANCE_M) {
        return false;
    }

    // A valid distance is kept regardless of RSSI/FP availability; NaN power
    // only means the diagnostics read came back empty.
    latest_distances[pair_index] = meters;
    latest_rx_power_dbm[pair_index] = rx_power_dbm;
    latest_fp_power_dbm[pair_index] = fp_power_dbm;
    latest_cir[pair_index] = current_cir;
    latest_distance_valid[pair_index] = true;
    latest_distance_recovered[pair_index] = recovered;
    latest_distance_seq[pair_index] = seq;
    latest_distance_ms[pair_index] = millis();
    return true;
}

static void invalidate_distance(uint8_t pair_index) {
    if (pair_index >= PAIR_COUNT) {
        return;
    }

    latest_distance_valid[pair_index] = false;
    latest_distance_recovered[pair_index] = false;
    latest_distances[pair_index] = NAN;
    latest_rx_power_dbm[pair_index] = NAN;
    latest_fp_power_dbm[pair_index] = NAN;
    clear_cir_window(&latest_cir[pair_index]);
    latest_cir_measurer_uid[pair_index] = U0;
}

static bool send_range_response(const uint8_t *poll_frame,
                                uint64_t poll_rx_ts) {
    const uint8_t initiator_uid = poll_frame[MSG_SID_IDX];
    const uint8_t pair_index = poll_frame[MSG_PAIR_IDX];

    if (!is_known_uid(initiator_uid) || !active_pair(pair_index)) {
        return false;
    }
    if (!pair_contains_uid(pair_index, UID) ||
        !pair_contains_uid(pair_index, initiator_uid) ||
        poll_frame[MSG_FROM_UID_IDX] != initiator_uid ||
        poll_frame[MSG_TO_UID_IDX] != UID) {
        return false;
    }

    prepare_frame(FUNC_CODE_RANGE_RESP, initiator_uid);
    tx_msg[MSG_PAIR_IDX] = pair_index;
    tx_msg[MSG_FROM_UID_IDX] = initiator_uid;
    tx_msg[MSG_TO_UID_IDX] = UID;

    const uint32_t resp_tx_time =
        (uint32_t)((poll_rx_ts +
                    ((uint64_t)POLL_RX_TO_RESP_TX_DLY_UUS * UUS_TO_DWT_TIME)) >>
                   8);
    dwt_setdelayedtrxtime(resp_tx_time);

    const uint64_t resp_tx_ts =
        (((uint64_t)(resp_tx_time & 0xFFFFFFFEUL)) << 8) + TX_ANT_DLY;
    resp_msg_set_ts(&tx_msg[RESP_MSG_POLL_RX_TS_IDX], poll_rx_ts);
    resp_msg_set_ts(&tx_msg[RESP_MSG_RESP_TX_TS_IDX], resp_tx_ts);

    clear_radio_status();
    tx_msg[MSG_SN_IDX] = frame_seq_nb;
    dwt_writetxdata((uint16_t)MSG_LEN, tx_msg, 0);
    dwt_writetxfctrl((uint16_t)MSG_LEN, 0, 1);

    ret = dwt_starttx(DWT_START_TX_DELAYED);
    if (ret != DWT_SUCCESS) {
        dwt_forcetrxoff();
        clear_radio_status();
        worker_debug_note_response(false, false);
        return false;
    }

    const bool ok = wait_for_tx_done();
    ++frame_seq_nb;
    worker_debug_note_response(true, ok);
    return ok;
}

static bool range_to_peer(uint8_t pair_index, uint8_t target_uid,
                          float *meters_out, float *rx_power_dbm_out,
                          float *fp_power_dbm_out,
                          uint8_t *report_status_out) {
    *report_status_out = REPORT_STATUS_LOCAL_ERROR;
    *rx_power_dbm_out = NAN;
    *fp_power_dbm_out = NAN;
    clear_cir_window(&current_cir);
    if (!collector_has_time()) {
        *report_status_out = REPORT_STATUS_NO_RESPONSE;
        return false;
    }
    if (pair_index >= PAIR_COUNT || !is_known_uid(target_uid) ||
        !pair_contains_uid(pair_index, UID) ||
        !pair_contains_uid(pair_index, target_uid)) {
        return false;
    }

    prepare_frame(FUNC_CODE_RANGE_POLL, target_uid);
    tx_msg[MSG_PAIR_IDX] = pair_index;
    tx_msg[MSG_FROM_UID_IDX] = UID;
    tx_msg[MSG_TO_UID_IDX] = target_uid;

    clear_radio_status();
    dwt_setrxaftertxdelay(POLL_TX_TO_RESP_RX_DLY_UUS);
    dwt_setrxtimeout(RESP_RX_TIMEOUT_UUS);
    tx_msg[MSG_SN_IDX] = frame_seq_nb;
    dwt_writetxdata((uint16_t)MSG_LEN, tx_msg, 0);
    dwt_writetxfctrl((uint16_t)MSG_LEN, 0, 1);

    ret = dwt_starttx(DWT_START_TX_IMMEDIATE | DWT_RESPONSE_EXPECTED);
    if (ret != DWT_SUCCESS) {
        dwt_forcetrxoff();
        clear_radio_status();
        return false;
    }
    ++frame_seq_nb;

    const unsigned long deadline_ms = radio_deadline(TX_DONE_TIMEOUT_MS);
    while (time_before(millis(), deadline_ms)) {
        status_reg = dwt_read32bitreg(SYS_STATUS_ID);

        if (status_reg & SYS_STATUS_RXFCG_BIT_MASK) {
            dwt_write32bitreg(SYS_STATUS_ID,
                              SYS_STATUS_RXFCG_BIT_MASK |
                                  SYS_STATUS_TXFRS_BIT_MASK);
            read_rx_frame(rx_msg);

            if (frame_header_ok(rx_msg) && frame_is_for_me(rx_msg) &&
                rx_msg[MSG_FUNC_IDX] == FUNC_CODE_RANGE_RESP &&
                rx_msg[MSG_PAIR_IDX] == pair_index &&
                rx_msg[MSG_SID_IDX] == target_uid &&
                rx_msg[MSG_FROM_UID_IDX] == UID &&
                rx_msg[MSG_TO_UID_IDX] == target_uid) {
                // Snapshot every value used by ranging before any optional
                // signal-quality diagnostics are read.
                const uint32_t poll_tx_ts = dwt_readtxtimestamplo32();
                const uint32_t resp_rx_ts = dwt_readrxtimestamplo32();
                uint32_t poll_rx_ts = 0;
                uint32_t resp_tx_ts = 0;
                resp_msg_get_ts(&rx_msg[RESP_MSG_POLL_RX_TS_IDX],
                                &poll_rx_ts);
                resp_msg_get_ts(&rx_msg[RESP_MSG_RESP_TX_TS_IDX],
                                &resp_tx_ts);

                const int32_t rtd_init = (int32_t)(resp_rx_ts - poll_tx_ts);
                const int32_t rtd_resp = (int32_t)(resp_tx_ts - poll_rx_ts);
                const float clock_offset_ratio =
                    ((float)dwt_readclockoffset()) / (uint32_t)(1 << 26);

                const double tof =
                    ((rtd_init - rtd_resp * (1 - clock_offset_ratio)) / 2.0) *
                    DWT_TIME_UNITS;
                const double measured_distance = tof * SPEED_OF_LIGHT;

                if (!(measured_distance > 0.0) ||
                    measured_distance > MAX_VALID_DISTANCE_M) {
                    dwt_forcetrxoff();
                    clear_radio_status();
                    *report_status_out = REPORT_STATUS_INVALID_RANGE;
                    return false;
                }

                // A valid distance never depends on RSSI/FP availability.
                *meters_out = (float)measured_distance;
                *report_status_out = REPORT_STATUS_OK;

                float rx_power_dbm = NAN;
                float fp_power_dbm = NAN;
                read_signal_power_dbm(&rx_power_dbm, &fp_power_dbm);
                *rx_power_dbm_out = rx_power_dbm;
                *fp_power_dbm_out = fp_power_dbm;
                read_cir_window(&current_cir);

                dwt_forcetrxoff();
                clear_radio_status();
                return true;
            }

            dwt_rxenable(DWT_START_RX_IMMEDIATE);
        } else if (status_reg & (SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR)) {
            dwt_write32bitreg(SYS_STATUS_ID,
                              SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
            dwt_forcetrxoff();
            clear_radio_status();
            *report_status_out = REPORT_STATUS_NO_RESPONSE;
            return false;
        }

        yield();
    }

    dwt_forcetrxoff();
    clear_radio_status();
    *report_status_out = REPORT_STATUS_NO_RESPONSE;
    return false;
}

static bool send_report(uint8_t report_dest_uid, uint8_t pair_index,
                        float meters, float rx_power_dbm,
                        float fp_power_dbm, uint8_t report_status,
                        uint8_t request_id, uint8_t measurer_uid) {
    if (!is_known_uid(report_dest_uid) || pair_index >= PAIR_COUNT ||
        (report_status == REPORT_STATUS_OK &&
         !pair_contains_uid(pair_index, measurer_uid))) {
        return false;
    }

    const bool ok = report_status == REPORT_STATUS_OK;
    prepare_frame(FUNC_CODE_RANGE_REPORT, report_dest_uid);
    tx_msg[MSG_PAIR_IDX] = pair_index;
    tx_msg[MSG_FROM_UID_IDX] = pair_from[pair_index];
    tx_msg[MSG_TO_UID_IDX] = pair_to[pair_index];
    tx_msg[MSG_STATUS_IDX] = report_status;
    write_u16_le(&tx_msg[MSG_DISTANCE_CM_IDX],
                 ok ? distance_to_cm(meters) : REPORT_INVALID_CM);
    const int16_t power_cdbm =
        (ok && isfinite(rx_power_dbm))
            ? (int16_t)roundf(rx_power_dbm * 100.0f)
            : INT16_MIN;
    write_i16_le(&tx_msg[MSG_RX_POWER_CDBM_IDX], power_cdbm);
    const int16_t fp_power_cdbm =
        (ok && isfinite(fp_power_dbm))
            ? (int16_t)roundf(fp_power_dbm * 100.0f)
            : INT16_MIN;
    write_i16_le(&tx_msg[MSG_FP_POWER_CDBM_IDX], fp_power_cdbm);
    tx_msg[MSG_REQUEST_ID_IDX] = request_id;
    tx_msg[MSG_MEASURER_UID_IDX] = ok ? measurer_uid : U0;
    write_u16_le(&tx_msg[MSG_CIR_FP_INDEX_IDX],
                 ok && current_cir.valid ? current_cir.fp_index_q10_6
                                         : CIR_FP_INDEX_INVALID);
    if (ok && current_cir.valid) {
        for (uint8_t i = 0; i < CIR_DATA_BYTES; ++i) {
            tx_msg[MSG_CIR_DATA_IDX + i] = current_cir.iq[i];
        }
    }
    return transmit_current_frame(false);
}

static bool wait_for_report(uint8_t pair_index,
                            uint8_t expected_reporter_uid,
                            uint8_t expected_measurer_uid,
                            uint8_t expected_request_id,
                            unsigned long report_wait_ms,
                            float *meters_out,
                            float *rx_power_dbm_out,
                            float *fp_power_dbm_out,
                            uint8_t *measurer_uid_out,
                            uint8_t *report_status_out) {
    *meters_out = 0.0f;
    *rx_power_dbm_out = NAN;
    *fp_power_dbm_out = NAN;
    *measurer_uid_out = U0;
    *report_status_out = REPORT_STATUS_LOCAL_ERROR;
    clear_cir_window(&current_cir);
    last_report_reporter_responded = false;
    last_report_wait_exhausted = false;
    if (pair_index >= PAIR_COUNT ||
        !is_known_uid(expected_reporter_uid) ||
        expected_request_id == 0) {
        return false;
    }

    const unsigned long full_deadline_ms = millis() + report_wait_ms;
    const unsigned long deadline_ms = radio_deadline(report_wait_ms);
    clear_radio_status();
    dwt_rxenable(DWT_START_RX_IMMEDIATE);

    while (time_before(millis(), deadline_ms)) {
        status_reg = dwt_read32bitreg(SYS_STATUS_ID);

        if (status_reg & SYS_STATUS_RXFCG_BIT_MASK) {
            uint64_t rx_timestamp = 0;
            dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_RXFCG_BIT_MASK);
            read_rx_frame(rx_msg);
            rx_timestamp = get_rx_timestamp_u64();

            if (frame_header_ok(rx_msg) && frame_is_for_me(rx_msg)) {
                if (rx_msg[MSG_FUNC_IDX] == FUNC_CODE_RANGE_REPORT &&
                    rx_msg[MSG_SID_IDX] == expected_reporter_uid) {
                    // Any report from the expected reporter proves it heard the
                    // request, whatever it ended up reporting.
                    last_report_reporter_responded = true;
                }

                if (rx_msg[MSG_FUNC_IDX] == FUNC_CODE_RANGE_REPORT &&
                    rx_msg[MSG_DID_IDX] == UID &&
                    rx_msg[MSG_PAIR_IDX] == pair_index &&
                    rx_msg[MSG_SID_IDX] == expected_reporter_uid &&
                    rx_msg[MSG_FROM_UID_IDX] == pair_from[pair_index] &&
                    rx_msg[MSG_TO_UID_IDX] == pair_to[pair_index] &&
                    rx_msg[MSG_REQUEST_ID_IDX] ==
                        expected_request_id) {
                    const uint8_t received_status =
                        rx_msg[MSG_STATUS_IDX];
                    const uint16_t cm =
                        read_u16_le(&rx_msg[MSG_DISTANCE_CM_IDX]);
                    const uint8_t measurer_uid =
                        rx_msg[MSG_MEASURER_UID_IDX];
                    dwt_forcetrxoff();
                    clear_radio_status();

                    if (received_status > REPORT_STATUS_INVALID_RANGE) {
                        return false;
                    }
                    *report_status_out = received_status;
                    if (received_status != REPORT_STATUS_OK) {
                        return false;
                    }
                    if (cm == REPORT_INVALID_CM ||
                        !pair_contains_uid(pair_index, measurer_uid) ||
                        (expected_measurer_uid != U0 &&
                         measurer_uid != expected_measurer_uid)) {
                        *report_status_out = REPORT_STATUS_INVALID_RANGE;
                        return false;
                    }

                    const float meters = cm / 100.0f;
                    if (!(meters > 0.0f) ||
                        meters > MAX_VALID_DISTANCE_M) {
                        *report_status_out = REPORT_STATUS_INVALID_RANGE;
                        return false;
                    }

                    *meters_out = meters;
                    *measurer_uid_out = measurer_uid;
                    const int16_t power_cdbm =
                        read_i16_le(&rx_msg[MSG_RX_POWER_CDBM_IDX]);
                    *rx_power_dbm_out =
                        power_cdbm == INT16_MIN ? NAN : power_cdbm / 100.0f;
                    const int16_t fp_power_cdbm =
                        read_i16_le(&rx_msg[MSG_FP_POWER_CDBM_IDX]);
                    *fp_power_dbm_out =
                        fp_power_cdbm == INT16_MIN
                            ? NAN : fp_power_cdbm / 100.0f;
                    const uint16_t fp_index =
                        read_u16_le(&rx_msg[MSG_CIR_FP_INDEX_IDX]);
                    if (cir_fp_index_valid(fp_index)) {
                        current_cir.fp_index_q10_6 = fp_index;
                        for (uint8_t i = 0; i < CIR_DATA_BYTES; ++i) {
                            current_cir.iq[i] =
                                rx_msg[MSG_CIR_DATA_IDX + i];
                        }
                        current_cir.valid = true;
                    }
                    return true;
                }

                if (rx_msg[MSG_FUNC_IDX] == FUNC_CODE_RANGE_POLL &&
                    rx_msg[MSG_DID_IDX] == UID) {
                    send_range_response(rx_msg, rx_timestamp);
                }
            }

            dwt_rxenable(DWT_START_RX_IMMEDIATE);
        } else if (status_reg & (SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR)) {
            dwt_write32bitreg(SYS_STATUS_ID,
                              SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
            dwt_rxenable(DWT_START_RX_IMMEDIATE);
        }

        yield();
    }

    dwt_forcetrxoff();
    clear_radio_status();
    last_report_wait_exhausted = !time_before(millis(), full_deadline_ms);
    *report_status_out = REPORT_STATUS_NO_RESPONSE;
    return false;
}

static bool request_remote_pair(uint8_t pair_index,
                                uint8_t initiator_uid,
                                float *meters_out,
                                float *rx_power_dbm_out,
                                float *fp_power_dbm_out,
                                uint8_t *measurer_uid_out,
                                uint8_t *report_status_out) {
    *meters_out = 0.0f;
    *rx_power_dbm_out = NAN;
    *fp_power_dbm_out = NAN;
    *measurer_uid_out = U0;
    *report_status_out = REPORT_STATUS_LOCAL_ERROR;
    if (pair_index >= PAIR_COUNT) {
        return false;
    }

    const uint8_t responder_uid =
        other_pair_endpoint(pair_index, initiator_uid);
    if (!is_known_uid(initiator_uid) ||
        !is_known_uid(responder_uid) || initiator_uid == UID) {
        return false;
    }

    const uint8_t request_id = allocate_request_id();
    prepare_frame(FUNC_CODE_RANGE_CMD, initiator_uid);
    tx_msg[MSG_PAIR_IDX] = pair_index;
    tx_msg[MSG_FROM_UID_IDX] = initiator_uid;
    tx_msg[MSG_TO_UID_IDX] = responder_uid;
    tx_msg[MSG_STATUS_IDX] = REPORT_STATUS_OK;
    tx_msg[MSG_REQUEST_ID_IDX] = request_id;
    tx_msg[MSG_MEASURER_UID_IDX] = U0;

    if (!transmit_current_frame(false)) {
        return false;
    }

    return wait_for_report(
        pair_index, initiator_uid, initiator_uid, request_id,
        POLLING_REPORT_WAIT_MS, meters_out, rx_power_dbm_out,
        fp_power_dbm_out, measurer_uid_out, report_status_out);
}

static bool attempt_gateway_pair(uint8_t pair_index,
                                 uint8_t initiator_uid,
                                 float *meters_out,
                                 float *rx_power_dbm_out,
                                 float *fp_power_dbm_out,
                                 uint8_t *measurer_uid_out,
                                 uint8_t *report_status_out) {
    if (initiator_uid == UID) {
        const uint8_t responder_uid =
            other_pair_endpoint(pair_index, initiator_uid);
        if (!is_known_uid(responder_uid)) {
            *report_status_out = REPORT_STATUS_LOCAL_ERROR;
            return false;
        }

        const bool ok = range_to_peer(
            pair_index, responder_uid, meters_out, rx_power_dbm_out,
            fp_power_dbm_out, report_status_out);
        *measurer_uid_out = ok ? UID : U0;
        return ok;
    }

    return request_remote_pair(
        pair_index, initiator_uid, meters_out, rx_power_dbm_out,
        fp_power_dbm_out, measurer_uid_out, report_status_out);
}

// Runs on whichever node B picked as gateway for this pair. Any node but B can
// end up here, so nothing below assumes a particular UID.
static bool collect_gateway_pair(uint8_t pair_index,
                                 float *meters_out,
                                 float *rx_power_dbm_out,
                                 float *fp_power_dbm_out,
                                 uint8_t *measurer_uid_out,
                                 uint8_t *report_status_out) {
    *report_status_out = REPORT_STATUS_LOCAL_ERROR;
    if (UID == NODE_B_UID || !is_known_uid(UID) ||
        !is_gateway_routed_pair(pair_index)) {
        return false;
    }

    // When the selected gateway is an endpoint, let it measure first. A
    // non-endpoint gateway asks each endpoint in the normal pair order.
    const uint8_t first_initiator =
        pair_contains_uid(pair_index, UID) ? UID : pair_from[pair_index];
    const uint8_t second_initiator =
        first_initiator == pair_from[pair_index]
            ? pair_to[pair_index] : pair_from[pair_index];

    uint8_t first_status = REPORT_STATUS_LOCAL_ERROR;
    bool ok = attempt_gateway_pair(
        pair_index, first_initiator, meters_out,
        rx_power_dbm_out, fp_power_dbm_out, measurer_uid_out,
        &first_status);
    if (ok) {
        *report_status_out = REPORT_STATUS_OK;
        return true;
    }

    delay(POLLING_DIRECTION_RETRY_GAP_MS);
    uint8_t second_status = REPORT_STATUS_LOCAL_ERROR;
    ok = attempt_gateway_pair(
        pair_index, second_initiator, meters_out,
        rx_power_dbm_out, fp_power_dbm_out, measurer_uid_out,
        &second_status);
    if (ok) {
        *report_status_out = REPORT_STATUS_OK;
        return true;
    }

    *measurer_uid_out = U0;
    *report_status_out =
        combine_failed_status(first_status, second_status);
    return false;
}

static bool request_pair_via_gateway(uint8_t pair_index,
                                     uint8_t gateway_uid,
                                     float *meters_out,
                                     float *rx_power_dbm_out,
                                     float *fp_power_dbm_out,
                                     uint8_t *measurer_uid_out,
                                     uint8_t *report_status_out) {
    *report_status_out = REPORT_STATUS_LOCAL_ERROR;
    // Clear here as well as in wait_for_report(): the early returns below skip
    // that call, and a leftover true from the previous pair would credit this
    // gateway with a response it never sent.
    last_report_reporter_responded = false;
    last_report_wait_exhausted = false;
    if (UID != NODE_B_UID || gateway_uid == NODE_B_UID ||
        !is_known_uid(gateway_uid) ||
        !is_gateway_routed_pair(pair_index)) {
        return false;
    }

    const uint8_t request_id = allocate_request_id();
    prepare_frame(FUNC_CODE_GATEWAY_CMD, gateway_uid);
    tx_msg[MSG_PAIR_IDX] = pair_index;
    tx_msg[MSG_FROM_UID_IDX] = pair_from[pair_index];
    tx_msg[MSG_TO_UID_IDX] = pair_to[pair_index];
    tx_msg[MSG_STATUS_IDX] = REPORT_STATUS_OK;
    tx_msg[MSG_REQUEST_ID_IDX] = request_id;
    tx_msg[MSG_MEASURER_UID_IDX] = U0;

    if (!transmit_current_frame(false)) {
        return false;
    }

    // The gateway may delegate to either endpoint, so any endpoint is an
    // acceptable measurer.
    return wait_for_report(
        pair_index, gateway_uid, U0, request_id,
        GATEWAY_REPORT_WAIT_MS, meters_out, rx_power_dbm_out,
        fp_power_dbm_out, measurer_uid_out, report_status_out);
}

#if GATEWAY_DEBUG_VERBOSE
static const char *report_status_label(uint8_t status) {
    switch (status) {
        case REPORT_STATUS_OK:
            return "OK";
        case REPORT_STATUS_NO_RESPONSE:
            return "NO_RESPONSE";
        case REPORT_STATUS_LOCAL_ERROR:
            return "LOCAL_ERROR";
        case REPORT_STATUS_INVALID_RANGE:
            return "INVALID_RANGE";
        default:
            return "UNKNOWN";
    }
}

static void print_gateway_choice(const char *event, uint8_t pair_index,
                                 uint8_t gateway_uid,
                                 bool include_status,
                                 uint8_t status) {
    Serial.print(event);
    Serial.print(",pair=");
    Serial.print(pair_label[pair_index]);
    Serial.print(",gateway=");
    Serial.print(node_label_from_uid(gateway_uid));
    if (include_status) {
        Serial.print(",status=");
        Serial.print(report_status_label(status));
    }
    Serial.println();
}
#endif  // GATEWAY_DEBUG_VERBOSE

// Per-attempt trace. Compiled out unless GATEWAY_DEBUG_VERBOSE is set, so a
// normal run prints nothing per pair.
static void print_gateway_trace(const char *event, uint8_t pair_index,
                                uint8_t gateway_uid, bool include_status,
                                uint8_t status) {
#if GATEWAY_DEBUG_VERBOSE
    print_gateway_choice(event, pair_index, gateway_uid, include_status,
                         status);
#else
    (void)event;
    (void)pair_index;
    (void)gateway_uid;
    (void)include_status;
    (void)status;
#endif
}

static void print_gateway_candidates(uint8_t pair_index,
                                     const GatewayCandidate *candidates,
                                     uint8_t count) {
#if GATEWAY_DEBUG_VERBOSE
    // The candidates for one pair, in the order they will be tried:
    // GATEWAY_CAND,pair=DE,D:t0:3.21,E:t0:6.40,C:t1:2.05
    Serial.print("GATEWAY_CAND,pair=");
    Serial.print(pair_label[pair_index]);
    for (uint8_t i = 0; i < count; ++i) {
        Serial.print(",");
        Serial.print(node_label_from_uid(candidates[i].uid));
        Serial.print(":t");
        Serial.print(candidates[i].tier);
        Serial.print(":");
        if (isfinite(candidates[i].distance_to_b_m)) {
            Serial.print(candidates[i].distance_to_b_m, 2);
        } else {
            Serial.print("nan");
        }
    }
    Serial.println();
#else
    (void)pair_index;
    (void)candidates;
    (void)count;
#endif
}

static bool collect_pair_via_gateways(uint8_t pair_index,
                                      float *meters_out,
                                      float *rx_power_dbm_out,
                                      float *fp_power_dbm_out,
                                      uint8_t *measurer_uid_out,
                                      uint8_t *report_status_out,
                                      uint8_t *attempts_out) {
    GatewayCandidate candidates[GATEWAY_CANDIDATE_SLOTS];
    const uint8_t candidate_count =
        build_gateway_candidates(pair_index, candidates);

    *report_status_out = REPORT_STATUS_NO_RESPONSE;
    *measurer_uid_out = U0;
    *attempts_out = 0;
    if (candidate_count == 0) {
#if GATEWAY_DEBUG_VERBOSE
        Serial.print("GATEWAY_NONE,pair=");
        Serial.print(pair_label[pair_index]);
        Serial.println(",status=NO_RESPONSE");
#endif
        return false;
    }

    print_gateway_candidates(pair_index, candidates, candidate_count);

    uint8_t attempts = candidate_count;
    if (attempts > MAX_GATEWAY_ATTEMPTS_PER_PAIR) {
        // Never let a truncated candidate list read as "everything was tried".
        Serial.print("GATEWAY_SKIP,pair=");
        Serial.print(pair_label[pair_index]);
        Serial.print(",untried=");
        Serial.println(attempts - MAX_GATEWAY_ATTEMPTS_PER_PAIR);
        attempts = MAX_GATEWAY_ATTEMPTS_PER_PAIR;
    }

    for (uint8_t i = 0; i < attempts; ++i) {
        // Do not send a command that B cannot wait long enough to finish.
        // Otherwise a missing endpoint can keep this healthy gateway busy
        // well into the next pair while B mistakes it for an offline node.
        if (!collector_has_time_for(COLLECTOR_GATEWAY_REQUEST_BUDGET_MS)) {
            break;
        }
        const uint8_t gateway_uid = candidates[i].uid;
        print_gateway_trace(
            i == 0 ? "GATEWAY_SELECT" : "GATEWAY_RETRY",
            pair_index, gateway_uid, false, REPORT_STATUS_OK);

        uint8_t attempt_status = REPORT_STATUS_LOCAL_ERROR;
        ++(*attempts_out);
        const bool ok = request_pair_via_gateway(
            pair_index, gateway_uid, meters_out, rx_power_dbm_out,
            fp_power_dbm_out, measurer_uid_out, &attempt_status);
        if (ok) {
            *report_status_out = REPORT_STATUS_OK;
            mark_gateway_responded(gateway_uid);
            // Recorded, not printed: the whole scan goes out as one GATEWAY
            // line when the cycle completes.
            pair_gateway_uid[pair_index] = gateway_uid;
            preferred_pair_gateway_uid[pair_index] = gateway_uid;
            print_gateway_trace(
                "GATEWAY_SUCCESS", pair_index, gateway_uid,
                false, REPORT_STATUS_OK);
            return true;
        }

        if (last_report_reporter_responded) {
            // The gateway answered, it just could not reach this pair. Keep it
            // available for the remaining pairs.
            mark_gateway_responded(gateway_uid);
        } else if (last_report_wait_exhausted) {
            drop_gateway_candidate(gateway_uid);
        }

        print_gateway_trace(
            "GATEWAY_FAIL", pair_index, gateway_uid,
            true, attempt_status);

        if (i + 1 < attempts) {
            budgeted_delay(POLLING_DIRECTION_RETRY_GAP_MS);
        }
    }

#if GATEWAY_DEBUG_VERBOSE
    // Every candidate failed. gateway=none separates this summary from the
    // per-attempt GATEWAY_FAIL lines above it.
    Serial.print("GATEWAY_FAIL,pair=");
    Serial.print(pair_label[pair_index]);
    Serial.print(",gateway=none,tried=");
    Serial.print(attempts);
    Serial.println(",status=NO_RESPONSE");
#endif

    // Keep the final status deterministic for mask generation.
    *report_status_out = REPORT_STATUS_NO_RESPONSE;
    *measurer_uid_out = U0;
    return false;
}

static void handle_gateway_command(const uint8_t *frame) {
    // Snapshot command fields because nested ranging overwrites rx_msg.
    const uint8_t pair_index = frame[MSG_PAIR_IDX];
    const uint8_t request_id = frame[MSG_REQUEST_ID_IDX];

    // Any node but B may be asked to act as gateway; only B may ask.
    if (UID == NODE_B_UID || !is_known_uid(UID) ||
        frame[MSG_DID_IDX] != UID ||
        frame[MSG_SID_IDX] != NODE_B_UID ||
        frame[MSG_FUNC_IDX] != FUNC_CODE_GATEWAY_CMD ||
        frame[MSG_STATUS_IDX] != REPORT_STATUS_OK || request_id == 0 ||
        !is_gateway_routed_pair(pair_index) ||
        frame[MSG_FROM_UID_IDX] != pair_from[pair_index] ||
        frame[MSG_TO_UID_IDX] != pair_to[pair_index]) {
        return;
    }

    float meters = 0.0f;
    float rx_power_dbm = NAN;
    float fp_power_dbm = NAN;
    uint8_t measurer_uid = U0;
    uint8_t report_status = REPORT_STATUS_LOCAL_ERROR;

    delay(POLLING_WORKER_SETTLE_MS);
    collect_gateway_pair(
        pair_index, &meters, &rx_power_dbm, &fp_power_dbm,
        &measurer_uid, &report_status);
    // Always answer, even on failure: a report proves to B that this gateway is
    // alive and should stay in the candidate list.
    send_report(
        NODE_B_UID, pair_index, meters, rx_power_dbm, fp_power_dbm,
        report_status, request_id, measurer_uid);
}

static void print_setup_roster() {
    Serial.println(APP_NAME);
    Serial.print("ROLE,");
    Serial.print(ROLE_LABEL);
    Serial.print(",");
    Serial.print(ROLE_NAME);
    Serial.print(",UID,");
    Serial.print(UID);
    Serial.print(",TAG,0x");
    if (TAG_ID < 0x10) {
        Serial.print("0");
    }
    Serial.println(TAG_ID, HEX);
    Serial.println("MODE,U2_CENTERED_POLLING");
    print_pair_order();
#ifdef COLLECTOR_NODE
    Serial.println("CIR_FORMAT,IPATOV_IQ18_LE,fp_index=Q10.6,pre=2,samples=4");
#endif
#ifdef COLLECTOR_NODE
    Serial.print("COLLECTOR,B,serial_output=TABULAR_COMPLETED_SCAN,max_cycle_ms=");
    Serial.print(COLLECTOR_MAX_CYCLE_MS);
    Serial.print(",scan_budget_ms=");
    Serial.print(COLLECTOR_SCAN_BUDGET_MS);
    Serial.print(",stale_ms=");
    Serial.println(MAX_DISTANCE_AGE_MS);
    Serial.print(
        "GATEWAY_MODE,DYNAMIC,candidates=B_DIRECT_EXCHANGE,"
        "order=ENDPOINT|LINKED|REACHABLE_THEN_NEAREST_B,rssi_threshold=OFF,"
        "max_attempts_per_pair=");
    Serial.print(MAX_GATEWAY_ATTEMPTS_PER_PAIR);
    Serial.print(",miss_limit=");
    Serial.println(GATEWAY_MISS_LIMIT);
#endif
    Serial.println("Setup over........");
}

static void print_collector_table(uint8_t phase) {
#ifdef COLLECTOR_NODE
    const bool complete = phase == block_count;
    if (complete) {
        Serial.println();
        Serial.print("[UWB POLLING DISTANCE] SCAN: ");
        Serial.print(last_completed_cycle_seq);
        Serial.print(" | NEXT: ");
        Serial.print(pair_label[pair_scan_order[polling_pair_index]]);
        Serial.print(" | TIME: ");
        print_session_clock(session_ms());
        Serial.println();
        print_monitor_distance_table(millis(), is_completed_scan_distance);
    }

    // Use one acquisition clock for the whole row, including across millis()
    // wrap. Sending a distance again as context never resets its age.
    const unsigned long now = millis();
    const unsigned long elapsed = now - session_start_ms;
    const PairMask fresh_mask =
        last_completed_measured_mask | last_completed_recovered_mask;
    const PairMask recovered_mask = last_completed_recovered_mask;
    // ms is the experiment clock, not board uptime, so a log replayed by
    // gat_distance_filter.py / uwb_probability_pipeline.py is timestamped from
    // the start of the run. It stays monotonic for the whole session; the only
    // step back is a deliberate session reset.
    Serial.print("Original_DIST,seq=");
    Serial.print(last_completed_cycle_seq);
    Serial.print(",ms=");
    Serial.print(elapsed);
    for (int i = 0; i < PAIR_COUNT; ++i) {
        Serial.print(",");
        Serial.print(pair_label[i]);
        Serial.print("=");
        if (is_completed_scan_distance((uint8_t)i)) {
            Serial.print(latest_distances[i], 3);
        } else {
            Serial.print("nan");
        }
    }
    for (int i = 0; i < PAIR_COUNT; ++i) {
        Serial.print(",rssi_");
        Serial.print(pair_label[i]);
        Serial.print("=");
        if (is_completed_scan_distance((uint8_t)i) &&
            isfinite(latest_rx_power_dbm[i])) {
            Serial.print(latest_rx_power_dbm[i], 2);
        } else {
            Serial.print("nan");
        }
    }
    // First-path power, the other half of the NLOS indicator. rssi_XX is the
    // total energy the receiver accumulated; fp_XX is the energy in the first
    // arriving path alone, which is the one the time of flight is taken from.
    // rssi - fp is what separates a clean line of sight (<= ~6 dB) from a
    // blocked direct path whose distance is biased long (> ~10 dB).
    // gat_distance_filter.py derives rssi_fp_diff_XX itself when it is absent,
    // so only fp_XX is sent.
    for (int i = 0; i < PAIR_COUNT; ++i) {
        Serial.print(",fp_");
        Serial.print(pair_label[i]);
        Serial.print("=");
        if (is_completed_scan_distance((uint8_t)i) &&
            isfinite(latest_fp_power_dbm[i])) {
            Serial.print(latest_fp_power_dbm[i], 2);
        } else {
            Serial.print("nan");
        }
    }
    // A nan is only evidence about the pair when its attempted bit is set.
    Serial.print(",attempted_mask=0x");
    print_pair_mask(last_completed_attempted_mask);
    Serial.print(",fresh_mask=0x");
    print_pair_mask(fresh_mask);
    Serial.print(",recovered_mask=0x");
    print_pair_mask(recovered_mask);
    Serial.print(",last_scan_seq=");
    Serial.print(last_completed_cycle_seq);
    Serial.print(",last_measured_mask=0x");
    print_pair_mask(last_completed_measured_mask);
    Serial.print(",last_no_response_mask=0x");
    print_pair_mask(last_completed_no_response_mask);
    Serial.print(",last_recovered_mask=0x");
    print_pair_mask(last_completed_recovered_mask);
    Serial.print(",phase=");
    Serial.print(phase);
    for (uint8_t i = 0; i < PAIR_COUNT; ++i) {
        if (!is_completed_scan_distance(i)) continue;
        Serial.print(",age_");
        Serial.print(pair_label[i]);
        Serial.print("=");
        Serial.print(now - latest_distance_ms[i]);
    }
    Serial.println();
    if (!complete) {
        Serial.flush();
        return;
    }

    // The gateway assignment for the whole scan, one line. Pairs B measured
    // itself and pairs no gateway could reach are simply absent.
    Serial.print("GATEWAY,seq=");
    Serial.print(last_completed_cycle_seq);
    for (int i = 0; i < PAIR_COUNT; ++i) {
        if (last_completed_pair_gateway_uid[i] == U0) {
            continue;
        }
        Serial.print(",");
        Serial.print(pair_label[i]);
        Serial.print("=");
        Serial.print(node_label_from_uid(last_completed_pair_gateway_uid[i]));
    }
    Serial.println();
    // Each value is receiver:Q10.6-first-path-index:four raw I/Q samples.
    // The samples are 3-byte signed little-endian I, then 3-byte Q, with the
    // leading dummy accumulator byte already removed. "nan" means no CIR was
    // obtained for this pair in this scan; it does not classify the link.
    Serial.print("CIR,seq=");
    Serial.print(last_completed_cycle_seq);
    Serial.print(",ms=");
    Serial.print(elapsed);
    Serial.print(",format=IPATOV_IQ18_LE,pre=2,samples=");
    Serial.print(CIR_SAMPLE_COUNT);
    for (int i = 0; i < PAIR_COUNT; ++i) {
        Serial.print(",");
        Serial.print(pair_label[i]);
        Serial.print("=");
        if (!is_completed_scan_distance((uint8_t)i) ||
            !latest_cir[i].valid) {
            Serial.print("nan");
            continue;
        }
        Serial.print(node_label_from_uid(latest_cir_measurer_uid[i]));
        Serial.print(":");
        Serial.print(latest_cir[i].fp_index_q10_6);
        Serial.print(":");
        for (uint8_t j = 0; j < CIR_DATA_BYTES; ++j) {
            const uint8_t value = latest_cir[i].iq[j];
            if (value < 0x10) {
                Serial.print("0");
            }
            Serial.print(value, HEX);
        }
    }
    Serial.println();
    // Finish this cycle's UART output before starting the next measurement.
    Serial.flush();
#endif
}

static void handle_worker_frame(const uint8_t *frame, uint64_t rx_timestamp) {
    if (!frame_header_ok(frame) || !frame_is_for_me(frame)) {
        return;
    }

    const uint8_t func = frame[MSG_FUNC_IDX];
    const uint8_t pair_index = frame[MSG_PAIR_IDX];
    if (UID == NODE_A_UID || !active_pair(pair_index)) return;

    if (func == FUNC_CODE_RANGE_POLL && frame[MSG_DID_IDX] == UID) {
        worker_debug_note_poll();
        send_range_response(frame, rx_timestamp);
        return;
    }

    if (func == FUNC_CODE_GATEWAY_CMD && frame[MSG_DID_IDX] == UID) {
        handle_gateway_command(frame);
        return;
    }

    if (func != FUNC_CODE_RANGE_CMD || frame[MSG_DID_IDX] != UID) {
        return;
    }
    // Snapshot these fields before range_to_peer() overwrites rx_msg.
    const uint8_t coordinator_uid = frame[MSG_SID_IDX];
    const uint8_t request_id = frame[MSG_REQUEST_ID_IDX];
    // B may command any pair it is part of; any other coordinator is a gateway
    // relaying for a B-less pair.
    if (!is_known_uid(coordinator_uid) || coordinator_uid == UID ||
        (coordinator_uid != NODE_B_UID &&
         !is_gateway_routed_pair(pair_index)) ||
        frame[MSG_STATUS_IDX] != REPORT_STATUS_OK ||
        request_id == 0 || pair_index >= PAIR_COUNT ||
        frame[MSG_FROM_UID_IDX] != UID) {
        return;
    }

    const uint8_t target_uid = other_pair_endpoint(pair_index, UID);
    if (target_uid == U0 || frame[MSG_TO_UID_IDX] != target_uid) {
        return;
    }

    float meters = 0.0f;
    float rx_power_dbm = NAN;
    float fp_power_dbm = NAN;
    uint8_t report_status = REPORT_STATUS_LOCAL_ERROR;

    delay(POLLING_WORKER_SETTLE_MS);
    range_to_peer(pair_index, target_uid, &meters, &rx_power_dbm,
                  &fp_power_dbm, &report_status);
    send_report(coordinator_uid, pair_index, meters, rx_power_dbm,
                fp_power_dbm, report_status, request_id, UID);
}

void start_uwb() {
    while (!dwt_checkidlerc()) {
        UART_puts("IDLE FAILED\r\n");
        while (1) {
        }
    }

    if (dwt_initialise(DWT_DW_INIT) == DWT_ERROR) {
        UART_puts("INIT FAILED\r\n");
        while (1) {
        }
    }

    dwt_setleds(DWT_LEDS_DISABLE);

    if (dwt_configure(&config)) {
        UART_puts("CONFIG FAILED\r\n");
        while (1) {
        }
    }

    dwt_configuretxrf(&txconfig_options);
    dwt_setrxantennadelay(RX_ANT_DLY);
    dwt_settxantennadelay(TX_ANT_DLY);
    dwt_setrxaftertxdelay(POLL_TX_TO_RESP_RX_DLY_UUS);
    dwt_setrxtimeout(RESP_RX_TIMEOUT_UUS);
    dwt_setlnapamode(DWT_LNA_ENABLE | DWT_PA_ENABLE);
    dwt_configciadiag(DW_CIA_DIAG_LOG_ALL);

    reset_gateway_candidates();
    session_start_ms = millis();
    print_setup_roster();
}

void polling_master() {
    poll_session_reset();

    const ScanBlock &block = scan_blocks[block_index];
    const uint8_t pair_index = pair_scan_order[polling_pair_index];
    float meters = 0.0f;
    float rx_power_dbm = NAN;
    float fp_power_dbm = NAN;
    bool ok = false;
    bool pair_no_response = false;
    uint8_t measurer_uid = U0;
    uint8_t range_status = REPORT_STATUS_LOCAL_ERROR;
    uint8_t attempts_made = 0;

    if (polling_pair_index == block.begin) {
        collector_budget_active = true;
        collector_block_deadline_ms = millis() + block.budget_ms;
        if (block.begin == 0) reset_gateway_candidates();
    }
    if (block_index == 0 && polling_pair_index == 0) {
        current_cycle_mask_seq = cycle_seq_nb;
        current_cycle_measured_mask = 0;
        current_cycle_no_response_mask = 0;
        current_cycle_recovered_mask = 0;
        current_cycle_attempted_mask = 0;
        for (int i = 0; i < PAIR_COUNT; ++i) {
            pair_gateway_uid[i] = U0;
        }
    }

    // A repeat replaces, never accumulates with, its earlier attempt. Even
    // a skipped retry must not inherit an old success, failure or gateway.
    const PairMask current_pair_bit = pair_bit(pair_index);
    current_cycle_attempted_mask &= ~current_pair_bit;
    current_cycle_measured_mask &= ~current_pair_bit;
    current_cycle_no_response_mask &= ~current_pair_bit;
    current_cycle_recovered_mask &= ~current_pair_bit;
    pair_gateway_uid[pair_index] = U0;

    // Weight direct and gateway pairs by their complete transaction budgets.
    // A gateway's failure report can take >120 ms when an endpoint is absent;
    // splitting the old budget evenly gave it only ~50 ms and dropped it early.
    unsigned long remaining_budget_ms = 0;
    for (uint8_t pos = polling_pair_index; pos < block.end; ++pos) {
        remaining_budget_ms += is_gateway_routed_pair(pair_scan_order[pos])
            ? COLLECTOR_GATEWAY_PAIR_BUDGET_MS
            : COLLECTOR_DIRECT_PAIR_BUDGET_MS;
    }
    const unsigned long pair_budget_ms = is_gateway_routed_pair(pair_index)
        ? COLLECTOR_GATEWAY_PAIR_BUDGET_MS
        : COLLECTOR_DIRECT_PAIR_BUDGET_MS;
    const unsigned long pair_start_ms = millis();
    const unsigned long remaining_ms =
        time_before(pair_start_ms, collector_block_deadline_ms)
            ? collector_block_deadline_ms - pair_start_ms : 0;
    collector_pair_deadline_ms =
        pair_start_ms + remaining_ms * pair_budget_ms / remaining_budget_ms;

    if (!collector_has_time()) {
        range_status = REPORT_STATUS_NO_RESPONSE;
    } else if (UID == NODE_B_UID && is_gateway_routed_pair(pair_index)) {
        ok = collect_pair_via_gateways(
            pair_index, &meters, &rx_power_dbm, &fp_power_dbm,
            &measurer_uid, &range_status, &attempts_made);
    } else if (pair_from[pair_index] == UID ||
               pair_to[pair_index] == UID) {
        const uint8_t peer_uid =
            (pair_from[pair_index] == UID) ? pair_to[pair_index]
                                           : pair_from[pair_index];
        ok = range_to_peer(pair_index, peer_uid, &meters, &rx_power_dbm,
                           &fp_power_dbm, &range_status);
        measurer_uid = ok ? UID : U0;
        attempts_made = 1;
    } else {
        ok = request_remote_pair(
            pair_index, pair_from[pair_index], &meters,
            &rx_power_dbm, &fp_power_dbm, &measurer_uid,
            &range_status);
        attempts_made = 1;
    }

    pair_no_response =
        attempts_made > 0 && !ok &&
        range_status == REPORT_STATUS_NO_RESPONSE;

    if (attempts_made > 0) {
        current_cycle_attempted_mask |= current_pair_bit;
    }
    if (ok) {
        const bool stored =
            store_distance(pair_index, meters, rx_power_dbm, fp_power_dbm,
                           cycle_seq_nb, false);
        if (stored) {
            latest_cir_measurer_uid[pair_index] =
                current_cir.valid ? measurer_uid : U0;
            current_cycle_measured_mask |= current_pair_bit;
            current_cycle_no_response_mask &=
                ~current_pair_bit;
            current_cycle_recovered_mask &=
                ~current_pair_bit;
            mark_gateway_candidate(pair_index, meters);
        } else {
            invalidate_distance(pair_index);
        }
    } else {
        if (pair_contains_uid(pair_index, NODE_B_UID) &&
            range_status == REPORT_STATUS_INVALID_RANGE) {
            // A valid RANGE_RESP proves direct B communication even when the
            // calculated distance is unusable for distance-based ordering.
            mark_gateway_candidate(pair_index, NAN);
        }
        // A failed pair reports NaN: it must never fall back to an older
        // cached distance.
        invalidate_distance(pair_index);
        if (pair_no_response) {
            current_cycle_no_response_mask |= current_pair_bit;
        }
    }

    ++polling_pair_index;
    if (polling_pair_index >= block.end) {
        const uint8_t phase = block_index + 1;
        last_completed_cycle_seq = current_cycle_mask_seq;
        last_completed_measured_mask = current_cycle_measured_mask;
        last_completed_no_response_mask =
            current_cycle_no_response_mask;
        last_completed_recovered_mask = current_cycle_recovered_mask;
        last_completed_attempted_mask = current_cycle_attempted_mask;
        if (phase == block_count) {
            for (int i = 0; i < PAIR_COUNT; ++i) {
                last_completed_pair_gateway_uid[i] = pair_gateway_uid[i];
            }
            ++cycle_seq_nb;
        }
        block_index = phase % block_count;
        polling_pair_index = scan_blocks[block_index].begin;
        collector_budget_active = false;
        print_collector_table(phase);
    } else {
        budgeted_delay(POLLING_PAIR_GAP_MS);
    }
}

// One line per second, printed after the RX/TX path has finished so it can
// never eat into a response slot. An all-zero line is a result too: it is the
// difference between "heard nothing" and "was never asked".
static void print_worker_rx_summary() {
#if WORKER_DEBUG_RX
    const unsigned long now = millis();
    if (now - last_worker_summary_millis < 1000UL) {
        return;
    }
    last_worker_summary_millis = now;

    Serial.print("RX_SUM,node=");
    Serial.print(ROLE_LABEL);
    Serial.print(",ms=");
    Serial.print(session_ms());
    Serial.print(",rx=");
    Serial.print(worker_rx_frames);
    Serial.print(",mine=");
    Serial.print(worker_rx_for_me);
    Serial.print(",poll=");
    Serial.print(worker_rx_polls);
    Serial.print(",ok=");
    Serial.print(worker_resp_ok);
    Serial.print(",late=");
    Serial.print(worker_resp_late);
    Serial.print(",txfail=");
    Serial.print(worker_resp_txfail);
    for (int i = 0; i < NUM_NODES; ++i) {
        if (worker_rx_from[i] == 0) {
            continue;
        }
        Serial.print(",");
        Serial.print(node_label[i]);
        Serial.print(":");
        Serial.print(worker_rx_from[i]);
    }
    Serial.println();
#endif
}

void polling_node() {
    poll_session_reset();

    uint64_t rx_timestamp = 0;
    if (receive_frame(POLLING_WORKER_RX_WINDOW_MS, &rx_timestamp)) {
        worker_debug_note_frame(rx_msg);
        handle_worker_frame(rx_msg, rx_timestamp);
    }
    print_worker_rx_summary();
}

void initiator() {
    polling_master();
}

void responder() {
    polling_node();
}

#endif  // USE_DYNAMIC_GATEWAY

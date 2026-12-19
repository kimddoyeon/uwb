#pragma once

#include "uwb.h"

// Shared by the dynamic and fixed gateway implementations.
static const uint8_t node_uid[] = {
    NODE_A_UID, NODE_B_UID, NODE_C_UID, NODE_D_UID, NODE_E_UID,
    NODE_F_UID, NODE_G_UID, NODE_H_UID, NODE_I_UID};
static const char *const node_label[] = {
    "A", "B", "C", "D", "E", "F", "G", "H", "I"};

// Preserve indices 0..14 so existing A-F logs and wall rules keep their meaning.
// Append all 21 links involving G, H or I.
#define UWB_PAIRS(X) \
    X(U1, U2, "AB") X(U2, U3, "BC") X(U2, U4, "BD") \
    X(U2, U5, "BE") X(U2, U6, "BF") X(U3, U4, "CD") \
    X(U4, U5, "DE") X(U5, U6, "EF") X(U3, U5, "CE") \
    X(U3, U6, "CF") X(U4, U6, "DF") X(U1, U3, "AC") \
    X(U1, U4, "AD") X(U1, U5, "AE") X(U1, U6, "AF") \
    X(U2, U7, "BG") X(U2, U8, "BH") X(U2, U9, "BI") \
    X(U1, U7, "AG") X(U1, U8, "AH") X(U1, U9, "AI") \
    X(U3, U7, "CG") X(U3, U8, "CH") X(U3, U9, "CI") \
    X(U4, U7, "DG") X(U4, U8, "DH") X(U4, U9, "DI") \
    X(U5, U7, "EG") X(U5, U8, "EH") X(U5, U9, "EI") \
    X(U6, U7, "FG") X(U6, U8, "FH") X(U6, U9, "FI") \
    X(U7, U8, "GH") X(U7, U9, "GI") X(U8, U9, "HI")

#define PAIR_FROM(from, to, label) from,
static constexpr uint8_t pair_from[] = {UWB_PAIRS(PAIR_FROM)};
#undef PAIR_FROM
#define PAIR_TO(from, to, label) to,
static constexpr uint8_t pair_to[] = {UWB_PAIRS(PAIR_TO)};
#undef PAIR_TO
#define PAIR_LABEL(from, to, label) label,
static const char *const pair_label[] = {UWB_PAIRS(PAIR_LABEL)};
#undef PAIR_LABEL
#undef UWB_PAIRS

// Only the scan schedule changes. The pair registry above is the wire format.
#ifdef USE_DYNAMIC_GATEWAY
static constexpr bool active_pair(uint8_t i) {
    return i < PAIR_COUNT && pair_from[i] != NODE_A_UID && pair_to[i] != NODE_A_UID;
}

static constexpr uint8_t pair_scan_order[] = {
    4, 1, 2, 3, 15, 16, 17,              // BF, BC, BD, BE, BG, BH, BI
    9, 10, 7, 30, 31, 32,                 // CF, DF, EF, FG, FH, FI
    21, 23, 6, 24, 26, 28, 29, 33,        // CG, CI, DE, DG, DI, EH, EI, GH
    5, 27, 35, 8, 25, 34, 22};            // CD, EG, HI, CE, DH, GI, CH

// Half-open slices of the same 28 unique wire indices. Each peer group
// observes every moving radio at least twice. The shorter group precedes
// the more expensive end-of-cycle table, gateway and CIR diagnostics.
struct ScanBlock {
    uint8_t begin;
    uint8_t end;
    unsigned long budget_ms;
};
static constexpr uint8_t peer_split = ANCHOR_PAIR_COUNT + (PEER_PAIR_COUNT + 1) / 2;
static constexpr ScanBlock anchor_block = {0, ANCHOR_PAIR_COUNT, ANCHOR_BUDGET_MS};
static constexpr ScanBlock scan_blocks[] = {
    anchor_block,
    {ANCHOR_PAIR_COUNT, peer_split, (peer_split - ANCHOR_PAIR_COUNT) * COLLECTOR_GATEWAY_PAIR_BUDGET_MS},
    anchor_block,
    {peer_split, ACTIVE_PAIR_COUNT, (ACTIVE_PAIR_COUNT - peer_split) * COLLECTOR_GATEWAY_PAIR_BUDGET_MS}
};
static constexpr uint8_t block_count = sizeof(scan_blocks) / sizeof(scan_blocks[0]);
static_assert(block_count == 4 && scan_blocks[0].budget_ms + scan_blocks[1].budget_ms +
              scan_blocks[2].budget_ms + scan_blocks[3].budget_ms == COLLECTOR_SCAN_BUDGET_MS,
              "Inconsistent B/F reporting budget");

// B and F are surveyed anchors. B collects all links. F still responds
// and relays just like any other worker on the radio.
static constexpr bool touches(uint8_t i, uint8_t uid) {
    return pair_from[i] == uid || pair_to[i] == uid;
}

// C++11 compile-time check: BF first, other B links, then all other F links.
static constexpr bool valid_schedule(unsigned pos, PairMask seen) {
    return pos == ACTIVE_PAIR_COUNT ||
        (active_pair(pair_scan_order[pos]) &&
         !(seen & (PairMask{1} << pair_scan_order[pos])) &&
         ((pos < COLLECTOR_DIRECT_PAIR_COUNT) == touches(pair_scan_order[pos], NODE_B_UID)) &&
         ((pos == 0 || (pos >= COLLECTOR_DIRECT_PAIR_COUNT &&
                        pos < ANCHOR_PAIR_COUNT)) ==
          touches(pair_scan_order[pos], NODE_F_UID)) &&
         valid_schedule(pos + 1, seen | (PairMask{1} << pair_scan_order[pos])));
}
static_assert(valid_schedule(0, 0), "Invalid B/F scan schedule");
#else
static constexpr uint8_t pair_scan_order[] = {
    0, 1, 2, 3, 4, 15, 16, 17,
    5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    18, 19, 20, 21, 22, 23, 24, 25, 26,
    27, 28, 29, 30, 31, 32, 33, 34, 35};
#endif

static_assert(sizeof(node_uid) / sizeof(node_uid[0]) == NUM_NODES,
              "Node UID count mismatch");
static_assert(sizeof(node_label) / sizeof(node_label[0]) == NUM_NODES,
              "Node label count mismatch");
static_assert(sizeof(pair_from) / sizeof(pair_from[0]) == PAIR_COUNT,
              "Pair count mismatch");
static_assert(sizeof(pair_scan_order) / sizeof(pair_scan_order[0]) == ACTIVE_PAIR_COUNT,
              "Scan order count mismatch");

static bool is_known_uid(uint8_t uid) {
#ifdef USE_DYNAMIC_GATEWAY
    if (uid == NODE_A_UID) return false;
#endif
    for (uint8_t known_uid : node_uid) {
        if (uid == known_uid) {
            return true;
        }
    }
    return false;
}

static constexpr PairMask pair_bit(uint8_t pair_index) {
    return PairMask{1} << pair_index;
}

static_assert(pair_bit(35) == 0x800000000ULL,
              "Pair bits above 31 must not be truncated");

// Avoid Arduino Print overloads that may narrow a uint64_t to 32 bits.
static void print_pair_mask(PairMask mask) {
    char text[17];
    snprintf(text, sizeof(text), "%llX", static_cast<unsigned long long>(mask));
    Serial.print(text);
}

static void print_pair_order() {
    Serial.print("PAIR_ORDER");
    for (const char *label : pair_label) {
        Serial.print(",");
        Serial.print(label);
    }
    Serial.println();
}

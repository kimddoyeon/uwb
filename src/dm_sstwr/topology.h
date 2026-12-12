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
static const uint8_t pair_from[] = {UWB_PAIRS(PAIR_FROM)};
#undef PAIR_FROM
#define PAIR_TO(from, to, label) to,
static const uint8_t pair_to[] = {UWB_PAIRS(PAIR_TO)};
#undef PAIR_TO
#define PAIR_LABEL(from, to, label) label,
static const char *const pair_label[] = {UWB_PAIRS(PAIR_LABEL)};
#undef PAIR_LABEL
#undef UWB_PAIRS

// Discover all eight B links before routing any worker-to-worker measurement.
// Scan positions are separate from the stable wire/log pair indices above.
static const uint8_t pair_scan_order[] = {
    0, 1, 2, 3, 4, 15, 16, 17,
    5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    18, 19, 20, 21, 22, 23, 24, 25, 26,
    27, 28, 29, 30, 31, 32, 33, 34, 35};

static_assert(sizeof(node_uid) / sizeof(node_uid[0]) == NUM_NODES,
              "Node UID count mismatch");
static_assert(sizeof(node_label) / sizeof(node_label[0]) == NUM_NODES,
              "Node label count mismatch");
static_assert(sizeof(pair_from) / sizeof(pair_from[0]) == PAIR_COUNT,
              "Pair count mismatch");
static_assert(sizeof(pair_scan_order) / sizeof(pair_scan_order[0]) == PAIR_COUNT,
              "Scan order count mismatch");

static bool is_known_uid(uint8_t uid) {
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

#pragma once

#include "topology.h"

#ifdef COLLECTOR_NODE

// Each half is 56 characters wide, separated by five spaces (117 total).
static const char *const monitor_table_border =
    "+------+-------------+-----------+-----------+---------+";
static const char *const monitor_table_heading =
    "| PAIR | DISTANCE(m) | RSSI(dBm) | STATUS    | AGE(ms) |";

static void print_monitor_halves(const char *left, const char *right) {
    Serial.print(left);
    Serial.print("     ");
    Serial.println(right);
}

static void format_monitor_cell(char *cell, size_t capacity, uint8_t pair_index,
                                unsigned long now, bool valid) {
    char distance[16] = "--";
    char power[16] = "--";
    char age[11] = "--";
    const char *status = "TIMEOUT";
    if (valid) {
        snprintf(distance, sizeof(distance), "%.3f", latest_distances[pair_index]);
        if (isfinite(latest_rx_power_dbm[pair_index])) {
            snprintf(power, sizeof(power), "%.2f", latest_rx_power_dbm[pair_index]);
        }
        snprintf(age, sizeof(age), "%lu", now - latest_distance_ms[pair_index]);
        status = latest_distance_recovered[pair_index] ? "RECOVERED" : "VALID";
    }
    snprintf(cell, capacity, "| %-4s | %11s | %9s | %-9s | %7s |",
             pair_label[pair_index], distance, power, status, age);
}

static void print_monitor_distance_table(unsigned long now,
                                         bool (*is_current)(uint8_t)) {
    constexpr uint8_t rows = (PAIR_COUNT + 1) / 2;
    char left[80];
    char right[80];
    char title[32];
    print_monitor_halves(monitor_table_border, monitor_table_border);
    snprintf(title, sizeof(title), "PAIRS 01-%02u", static_cast<unsigned>(rows));
    snprintf(left, sizeof(left), "| %-52s |", title);
    snprintf(title, sizeof(title), "PAIRS %02u-%02u",
             static_cast<unsigned>(rows + 1), static_cast<unsigned>(PAIR_COUNT));
    snprintf(right, sizeof(right), "| %-52s |", title);
    print_monitor_halves(left, right);
    print_monitor_halves(monitor_table_border, monitor_table_border);
    print_monitor_halves(monitor_table_heading, monitor_table_heading);
    print_monitor_halves(monitor_table_border, monitor_table_border);
    for (uint8_t row = 0; row < rows; ++row) {
        format_monitor_cell(left, sizeof(left), row, now, is_current(row));
        const uint8_t right_index = row + rows;
        if (right_index < PAIR_COUNT) {
            format_monitor_cell(right, sizeof(right), right_index, now,
                                is_current(right_index));
        } else {
            snprintf(right, sizeof(right), "| %-52s |", "");
        }
        print_monitor_halves(left, right);
    }
    print_monitor_halves(monitor_table_border, monitor_table_border);
}

#endif

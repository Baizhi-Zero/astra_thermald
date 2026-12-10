/*
 * Copyright (C) 2026 Baizhi, Gemini. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * by Baizhi, Gemini
 */

#ifndef ARBITER_VOTING_H
#define ARBITER_VOTING_H

#include "astra_thermald.h"
#include "sensor_hub.h"
#include "conf_parser.h"
#include "virtual_synth.h"
#include "safety_guard.h"

#define ARBITER_MAX_TIERS         32
#define ARBITER_MAX_RULES_PER_DEV 4
#define DEFAULT_EMERGENCY_TEMP_MC 55000
#define CORE_JUNCTION_TRIP_MC     98000
#define CORE_JUNCTION_CLR_MC      90000

typedef enum {
    SENSOR_SRC_VIRTUAL  = 0,
    SENSOR_SRC_BATTERY  = 1,
    SENSOR_SRC_QUIET    = 2,
    SENSOR_SRC_CPU_THERM= 3,
    SENSOR_SRC_CPU_CORE = 4,
    SENSOR_SRC_PA0      = 5,
    SENSOR_SRC_PA1      = 6,
    SENSOR_SRC_CHARGER  = 7,
    SENSOR_SRC_WIFI     = 8
} arbiter_sensor_src_t;

typedef struct {
    char device_name[32];
    arbiter_sensor_src_t sensor_src;
    int num_tiers;
    int current_tier;
    int32_t trig[ARBITER_MAX_TIERS];
    int32_t clr[ARBITER_MAX_TIERS];
    int32_t target[ARBITER_MAX_TIERS];
    int32_t emergency_temp_mc;

    uint32_t hot_dwell_ms;
    uint32_t cool_dwell_ms;
    uint32_t dwell_up_req_ms;
    uint32_t dwell_down_req_ms;
} arbiter_stepwise_device_t;

typedef struct {
    arbiter_stepwise_device_t rules[ARBITER_MAX_RULES_PER_DEV];
    int count;
} arbiter_device_slot_t;

typedef struct {
    int32_t cpu_cluster0_limit_khz;
    int32_t cpu_cluster1_limit_khz;
    int32_t cpu_cluster2_limit_khz;
    int32_t cpu_cluster3_limit_khz;

    int32_t gpu_cool_level;
    int32_t gpu_max_state;
    int32_t brightness_max_limit;

    bool hotplug_locked_online;
    bool junction_guard_active;

    bool using_custom_policy;
    char active_profile_name[64];
} arbiter_state_t;

int arbiter_voting_init(void);

int arbiter_load_parsed_policy(const thermal_policy_t *policy);

void arbiter_clear_custom_policy(void);

bool arbiter_has_active_limits(void);

int arbiter_voting_dispatch(astra_profile_t profile, const sensor_snapshot_t *snap, int32_t virtual_temp);

int arbiter_force_cores_online(void);

const arbiter_state_t* arbiter_get_state(void);

void arbiter_voting_restore(void);

#endif

/*
 * Copyright (C) 2026 Baizhi, Gemini. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * by Baizhi, Gemini
 */

#include "safety_guard.h"

#define PATH_FCC_OVERRIDE       "/sys/class/power_supply/battery/constant_charge_current"
#define PATH_TEMP_STATE         "/sys/class/thermal/thermal_message/temp_state"
#define MIN_VALID_INIT_FCC_UA   3000000LL
#define DEFAULT_RESTORE_FCC_UA  22000000LL

static safety_state_t s_state;
static int s_fd_fcc = -1;
static int s_fd_temp_state = -1;

static int     s_builtin_fcc_tier    = 0;
static int64_t s_batt_smooth_q8      = 0;
static bool    s_batt_smooth_inited  = false;

static parsed_sic_rule_t s_sic_rule;
static int32_t  s_sic_cur_fcc_ma = 22000;
static int32_t  s_sic_prev_temp  = 0;
static int32_t  s_sic_prev_err   = 0;
static uint64_t s_sic_last_ms    = 0;
static bool     s_sic_has_prev   = false;

static uint64_t get_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool read_sysfs_int64(int fd, int64_t *out_val) {
    if (fd < 0 || !out_val) return false;
    if (lseek(fd, 0, SEEK_SET) < 0 && errno != ESPIPE && errno != EINVAL) {
        return false;
    }
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';

    char *p = buf;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0' || *p == '\r' || *p == '\n') return false;

    errno = 0;
    char *endptr = NULL;
    long long v = strtoll(p, &endptr, 10);
    if (p == endptr || errno == ERANGE) return false;
    *out_val = (int64_t)v;
    return true;
}

static int write_sysfs_int(int fd, int64_t val) {
    if (fd < 0) return -EBADF;
    if (lseek(fd, 0, SEEK_SET) < 0) {
        if (errno != ESPIPE && errno != EINVAL) {
            return -errno;
        }
    }

    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%lld\n", (long long)val);
    if (len <= 0 || len >= (int)sizeof(buf)) return -EINVAL;

    ssize_t written = write(fd, buf, (size_t)len);
    return (written == (ssize_t)len) ? 0 : -EIO;
}

static int32_t normalize_fcc_to_ma(int32_t raw) {
    if (raw <= 0) return 300;
    int32_t ma = (raw > 100000) ? (raw / 1000) : raw;
    if (ma < 300)   ma = 300;
    if (ma > 22000) ma = 22000;
    return ma;
}

int safety_guard_init(void) {
    memset(&s_state, 0, sizeof(s_state));
    s_state.current_fcc_limit_ma = 22000;
    s_state.desired_fcc_ma       = 22000;
    s_state.applied_fcc_ma       = -1;
    s_state.observed_fcc_ma      = -1;
    s_state.fcc_dirty            = true;
    s_state.fcc_modified_by_us   = false;

    s_builtin_fcc_tier   = 0;
    s_batt_smooth_q8     = 0;
    s_batt_smooth_inited = false;

    s_sic_cur_fcc_ma = 22000;
    s_sic_prev_temp  = 0;
    s_sic_prev_err   = 0;
    s_sic_last_ms    = 0;
    s_sic_has_prev   = false;

    s_fd_fcc = open(PATH_FCC_OVERRIDE, O_RDWR);
    if (s_fd_fcc < 0) {
        ASTRA_LOG_WARN("Failed to open %s: %s (Will retry dynamically)",
                       PATH_FCC_OVERRIDE, strerror(errno));
    } else {
        int64_t init_ua = 0;
        if (read_sysfs_int64(s_fd_fcc, &init_ua) && init_ua > 0) {
            s_state.observed_fcc_ma = (int32_t)(init_ua / 1000LL);

            if (init_ua >= MIN_VALID_INIT_FCC_UA) {
                s_state.initial_fcc_ua       = init_ua;
                s_state.initial_fcc_captured = true;
            } else {
                s_state.initial_fcc_ua       = DEFAULT_RESTORE_FCC_UA;
                s_state.initial_fcc_captured = false;
                ASTRA_LOG_WARN("[SAFETY-INIT] Ignored suspiciously low initial FCC (%lld uA < 3A); restore target defaulted to 22A",
                               (long long)init_ua);
            }
        }
        ASTRA_LOG_INFO("Bound to 120W FCC Override Node (fd=%d, observed=%d mA, restore_target=%lld uA)",
                       s_fd_fcc, s_state.observed_fcc_ma,
                       (long long)(s_state.initial_fcc_captured ? s_state.initial_fcc_ua : DEFAULT_RESTORE_FCC_UA));
    }

    s_fd_temp_state = open(PATH_TEMP_STATE, O_RDWR);
    if (s_fd_temp_state < 0) {
        ASTRA_LOG_WARN("Failed to open %s: %s", PATH_TEMP_STATE, strerror(errno));
    } else {
        int64_t init_ts = 0;
        if (read_sysfs_int64(s_fd_temp_state, &init_ts)) {
            s_state.initial_temp_state          = (int32_t)init_ts;
            s_state.initial_temp_state_captured = true;
        }
        ASTRA_LOG_INFO("Bound to Temp State Safety Node (fd=%d, initial=%d)",
                       s_fd_temp_state, s_state.initial_temp_state);
    }

    return 0;
}

int safety_guard_load_sic_policy(const parsed_sic_rule_t *sic) {
    if (!sic || sic->num_tiers <= 0) return -EINVAL;

    if (strcmp(sic->device, "thermal_fcc_override") != 0 &&
        strcmp(sic->device, "battery") != 0) {
        ASTRA_LOG_WARN("[SAFETY-SIC] Rejected SIC rule [%s]: unsupported device '%s'",
                       sic->section, sic->device);
        return -EINVAL;
    }

    memcpy(&s_sic_rule, sic, sizeof(s_sic_rule));
    s_sic_rule.current_tier  = 0;
    s_sic_cur_fcc_ma         = 22000;
    s_sic_has_prev           = false;
    s_sic_last_ms            = 0;
    s_state.using_custom_sic = true;
    s_state.fcc_dirty        = true;
    ASTRA_LOG_INFO("[SAFETY-SIC] Loaded Verified SIC Fast-Charge PID Policy [%s] (dev=%s, %d tiers)",
                   sic->section, sic->device, sic->num_tiers);
    return 0;
}

void safety_guard_clear_sic_policy(void) {
    s_state.using_custom_sic = false;
    s_sic_has_prev           = false;
    s_sic_last_ms            = 0;
    s_builtin_fcc_tier       = 0;
    s_state.fcc_dirty        = true;
}

static int32_t evaluate_sic_pid_ma(int32_t temp_mc) {
    parsed_sic_rule_t *r = &s_sic_rule;
    int tier = r->current_tier;

    while (tier < r->num_tiers && temp_mc >= r->trig[tier]) {
        tier++;
    }
    while (tier > 0 && temp_mc < r->clr[tier - 1]) {
        tier--;
    }
    r->current_tier = tier;

    uint64_t now_ms = get_monotonic_ms();
    uint32_t dt_ms  = (s_sic_last_ms > 0 && now_ms > s_sic_last_ms) ? (uint32_t)(now_ms - s_sic_last_ms) : 1000u;
    if (dt_ms < 100u) dt_ms = 100u;
    if (dt_ms > 10000u) dt_ms = 10000u;
    s_sic_last_ms = now_ms;

    if (!s_sic_has_prev) {
        s_sic_prev_temp = temp_mc;
        s_sic_prev_err  = 0;
        s_sic_has_prev  = true;
    }

    if (tier == 0) {
        s_sic_prev_temp  = temp_mc;
        s_sic_prev_err   = 0;
        s_sic_cur_fcc_ma = 22000;
        return 22000;
    }

    int idx = tier - 1;
    int32_t max_ma = normalize_fcc_to_ma(r->max[idx]);
    int32_t min_ma = normalize_fcc_to_ma(r->min[idx]);
    if (min_ma > max_ma) min_ma = max_ma;

    int32_t tgt_temp = r->target[idx];
    if (tgt_temp <= 0) {
        s_sic_prev_temp  = temp_mc;
        s_sic_prev_err   = 0;
        s_sic_cur_fcc_ma = max_ma;
        return max_ma;
    }

    int32_t err      = temp_mc - tgt_temp;
    int32_t d_err    = err - s_sic_prev_err;
    int32_t d_temp   = temp_mc - s_sic_prev_temp;
    s_sic_prev_err   = err;
    s_sic_prev_temp  = temp_mc;

    int64_t poll_ms  = (r->polling_ms > 0) ? (int64_t)r->polling_ms : 2000LL;
    int64_t ks       = (r->ks[idx] > 0) ? (int64_t)r->ks[idx] : 1000000LL;
    int64_t ki       = (r->ki[idx] > 0) ? (int64_t)r->ki[idx] : 15000LL;
    int64_t kc       = (r->kc[idx] > 0) ? (int64_t)r->kc[idx] : 20000LL;

    int64_t p_term = -((int64_t)d_err  * ks) / 10000000LL;
    int64_t i_term = -(((int64_t)err   * ki * (int64_t)dt_ms) / (poll_ms * 200000LL));
    int64_t d_term = -((int64_t)d_temp * kc) / 1000000LL;

    int64_t delta_ma = p_term + i_term + d_term;
    if (delta_ma >  1500) delta_ma =  1500;
    if (delta_ma < -2500) delta_ma = -2500;

    int32_t next_ma = s_sic_cur_fcc_ma + (int32_t)delta_ma;
    if (next_ma > max_ma) next_ma = max_ma;
    if (next_ma < min_ma) next_ma = min_ma;

    s_sic_cur_fcc_ma = next_ma;
    return s_sic_cur_fcc_ma;
}

static int32_t calculate_builtin_fcc_ma(int32_t t_batt, int32_t t_virtual) {
    if (!s_batt_smooth_inited) {
        s_batt_smooth_q8     = (int64_t)t_batt * 256LL;
        s_batt_smooth_inited = true;
    } else {
        int64_t raw_q8 = (int64_t)t_batt * 256LL;
        int64_t num_q8 = raw_q8 + 3LL * s_batt_smooth_q8;
        s_batt_smooth_q8 = (num_q8 >= 0) ? ((num_q8 + 2LL) / 4LL) : ((num_q8 - 2LL) / 4LL);
    }
    int32_t batt_smoothed = (int32_t)((s_batt_smooth_q8 >= 0) ? ((s_batt_smooth_q8 + 128LL) / 256LL)
                                                              : ((s_batt_smooth_q8 - 128LL) / 256LL));

    int32_t max_t = (batt_smoothed > t_virtual) ? batt_smoothed : t_virtual;

    static const int32_t k_trig[8]   = { 33000, 35000, 38000, 40000, 41500, 44000, 45000, 46000 };
    static const int32_t k_clr[8]    = { 31500, 33800, 36500, 38500, 40200, 42500, 43800, 44800 };
    static const int32_t k_fcc_ma[9] = { 22000, 18000, 16000, 9000,  8000,  6500,  2500,  1000,  500 };

    while (s_builtin_fcc_tier < 8 && max_t >= k_trig[s_builtin_fcc_tier]) {
        s_builtin_fcc_tier++;
    }
    while (s_builtin_fcc_tier > 0 && max_t < k_clr[s_builtin_fcc_tier - 1]) {
        s_builtin_fcc_tier--;
    }

    return k_fcc_ma[s_builtin_fcc_tier];
}

int safety_guard_evaluate(const sensor_snapshot_t *snap, int32_t virtual_temp) {
    if (!snap) return -EINVAL;

    if (virtual_temp >= 55000 || snap->temp_battery >= 48000) {
        if (!s_state.extreme_overheat_engaged) {
            s_state.extreme_overheat_engaged = true;
            s_state.fcc_dirty = true;
            ASTRA_LOG_ERROR("[SAFETY-EXTREME] Critical thermal threshold breached! (Virt: %.1f°C, Batt: %.1f°C). Enforcing 500mA trickle limit.",
                            virtual_temp / 1000.0f, snap->temp_battery / 1000.0f);
        }
    } else if (virtual_temp <= 50000 && snap->temp_battery <= 45000) {
        if (s_state.extreme_overheat_engaged) {
            s_state.extreme_overheat_engaged = false;
            s_state.fcc_dirty = true;
            ASTRA_LOG_INFO("[SAFETY-EXTREME] Temperature normalized below critical threshold. Emergency override released.");
        }
    }

    int32_t normal_fcc_ma = 22000;
    if (s_state.using_custom_sic) {
        int32_t sic_temp = virtual_temp;
        if (strcmp(s_sic_rule.sensor, "battery") == 0 || strcmp(s_sic_rule.sensor, "batt_therm") == 0) {
            sic_temp = snap->temp_battery;
        } else {
            sic_temp = (snap->temp_battery > virtual_temp) ? snap->temp_battery : virtual_temp;
        }
        normal_fcc_ma = evaluate_sic_pid_ma(sic_temp);
    } else {
        normal_fcc_ma = calculate_builtin_fcc_ma(snap->temp_battery, virtual_temp);
    }

    if (!snap->sensor_health_ok && normal_fcc_ma > 6500) {
        normal_fcc_ma = 6500;
    }

    s_state.desired_fcc_ma = s_state.extreme_overheat_engaged ? 500 : normal_fcc_ma;

    if (s_state.desired_fcc_ma != s_state.applied_fcc_ma || s_state.fcc_dirty) {
        if (s_fd_fcc < 0) {
            s_fd_fcc = open(PATH_FCC_OVERRIDE, O_RDWR);
        }

        if (s_fd_fcc >= 0) {
            int64_t fcc_ua = (int64_t)s_state.desired_fcc_ma * 1000LL;
            if (write_sysfs_int(s_fd_fcc, fcc_ua) == 0) {
                s_state.applied_fcc_ma       = s_state.desired_fcc_ma;
                s_state.current_fcc_limit_ma = s_state.desired_fcc_ma;
                s_state.fcc_dirty            = false;
                s_state.fcc_modified_by_us   = true;

                int64_t obs_ua = 0;
                if (read_sysfs_int64(s_fd_fcc, &obs_ua)) {
                    s_state.observed_fcc_ma = (int32_t)(obs_ua / 1000LL);
                } else {
                    s_state.observed_fcc_ma = s_state.applied_fcc_ma;
                }

                ASTRA_LOG_INFO("[SAFETY-FCC] Applied FCC limit -> %d mA (Batt: %.1f°C, Virt: %.1f°C%s)",
                               s_state.applied_fcc_ma,
                               snap->temp_battery / 1000.0f,
                               virtual_temp / 1000.0f,
                               s_state.extreme_overheat_engaged ? ", EXTREME-OVERRIDE" : "");
            } else {
                close(s_fd_fcc);
                s_fd_fcc = -1;
                s_state.fcc_dirty = true;
            }
        } else {
            s_state.fcc_dirty = true;
        }
    }

    if (snap->valid_mask & SENSOR_VALID_FLASH) {
        if (snap->temp_flash >= 65000) {
            if (!s_state.torch_melt_protection_on) {
                if (s_fd_temp_state < 0) {
                    s_fd_temp_state = open(PATH_TEMP_STATE, O_RDWR);
                }
                if (s_fd_temp_state >= 0 && write_sysfs_int(s_fd_temp_state, 110100004LL) == 0) {
                    s_state.torch_melt_protection_on  = true;
                    s_state.temp_state_modified_by_us = true;
                    ASTRA_LOG_WARN("[SAFETY-TORCH] Real flash_therm reached %d m°C! Enforced LED shutdown (110100004).",
                                   snap->temp_flash);
                }
            }
        } else if (snap->temp_flash <= 62000) {
            if (s_state.torch_melt_protection_on) {
                if (s_fd_temp_state < 0) {
                    s_fd_temp_state = open(PATH_TEMP_STATE, O_RDWR);
                }
                int64_t restore_ts = s_state.initial_temp_state_captured ? s_state.initial_temp_state : 0LL;
                if (s_fd_temp_state >= 0 && write_sysfs_int(s_fd_temp_state, restore_ts) == 0) {
                    s_state.torch_melt_protection_on = false;
                    ASTRA_LOG_INFO("[SAFETY-TORCH] Flashlight temp recovered to %d m°C. Restored temp_state=%lld.",
                                   snap->temp_flash, (long long)restore_ts);
                }
            }
        }
    }

    return 0;
}

const safety_state_t* safety_guard_get_state(void) {
    return &s_state;
}

void safety_guard_restore(void) {
    if (s_state.fcc_modified_by_us) {
        if (s_fd_fcc < 0) {
            s_fd_fcc = open(PATH_FCC_OVERRIDE, O_RDWR);
        }
        if (s_fd_fcc >= 0) {
            int64_t restore_ua = s_state.initial_fcc_captured ? s_state.initial_fcc_ua : DEFAULT_RESTORE_FCC_UA;
            write_sysfs_int(s_fd_fcc, restore_ua);
            ASTRA_LOG_INFO("[SAFETY-RESTORE] Restored FCC limit to %lld uA", (long long)restore_ua);
        }
        s_state.fcc_modified_by_us = false;
    }

    if (s_state.temp_state_modified_by_us) {
        if (s_fd_temp_state < 0) {
            s_fd_temp_state = open(PATH_TEMP_STATE, O_RDWR);
        }
        if (s_fd_temp_state >= 0) {
            int64_t restore_ts = s_state.initial_temp_state_captured ? s_state.initial_temp_state : 0LL;
            write_sysfs_int(s_fd_temp_state, restore_ts);
            ASTRA_LOG_INFO("[SAFETY-RESTORE] Restored temp_state to %lld", (long long)restore_ts);
        }
        s_state.temp_state_modified_by_us = false;
    }

    if (s_fd_fcc >= 0) {
        close(s_fd_fcc);
        s_fd_fcc = -1;
    }
    if (s_fd_temp_state >= 0) {
        close(s_fd_temp_state);
        s_fd_temp_state = -1;
    }
}

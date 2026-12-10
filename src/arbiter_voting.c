/*
 * Copyright (C) 2026 Baizhi, Gemini. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * by Baizhi, Gemini
 */

#include "arbiter_voting.h"

#define PATH_CPU_LIMITS         "/sys/class/thermal/thermal_message/cpu_limits"
#define PATH_THERMAL_BRIGHTNESS "/sys/class/thermal/thermal_message/thermal_max_brightness"
#define MIN_VALID_CPU_FREQ_KHZ  300000

static arbiter_state_t s_state;
static int  s_fd_cpu_limits = -1;
static int  s_fd_gpu_cdev   = -1;
static int  s_fd_brightness = -1;
static int  s_fd_cpu_online[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static char s_gpu_cdev_cur_path[64] = "";

static int32_t s_full_cpu_khz[4] = { 2265600, 3148800, 2956800, 3302400 };

static int32_t s_applied_cpu_khz[4] = { -1, -1, -1, -1 };
static int32_t s_applied_gpu_level  = -1;
static int32_t s_applied_brightness = -1;

static int32_t  s_initial_gpu_level        = 0;
static bool     s_initial_gpu_captured     = false;
static int32_t  s_initial_brightness       = 0;
static bool     s_initial_bright_captured  = false;
static uint8_t  s_initial_cpu_online[8]    = { 1, 1, 1, 1, 1, 1, 1, 1 };
static uint32_t s_cpu_online_modified_mask = 0;
static bool     s_cpu_limits_modified      = false;
static bool     s_gpu_cdev_modified        = false;
static bool     s_brightness_modified      = false;

static thermal_policy_t s_parsed_policy;
static bool s_has_parsed_policy = false;

static arbiter_device_slot_t s_slot_c0;
static arbiter_device_slot_t s_slot_c1;
static arbiter_device_slot_t s_slot_c2;
static arbiter_device_slot_t s_slot_c3;
static arbiter_device_slot_t s_slot_gpu;
static arbiter_device_slot_t s_slot_brightness;

static uint64_t s_last_dispatch_ms = 0;

static uint64_t get_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool read_file_int32(const char *path, int32_t *out_val) {
    if (!path || !out_val) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    return astra_parse_int32_strict(buf, out_val);
}

static int write_sysfs_str(int fd, const char *str) {
    if (fd < 0 || !str) return -EBADF;
    if (lseek(fd, 0, SEEK_SET) < 0) {
        if (errno != ESPIPE && errno != EINVAL) {
            return -errno;
        }
    }

    size_t len = strlen(str);
    ssize_t written = write(fd, str, len);
    return (written == (ssize_t)len) ? 0 : -EIO;
}

static int find_gpu_cdev_fd(void) {
    char type_path[64];
    char max_path[64];
    char cur_path[64];
    char buf[64];

    s_state.gpu_max_state = 11;
    s_gpu_cdev_cur_path[0] = '\0';

    for (int i = 0; i < 128; i++) {
        snprintf(type_path, sizeof(type_path), "/sys/class/thermal/cooling_device%d/type", i);
        int tfd = open(type_path, O_RDONLY);
        if (tfd < 0) continue;

        ssize_t n = read(tfd, buf, sizeof(buf) - 1);
        close(tfd);
        if (n <= 0) continue;

        buf[n] = '\0';
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
            buf[--n] = '\0';
        }

        if (strcasecmp(buf, "gpu") == 0) {
            snprintf(max_path, sizeof(max_path), "/sys/class/thermal/cooling_device%d/max_state", i);
            int32_t max_st = 0;
            if (read_file_int32(max_path, &max_st) && max_st > 0) {
                s_state.gpu_max_state = max_st;
            }

            snprintf(cur_path, sizeof(cur_path), "/sys/class/thermal/cooling_device%d/cur_state", i);
            int32_t cur_st = 0;
            if (!s_initial_gpu_captured && read_file_int32(cur_path, &cur_st) && cur_st >= 0) {
                s_initial_gpu_level    = cur_st;
                s_initial_gpu_captured = true;
            }

            int cfd = open(cur_path, O_RDWR);
            if (cfd >= 0) {
                strncpy(s_gpu_cdev_cur_path, cur_path, sizeof(s_gpu_cdev_cur_path) - 1);
                ASTRA_LOG_INFO("[ARBITER] Verified GPU cooling device -> %s (type='%s', max_state=%d, init_state=%d, fd=%d)",
                               cur_path, buf, s_state.gpu_max_state, s_initial_gpu_level, cfd);
                return cfd;
            }
        }
    }

    ASTRA_LOG_WARN("[ARBITER] No cooling_device with type=='gpu' found; GPU cdev control disabled for safety.");
    return -1;
}

static void probe_hardware_topology_and_initial_state(void) {
    const int policies[4] = { 0, 2, 5, 7 };
    char path[96];

    for (int c = 0; c < 4; c++) {
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_max_freq", policies[c]);
        int32_t max_khz = 0;
        if (read_file_int32(path, &max_khz) && max_khz > 500000) {
            s_full_cpu_khz[c] = max_khz;
        }
    }
    ASTRA_LOG_INFO("[ARBITER] Probed SM8650 Cluster Max Clocks -> c0:%d c2:%d c5:%d c7:%d kHz",
                   s_full_cpu_khz[0], s_full_cpu_khz[1], s_full_cpu_khz[2], s_full_cpu_khz[3]);

    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", i);
        int32_t on = 1;
        if (read_file_int32(path, &on)) {
            s_initial_cpu_online[i] = (on != 0) ? 1 : 0;
        } else {
            s_initial_cpu_online[i] = 1;
        }
        if (i >= 1) {
            s_fd_cpu_online[i] = open(path, O_RDWR);
        }
    }

    int32_t init_br = 0;
    if (read_file_int32(PATH_THERMAL_BRIGHTNESS, &init_br)) {
        s_initial_brightness      = init_br;
        s_initial_bright_captured = true;
    }
}

int arbiter_force_cores_online(void) {
    char path[64];
    char status[8];
    bool all_online = true;

    for (int i = 1; i < 8; i++) {
        if (s_fd_cpu_online[i] < 0) {
            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", i);
            s_fd_cpu_online[i] = open(path, O_RDWR);
            if (s_fd_cpu_online[i] < 0) {
                int32_t ro_on = 0;
                if (!read_file_int32(path, &ro_on) || ro_on != 1) {
                    all_online = false;
                }
                continue;
            }
        }

        int fd = s_fd_cpu_online[i];
        if (lseek(fd, 0, SEEK_SET) < 0 && errno != ESPIPE && errno != EINVAL) {
            close(fd);
            s_fd_cpu_online[i] = -1;
            all_online = false;
            continue;
        }

        ssize_t n = read(fd, status, sizeof(status) - 1);
        if (n > 0 && status[0] == '0') {
            if (lseek(fd, 0, SEEK_SET) >= 0 || errno == ESPIPE || errno == EINVAL) {
                ssize_t w = write(fd, "1\n", 2);
                if (w == 2) {
                    char verify_buf[8] = {0};
                    if (lseek(fd, 0, SEEK_SET) >= 0 &&
                        read(fd, verify_buf, sizeof(verify_buf) - 1) > 0 &&
                        verify_buf[0] == '1') {
                        s_cpu_online_modified_mask |= (1u << i);
                        ASTRA_LOG_WARN("[ARBITER] Unplugged CPU core detected! Revived & verified cpu%d online", i);
                    } else {
                        all_online = false;
                    }
                } else {
                    close(fd);
                    s_fd_cpu_online[i] = -1;
                    all_online = false;
                }
            } else {
                all_online = false;
            }
        } else if (n <= 0) {
            close(fd);
            s_fd_cpu_online[i] = -1;
            all_online = false;
        } else if (status[0] != '1') {
            all_online = false;
        }
    }

    s_state.hotplug_locked_online = all_online;
    return all_online ? 0 : -EIO;
}

static int apply_cpu_cluster_limit(const char *cluster_dev, int32_t freq_khz) {
    if (freq_khz < MIN_VALID_CPU_FREQ_KHZ) return -EINVAL;

    if (s_fd_cpu_limits < 0) {
        s_fd_cpu_limits = open(PATH_CPU_LIMITS, O_RDWR);
        if (s_fd_cpu_limits < 0) return -errno;
    }

    char cmd[64];
    snprintf(cmd, sizeof(cmd), "%s %d\n", cluster_dev, freq_khz);
    int ret = write_sysfs_str(s_fd_cpu_limits, cmd);
    if (ret < 0) {
        close(s_fd_cpu_limits);
        s_fd_cpu_limits = -1;
        return ret;
    }
    s_cpu_limits_modified = true;
    return 0;
}

static int apply_gpu_level(int32_t level) {
    if (level < 0) level = 0;
    if (s_state.gpu_max_state > 0 && level > s_state.gpu_max_state) {
        level = s_state.gpu_max_state;
    }

    if (s_fd_gpu_cdev < 0) {
        if (s_gpu_cdev_cur_path[0] != '\0') {
            s_fd_gpu_cdev = open(s_gpu_cdev_cur_path, O_RDWR);
        } else {
            s_fd_gpu_cdev = find_gpu_cdev_fd();
        }
        if (s_fd_gpu_cdev < 0) return -ENODEV;
    }

    char cmd[16];
    snprintf(cmd, sizeof(cmd), "%d\n", level);
    int ret = write_sysfs_str(s_fd_gpu_cdev, cmd);
    if (ret < 0) {
        close(s_fd_gpu_cdev);
        s_fd_gpu_cdev = -1;
        return ret;
    }
    s_gpu_cdev_modified = true;
    return 0;
}

static int apply_brightness_limit(int32_t limit_val) {
    if (limit_val < 0) limit_val = 0;
    if (s_fd_brightness < 0) {
        s_fd_brightness = open(PATH_THERMAL_BRIGHTNESS, O_RDWR);
        if (s_fd_brightness < 0) return -ENODEV;
    }

    char cmd[16];
    snprintf(cmd, sizeof(cmd), "%d\n", limit_val);
    int ret = write_sysfs_str(s_fd_brightness, cmd);
    if (ret < 0) {
        close(s_fd_brightness);
        s_fd_brightness = -1;
        return ret;
    }
    s_brightness_modified = true;
    return 0;
}

static arbiter_sensor_src_t map_sensor_name_to_src(const char *sensor_name) {
    if (!sensor_name || sensor_name[0] == '\0') return SENSOR_SRC_VIRTUAL;
    if (strncasecmp(sensor_name, "VIRTUAL", 7) == 0) return SENSOR_SRC_VIRTUAL;
    if (strcmp(sensor_name, "battery") == 0 || strcmp(sensor_name, "batt_therm") == 0) return SENSOR_SRC_BATTERY;
    if (strcmp(sensor_name, "quiet_therm") == 0) return SENSOR_SRC_QUIET;
    if (strcmp(sensor_name, "cpu_therm") == 0) return SENSOR_SRC_CPU_THERM;
    if (strncmp(sensor_name, "cpu-2-", 6) == 0 || strncmp(sensor_name, "cpu-1-", 6) == 0 ||
        strstr(sensor_name, "tsens") != NULL) {
        return SENSOR_SRC_CPU_CORE;
    }
    if (strcmp(sensor_name, "pa_therm0") == 0) return SENSOR_SRC_PA0;
    if (strcmp(sensor_name, "pa_therm1") == 0) return SENSOR_SRC_PA1;
    if (strcmp(sensor_name, "charger_therm0") == 0) return SENSOR_SRC_CHARGER;
    if (strcmp(sensor_name, "wifi_therm") == 0) return SENSOR_SRC_WIFI;
    return SENSOR_SRC_VIRTUAL;
}

static int32_t resolve_rule_temperature(arbiter_sensor_src_t src, const sensor_snapshot_t *snap, int32_t virtual_temp) {
    if (!snap) return virtual_temp;
    switch (src) {
        case SENSOR_SRC_BATTERY:   return snap->temp_battery;
        case SENSOR_SRC_QUIET:     return snap->temp_quiet;
        case SENSOR_SRC_CPU_THERM: return snap->temp_cpu;
        case SENSOR_SRC_CPU_CORE:  return (snap->valid_mask & SENSOR_VALID_CPU_CORE) ? snap->temp_cpu_core_max : snap->temp_cpu;
        case SENSOR_SRC_PA0:       return snap->temp_pa0;
        case SENSOR_SRC_PA1:       return snap->temp_pa1;
        case SENSOR_SRC_CHARGER:   return snap->temp_charger0;
        case SENSOR_SRC_WIFI:      return snap->temp_wifi;
        case SENSOR_SRC_VIRTUAL:
        default:                   return virtual_temp;
    }
}

static bool validate_and_finalize_rule(arbiter_stepwise_device_t *dev,
                                       int32_t min_hw_cap,
                                       int32_t max_hw_cap,
                                       bool reject_above_max) {
    if (!dev || dev->num_tiers <= 0 || dev->num_tiers > ARBITER_MAX_TIERS) {
        return false;
    }

    for (int i = 0; i < dev->num_tiers; i++) {
        if (i > 0) {
            if (dev->trig[i] <= dev->trig[i - 1] || dev->clr[i] <= dev->clr[i - 1]) {
                ASTRA_LOG_WARN("[ARBITER] Rule for '%s' rejected: non-monotonic thresholds at tier %d (trig:%d<=%d or clr:%d<=%d)",
                               dev->device_name, i, dev->trig[i], dev->trig[i - 1], dev->clr[i], dev->clr[i - 1]);
                return false;
            }
        }
        if (dev->clr[i] >= dev->trig[i]) {
            dev->clr[i] = dev->trig[i] - 1000;
        }
        if (dev->target[i] < min_hw_cap) {
            ASTRA_LOG_WARN("[ARBITER] Rule for '%s' rejected: target[%d]=%d below min bound %d",
                           dev->device_name, i, dev->target[i], min_hw_cap);
            return false;
        }
        if (max_hw_cap > 0 && dev->target[i] > max_hw_cap) {
            if (reject_above_max) {
                ASTRA_LOG_WARN("[ARBITER] Rule for '%s' rejected: target[%d]=%d exceeds max_state %d (unit mismatch, refusing to clamp to deepest throttle)",
                               dev->device_name, i, dev->target[i], max_hw_cap);
                return false;
            }
            dev->target[i] = max_hw_cap;
        }
    }

    int32_t top_trig = dev->trig[dev->num_tiers - 1];
    int32_t base_emerg = (dev->sensor_src == SENSOR_SRC_CPU_CORE) ? CORE_JUNCTION_TRIP_MC : DEFAULT_EMERGENCY_TEMP_MC;
    dev->emergency_temp_mc = (top_trig > base_emerg) ? top_trig : base_emerg;
    return true;
}

static int32_t evaluate_stepwise(arbiter_stepwise_device_t *dev, int32_t temp, uint32_t dt_ms, int32_t fallback_target) {
    if (!dev || dev->num_tiers <= 0) return fallback_target;

    int tier = dev->current_tier;
    int32_t emerg_mc = (dev->emergency_temp_mc > 0) ? dev->emergency_temp_mc : DEFAULT_EMERGENCY_TEMP_MC;

    if (temp >= emerg_mc && tier < dev->num_tiers) {
        dev->current_tier  = dev->num_tiers;
        dev->hot_dwell_ms  = 0;
        dev->cool_dwell_ms = 0;
        ASTRA_LOG_WARN("[CHRONO-SAFETY] Emergency Overheat Triggered (%d m°C >= %d m°C)! Hard Clamped %s to Tier %d",
                       temp, emerg_mc, dev->device_name, dev->current_tier);
        return dev->target[dev->current_tier - 1];
    }

    uint32_t req_up_ms = (dev->dwell_up_req_ms > 0) ? dev->dwell_up_req_ms : 3000;
    if (tier < dev->num_tiers && temp >= dev->trig[tier]) {
        dev->cool_dwell_ms = 0;
        dev->hot_dwell_ms += dt_ms;
        if (dev->hot_dwell_ms >= req_up_ms) {
            while (dev->current_tier < dev->num_tiers && temp >= dev->trig[dev->current_tier]) {
                dev->current_tier++;
            }
            dev->hot_dwell_ms = 0;
            ASTRA_LOG_INFO("[CHRONO-STEP] %s Escalated to Tier %d (target=%d) after %u ms dwell",
                           dev->device_name, dev->current_tier,
                           dev->target[dev->current_tier - 1], req_up_ms);
        }
    } else {
        dev->hot_dwell_ms = 0;
    }

    tier = dev->current_tier;
    uint32_t req_down_ms = (dev->dwell_down_req_ms > 0) ? dev->dwell_down_req_ms : 2000;
    if (tier > 0 && temp < dev->clr[tier - 1]) {
        dev->hot_dwell_ms = 0;
        dev->cool_dwell_ms += dt_ms;
        if (dev->cool_dwell_ms >= req_down_ms) {
            while (dev->current_tier > 0 && temp < dev->clr[dev->current_tier - 1]) {
                dev->current_tier--;
            }
            dev->cool_dwell_ms = 0;
            ASTRA_LOG_INFO("[CHRONO-STEP] %s Recovered to Tier %d (target=%d) after %u ms cooldown",
                           dev->device_name, dev->current_tier,
                           (dev->current_tier > 0) ? dev->target[dev->current_tier - 1] : fallback_target,
                           req_down_ms);
        }
    } else {
        dev->cool_dwell_ms = 0;
    }

    if (dev->current_tier == 0) {
        return fallback_target;
    }
    return dev->target[dev->current_tier - 1];
}

static void reset_all_slots(void) {
    memset(&s_slot_c0, 0, sizeof(s_slot_c0));
    memset(&s_slot_c1, 0, sizeof(s_slot_c1));
    memset(&s_slot_c2, 0, sizeof(s_slot_c2));
    memset(&s_slot_c3, 0, sizeof(s_slot_c3));
    memset(&s_slot_gpu, 0, sizeof(s_slot_gpu));
    memset(&s_slot_brightness, 0, sizeof(s_slot_brightness));
}

static bool append_rule_to_slot(arbiter_device_slot_t *slot,
                                const char *dev_name,
                                arbiter_sensor_src_t sensor_src,
                                int num_tiers,
                                const int32_t *trig,
                                const int32_t *clr,
                                const int32_t *target,
                                uint32_t up_ms,
                                uint32_t down_ms,
                                int32_t min_cap,
                                int32_t max_cap,
                                bool reject_above_max) {
    if (!slot || slot->count >= ARBITER_MAX_RULES_PER_DEV || num_tiers <= 0 || num_tiers > ARBITER_MAX_TIERS) {
        return false;
    }
    arbiter_stepwise_device_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    strncpy(tmp.device_name, dev_name, sizeof(tmp.device_name) - 1);
    tmp.sensor_src        = sensor_src;
    tmp.num_tiers         = num_tiers;
    tmp.dwell_up_req_ms   = up_ms;
    tmp.dwell_down_req_ms = down_ms;
    memcpy(tmp.trig, trig, (size_t)num_tiers * sizeof(int32_t));
    memcpy(tmp.clr, clr, (size_t)num_tiers * sizeof(int32_t));
    memcpy(tmp.target, target, (size_t)num_tiers * sizeof(int32_t));

    if (!validate_and_finalize_rule(&tmp, min_cap, max_cap, reject_above_max)) {
        return false;
    }
    slot->rules[slot->count++] = tmp;
    return true;
}

static inline int32_t get_effective_gpu_max_state(void) {
    return (s_state.gpu_max_state > 0) ? s_state.gpu_max_state : 11;
}

static void init_gentle_daily_profile(void) {
    reset_all_slots();

    const int32_t c3_trig[]   = { 42000, 44000, 45500, 47000, 48500, 50000 };
    const int32_t c3_clr[]    = { 40500, 42500, 44000, 45500, 47000, 48500 };
    const int32_t c3_target[] = { 3187200, 2976000, 2745600, 2496000, 2246400, 2035200 };
    append_rule_to_slot(&s_slot_c3, "cpu7", SENSOR_SRC_VIRTUAL, 6, c3_trig, c3_clr, c3_target,
                        3000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[3], false);

    const int32_t c2_target[] = { 2841600, 2707200, 2476800, 2323200, 2112000, 1920000 };
    append_rule_to_slot(&s_slot_c2, "cpu5", SENSOR_SRC_VIRTUAL, 6, c3_trig, c3_clr, c2_target,
                        3000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[2], false);

    const int32_t c1_target[] = { 2956800, 2707200, 2476800, 2323200, 2112000, 1920000 };
    append_rule_to_slot(&s_slot_c1, "cpu2", SENSOR_SRC_VIRTUAL, 6, c3_trig, c3_clr, c1_target,
                        3000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[1], false);

    const int32_t c0_trig[]   = { 43000, 45000, 47000, 49000 };
    const int32_t c0_clr[]    = { 41500, 43500, 45500, 47500 };
    const int32_t c0_target[] = { 2016000, 1900800, 1785600, 1670400 };
    append_rule_to_slot(&s_slot_c0, "cpu0", SENSOR_SRC_VIRTUAL, 4, c0_trig, c0_clr, c0_target,
                        4000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[0], false);

    const int32_t gpu_trig[]   = { 44000, 46500, 48500, 50500 };
    const int32_t gpu_clr[]    = { 42500, 45000, 47000, 49000 };
    const int32_t gpu_target[] = { 1, 2, 3, 4 };
    append_rule_to_slot(&s_slot_gpu, "gpu", SENSOR_SRC_VIRTUAL, 4, gpu_trig, gpu_clr, gpu_target,
                        3000, 2000, 0, get_effective_gpu_max_state(), false);
}

static void init_esports_aggressive_profile(void) {
    reset_all_slots();

    const int32_t c3_trig[]   = { 44000, 46500, 49000, 51500, 54000 };
    const int32_t c3_clr[]    = { 42000, 44500, 47000, 49500, 52000 };
    const int32_t c3_target[] = { 3187200, 2976000, 2745600, 2496000, 2246400 };
    append_rule_to_slot(&s_slot_c3, "cpu7", SENSOR_SRC_VIRTUAL, 5, c3_trig, c3_clr, c3_target,
                        4000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[3], false);

    const int32_t c2_target[] = { 2841600, 2707200, 2592000, 2323200, 2112000 };
    append_rule_to_slot(&s_slot_c2, "cpu5", SENSOR_SRC_VIRTUAL, 5, c3_trig, c3_clr, c2_target,
                        4000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[2], false);

    const int32_t c1_target[] = { 3014400, 2841600, 2611200, 2323200, 2112000 };
    append_rule_to_slot(&s_slot_c1, "cpu2", SENSOR_SRC_VIRTUAL, 5, c3_trig, c3_clr, c1_target,
                        4000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[1], false);

    const int32_t c0_trig[]   = { 46500, 49000, 51500 };
    const int32_t c0_clr[]    = { 44500, 47000, 49500 };
    const int32_t c0_target[] = { 2016000, 1900800, 1785600 };
    append_rule_to_slot(&s_slot_c0, "cpu0", SENSOR_SRC_VIRTUAL, 3, c0_trig, c0_clr, c0_target,
                        4000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[0], false);

    const int32_t gpu_trig[]   = { 45000, 48000, 51000 };
    const int32_t gpu_clr[]    = { 43000, 46000, 49000 };
    const int32_t gpu_target[] = { 1, 2, 3 };
    append_rule_to_slot(&s_slot_gpu, "gpu", SENSOR_SRC_VIRTUAL, 3, gpu_trig, gpu_clr, gpu_target,
                        3000, 2000, 0, get_effective_gpu_max_state(), false);
}

static void init_beast_unlocked_profile(void) {
    reset_all_slots();

    const int32_t trig[]      = { 52000, 55000 };
    const int32_t clr[]       = { 50000, 53000 };
    const int32_t c3_target[] = { 2976000, 2496000 };
    const int32_t c2_target[] = { 2841600, 2323200 };
    const int32_t gpu_target[]= { 1, 2 };

    append_rule_to_slot(&s_slot_c3, "cpu7", SENSOR_SRC_VIRTUAL, 2, trig, clr, c3_target,
                        3000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[3], false);
    append_rule_to_slot(&s_slot_c2, "cpu5", SENSOR_SRC_VIRTUAL, 2, trig, clr, c2_target,
                        3000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[2], false);
    append_rule_to_slot(&s_slot_c1, "cpu2", SENSOR_SRC_VIRTUAL, 2, trig, clr, c2_target,
                        3000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[1], false);
    append_rule_to_slot(&s_slot_gpu, "gpu", SENSOR_SRC_VIRTUAL, 2, trig, clr, gpu_target,
                        3000, 2000, 0, get_effective_gpu_max_state(), false);
}

static void init_stock_replica_profile(void) {
    reset_all_slots();

    const int32_t c3_trig[]   = { 25000, 32000, 37000, 39000, 41000, 43000, 44000, 45000, 46000, 47000, 48000 };
    const int32_t c3_clr[]    = { 23000, 30000, 35000, 37000, 39000, 41000, 43000, 44000, 45000, 46000, 47000 };
    const int32_t c3_target[] = { 2745600, 2246400, 2035200, 1824000, 1593600, 1363200, 1248000, 1132800, 1017600, 902400, 787200 };
    append_rule_to_slot(&s_slot_c3, "cpu7", SENSOR_SRC_VIRTUAL, 11, c3_trig, c3_clr, c3_target,
                        2000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[3], false);

    const int32_t c2_trig[]   = { 25000, 32000, 37000, 39000, 41000, 43000, 44000, 45000, 46000, 47000, 48000, 49000, 50000 };
    const int32_t c2_clr[]    = { 23000, 30000, 35000, 37000, 39000, 41000, 43000, 44000, 45000, 46000, 47000, 48000, 49000 };
    const int32_t c2_target[] = { 2707200, 2323200, 2035200, 1824000, 1497600, 1497600, 1497600, 1401600, 1401600, 1286400, 844800, 729600, 499200 };
    append_rule_to_slot(&s_slot_c2, "cpu5", SENSOR_SRC_VIRTUAL, 13, c2_trig, c2_clr, c2_target,
                        2000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[2], false);
    append_rule_to_slot(&s_slot_c1, "cpu2", SENSOR_SRC_VIRTUAL, 13, c2_trig, c2_clr, c2_target,
                        2000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[1], false);

    const int32_t c0_trig[]   = { 40000, 45000, 48000 };
    const int32_t c0_clr[]    = { 38000, 43000, 46000 };
    const int32_t c0_target[] = { 1804800, 1459200, 1132800 };
    append_rule_to_slot(&s_slot_c0, "cpu0", SENSOR_SRC_VIRTUAL, 3, c0_trig, c0_clr, c0_target,
                        2000, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[0], false);

    const int32_t gpu_trig[]   = { 15000, 40000, 45000 };
    const int32_t gpu_clr[]    = { 13000, 38000, 43000 };
    const int32_t gpu_target[] = { 4, 5, 8 };
    append_rule_to_slot(&s_slot_gpu, "gpu", SENSOR_SRC_VIRTUAL, 3, gpu_trig, gpu_clr, gpu_target,
                        2000, 2000, 0, get_effective_gpu_max_state(), false);

    const int32_t br_trig[]   = { 51000 };
    const int32_t br_clr[]    = { 49000 };
    const int32_t br_target[] = { 160 };
    append_rule_to_slot(&s_slot_brightness, "brightness", SENSOR_SRC_VIRTUAL, 1, br_trig, br_clr, br_target,
                        2000, 2000, 1, 4095, false);
}

static astra_profile_t s_current_loaded_profile = (astra_profile_t)-1;

static void switch_profile_gradient_table(astra_profile_t profile) {
    if (s_current_loaded_profile == profile && !s_has_parsed_policy) return;

    s_current_loaded_profile    = profile;
    s_state.using_custom_policy = false;

    switch (profile) {
        case PROFILE_BEAST_UNLOCKED:
            init_beast_unlocked_profile();
            strncpy(s_state.active_profile_name, "BEAST_UNLOCKED", sizeof(s_state.active_profile_name) - 1);
            break;
        case PROFILE_ESPORTS:
            init_esports_aggressive_profile();
            strncpy(s_state.active_profile_name, "ESPORTS_AGGRESSIVE", sizeof(s_state.active_profile_name) - 1);
            break;
        case PROFILE_BALANCED:
            init_gentle_daily_profile();
            strncpy(s_state.active_profile_name, "GENTLE_DAILY", sizeof(s_state.active_profile_name) - 1);
            break;
        case PROFILE_STOCK_REPLICA:
        default:
            init_stock_replica_profile();
            strncpy(s_state.active_profile_name, "STOCK_REPLICA", sizeof(s_state.active_profile_name) - 1);
            break;
    }

    ASTRA_LOG_INFO("[ARBITER] Active Profile Gradient Tables Switched -> %s", s_state.active_profile_name);
}

void arbiter_clear_custom_policy(void) {
    if (s_has_parsed_policy) {
        s_has_parsed_policy         = false;
        s_state.using_custom_policy = false;
        s_current_loaded_profile    = (astra_profile_t)-1;
        virtual_synth_reset_default();
        safety_guard_clear_sic_policy();
        ASTRA_LOG_INFO("[ARBITER] Released Custom Policy lock; restored built-in profile switching.");
    }
}

static bool slot_has_active_tier(const arbiter_device_slot_t *slot) {
    for (int i = 0; i < slot->count; i++) {
        if (slot->rules[i].current_tier > 0) return true;
    }
    return false;
}

bool arbiter_has_active_limits(void) {
    if (s_applied_cpu_khz[0] < 0 || s_applied_gpu_level < 0) return true;
    if (s_state.junction_guard_active) return true;
    if (s_brightness_modified) {
        int32_t restore_br = s_initial_bright_captured ? s_initial_brightness : 0;
        if (s_applied_brightness != restore_br) return true;
    }
    if (slot_has_active_tier(&s_slot_c0) || slot_has_active_tier(&s_slot_c1) ||
        slot_has_active_tier(&s_slot_c2) || slot_has_active_tier(&s_slot_c3) ||
        slot_has_active_tier(&s_slot_gpu) || slot_has_active_tier(&s_slot_brightness)) {
        return true;
    }
    return false;
}

int arbiter_voting_init(void) {
    memset(&s_state, 0, sizeof(s_state));
    s_has_parsed_policy        = false;
    s_last_dispatch_ms         = 0;
    s_cpu_online_modified_mask = 0;
    s_cpu_limits_modified      = false;
    s_gpu_cdev_modified        = false;
    s_brightness_modified      = false;

    for (int i = 0; i < 4; i++) {
        s_applied_cpu_khz[i] = -1;
    }
    s_applied_gpu_level  = -1;
    s_applied_brightness = -1;

    probe_hardware_topology_and_initial_state();

    s_fd_cpu_limits = open(PATH_CPU_LIMITS, O_RDWR);
    if (s_fd_cpu_limits < 0) {
        ASTRA_LOG_WARN("Failed to open %s: %s", PATH_CPU_LIMITS, strerror(errno));
    } else {
        ASTRA_LOG_INFO("Bound to CPU Limits Arbiter Node (fd=%d)", s_fd_cpu_limits);
    }

    s_fd_gpu_cdev   = find_gpu_cdev_fd();
    s_fd_brightness = open(PATH_THERMAL_BRIGHTNESS, O_RDWR);

    switch_profile_gradient_table(PROFILE_BALANCED);
    arbiter_force_cores_online();
    return 0;
}

int arbiter_load_parsed_policy(const thermal_policy_t *policy) {
    if (!policy || !policy->loaded || !policy->validated) {
        return -EINVAL;
    }

    arbiter_device_slot_t next_c0, next_c1, next_c2, next_c3, next_gpu, next_br;
    memset(&next_c0, 0, sizeof(next_c0));
    memset(&next_c1, 0, sizeof(next_c1));
    memset(&next_c2, 0, sizeof(next_c2));
    memset(&next_c3, 0, sizeof(next_c3));
    memset(&next_gpu, 0, sizeof(next_gpu));
    memset(&next_br, 0, sizeof(next_br));

    int bound_rules = 0;

    for (int i = 0; i < policy->num_ss_rules; i++) {
        const parsed_ss_rule_t *r = &policy->ss_rules[i];
        if (r->is_composite) continue;

        arbiter_sensor_src_t ssrc = map_sensor_name_to_src(r->sensor);
        uint32_t up_ms = (r->polling_ms > 0) ? (uint32_t)(r->polling_ms * 2) : 3000;

        if (strcmp(r->device, "cpu7") == 0 || strcmp(r->device, "cluster3") == 0) {
            if (append_rule_to_slot(&next_c3, "cpu7", ssrc, r->num_tiers, r->trig, r->clr, r->target,
                                    up_ms, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[3], false)) {
                bound_rules++;
            }
        } else if (strcmp(r->device, "cpu5") == 0 || strcmp(r->device, "cluster2") == 0) {
            if (append_rule_to_slot(&next_c2, "cpu5", ssrc, r->num_tiers, r->trig, r->clr, r->target,
                                    up_ms, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[2], false)) {
                bound_rules++;
            }
        } else if (strcmp(r->device, "cpu2") == 0 || strcmp(r->device, "cluster1") == 0) {
            if (append_rule_to_slot(&next_c1, "cpu2", ssrc, r->num_tiers, r->trig, r->clr, r->target,
                                    up_ms, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[1], false)) {
                bound_rules++;
            }
        } else if (strcmp(r->device, "cpu0") == 0 || strcmp(r->device, "cluster0") == 0) {
            if (append_rule_to_slot(&next_c0, "cpu0", ssrc, r->num_tiers, r->trig, r->clr, r->target,
                                    up_ms, 2000, MIN_VALID_CPU_FREQ_KHZ, s_full_cpu_khz[0], false)) {
                bound_rules++;
            }
        } else if (strcmp(r->device, "gpu") == 0) {

            if (append_rule_to_slot(&next_gpu, "gpu", ssrc, r->num_tiers, r->trig, r->clr, r->target,
                                    up_ms, 2000, 0, get_effective_gpu_max_state(), true)) {
                bound_rules++;
            }
        }
    }

    for (int i = 0; i < policy->num_mon_rules; i++) {
        const parsed_monitor_rule_t *r = &policy->mon_rules[i];
        if (r->reverse != 0 || r->is_composite) continue;

        arbiter_sensor_src_t ssrc = map_sensor_name_to_src(r->sensor);
        uint32_t up_ms = (r->polling_ms > 0) ? (uint32_t)r->polling_ms : 2000;

        if (strcmp(r->device, "gpu") == 0) {
            if (append_rule_to_slot(&next_gpu, "gpu", ssrc, r->num_tiers, r->trig, r->clr, r->target,
                                    up_ms, 2000, 0, get_effective_gpu_max_state(), true)) {
                bound_rules++;
            }
        } else if (strcmp(r->device, "thermal_max_brightness") == 0) {
            if (append_rule_to_slot(&next_br, "brightness", ssrc, r->num_tiers, r->trig, r->clr, r->target,
                                    up_ms, 2000, 1, 4095, false)) {
                bound_rules++;
            }
        }
    }

    const parsed_sic_rule_t *matched_sic = NULL;
    for (int i = 0; i < policy->num_sic_rules; i++) {
        const parsed_sic_rule_t *sr = &policy->sic_rules[i];
        if (strcmp(sr->device, "thermal_fcc_override") == 0 ||
            strcmp(sr->device, "battery") == 0) {
            matched_sic = sr;
            break;
        }
    }

    if (bound_rules == 0 && matched_sic == NULL) {
        ASTRA_LOG_WARN("[ARBITER] Rejected policy [%s]: 0 supported executable rules matched (preserving current policy)",
                       policy->profile_name);
        return -EINVAL;
    }

    s_slot_c0         = next_c0;
    s_slot_c1         = next_c1;
    s_slot_c2         = next_c2;
    s_slot_c3         = next_c3;
    s_slot_gpu        = next_gpu;
    s_slot_brightness = next_br;

    if (policy->has_virtual_sensor) {
        if (virtual_synth_load_config(&policy->v_sensor) != 0) {
            virtual_synth_reset_default();
        }
    } else {
        virtual_synth_reset_default();
    }

    if (matched_sic != NULL) {
        if (safety_guard_load_sic_policy(matched_sic) != 0) {
            safety_guard_clear_sic_policy();
        }
    } else {
        safety_guard_clear_sic_policy();
    }

    memcpy(&s_parsed_policy, policy, sizeof(s_parsed_policy));
    s_has_parsed_policy         = true;
    s_state.using_custom_policy = true;
    strncpy(s_state.active_profile_name, policy->profile_name, sizeof(s_state.active_profile_name) - 1);
    s_state.active_profile_name[sizeof(s_state.active_profile_name) - 1] = '\0';

    ASTRA_LOG_INFO("[ARBITER] Activated Custom Policy [%s] (bound_rules=%d, sic=%d, virtual=%d)",
                   s_state.active_profile_name, bound_rules,
                   matched_sic ? 1 : 0, policy->has_virtual_sensor ? 1 : 0);
    return 0;
}

static int32_t evaluate_cpu_slot(arbiter_device_slot_t *slot,
                                 const sensor_snapshot_t *snap,
                                 int32_t virtual_temp,
                                 uint32_t dt_ms,
                                 int32_t full_khz) {
    int32_t best_lim = full_khz;
    for (int i = 0; i < slot->count; i++) {
        int32_t t = resolve_rule_temperature(slot->rules[i].sensor_src, snap, virtual_temp);
        int32_t lim = evaluate_stepwise(&slot->rules[i], t, dt_ms, full_khz);
        if (lim < best_lim) best_lim = lim;
    }
    return best_lim;
}

static int32_t evaluate_gpu_slot(arbiter_device_slot_t *slot,
                                 const sensor_snapshot_t *snap,
                                 int32_t virtual_temp,
                                 uint32_t dt_ms) {
    int32_t max_lvl = 0;
    for (int i = 0; i < slot->count; i++) {
        int32_t t = resolve_rule_temperature(slot->rules[i].sensor_src, snap, virtual_temp);
        int32_t lvl = evaluate_stepwise(&slot->rules[i], t, dt_ms, 0);
        if (lvl > max_lvl) max_lvl = lvl;
    }
    if (max_lvl < 0) max_lvl = 0;
    if (s_state.gpu_max_state > 0 && max_lvl > s_state.gpu_max_state) {
        max_lvl = s_state.gpu_max_state;
    }
    return max_lvl;
}

static int32_t evaluate_brightness_slot(arbiter_device_slot_t *slot,
                                        const sensor_snapshot_t *snap,
                                        int32_t virtual_temp,
                                        uint32_t dt_ms) {
    int32_t restore_val = s_initial_bright_captured ? s_initial_brightness : 0;
    if (slot->count == 0) {
        return restore_val;
    }

    bool any_active = false;
    int32_t min_limit = INT32_MAX;
    for (int i = 0; i < slot->count; i++) {
        int32_t t = resolve_rule_temperature(slot->rules[i].sensor_src, snap, virtual_temp);
        int32_t v = evaluate_stepwise(&slot->rules[i], t, dt_ms, -1);
        if (v > 0 && v < min_limit) {
            min_limit  = v;
            any_active = true;
        }
    }
    return any_active ? min_limit : restore_val;
}

int arbiter_voting_dispatch(astra_profile_t profile, const sensor_snapshot_t *snap, int32_t virtual_temp) {
    if (!s_has_parsed_policy) {
        switch_profile_gradient_table(profile);
    }

    uint64_t now_ms = get_monotonic_ms();
    uint32_t max_dt = (g_astra_ctx.poll_interval_ms + 2000u > 5000u)
                      ? (g_astra_ctx.poll_interval_ms + 2000u) : 5000u;
    uint32_t dt_ms  = (g_astra_ctx.poll_interval_ms > 0) ? g_astra_ctx.poll_interval_ms : 1000u;
    if (s_last_dispatch_ms > 0 && now_ms > s_last_dispatch_ms) {
        uint64_t diff = now_ms - s_last_dispatch_ms;
        if (diff < 50ULL) diff = 50ULL;
        if (diff > (uint64_t)max_dt) diff = (uint64_t)max_dt;
        dt_ms = (uint32_t)diff;
    }
    s_last_dispatch_ms = now_ms;

    int32_t desired_c[4];
    desired_c[0] = evaluate_cpu_slot(&s_slot_c0, snap, virtual_temp, dt_ms, s_full_cpu_khz[0]);
    desired_c[1] = evaluate_cpu_slot(&s_slot_c1, snap, virtual_temp, dt_ms, s_full_cpu_khz[1]);
    desired_c[2] = evaluate_cpu_slot(&s_slot_c2, snap, virtual_temp, dt_ms, s_full_cpu_khz[2]);
    desired_c[3] = evaluate_cpu_slot(&s_slot_c3, snap, virtual_temp, dt_ms, s_full_cpu_khz[3]);

    int32_t desired_gpu    = evaluate_gpu_slot(&s_slot_gpu, snap, virtual_temp, dt_ms);
    int32_t desired_bright = evaluate_brightness_slot(&s_slot_brightness, snap, virtual_temp, dt_ms);

    if (snap && (snap->valid_mask & SENSOR_VALID_CPU_CORE)) {
        if (snap->temp_cpu_core_max >= CORE_JUNCTION_TRIP_MC) {
            if (!s_state.junction_guard_active) {
                s_state.junction_guard_active = true;
                ASTRA_LOG_WARN("[ARBITER-JUNCTION] Real CPU Core Junction reached %.1f°C (>=98°C)! Engaging silicon protection clamp.",
                               snap->temp_cpu_core_max / 1000.0f);
            }
        } else if (snap->temp_cpu_core_max <= CORE_JUNCTION_CLR_MC) {
            if (s_state.junction_guard_active) {
                s_state.junction_guard_active = false;
                ASTRA_LOG_INFO("[ARBITER-JUNCTION] CPU Core Junction cooled to %.1f°C. Silicon protection released.",
                               snap->temp_cpu_core_max / 1000.0f);
            }
        }
    }

    if (s_state.junction_guard_active) {
        if (desired_c[3] > 2035200) desired_c[3] = 2035200;
        if (desired_c[2] > 2112000) desired_c[2] = 2112000;
        if (desired_c[1] > 2112000) desired_c[1] = 2112000;
    }

    const char *c_names[4] = { "cpu0", "cpu2", "cpu5", "cpu7" };
    bool any_cpu_updated = false;

    for (int i = 0; i < 4; i++) {
        if (desired_c[i] != s_applied_cpu_khz[i]) {
            if (apply_cpu_cluster_limit(c_names[i], desired_c[i]) == 0) {
                s_applied_cpu_khz[i] = desired_c[i];
                any_cpu_updated      = true;
            }
        }
    }

    s_state.cpu_cluster0_limit_khz = (s_applied_cpu_khz[0] > 0) ? s_applied_cpu_khz[0] : desired_c[0];
    s_state.cpu_cluster1_limit_khz = (s_applied_cpu_khz[1] > 0) ? s_applied_cpu_khz[1] : desired_c[1];
    s_state.cpu_cluster2_limit_khz = (s_applied_cpu_khz[2] > 0) ? s_applied_cpu_khz[2] : desired_c[2];
    s_state.cpu_cluster3_limit_khz = (s_applied_cpu_khz[3] > 0) ? s_applied_cpu_khz[3] : desired_c[3];

    if (any_cpu_updated) {
        ASTRA_LOG_INFO("[ARBITER-DISPATCH] Applied Clocks -> c0:%d c2:%d c5:%d c7:%d kHz | Virt: %.1f°C | Profile: %s",
                       s_state.cpu_cluster0_limit_khz,
                       s_state.cpu_cluster1_limit_khz,
                       s_state.cpu_cluster2_limit_khz,
                       s_state.cpu_cluster3_limit_khz,
                       virtual_temp / 1000.0f,
                       s_state.active_profile_name);
    }

    if (desired_gpu != s_applied_gpu_level) {
        if (apply_gpu_level(desired_gpu) == 0) {
            s_applied_gpu_level    = desired_gpu;
            s_state.gpu_cool_level = desired_gpu;
            ASTRA_LOG_INFO("[ARBITER-DISPATCH] Applied GPU Cooling Level -> %d (max=%d) | Virt: %.1f°C",
                           desired_gpu, s_state.gpu_max_state, virtual_temp / 1000.0f);
        }
    }

    if ((s_slot_brightness.count > 0 || s_brightness_modified) && desired_bright != s_applied_brightness) {
        if (apply_brightness_limit(desired_bright) == 0) {
            s_applied_brightness         = desired_bright;
            s_state.brightness_max_limit = desired_bright;
            ASTRA_LOG_INFO("[ARBITER-DISPATCH] Applied Thermal Brightness Limit -> %d | Virt: %.1f°C",
                           desired_bright, virtual_temp / 1000.0f);
        }
    }

    arbiter_force_cores_online();
    return 0;
}

const arbiter_state_t* arbiter_get_state(void) {
    return &s_state;
}

void arbiter_voting_restore(void) {
    if (s_cpu_limits_modified) {
        apply_cpu_cluster_limit("cpu0", s_full_cpu_khz[0]);
        apply_cpu_cluster_limit("cpu2", s_full_cpu_khz[1]);
        apply_cpu_cluster_limit("cpu5", s_full_cpu_khz[2]);
        apply_cpu_cluster_limit("cpu7", s_full_cpu_khz[3]);
        s_cpu_limits_modified = false;
        ASTRA_LOG_INFO("[ARBITER-RESTORE] Restored CPU clusters to hardware max clocks.");
    }

    if (s_gpu_cdev_modified) {
        int32_t restore_gpu = (!g_astra_ctx.takeover_mi_thermald && s_initial_gpu_captured) ? s_initial_gpu_level : 0;
        apply_gpu_level(restore_gpu);
        s_gpu_cdev_modified = false;
        ASTRA_LOG_INFO("[ARBITER-RESTORE] Restored GPU cooling level to %d.", restore_gpu);
    }

    if (s_brightness_modified) {
        int32_t restore_br = s_initial_bright_captured ? s_initial_brightness : 0;
        apply_brightness_limit(restore_br);
        s_brightness_modified = false;
        ASTRA_LOG_INFO("[ARBITER-RESTORE] Restored thermal_max_brightness to %d.", restore_br);
    }

    if (s_cpu_online_modified_mask != 0) {
        char path[64];
        for (int i = 1; i < 8; i++) {
            if (s_cpu_online_modified_mask & (1u << i)) {
                snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", i);
                int fd = (s_fd_cpu_online[i] >= 0) ? s_fd_cpu_online[i] : open(path, O_WRONLY);
                if (fd >= 0) {
                    const char *v = (s_initial_cpu_online[i] != 0) ? "1\n" : "0\n";
                    if (lseek(fd, 0, SEEK_SET) >= 0 || errno == ESPIPE || errno == EINVAL) {
                        (void)write(fd, v, 2);
                    }
                    if (fd != s_fd_cpu_online[i]) close(fd);
                }
            }
        }
        s_cpu_online_modified_mask = 0;
    }

    for (int i = 1; i < 8; i++) {
        if (s_fd_cpu_online[i] >= 0) {
            close(s_fd_cpu_online[i]);
            s_fd_cpu_online[i] = -1;
        }
    }
    if (s_fd_cpu_limits >= 0) { close(s_fd_cpu_limits); s_fd_cpu_limits = -1; }
    if (s_fd_gpu_cdev >= 0)   { close(s_fd_gpu_cdev);   s_fd_gpu_cdev   = -1; }
    if (s_fd_brightness >= 0) { close(s_fd_brightness); s_fd_brightness = -1; }
}

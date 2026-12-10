/*
 * Copyright (C) 2026 Baizhi, Gemini. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * by Baizhi, Gemini
 */

#include "astra_thermald.h"
#include <sys/wait.h>
#include <sys/system_properties.h>

#define DAEMON_BIN_PATH        "/data/local/tmp/astra_thermald"
#define LAUNCHER_PID_PATH      "/data/local/tmp/astra_launcher.pid"
#define PATH_FCC_NODE          "/sys/class/power_supply/battery/constant_charge_current"
#define PATH_TEMP_ST_NODE      "/sys/class/thermal/thermal_message/temp_state"
#define PATH_CPU_LIM_NODE      "/sys/class/thermal/thermal_message/cpu_limits"
#define PATH_BRIGHTNESS_NODE   "/sys/class/thermal/thermal_message/thermal_max_brightness"
#define MIN_VALID_INIT_FCC_UA  3000000LL

typedef struct {
    char    fcc_orig[32];
    char    gpu_cdev_path[64];
    char    gpu_orig[16];
    char    bright_orig[16];
    int32_t cpu_max_khz[4];
    bool    mi_was_running;
    bool    takeover_requested;
} hw_snapshot_t;

static void read_one_line(const char *path, char *out, size_t max_len) {
    if (!out || max_len == 0) return;
    out[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, out, max_len - 1);
    close(fd);
    if (n > 0) {
        out[n] = '\0';
        for (ssize_t i = 0; i < n; i++) {
            if (out[i] == '\r' || out[i] == '\n') {
                out[i] = '\0';
                break;
            }
        }
    }
}

static void write_line_with_nl(const char *path, const char *str) {
    if (!path || !str || str[0] == '\0') return;
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;

    char buf[96];
    size_t slen = strlen(str);
    bool has_nl = (slen > 0 && str[slen - 1] == '\n');
    int len = snprintf(buf, sizeof(buf), has_nl ? "%s" : "%s\n", str);
    if (len > 0 && len < (int)sizeof(buf)) {
        (void)write(fd, buf, (size_t)len);
    }
    close(fd);
}

static void capture_pre_start_snapshot(hw_snapshot_t *snap, bool takeover) {
    memset(snap, 0, sizeof(*snap));
    snap->takeover_requested = takeover;
    snap->cpu_max_khz[0] = 2265600;
    snap->cpu_max_khz[1] = 3148800;
    snap->cpu_max_khz[2] = 2956800;
    snap->cpu_max_khz[3] = 3302400;

    char raw_fcc[32];
    read_one_line(PATH_FCC_NODE, raw_fcc, sizeof(raw_fcc));
    int32_t fcc_val = 0;
    if (astra_parse_int32_strict(raw_fcc, &fcc_val) && (int64_t)fcc_val >= MIN_VALID_INIT_FCC_UA) {
        snprintf(snap->fcc_orig, sizeof(snap->fcc_orig), "%d", fcc_val);
    } else {
        strncpy(snap->fcc_orig, "22000000", sizeof(snap->fcc_orig) - 1);
    }

    read_one_line(PATH_BRIGHTNESS_NODE, snap->bright_orig, sizeof(snap->bright_orig));
    if (snap->bright_orig[0] == '\0') {
        strncpy(snap->bright_orig, "0", sizeof(snap->bright_orig) - 1);
    }

    const int policies[4] = { 0, 2, 5, 7 };
    char ppath[96], pval[32];
    for (int i = 0; i < 4; i++) {
        snprintf(ppath, sizeof(ppath), "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_max_freq", policies[i]);
        read_one_line(ppath, pval, sizeof(pval));
        int32_t khz = 0;
        if (astra_parse_int32_strict(pval, &khz) && khz > 500000) {
            snap->cpu_max_khz[i] = khz;
        }
    }

    char type_path[64], type_buf[32];
    for (int i = 0; i < 128; i++) {
        snprintf(type_path, sizeof(type_path), "/sys/class/thermal/cooling_device%d/type", i);
        read_one_line(type_path, type_buf, sizeof(type_buf));
        if (strcasecmp(type_buf, "gpu") == 0) {
            snprintf(snap->gpu_cdev_path, sizeof(snap->gpu_cdev_path),
                     "/sys/class/thermal/cooling_device%d/cur_state", i);
            read_one_line(snap->gpu_cdev_path, snap->gpu_orig, sizeof(snap->gpu_orig));
            break;
        }
    }

    char prop_val[PROP_VALUE_MAX] = "";
    snap->mi_was_running = (__system_property_get("init.svc.mi_thermald", prop_val) > 0 &&
                            strcmp(prop_val, "running") == 0);
}

static void external_supervisor_emergency_restore(const hw_snapshot_t *snap, int termsig) {

    int lfd = open(ASTRA_DEFAULT_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    if (lfd >= 0) {
        char msg[256];
        int n = snprintf(msg, sizeof(msg),
                         "[ASTRA-LAUNCHER] [SUPERVISOR-RECOVERY] Daemon died with signal %d! Executing external hardware restore...\n",
                         termsig);
        if (n > 0) (void)write(lfd, msg, (size_t)n);
    }

    write_line_with_nl(PATH_FCC_NODE, snap->fcc_orig[0] ? snap->fcc_orig : "22000000");
    write_line_with_nl(PATH_TEMP_ST_NODE, "0");
    write_line_with_nl(PATH_BRIGHTNESS_NODE, snap->bright_orig[0] ? snap->bright_orig : "0");

    if (snap->gpu_cdev_path[0] != '\0') {
        const char *g_restore = (!snap->takeover_requested && snap->gpu_orig[0] != '\0') ? snap->gpu_orig : "0";
        write_line_with_nl(snap->gpu_cdev_path, g_restore);
    }

    const char *devs[4] = { "cpu0", "cpu2", "cpu5", "cpu7" };
    char lim_cmd[64];
    for (int i = 0; i < 4; i++) {
        snprintf(lim_cmd, sizeof(lim_cmd), "%s %d", devs[i], snap->cpu_max_khz[i]);
        write_line_with_nl(PATH_CPU_LIM_NODE, lim_cmd);
    }

    if (snap->takeover_requested && snap->mi_was_running) {
        __system_property_set("ctl.start", "mi_thermald");
    }

    if (lfd >= 0) {
        const char done_msg[] = "[ASTRA-LAUNCHER] [SUPERVISOR-RECOVERY] Hardware limits restored safely.\n";
        (void)write(lfd, done_msg, sizeof(done_msg) - 1);
        close(lfd);
    }
}

static pid_t read_alive_pid(const char *pid_file) {
    char buf[32];
    read_one_line(pid_file, buf, sizeof(buf));
    int32_t pid_val = 0;
    if (!astra_parse_int32_strict(buf, &pid_val) || pid_val <= 1) {
        return -1;
    }
    if (kill((pid_t)pid_val, 0) == 0) {
        return (pid_t)pid_val;
    }
    return -1;
}

static int write_pid_file(const char *path, pid_t pid) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) return -errno;
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%d\n", (int)pid);
    if (len > 0) (void)write(fd, buf, (size_t)len);
    close(fd);
    return 0;
}

static int cmd_stop(void) {
    pid_t pid = read_alive_pid(ASTRA_DEFAULT_PID_PATH);
    pid_t sup = read_alive_pid(LAUNCHER_PID_PATH);

    if (pid <= 0) {
        unlink(ASTRA_DEFAULT_PID_PATH);
        unlink(LAUNCHER_PID_PATH);
        printf("[AstraLauncher] astra_thermald is not running.\n");
        return 0;
    }

    printf("[AstraLauncher] Sending SIGTERM to astra_thermald (PID %d)...\n", (int)pid);
    kill(pid, SIGTERM);

    for (int i = 0; i < 140; i++) {
        if (kill(pid, 0) != 0) {

            for (int w = 0; sup > 0 && w < 20; w++) {
                if (kill(sup, 0) != 0) break;
                usleep(20000);
            }
            unlink(ASTRA_DEFAULT_PID_PATH);
            unlink(LAUNCHER_PID_PATH);
            printf("[AstraLauncher] astra_thermald stopped cleanly.\n");
            return 0;
        }
        usleep(25000);
    }

    printf("[AstraLauncher] Warning: daemon did not exit within 3.5s, sending SIGKILL...\n");
    kill(pid, SIGKILL);

    if (sup > 0 && kill(sup, 0) == 0) {

        for (int w = 0; w < 40; w++) {
            if (kill(sup, 0) != 0) break;
            usleep(25000);
        }
    } else {

        hw_snapshot_t fallback_snap;
        capture_pre_start_snapshot(&fallback_snap, true);
        fallback_snap.mi_was_running = true;
        external_supervisor_emergency_restore(&fallback_snap, SIGKILL);
    }

    unlink(ASTRA_DEFAULT_PID_PATH);
    unlink(LAUNCHER_PID_PATH);
    return 0;
}

static bool is_valid_builtin_profile(const char *p) {
    if (!p) return false;
    return (strcmp(p, "auto") == 0 || strcmp(p, "beast") == 0 ||
            strcmp(p, "esports") == 0 || strcmp(p, "balance") == 0 ||
            strcmp(p, "balanced") == 0 || strcmp(p, "gentle") == 0 ||
            strcmp(p, "stock") == 0);
}

static int cmd_start(const char *profile, bool takeover, const char *custom_conf) {
    if (!is_valid_builtin_profile(profile)) {
        fprintf(stderr, "[AstraLauncher] Error: Unknown profile '%s' (expected: auto|beast|esports|balance|stock)\n",
                profile ? profile : "(null)");
        return 1;
    }
    mkdir(ASTRA_MOD_DIR, 0755);

    pid_t existing = read_alive_pid(ASTRA_DEFAULT_PID_PATH);
    if (existing > 0) {
        printf("[AstraLauncher] Stopping existing instance (PID %d)...\n", (int)existing);
        cmd_stop();
        usleep(100000);
    }

    const char *bin_path = DAEMON_BIN_PATH;
    if (access(bin_path, X_OK) != 0) {
        fprintf(stderr, "[AstraLauncher] Error: Executable binary not found at %s\n", DAEMON_BIN_PATH);
        return 1;
    }

    hw_snapshot_t snap;
    capture_pre_start_snapshot(&snap, takeover);

    int report_pipe[2];
    if (pipe(report_pipe) < 0) {
        perror("pipe report");
        return 1;
    }

    pid_t sup_pid = fork();
    if (sup_pid < 0) {
        perror("fork supervisor");
        close(report_pipe[0]);
        close(report_pipe[1]);
        return 1;
    }

    if (sup_pid > 0) {
        close(report_pipe[1]);
        int result_code = -1;
        ssize_t rn = read(report_pipe[0], &result_code, sizeof(result_code));
        close(report_pipe[0]);

        if (rn == (ssize_t)sizeof(result_code) && result_code > 0) {
            printf("[AstraLauncher] AstraThermald started (PID: %d, Profile: %s, Takeover: %s)\n",
                   result_code, profile, takeover ? "ON" : "OFF");
            return 0;
        }
        int err = (rn == (ssize_t)sizeof(result_code) && result_code < 0) ? -result_code : ECHILD;
        fprintf(stderr, "[AstraLauncher] Failed to exec %s: %s\n", bin_path, strerror(err));
        return 1;
    }

    close(report_pipe[0]);
    setsid();
    write_pid_file(LAUNCHER_PID_PATH, getpid());

    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
        (void)dup2(null_fd, STDIN_FILENO);
        (void)dup2(null_fd, STDOUT_FILENO);
        (void)dup2(null_fd, STDERR_FILENO);
        if (null_fd > STDERR_FILENO) close(null_fd);
    }

    int exec_pipe[2];
    if (pipe(exec_pipe) < 0) {
        int err = -errno;
        (void)write(report_pipe[1], &err, sizeof(err));
        close(report_pipe[1]);
        unlink(LAUNCHER_PID_PATH);
        _exit(1);
    }
    (void)fcntl(exec_pipe[1], F_SETFD, FD_CLOEXEC);

    pid_t worker_pid = fork();
    if (worker_pid < 0) {
        int err = -errno;
        (void)write(report_pipe[1], &err, sizeof(err));
        close(report_pipe[1]);
        close(exec_pipe[0]);
        close(exec_pipe[1]);
        unlink(LAUNCHER_PID_PATH);
        _exit(1);
    }

    if (worker_pid == 0) {
        close(report_pipe[1]);
        close(exec_pipe[0]);

        const char *args[12];
        int idx = 0;
        args[idx++] = bin_path;
        args[idx++] = "-p";
        args[idx++] = profile;
        if (takeover) {
            args[idx++] = "-t";
        }
        if (custom_conf && custom_conf[0] != '\0') {
            args[idx++] = "-c";
            args[idx++] = custom_conf;
        }
        args[idx++] = "-l";
        args[idx++] = ASTRA_DEFAULT_LOG_PATH;
        args[idx]   = NULL;

        execv(bin_path, (char *const *)args);
        int exec_err = errno;
        (void)write(exec_pipe[1], &exec_err, sizeof(exec_err));
        close(exec_pipe[1]);
        _exit(127);
    }

    close(exec_pipe[1]);
    int child_exec_err = 0;
    ssize_t en = read(exec_pipe[0], &child_exec_err, sizeof(child_exec_err));
    close(exec_pipe[0]);

    if (en > 0) {

        int st = 0;
        (void)waitpid(worker_pid, &st, 0);
        int neg_err = -(child_exec_err > 0 ? child_exec_err : EIO);
        (void)write(report_pipe[1], &neg_err, sizeof(neg_err));
        close(report_pipe[1]);
        unlink(LAUNCHER_PID_PATH);
        _exit(1);
    }

    write_pid_file(ASTRA_DEFAULT_PID_PATH, worker_pid);
    int ok_pid = (int)worker_pid;
    (void)write(report_pipe[1], &ok_pid, sizeof(ok_pid));
    close(report_pipe[1]);

    int status = 0;
    while (waitpid(worker_pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }

    unlink(ASTRA_DEFAULT_PID_PATH);
    unlink(LAUNCHER_PID_PATH);

    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (sig != SIGTERM && sig != SIGINT && sig != SIGHUP) {
            external_supervisor_emergency_restore(&snap, sig);
        }
    }

    _exit(0);
}

static int cmd_profile(const char *prof) {
    if (!prof || prof[0] == '\0' || strlen(prof) >= 240) return 1;
    mkdir(ASTRA_MOD_DIR, 0755);

    char tmp_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", ASTRA_CTRL_NODE_PATH, (int)getpid());
    unlink(tmp_path);

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
        fprintf(stderr, "[AstraLauncher] Failed to create temp ctrl file %s: %s\n", tmp_path, strerror(errno));
        return 1;
    }

    char payload[256];
    int len = snprintf(payload, sizeof(payload), "%s\n", prof);
    ssize_t wn = (len > 0) ? write(fd, payload, (size_t)len) : -1;
    close(fd);

    if (wn != (ssize_t)len) {
        unlink(tmp_path);
        fprintf(stderr, "[AstraLauncher] Failed to write payload to temp ctrl file\n");
        return 1;
    }

    if (rename(tmp_path, ASTRA_CTRL_NODE_PATH) < 0) {
        int err = errno;
        unlink(tmp_path);
        fprintf(stderr, "[AstraLauncher] Failed to atomically publish ctrl file: %s\n", strerror(err));
        return 1;
    }

    printf("[AstraLauncher] Atomically dispatched runtime profile switch -> %s\n", prof);
    return 0;
}

static int cmd_status(void) {
    pid_t pid = read_alive_pid(ASTRA_DEFAULT_PID_PATH);
    char mi_prop[PROP_VALUE_MAX] = "unknown";
    __system_property_get("init.svc.mi_thermald", mi_prop);

    bool lkm_loaded = (access("/proc/k70perf", F_OK) == 0);
    char sconfig_str[16] = "-1";
    read_one_line("/sys/class/thermal/thermal_message/sconfig", sconfig_str, sizeof(sconfig_str));

    char fcc_str[32] = "0";
    read_one_line(PATH_FCC_NODE, fcc_str, sizeof(fcc_str));
    int32_t fcc_ua = 0;
    astra_parse_int32_strict(fcc_str, &fcc_ua);

    printf("=== AstraThermald Standalone Launcher Status ===\n");
    printf("AstraThermald : %s (PID: %d)\n", (pid > 0) ? "RUNNING" : "STOPPED", (int)pid);
    printf("mi_thermald   : %s\n", mi_prop);
    printf("Optional LKM  : %s\n", lkm_loaded ? "ONLINE (/proc/k70perf)" : "NOT LOADED (Standalone Mode)");
    printf("Scene sconfig : %s\n", sconfig_str);
    printf("FCC Limit     : %d mA\n", fcc_ua / 1000);
    return (pid > 0) ? 0 : 1;
}

static void usage(const char *prog) {
    printf("AstraLauncher - Dedicated Standalone Launcher & Supervisor for AstraThermald\n");
    printf("Usage:\n");
    printf("  %s start [auto|beast|esports|balance|stock] [--standby] [-c <conf>]\n", prog);
    printf("  %s stop\n", prog);
    printf("  %s restart [profile]\n", prog);
    printf("  %s profile <auto|beast|esports|balance|stock|/path/to/conf>\n", prog);
    printf("  %s status\n", prog);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage(argv[0]);
        return 0;
    }

    if (getuid() != 0 && geteuid() != 0) {
        fprintf(stderr, "[AstraLauncher] Must run as root (UID 0).\n");
        return 1;
    }

    const char *sub = argv[1];
    if (strcmp(sub, "start") == 0 || strcmp(sub, "restart") == 0) {
        const char *prof = "auto";
        const char *conf = NULL;
        bool takeover    = true;

        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--standby") == 0 || strcmp(argv[i], "--no-takeover") == 0) {
                takeover = false;
            } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
                conf = argv[++i];
            } else if (argv[i][0] != '-') {
                prof = argv[i];
            }
        }
        return cmd_start(prof, takeover, conf);
    } else if (strcmp(sub, "stop") == 0) {
        return cmd_stop();
    } else if (strcmp(sub, "profile") == 0 && argc >= 3) {
        return cmd_profile(argv[2]);
    } else if (strcmp(sub, "status") == 0) {
        return cmd_status();
    }

    usage(argv[0]);
    return 1;
}

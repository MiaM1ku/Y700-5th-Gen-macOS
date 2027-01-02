// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-updated.c: Root LaunchDaemon for Y700 5th Gen (TB-323FU / baldur) in-macOS OTA updates.
//
// Listens on /private/var/run/baldur-update.sock (verified via LOCAL_PEERCRED for root or console UID),
// spawns /opt/baldur/libexec/baldur-update as root with BALDUR_OTA_HANDSHAKE=1, tracks structured
// PROGRESS / PROGRESS_DETAIL output, and serves single-line JSON status snapshots to BaldurControlCenter.

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define BALDUR_UPDATE_SOCK   "/private/var/run/baldur-update.sock"
#define BALDUR_UPDATE_BIN    "/opt/baldur/libexec/baldur-update"
#define BALDUR_PYTHON_BIN    "/usr/bin/python3"

typedef enum {
    JOB_IDLE = 0,
    JOB_RUNNING = 1,
    JOB_DONE = 2,
    JOB_ERROR = 3,
    JOB_CANCELLED = 4,
} JobState;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static JobState g_state = JOB_IDLE;
static char g_job_kind[32] = "idle";
static char g_stage[64] = "idle";
static char g_version[48] = "unknown";
static char g_latest[48] = "";
static char g_prev_version[48] = "";
static char g_msg[256] = "";
static char g_error[256] = "";
static int g_ram_gb = 0;
static int g_has_prev = 0;
static int g_has_update = 0;
static int g_reboot_required = 0;
static int g_percent = 0;
static long long g_done = 0;
static long long g_total = 0;
static long long g_bps = 0;
static int g_cancel_req = 0;
static int g_in_commit = 0;
static pid_t g_child_pid = -1;
static int g_handshake_fd = -1;

typedef struct {
    char cmd[32];
    char arg[1024];
    int force;
} WorkerArgs;

static void json_escape(const char *src, char *dst, size_t dst_sz)
{
    size_t j = 0;
    if (!dst_sz) return;
    for (size_t i = 0; src && src[i] && j + 6 < dst_sz; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c == '\n') {
            dst[j++] = '\\'; dst[j++] = 'n';
        } else if (c == '\r') {
            dst[j++] = '\\'; dst[j++] = 'r';
        } else if (c == '\t') {
            dst[j++] = '\\'; dst[j++] = 't';
        } else if (c < 0x20) {
            dst[j++] = ' ';
        } else {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static void url_decode_inplace(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hex[3] = { r[1], r[2], '\0' };
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

static bool extract_json_str(const char *line, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    ++p;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '"') return false;
    ++p;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && p[1]) ++p;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

static bool extract_json_int(const char *line, const char *key, int *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    ++p;
    while (*p == ' ' || *p == '\t') ++p;
    if (strncmp(p, "true", 4) == 0) { *out = 1; return true; }
    if (strncmp(p, "false", 5) == 0) { *out = 0; return true; }
    if (*p == '-' || isdigit((unsigned char)*p)) {
        *out = atoi(p);
        return true;
    }
    return false;
}

static void parse_progress_line(const char *line)
{
    if (strncmp(line, "PROGRESS ", 9) == 0) {
        int pct = 0;
        char stage[64] = {0};
        if (sscanf(line + 9, "%d %63s", &pct, stage) >= 1) {
            pthread_mutex_lock(&g_lock);
            g_percent = pct;
            if (stage[0]) snprintf(g_stage, sizeof(g_stage), "%s", stage);
            if (strcmp(stage, "commit") == 0 && g_handshake_fd >= 0) {
                char reply = g_cancel_req ? 'C' : 'G';
                if (!g_cancel_req) g_in_commit = 1;
                (void)write(g_handshake_fd, &reply, 1);
                close(g_handshake_fd);
                g_handshake_fd = -1;
            }
            pthread_mutex_unlock(&g_lock);
        }
        return;
    }
    if (strncmp(line, "PROGRESS_DETAIL ", 16) == 0) {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s", line + 16);
        pthread_mutex_lock(&g_lock);
        char *saveptr = NULL;
        for (char *tok = strtok_r(buf, " \r\n", &saveptr); tok; tok = strtok_r(NULL, " \r\n", &saveptr)) {
            char *eq = strchr(tok, '=');
            if (!eq) continue;
            *eq = '\0';
            char *val = eq + 1;
            if (strcmp(tok, "done") == 0) g_done = atoll(val);
            else if (strcmp(tok, "total") == 0) g_total = atoll(val);
            else if (strcmp(tok, "bps") == 0) g_bps = atoll(val);
            else if (strcmp(tok, "exact") == 0) g_percent = atoi(val);
            else if (strcmp(tok, "version") == 0) {
                url_decode_inplace(val);
                snprintf(g_latest, sizeof(g_latest), "%s", val);
            } else if (strcmp(tok, "msg") == 0) {
                url_decode_inplace(val);
                snprintf(g_msg, sizeof(g_msg), "%s", val);
            }
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (line[0] == '{') {
        char tmp[256];
        int iv = 0;
        pthread_mutex_lock(&g_lock);
        if (extract_json_str(line, "version", tmp, sizeof(tmp))) snprintf(g_version, sizeof(g_version), "%s", tmp);
        if (extract_json_str(line, "current_version", tmp, sizeof(tmp))) snprintf(g_version, sizeof(g_version), "%s", tmp);
        if (extract_json_str(line, "latest_version", tmp, sizeof(tmp))) snprintf(g_latest, sizeof(g_latest), "%s", tmp);
        if (extract_json_str(line, "prev_version", tmp, sizeof(tmp))) snprintf(g_prev_version, sizeof(g_prev_version), "%s", tmp);
        if (extract_json_str(line, "error", tmp, sizeof(tmp))) snprintf(g_error, sizeof(g_error), "%s", tmp);
        if (extract_json_int(line, "ram_gb", &iv)) g_ram_gb = iv;
        if (extract_json_int(line, "has_prev", &iv)) g_has_prev = iv;
        if (extract_json_int(line, "has_update", &iv)) g_has_update = iv;
        if (extract_json_int(line, "reboot_required", &iv)) g_reboot_required = iv;
        pthread_mutex_unlock(&g_lock);
    }
}

static void *worker_main(void *arg_ptr)
{
    WorkerArgs *wa = (WorkerArgs *)arg_ptr;
    int out_pipe[2] = { -1, -1 };
    int in_pipe[2] = { -1, -1 };
    if (pipe(out_pipe) != 0 || pipe(in_pipe) != 0) {
        pthread_mutex_lock(&g_lock);
        g_state = JOB_ERROR;
        snprintf(g_error, sizeof(g_error), "创建管道失败");
        pthread_mutex_unlock(&g_lock);
        free(wa);
        return NULL;
    }

    pid_t pid = fork();
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        setenv("BALDUR_OTA_HANDSHAKE", "1", 1);

        const char *argv[16];
        int ac = 0;
        argv[ac++] = BALDUR_PYTHON_BIN;
        argv[ac++] = BALDUR_UPDATE_BIN;
        argv[ac++] = "--json";
        if (strcmp(wa->cmd, "status") == 0) {
            argv[ac++] = "status";
        } else if (strcmp(wa->cmd, "check") == 0) {
            argv[ac++] = "check";
            argv[ac++] = "--manifest";
            argv[ac++] = wa->arg;
        } else if (strcmp(wa->cmd, "update_manifest") == 0) {
            argv[ac++] = "update";
            argv[ac++] = "--manifest";
            argv[ac++] = wa->arg;
            if (wa->force) argv[ac++] = "--force";
        } else if (strcmp(wa->cmd, "update_file") == 0) {
            argv[ac++] = "update";
            argv[ac++] = "--file";
            argv[ac++] = wa->arg;
            if (wa->force) argv[ac++] = "--force";
        } else if (strcmp(wa->cmd, "rollback") == 0) {
            argv[ac++] = "rollback";
        }
        argv[ac] = NULL;
        execv(BALDUR_PYTHON_BIN, (char *const *)argv);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);
    pthread_mutex_lock(&g_lock);
    g_child_pid = pid;
    g_handshake_fd = in_pipe[1];
    pthread_mutex_unlock(&g_lock);

    FILE *fp = fdopen(out_pipe[0], "r");
    char line[2048];
    while (fp && fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len) parse_progress_line(line);
    }
    if (fp) fclose(fp);

    int status = 0;
    waitpid(pid, &status, 0);

    pthread_mutex_lock(&g_lock);
    g_child_pid = -1;
    if (g_handshake_fd >= 0) {
        close(g_handshake_fd);
        g_handshake_fd = -1;
    }
    g_in_commit = 0;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    if (code == 0) {
        g_state = (strcmp(wa->cmd, "status") == 0 || strcmp(wa->cmd, "check") == 0) ? JOB_IDLE : JOB_DONE;
        if (g_state == JOB_DONE) g_percent = 100;
    } else if (code == 2 || g_cancel_req) {
        g_state = JOB_CANCELLED;
        snprintf(g_msg, sizeof(g_msg), "已取消更新");
    } else if (strcmp(wa->cmd, "status") == 0) {
        // Background status probe may fail before ESP disk finishes publishing; keep daemon idle.
        g_state = JOB_IDLE;
        g_error[0] = '\0';
    } else {
        g_state = JOB_ERROR;
        if (!g_error[0]) snprintf(g_error, sizeof(g_error), "更新任务失败 (exit=%d)", code);
    }
    pthread_mutex_unlock(&g_lock);
    free(wa);
    return NULL;
}

static bool peer_authorized(int fd)
{
    struct xucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &len) != 0) return false;
    if (cred.cr_uid == 0) return true;
    struct stat st;
    if (stat("/dev/console", &st) == 0 && cred.cr_uid == st.st_uid) return true;
    return cred.cr_uid >= 500;
}

static void send_status_json(int fd)
{
    char e_stage[128], e_ver[96], e_lat[96], e_prev[96], e_msg[512], e_err[512];
    pthread_mutex_lock(&g_lock);
    json_escape(g_stage, e_stage, sizeof(e_stage));
    json_escape(g_version, e_ver, sizeof(e_ver));
    json_escape(g_latest, e_lat, sizeof(e_lat));
    json_escape(g_prev_version, e_prev, sizeof(e_prev));
    json_escape(g_msg, e_msg, sizeof(e_msg));
    json_escape(g_error, e_err, sizeof(e_err));
    const char *st_str = (g_state == JOB_RUNNING) ? "running"
                       : (g_state == JOB_DONE) ? "done"
                       : (g_state == JOB_ERROR) ? "error"
                       : (g_state == JOB_CANCELLED) ? "cancelled" : "idle";
    char out[2048];
    int n = snprintf(out, sizeof(out),
        "{\"state\":\"%s\",\"job\":\"%s\",\"stage\":\"%s\",\"percent\":%d,"
        "\"done\":%lld,\"total\":%lld,\"bps\":%lld,"
        "\"version\":\"%s\",\"latest\":\"%s\",\"prev_version\":\"%s\","
        "\"ram_gb\":%d,\"has_prev\":%s,\"has_update\":%s,\"reboot_required\":%s,"
        "\"in_commit\":%s,\"msg\":\"%s\",\"error\":\"%s\"}\n",
        st_str, g_job_kind, e_stage, g_percent,
        g_done, g_total, g_bps,
        e_ver, e_lat, e_prev,
        g_ram_gb, g_has_prev ? "true" : "false", g_has_update ? "true" : "false",
        g_reboot_required ? "true" : "false", g_in_commit ? "true" : "false",
        e_msg, e_err);
    pthread_mutex_unlock(&g_lock);
    if (n > 0) (void)write(fd, out, (size_t)n);
}

static void start_worker(const char *cmd, const char *arg, int force)
{
    pthread_mutex_lock(&g_lock);
    if (g_state == JOB_RUNNING) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_state = JOB_RUNNING;
    snprintf(g_job_kind, sizeof(g_job_kind), "%s", cmd);
    snprintf(g_stage, sizeof(g_stage), "starting");
    g_percent = 0;
    g_done = 0;
    g_total = 0;
    g_bps = 0;
    g_cancel_req = 0;
    g_in_commit = 0;
    g_error[0] = '\0';
    g_msg[0] = '\0';
    pthread_mutex_unlock(&g_lock);

    WorkerArgs *wa = calloc(1, sizeof(*wa));
    if (!wa) return;
    snprintf(wa->cmd, sizeof(wa->cmd), "%s", cmd);
    if (arg) snprintf(wa->arg, sizeof(wa->arg), "%s", arg);
    wa->force = force;
    pthread_t th;
    if (pthread_create(&th, NULL, worker_main, wa) == 0) {
        pthread_detach(th);
    } else {
        free(wa);
        pthread_mutex_lock(&g_lock);
        g_state = JOB_ERROR;
        snprintf(g_error, sizeof(g_error), "无法创建后台线程");
        pthread_mutex_unlock(&g_lock);
    }
}

static bool arg_is_safe_ref(const char *arg)
{
    if (!arg || !arg[0] || arg[0] == '-') return false;
    bool valid_prefix = (arg[0] == '/' ||
                         strncmp(arg, "https://", 8) == 0 ||
                         strncmp(arg, "http://", 7) == 0);
    if (!valid_prefix) return false;
    for (const char *p = arg; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

static void handle_client(int cfd)
{
    if (!peer_authorized(cfd)) {
        const char *deny = "{\"state\":\"error\",\"error\":\"unauthorized\"}\n";
        (void)write(cfd, deny, strlen(deny));
        return;
    }
    char req[1536];
    ssize_t n = read(cfd, req, sizeof(req) - 1);
    if (n <= 0) return;
    req[n] = '\0';

    char cmd[32] = {0};
    char arg[1024] = {0};
    int force = 0;
    extract_json_str(req, "cmd", cmd, sizeof(cmd));
    extract_json_str(req, "arg", arg, sizeof(arg));
    extract_json_int(req, "force", &force);

    if (strcmp(cmd, "cancel") == 0) {
        pthread_mutex_lock(&g_lock);
        if (g_state == JOB_RUNNING && !g_in_commit) {
            g_cancel_req = 1;
            if (g_child_pid > 0) kill(g_child_pid, SIGTERM);
            if (g_handshake_fd >= 0) {
                char c = 'C';
                (void)write(g_handshake_fd, &c, 1);
                close(g_handshake_fd);
                g_handshake_fd = -1;
            }
        }
        pthread_mutex_unlock(&g_lock);
    } else if (strcmp(cmd, "refresh_status") == 0) {
        start_worker("status", NULL, 0);
    } else if (strcmp(cmd, "check") == 0 && arg_is_safe_ref(arg)) {
        start_worker("check", arg, 0);
    } else if (strcmp(cmd, "update_manifest") == 0 && arg_is_safe_ref(arg)) {
        start_worker("update_manifest", arg, force);
    } else if (strcmp(cmd, "update_file") == 0 && arg_is_safe_ref(arg)) {
        start_worker("update_file", arg, force);
    } else if (strcmp(cmd, "rollback") == 0) {
        start_worker("rollback", NULL, 0);
    }
    send_status_json(cfd);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    unlink(BALDUR_UPDATE_SOCK);

    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", BALDUR_UPDATE_SOCK);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) return 1;
    chmod(BALDUR_UPDATE_SOCK, 0666);
    if (listen(sfd, 16) != 0) return 1;

    // Warm up initial installed status in background
    start_worker("status", NULL, 0);

    for (;;) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        handle_client(cfd);
        close(cfd);
    }
    return 0;
}

/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

/*
 * ochv-agentd: Zero-kext macOS daemon for OC-HV Ring -1 watchdog & USB-NCM/Wi-Fi lease control.
 * Build: clang -O2 -Wall -Wextra -Werror macos/ochv_agentd.c -o build/ochv-agentd
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define OCHV_CPUID_LEAF       0x4F434856U
#define OCHV_HC_MAGIC         0x4F434856ULL
#define OCHV_HC_PING          1ULL
#define OCHV_HC_REBOOT        3ULL
#define OCHV_HC_WDT_ARM       5ULL
#define OCHV_HC_WDT_PET       6ULL
#define OCHV_HC_WDT_DISARM    7ULL
#define OCHV_HC_WDT_STATUS    8ULL

#define OCHV_CMD_REBOOT_WARM  0x10U
#define OCHV_CMD_REBOOT_COLD  0x11U
#define OCHV_CMD_REBOOT_ACPI  0x12U

static volatile sig_atomic_t g_stop = 0;
static sigjmp_buf g_ill_jmp;
static volatile sig_atomic_t g_in_vmcall = 0;

static void on_sigill(int sig) {
    (void)sig;
    if (g_in_vmcall) {
        g_in_vmcall = 0;
        siglongjmp(g_ill_jmp, 1);
    }
    _exit(128 + SIGILL);
}

static void on_term(int sig) {
    (void)sig;
    g_stop = 1;
}

static bool safe_vmcall(uint64_t cmd, uint64_t arg1, uint64_t arg2, uint64_t out4[4]) {
    struct sigaction sa, old_sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigill;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGILL, &sa, &old_sa);

    if (sigsetjmp(g_ill_jmp, 1) != 0) {
        sigaction(SIGILL, &old_sa, NULL);
        return false;
    }

    uint64_t rax = OCHV_HC_MAGIC, rcx = cmd, rdx = arg1, rbx = arg2;
    g_in_vmcall = 1;
    __asm__ volatile(
        "vmcall"
        : "+a"(rax), "+b"(rbx), "+c"(rcx), "+d"(rdx)
        :
        : "memory"
    );
    g_in_vmcall = 0;
    sigaction(SIGILL, &old_sa, NULL);

    if (out4) {
        out4[0] = rax;
        out4[1] = rbx;
        out4[2] = rcx;
        out4[3] = rdx;
    }
    return true;
}

static void read_cpuid_sig(uint32_t out[4]) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(OCHV_CPUID_LEAF), "c"(0));
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
}

static uint8_t parse_mode(const char *s) {
    if (!s || strcmp(s, "acpi") == 0) return OCHV_CMD_REBOOT_ACPI;
    if (strcmp(s, "cold") == 0) return OCHV_CMD_REBOOT_COLD;
    return OCHV_CMD_REBOOT_WARM;
}

static const char *mode_name(uint8_t m) {
    if (m == OCHV_CMD_REBOOT_ACPI) return "acpi";
    if (m == OCHV_CMD_REBOOT_COLD) return "cold";
    return "warm";
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static bool parse_u32_range(const char *s, uint32_t min_v, uint32_t max_v, uint32_t *out) {
    if (!s || s[0] < '0' || s[0] > '9') return false;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < min_v || v > max_v) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool parse_mode_strict(const char *s, uint8_t *out) {
    if (!s) return false;
    if (strcmp(s, "acpi") == 0) { *out = OCHV_CMD_REBOOT_ACPI; return true; }
    if (strcmp(s, "warm") == 0) { *out = OCHV_CMD_REBOOT_WARM; return true; }
    if (strcmp(s, "cold") == 0) { *out = OCHV_CMD_REBOOT_COLD; return true; }
    return false;
}

static bool ct_equal(const char *a, size_t alen, const char *b, size_t blen) {
    unsigned char diff = (alen == blen) ? 0U : 1U;
    size_t n = (alen < blen) ? alen : blen;
    for (size_t i = 0; i < n; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0U;
}

static bool load_token_file(const char *path, char *buf, size_t cap) {
    FILE *fp = fopen(path, "r");
    if (!fp) return false;
    size_t n = fread(buf, 1, cap - 1, fp);
    int extra = fgetc(fp);
    bool io_err = (ferror(fp) != 0);
    fclose(fp);
    if (io_err || extra != EOF) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        buf[--n] = '\0';
    }
    return n > 0;
}

static bool check_bearer_auth(const char *req, const char *token) {
    if (!token || token[0] == '\0') return true;
    const char *hdr_end = strstr(req, "\r\n\r\n");
    size_t hlen = hdr_end ? (size_t)(hdr_end - req) : strlen(req);
    const char *p = req;
    const char *end = req + hlen;
    const char *line = strstr(p, "\r\n");
    if (!line || line >= end) return false;
    p = line + 2;
    while (p < end) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol > end) eol = end;
        if ((size_t)(eol - p) >= 14U && strncasecmp(p, "Authorization:", 14) == 0) {
            const char *v = p + 14;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            if ((size_t)(eol - v) >= 7U && strncasecmp(v, "Bearer ", 7) == 0) {
                v += 7;
                return ct_equal(v, (size_t)(eol - v), token, strlen(token));
            }
            return false;
        }
        if (eol == end) break;
        p = eol + 2;
    }
    return false;
}

static bool parse_request_line(const char *req, char *method, size_t mcap,
                               char *path, size_t pcap, char *query, size_t qcap) {
    const char *eol = strstr(req, "\r\n");
    if (!eol) eol = req + strlen(req);
    const char *sp1 = memchr(req, ' ', (size_t)(eol - req));
    if (!sp1 || sp1 == req) return false;
    size_t mlen = (size_t)(sp1 - req);
    if (mlen >= mcap) return false;
    memcpy(method, req, mlen);
    method[mlen] = '\0';

    const char *t0 = sp1 + 1;
    const char *sp2 = memchr(t0, ' ', (size_t)(eol - t0));
    const char *t_end = sp2 ? sp2 : eol;
    const char *qm = memchr(t0, '?', (size_t)(t_end - t0));
    const char *p_end = qm ? qm : t_end;
    size_t plen = (size_t)(p_end - t0);
    if (plen == 0 || plen >= pcap) return false;
    memcpy(path, t0, plen);
    path[plen] = '\0';

    if (qm && qm + 1 < t_end) {
        size_t qlen = (size_t)(t_end - (qm + 1));
        if (qlen >= qcap) return false;
        memcpy(query, qm + 1, qlen);
        query[qlen] = '\0';
    } else {
        query[0] = '\0';
    }
    return true;
}

static bool query_get_param(const char *query, const char *key, char *val, size_t vcap) {
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t slen = amp ? (size_t)(amp - p) : strlen(p);
        if (slen >= klen + 1U && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = slen - klen - 1U;
            if (vlen >= vcap) {
                val[0] = '\0';
                return true;
            }
            memcpy(val, p + klen + 1U, vlen);
            val[vlen] = '\0';
            return true;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static int format_status_json(char *buf, size_t cap, bool lease_mode, int64_t lease_rem_ms) {
    uint64_t ping[4] = { 0 }, st[4] = { 0 };
    bool ok_p = safe_vmcall(OCHV_HC_PING, 0, 0, ping);
    bool ok_s = safe_vmcall(OCHV_HC_WDT_STATUS, 0, 0, st);
    if (!ok_p || !ok_s || ping[0] != 0x474E4F50ULL) {
        return snprintf(buf, cap, "{\"hv_active\":false}\n");
    }
    uint32_t armed = (uint32_t)(st[0] & 0xFFULL);
    uint8_t mode = (uint8_t)((st[0] >> 8) & 0xFFULL);
    uint32_t rem_ms = (uint32_t)st[1];
    uint32_t pets = (uint32_t)st[2];
    uint32_t n_ent = (uint32_t)(st[3] & 0xFFFFFFFFULL);
    uint32_t n_ext = (uint32_t)(st[3] >> 32);
    return snprintf(
        buf, cap,
        "{\"hv_active\":true,\"cpu\":%llu,\"preempt_exits\":%llu,\"total_exits\":%llu,"
        "\"wdt_armed\":%s,\"wdt_mode\":\"%s\",\"wdt_remaining_ms\":%u,\"wdt_pets\":%u,"
        "\"nested_entries\":%u,\"nested_exits\":%u,\"lease_mode\":%s,\"lease_remaining_ms\":%lld}\n",
        (unsigned long long)ping[1],
        (unsigned long long)ping[2],
        (unsigned long long)ping[3],
        armed ? "true" : "false",
        mode_name(mode),
        rem_ms,
        pets,
        n_ent,
        n_ext,
        lease_mode ? "true" : "false",
        (long long)(lease_rem_ms > 0 ? lease_rem_ms : 0)
    );
}

static void write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
}

static void send_http(int fd, int code, const char *status, const char *body) {
    char hdr[256];
    int blen = (int)strlen(body);
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
        code, status, blen
    );
    if (hlen > 0) {
        if ((size_t)hlen >= sizeof(hdr)) hlen = (int)sizeof(hdr) - 1;
        write_all(fd, hdr, (size_t)hlen);
    }
    if (blen > 0) {
        write_all(fd, body, (size_t)blen);
    }
}

static int run_serve(const char *bind_ip, int port, uint32_t wdt_sec, bool lease_mode,
                     uint32_t lease_sec, uint8_t mode, const char *token) {
    uint64_t out[4] = { 0 };
    if (!safe_vmcall(OCHV_HC_PING, 0, 0, out) || out[0] != 0x474E4F50ULL) {
        fprintf(stderr, "OC-HV Ring -1 hypervisor is not active (VMCALL unavailable).\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    struct in_addr bind_addr;
    if (inet_pton(AF_INET, bind_ip, &bind_addr) != 1) {
        fprintf(stderr, "Invalid --bind IPv4 address: %s\n", bind_ip);
        return 2;
    }
    if (strcmp(bind_ip, "127.0.0.1") != 0 && (!token || token[0] == '\0')) {
        fprintf(stderr, "WARNING: binding to %s without OCHV_TOKEN/--token-file; POST endpoints are unauthenticated.\n",
                bind_ip);
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr = bind_addr;
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(srv);
        return 1;
    }
    if (listen(srv, 8) < 0) {
        perror("listen");
        close(srv);
        return 1;
    }

    signal(SIGINT, on_term);
    signal(SIGTERM, on_term);

    safe_vmcall(OCHV_HC_WDT_ARM, (uint64_t)wdt_sec * 1000ULL, mode, out);
    uint64_t lease_deadline = now_ms() + (uint64_t)lease_sec * 2000ULL;
    uint64_t last_pet = now_ms();

    printf("ochv-agentd listening on %s:%d (wdt=%us mode=%s lease_mode=%s lease=%us auth=%s)\n",
           bind_ip, port, wdt_sec, mode_name(mode), lease_mode ? "on" : "off", lease_sec,
           (token && token[0]) ? "bearer" : "off");
    fflush(stdout);

    while (!g_stop) {
        uint64_t now = now_ms();
        int64_t lease_rem = (int64_t)(lease_deadline - now);

        if (now - last_pet >= 2000ULL) {
            if (!lease_mode || lease_rem > 0) {
                safe_vmcall(OCHV_HC_WDT_PET, 0, 0, out);
                last_pet = now;
            }
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv, &rfds);
        struct timeval tv = { 0, 250000 };
        int sel = select(srv + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0) continue;

        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;

        struct timeval rto = { 1, 0 };
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof(rto));
        setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &rto, sizeof(rto));

        char req[2048];
        size_t total = 0;
        while (total < sizeof(req) - 1) {
            ssize_t n = read(cli, req + total, sizeof(req) - 1 - total);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            total += (size_t)n;
            req[total] = '\0';
            if (strstr(req, "\r\n\r\n") != NULL) break;
        }
        if (total == 0) {
            close(cli);
            continue;
        }
        req[total] = '\0';

        char method[16], path[128], query[256];
        if (!parse_request_line(req, method, sizeof(method), path, sizeof(path), query, sizeof(query))) {
            send_http(cli, 400, "Bad Request", "{\"error\":\"bad_request\"}\n");
            close(cli);
            continue;
        }

        bool is_post = (strcmp(method, "POST") == 0);
        if (is_post && !check_bearer_auth(req, token)) {
            send_http(cli, 401, "Unauthorized", "{\"error\":\"unauthorized\"}\n");
            close(cli);
            continue;
        }

        char body[512];
        if (strcmp(method, "GET") == 0 && strcmp(path, "/status") == 0) {
            format_status_json(body, sizeof(body), lease_mode, lease_rem);
            send_http(cli, 200, "OK", body);
        } else if (is_post && strcmp(path, "/lease") == 0) {
            uint32_t sec = lease_sec;
            char qv[32];
            if (query_get_param(query, "sec", qv, sizeof(qv))) {
                if (!parse_u32_range(qv, 5U, 600U, &sec)) {
                    send_http(cli, 400, "Bad Request", "{\"error\":\"invalid_sec\"}\n");
                    close(cli);
                    continue;
                }
            }
            lease_deadline = now_ms() + (uint64_t)sec * 1000ULL;
            safe_vmcall(OCHV_HC_WDT_PET, 0, 0, out);
            last_pet = now_ms();
            snprintf(body, sizeof(body), "{\"ok\":true,\"lease_sec\":%u}\n", sec);
            send_http(cli, 200, "OK", body);
        } else if (is_post && strcmp(path, "/pet") == 0) {
            safe_vmcall(OCHV_HC_WDT_PET, 0, 0, out);
            last_pet = now_ms();
            snprintf(body, sizeof(body), "{\"ok\":true,\"remaining_ms\":%llu}\n",
                     (unsigned long long)out[1]);
            send_http(cli, 200, "OK", body);
        } else if (is_post && strcmp(path, "/disarm") == 0) {
            safe_vmcall(OCHV_HC_WDT_DISARM, 0, 0, out);
            snprintf(body, sizeof(body), "{\"ok\":true,\"wdt_armed\":false}\n");
            send_http(cli, 200, "OK", body);
        } else if (is_post && strcmp(path, "/force-reboot") == 0) {
            uint8_t rmode = mode;
            char qv[32];
            if (query_get_param(query, "mode", qv, sizeof(qv))) {
                if (!parse_mode_strict(qv, &rmode)) {
                    send_http(cli, 400, "Bad Request", "{\"error\":\"invalid_mode\"}\n");
                    close(cli);
                    continue;
                }
            }
            snprintf(body, sizeof(body), "{\"ok\":true,\"rebooting\":\"%s\"}\n", mode_name(rmode));
            send_http(cli, 200, "OK", body);
            close(cli);
            usleep(100000);
            safe_vmcall(OCHV_HC_REBOOT, 0, rmode, out);
            break;
        } else {
            send_http(cli, 404, "Not Found", "{\"error\":\"not_found\"}\n");
        }
        close(cli);
    }

    safe_vmcall(OCHV_HC_WDT_DISARM, 0, 0, out);
    close(srv);
    printf("ochv-agentd stopped (Ring -1 WDT disarmed).\n");
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s <command> [options]\n"
        "Commands:\n"
        "  ping\n"
        "  status\n"
        "  arm <seconds> [--mode acpi|warm|cold]\n"
        "  pet\n"
        "  disarm\n"
        "  boot-ok   (alias for disarm; called at end of macOS boot)\n"
        "  reboot [--mode acpi|warm|cold]\n"
        "  serve [--bind 127.0.0.1] [--port 17480] [--wdt-sec 20] [--lease-mode] [--lease-sec 25]\n"
        "        [--mode acpi|warm|cold] [--token-file <path>]  (or env OCHV_TOKEN)\n"
        "NVRAM switches (fallback GUID 7A4F4348-5600-4E56-9100-4F4348560001):\n"
        "  OcHvEnable=0|1             (default 0; FAT32 EFI\\OC\\ochv.enabled/ochv.once take precedence)\n"
        "  OcHvBootWdtSec=<0|15..600> (default 0; arms progress-bar watchdog in OcHv.efi)\n",
        prog
    );
}

static bool tcp_port_22_ready(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(22);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc == 0) {
        close(fd);
        return true;
    }
    if (errno != EINPROGRESS) {
        close(fd);
        return false;
    }
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv = { 0, 200000 };
    rc = select(fd + 1, NULL, &wfds, NULL, &tv);
    bool ok = false;
    if (rc > 0) {
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
            ok = true;
        }
    }
    close(fd);
    return ok;
}

static bool xegfx_boot_ready(void) {
    char ba[1024];
    memset(ba, 0, sizeof(ba));
    size_t blen = sizeof(ba) - 1U;
    if (sysctlbyname("kern.bootargs", ba, &blen, NULL, 0) == 0) {
        if (strstr(ba, "-xegfxoff") != NULL) {
            return true;
        }
    }
    int stage = 0;
    size_t slen = sizeof(stage);
    if (sysctlbyname("debug.xegfx_stage", &stage, &slen, NULL, 0) == 0) {
        return stage >= 7;
    }
    return true;
}

static bool windowserver_ready(void) {
    return system("/usr/bin/pgrep -qx WindowServer >/dev/null 2>&1") == 0;
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        usage(argv[0]);
        return (argc >= 2) ? 0 : 2;
    }

    const char *cmd = argv[1];
    uint64_t out[4] = { 0 };

    if (strcmp(cmd, "ping") == 0) {
        uint32_t sig[4] = { 0 };
        read_cpuid_sig(sig);
        if (!safe_vmcall(OCHV_HC_PING, 0, 0, out) || out[0] != 0x474E4F50ULL) {
            printf("OC-HV Ring -1 inactive (cpuid=0x%08x).\n", sig[0]);
            return 1;
        }
        printf("PONG cpuid=0x%08x cpu=%llu preempt=%llu total=%llu\n",
               sig[0], (unsigned long long)out[1],
               (unsigned long long)out[2], (unsigned long long)out[3]);
        return 0;
    }
    if (strcmp(cmd, "status") == 0) {
        char buf[512];
        format_status_json(buf, sizeof(buf), false, 0);
        fputs(buf, stdout);
        return strstr(buf, "\"hv_active\":true") ? 0 : 1;
    }
    if (strcmp(cmd, "arm") == 0 && argc >= 3) {
        uint32_t sec = 0;
        if (!parse_u32_range(argv[2], 1U, 600U, &sec)) {
            fprintf(stderr, "Invalid seconds (expected 1..600): %s\n", argv[2]);
            return 2;
        }
        uint8_t mode = OCHV_CMD_REBOOT_ACPI;
        for (int i = 3; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--mode") == 0) {
                if (!parse_mode_strict(argv[++i], &mode)) {
                    fprintf(stderr, "Invalid mode (expected acpi|warm|cold): %s\n", argv[i]);
                    return 2;
                }
            }
        }
        if (!safe_vmcall(OCHV_HC_WDT_ARM, (uint64_t)sec * 1000ULL, mode, out)) {
            fprintf(stderr, "OC-HV Ring -1 inactive.\n");
            return 1;
        }
        printf("WDT armed: %us (mode=%s)\n", sec, mode_name(mode));
        return 0;
    }
    if (strcmp(cmd, "pet") == 0) {
        if (!safe_vmcall(OCHV_HC_WDT_PET, 0, 0, out)) {
            fprintf(stderr, "OC-HV Ring -1 inactive.\n");
            return 1;
        }
        printf("WDT petted (remaining=%llums)\n", (unsigned long long)out[1]);
        return 0;
    }
    if (strcmp(cmd, "disarm") == 0) {
        if (!safe_vmcall(OCHV_HC_WDT_DISARM, 0, 0, out)) {
            fprintf(stderr, "OC-HV Ring -1 inactive.\n");
            return 1;
        }
        printf("WDT disarmed.\n");
        return 0;
    }
    if (strcmp(cmd, "boot-ok") == 0) {
        if (access("/etc/ochv.hold_boot_ok", F_OK) == 0) {
            printf("boot-ok: held by /etc/ochv.hold_boot_ok (waiting for remote SSH disarm)\n");
            return 0;
        }
        bool ready = false;
        for (int iter = 0; iter < 75; iter++) {
            bool ssh_up = tcp_port_22_ready();
            bool xe_ok = xegfx_boot_ready();
            bool ws_up = windowserver_ready();
            if (ws_up && xe_ok && (ssh_up || iter >= 35)) {
                sleep(8);
                if (windowserver_ready() && xegfx_boot_ready()) {
                    ready = true;
                    break;
                }
            }
            sleep(1);
        }
        if (!ready) {
            fprintf(stderr, "boot-ok: system not ready before timeout; leaving Ring -1 WDT armed.\n");
            return 1;
        }
        if (!safe_vmcall(OCHV_HC_WDT_DISARM, 0, 0, out)) {
            fprintf(stderr, "OC-HV Ring -1 inactive.\n");
            return 1;
        }
        printf("Boot OK: Ring -1 boot watchdog disarmed after readiness check.\n");
        return 0;
    }
    if (strcmp(cmd, "reboot") == 0) {
        uint8_t mode = OCHV_CMD_REBOOT_ACPI;
        for (int i = 2; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--mode") == 0) mode = parse_mode(argv[++i]);
        }
        if (!safe_vmcall(OCHV_HC_REBOOT, 0, mode, out)) {
            fprintf(stderr, "OC-HV Ring -1 inactive.\n");
            return 1;
        }
        return 0;
    }
    if (strcmp(cmd, "serve") == 0) {
        const char *bind_ip = "127.0.0.1";
        uint32_t port = 17480U;
        uint32_t wdt_sec = 20U;
        uint32_t lease_sec = 25U;
        bool lease_mode = false;
        uint8_t mode = OCHV_CMD_REBOOT_ACPI;
        const char *token_file = NULL;
        char token_buf[256];
        token_buf[0] = '\0';
        const char *token = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
                bind_ip = argv[++i];
            } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
                if (!parse_u32_range(argv[++i], 1U, 65535U, &port)) {
                    fprintf(stderr, "Invalid --port (expected 1..65535): %s\n", argv[i]);
                    return 2;
                }
            } else if (strcmp(argv[i], "--wdt-sec") == 0 && i + 1 < argc) {
                if (!parse_u32_range(argv[++i], 1U, 600U, &wdt_sec)) {
                    fprintf(stderr, "Invalid --wdt-sec (expected 1..600): %s\n", argv[i]);
                    return 2;
                }
            } else if (strcmp(argv[i], "--lease-sec") == 0 && i + 1 < argc) {
                if (!parse_u32_range(argv[++i], 5U, 600U, &lease_sec)) {
                    fprintf(stderr, "Invalid --lease-sec (expected 5..600): %s\n", argv[i]);
                    return 2;
                }
            } else if (strcmp(argv[i], "--lease-mode") == 0) {
                lease_mode = true;
            } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
                if (!parse_mode_strict(argv[++i], &mode)) {
                    fprintf(stderr, "Invalid --mode (expected acpi|warm|cold): %s\n", argv[i]);
                    return 2;
                }
            } else if (strcmp(argv[i], "--token-file") == 0 && i + 1 < argc) {
                token_file = argv[++i];
            } else {
                fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
                usage(argv[0]);
                return 2;
            }
        }
        if (token_file) {
            if (!load_token_file(token_file, token_buf, sizeof(token_buf))) {
                fprintf(stderr, "Failed to read non-empty token from %s\n", token_file);
                return 2;
            }
            token = token_buf;
        } else {
            const char *env_tok = getenv("OCHV_TOKEN");
            if (env_tok && env_tok[0] != '\0') token = env_tok;
        }
        return run_serve(bind_ip, (int)port, wdt_sec, lease_mode, lease_sec, mode, token);
    }

    usage(argv[0]);
    return 2;
}

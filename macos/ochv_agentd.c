/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

/*
 * ochv-agentd: Zero-kext macOS daemon for OC-HV Ring -1 watchdog & USB-NCM/Wi-Fi lease control.
 * Build: clang -O2 -Wall -Wextra -Werror macos/ochv_agentd.c -o build/ochv-agentd
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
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

static void send_http(int fd, int code, const char *status, const char *body) {
    char hdr[256];
    int blen = (int)strlen(body);
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
        code, status, blen
    );
    (void)write(fd, hdr, (size_t)hlen);
    (void)write(fd, body, (size_t)blen);
}

static int run_serve(int port, uint32_t wdt_sec, bool lease_mode, uint32_t lease_sec, uint8_t mode) {
    uint64_t out[4] = { 0 };
    if (!safe_vmcall(OCHV_HC_PING, 0, 0, out) || out[0] != 0x474E4F50ULL) {
        fprintf(stderr, "OC-HV Ring -1 hypervisor is not active (VMCALL unavailable).\n");
        return 1;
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
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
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
    uint64_t lease_deadline = now_ms() + (uint64_t)(lease_sec * 2U) * 1000ULL;
    uint64_t last_pet = now_ms();

    printf("ochv-agentd listening on 0.0.0.0:%d (wdt=%us mode=%s lease_mode=%s lease=%us)\n",
           port, wdt_sec, mode_name(mode), lease_mode ? "on" : "off", lease_sec);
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

        char req[1024];
        ssize_t n = read(cli, req, sizeof(req) - 1);
        if (n <= 0) {
            close(cli);
            continue;
        }
        req[n] = '\0';

        char body[512];
        if (strncmp(req, "GET /status", 11) == 0) {
            format_status_json(body, sizeof(body), lease_mode, lease_rem);
            send_http(cli, 200, "OK", body);
        } else if (strncmp(req, "POST /lease", 11) == 0) {
            uint32_t sec = lease_sec;
            const char *q = strstr(req, "sec=");
            if (q) {
                int v = atoi(q + 4);
                if (v >= 5 && v <= 600) sec = (uint32_t)v;
            }
            lease_deadline = now_ms() + (uint64_t)sec * 1000ULL;
            safe_vmcall(OCHV_HC_WDT_PET, 0, 0, out);
            last_pet = now_ms();
            snprintf(body, sizeof(body), "{\"ok\":true,\"lease_sec\":%u}\n", sec);
            send_http(cli, 200, "OK", body);
        } else if (strncmp(req, "POST /pet", 9) == 0) {
            safe_vmcall(OCHV_HC_WDT_PET, 0, 0, out);
            last_pet = now_ms();
            snprintf(body, sizeof(body), "{\"ok\":true,\"remaining_ms\":%llu}\n",
                     (unsigned long long)out[1]);
            send_http(cli, 200, "OK", body);
        } else if (strncmp(req, "POST /disarm", 12) == 0) {
            safe_vmcall(OCHV_HC_WDT_DISARM, 0, 0, out);
            snprintf(body, sizeof(body), "{\"ok\":true,\"wdt_armed\":false}\n");
            send_http(cli, 200, "OK", body);
        } else if (strncmp(req, "POST /force-reboot", 18) == 0) {
            uint8_t rmode = mode;
            const char *mq = strstr(req, "mode=");
            if (mq) {
                if (strncmp(mq + 5, "cold", 4) == 0) rmode = OCHV_CMD_REBOOT_COLD;
                else if (strncmp(mq + 5, "warm", 4) == 0) rmode = OCHV_CMD_REBOOT_WARM;
                else if (strncmp(mq + 5, "acpi", 4) == 0) rmode = OCHV_CMD_REBOOT_ACPI;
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
        "  serve [--port 17480] [--wdt-sec 20] [--lease-mode] [--lease-sec 25] [--mode acpi|warm|cold]\n"
        "NVRAM switches (GUID 7A4F4348-5600-4E56-9100-4F4348560001):\n"
        "  OcHvEnable=0|1          (default 1; 0 skips Ring -1 completely)\n"
        "  OcHvBootWdtSec=<0|15..600> (default 0; arms progress-bar watchdog in OcHv.efi)\n",
        prog
    );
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
        uint32_t sec = (uint32_t)atoi(argv[2]);
        uint8_t mode = OCHV_CMD_REBOOT_ACPI;
        for (int i = 3; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--mode") == 0) mode = parse_mode(argv[++i]);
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
    if (strcmp(cmd, "disarm") == 0 || strcmp(cmd, "boot-ok") == 0) {
        if (!safe_vmcall(OCHV_HC_WDT_DISARM, 0, 0, out)) {
            fprintf(stderr, "OC-HV Ring -1 inactive.\n");
            return 1;
        }
        if (strcmp(cmd, "boot-ok") == 0) {
            printf("Boot OK: Ring -1 boot watchdog disarmed.\n");
        } else {
            printf("WDT disarmed.\n");
        }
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
        int port = 17480;
        uint32_t wdt_sec = 20;
        uint32_t lease_sec = 25;
        bool lease_mode = false;
        uint8_t mode = OCHV_CMD_REBOOT_ACPI;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
            else if (strcmp(argv[i], "--wdt-sec") == 0 && i + 1 < argc) wdt_sec = (uint32_t)atoi(argv[++i]);
            else if (strcmp(argv[i], "--lease-sec") == 0 && i + 1 < argc) lease_sec = (uint32_t)atoi(argv[++i]);
            else if (strcmp(argv[i], "--lease-mode") == 0) lease_mode = true;
            else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) mode = parse_mode(argv[++i]);
        }
        return run_serve(port, wdt_sec, lease_mode, lease_sec, mode);
    }

    usage(argv[0]);
    return 2;
}

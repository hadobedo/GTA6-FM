// PS5-Radio: start the speaker service.
// Sends the embedded service ELF to the HEN loader (port 9021) as a standalone process.
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "svc_inject.h"

extern uint8_t vr_svc_elf_start[];
extern uint8_t vr_svc_elf_end[];
__asm__(".section .rodata\n"
        ".global vr_svc_elf_start\n"
        ".global vr_svc_elf_end\n"
        ".type   vr_svc_elf_start, @object\n"
        ".type   vr_svc_elf_end, @object\n"
        ".align  16\n"
        "vr_svc_elf_start:\n"
        ".incbin \"" VR_SVC_ELF "\"\n"
        "vr_svc_elf_end:\n"
        ".previous\n");

struct vr_hdr { char magic[4]; uint8_t type, flags; uint16_t reserved; uint32_t seq; };

int vr_service_alive(int wait_ms) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 0;
    struct timeval tv = {.tv_sec = 0, .tv_usec = 100 * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(9110);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct vr_hdr p = {{'V', 'R', 'A', 'D'}, 4, 0, 0, 0};
    int ok = 0;
    for (int t = 0; t < wait_ms / 100 && !ok; t++) {
        sendto(s, &p, sizeof p, 0, (struct sockaddr *)&to, sizeof to);
        char r[64];
        ssize_t n = recv(s, r, sizeof r - 1, 0);
        if (n > 4 && !memcmp(r, "PONG", 4)) ok = 1;
    }
    close(s);
    return ok;
}

static int to_loader(const uint8_t *b, size_t n) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(9021);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
    size_t off = 0;
    while (off < n) { ssize_t k = write(s, b + off, n - off); if (k <= 0) break; off += (size_t)k; }
    close(s);
    return off == n ? 0 : -1;
}

static void quit_old_service(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(9110);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct vr_hdr q = {{'V', 'R', 'A', 'D'}, 9, 0, 0, 1};
    sendto(s, &q, sizeof q, 0, (struct sockaddr *)&to, sizeof to);
    close(s);
}

static void kill_old_svc(void (*log)(const char *)) {
    int pid = 0;
    FILE *f = fopen("/data/gta6-fm/svc.pid", "r");
    if (f) { fscanf(f, "%d", &pid); fclose(f); }
    if (pid > 0 && kill(pid, 0) == 0) {
        char m[80]; snprintf(m, sizeof m, "killing old svc pid %d", pid);
        if (log) log(m);
        kill(pid, 9);
        for (int i = 0; i < 20; i++) {
            usleep(200000);
            if (kill(pid, 0) != 0) break;
            kill(pid, 9);
        }
    }
    unlink("/data/gta6-fm/svc.pid");
}

int vr_inject_service(void (*log)(const char *)) {
    kill_old_svc(log);
    if (vr_service_alive(300)) {
        if (log) log("old speaker service found, sending QUIT");
        quit_old_service();
        usleep(2000000);
        kill_old_svc(log);
    }
    size_t sz = (size_t)(vr_svc_elf_end - vr_svc_elf_start);
    for (int attempt = 0; attempt < 2; attempt++) {
        char m[96];
        snprintf(m, sizeof m, "starting speaker service via loader (%zu bytes, attempt %d)", sz, attempt + 1);
        if (log) log(m);
        if (to_loader(vr_svc_elf_start, sz)) {
            if (log) log("loader not reachable");
            if (attempt == 1) return -1;
            usleep(1000000);
            continue;
        }
        if (log) log("service ELF sent to loader");
        for (int i = 0; i < 30; i++) {
            if (vr_service_alive(200)) {
                if (log) log("speaker service started");
                return 2;
            }
        }
        if (attempt == 0) {
            if (log) log("service sent but no PONG, retrying...");
            quit_old_service();
            usleep(1000000);
        }
    }
    if (log) log("service sent but no PONG after retries (continuing anyway)");
    return 2;
}

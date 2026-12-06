// VI-Patch radio: put the speaker service into SceShellUI (OnionHEN Inject_Toolbox route),
// unless a copy already answers PING on 127.0.0.1:9110.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "onion/proc_query.h"
#include "vr_inject.h"

extern bool Inject_Toolbox(int pid, uint8_t *elf);

extern uint8_t vr_svc_elf_start[];
__asm__(".section .rodata\n"
        ".global vr_svc_elf_start\n"
        ".type   vr_svc_elf_start, @object\n"
        ".align  16\n"
        "vr_svc_elf_start:\n"
        ".incbin \"" VR_SVC_ELF "\"\n"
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

// 1 = already running, 2 = injected now, <0 = failed
int vr_inject_service(void (*log)(const char *)) {
    if (vr_service_alive(300)) { if (log) log("speaker service already running"); return 1; }
    pid_t shellui = onion_find_pid("SceShellUI");
    char m[96];
    snprintf(m, sizeof m, "SceShellUI pid %d", (int)shellui);
    if (log) log(m);
    if (shellui <= 0) return -1;
    bool ok = Inject_Toolbox((int)shellui, vr_svc_elf_start);
    if (log) log(ok ? "Inject_Toolbox -> SUCCESS" : "Inject_Toolbox -> FAILED");
    if (!ok) return -2;
    for (int i = 0; i < 30; i++) if (vr_service_alive(200)) return 2;   // up to ~6 s for its start-up
    if (log) log("service injected but no PONG yet");
    return 2;
}

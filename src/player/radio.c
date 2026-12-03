// GTA6-FM: internet radio & local music player for GTA VI on jailbroken PS5.
// Integrates with the game's radio wheel as a "Custom" station.
//   music:    /data/gta6-fm/  and  /mnt/usb0..7/radio/
//   stations: /data/gta6-fm/stations.txt  (Name=http://host:port/path)
//   settings: /data/gta6-fm/radio.txt     (mode=car|always, shuffle=1, volume=35)
//   control:  UDP 0.0.0.0:9112 or /data/gta6-fm/cmd.txt:
//             next | prev | pause | resume | stop | vol N | mode car|always | diag | status
//   log:      /data/gta6-fm/radio.log
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "decoders.h"
#include "stream.h"
#include "game.h"
#include "../svc/svc_inject.h"

#define DIR_      "/data/gta6-fm"
#define LOCK_PORT 9118
#define MAXT      4096
#define CHUNK     2048
#define PKT       512
#define HIGH      (48000 * 8 / 10)

int sceKernelSendNotificationRequest(int, void *, size_t, int);

struct vr_hdr { char magic[4]; uint8_t type, flags; uint16_t reserved; uint32_t seq; };

static FILE *g_log;
static int g_sock = -1, g_logsock = -1;
static struct sockaddr_in g_to;
static uint32_t g_seq;

static void L(const char *fmt, ...) {
    if (!g_log) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(g_log, "[%ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}
static void Ls(const char *s) { L("%s", s); }

static void notify(const char *fmt, ...) {
    char msg[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(msg, sizeof msg, fmt, a);
    va_end(a);
    struct __attribute__((packed)) {
        int32_t f[11];
        uint8_t use_icon;
        char message[1024];
        char icon[1024];
        char pad[1027];
    } req;
    _Static_assert(sizeof(req) == 0xc30, "");
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
    L("NOTE %s", msg);
}
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void pkt(uint8_t type, const void *data, int bytes) {
    static uint8_t b[sizeof(struct vr_hdr) + PKT * 4];
    struct vr_hdr h = {{'V', 'R', 'A', 'D'}, type, 0, 0, g_seq++};
    memcpy(b, &h, sizeof h);
    if (bytes) memcpy(b + sizeof h, data, bytes);
    sendto(g_sock, b, sizeof h + bytes, 0, (struct sockaddr *)&g_to, sizeof g_to);
}
static void pkt_begin(pid_t game_pid) {
    static uint8_t b[sizeof(struct vr_hdr)];
    struct vr_hdr h = {{'V', 'R', 'A', 'D'}, 1, 0, 0, (uint32_t)game_pid};
    memcpy(b, &h, sizeof h);
    sendto(g_sock, b, sizeof h, 0, (struct sockaddr *)&g_to, sizeof g_to);
}
static void set_volume(int v) { uint32_t u = v < 0 ? 0 : v > 100 ? 100 : (uint32_t)v; pkt(5, &u, 4); }
static void write_nowplaying(const char *name) {
    FILE *f = fopen(DIR_ "/nowplaying.txt", "w");
    if (f) { fprintf(f, "%.30s", name); fclose(f); }
    char buf[64];
    memset(buf, 0, sizeof buf);
    snprintf(buf, sizeof buf, "%.63s", name);
    pkt(10, buf, 64);
}

static long ping(void) {
    pkt(4, NULL, 0);
    char r[64];
    ssize_t n = recv(g_sock, r, sizeof r - 1, 0);
    if (n <= 4 || memcmp(r, "PONG", 4)) return -1;
    r[n] = 0;
    return strtol(r + 5, NULL, 10);
}
static void drain_service_log(void) {
    char b[600];
    ssize_t n;
    while (g_logsock >= 0 && (n = recv(g_logsock, b, sizeof b - 1, MSG_DONTWAIT)) > 0) {
        b[n] = 0;
        if (n && b[n - 1] == '\n') b[n - 1] = 0;
        L("%s", b);
    }
}

// ---------------- settings + playlist ----------------
static int g_shuffle = 1, g_volume = 35, g_mode_car = 1;
static int g_user_pause;
static void load_settings(void) {
    FILE *f = fopen(DIR_ "/radio.txt", "r");
    if (!f) {
        if ((f = fopen(DIR_ "/radio.txt", "w"))) {
            fprintf(f, "# GTA6-FM settings.\n"
                       "# Put music (mp3/flac/wav/ogg) in /data/gta6-fm/ or USB:/radio/\n"
                       "# Add stations in /data/gta6-fm/stations.txt\n"
                       "# mode=car: only in vehicles, mode=always: everywhere\n"
                       "mode=car\n"
                       "shuffle=1\n"
                       "volume=35\n"
                       "# autostart=0: wait for Custom station in wheel; 1: play right away\n"
                       "autostart=0\n");
            fclose(f);
        }
        return;
    }
    char l[128];
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "shuffle=", 8)) g_shuffle = atoi(l + 8) != 0;
        else if (!strncmp(l, "volume=", 7)) g_volume = atoi(l + 7);
        else if (!strncmp(l, "mode=", 5)) g_mode_car = strncmp(l + 5, "always", 6) != 0;
        else if (!strncmp(l, "autostart=", 10)) (void)0; /* GTA6-FM always autoplays */
    }
    fclose(f);
}
static char *g_tracks[MAXT];
static int g_nt;
static void scan(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_nt < MAXT) {
        if (e->d_name[0] == '.' || !vr_is_audio(e->d_name)) continue;
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        g_tracks[g_nt++] = strdup(p);
    }
    closedir(d);
}
static void load_stations(void) {
    FILE *f = fopen(DIR_ "/stations.txt", "r");
    if (!f) {
        if ((f = fopen(DIR_ "/stations.txt", "w"))) {
            fprintf(f, "# GTA6-FM internet radio stations.\n"
                       "# One per line: Station Name=http://host:port/path\n"
                       "# Lines starting with # are ignored.\n"
                       "# HTTP only - HTTPS will not work.\n#\n"
                       "THE LYNX CLASSIC ROCK=http://rock-lynxradio.radioca.st/stream\n"
                       "90s90s Hits=http://streams.90s90s.de/pop/mp3-192/streams.90s90s.de/\n"
                       "101 SMOOTH JAZZ=http://jking.cdnstream1.com/b22139_128mp3\n"
                       "Bassdrive DnB=http://bassdrive.radioca.st:8702/\n"
                       "Radio 105=http://icecast.unitedradio.it/Radio105.mp3\n"
                       "Nightwave Plaza=http://radio.plaza.one/mp3\n"
                       "Hard Rock Heaven=http://hydra.cdnstream.com/1521_128\n"
                       "Your Classical Relax=http://relax.stream.publicradio.org/relax.mp3\n");
            fclose(f);
        }
        return;
    }
    char l[512];
    while (fgets(l, sizeof l, f) && g_nt < MAXT) {
        size_t len = strlen(l);
        while (len && (l[len - 1] == '\n' || l[len - 1] == '\r')) l[--len] = 0;
        if (!len || l[0] == '#') continue;
        char *url = strstr(l, "http://");
        if (!url) url = strstr(l, "https://");
        if (!url) continue;
        char *eq = strchr(l, '=');
        if (eq && eq < url) {
            g_tracks[g_nt++] = strdup(l);
        } else {
            g_tracks[g_nt++] = strdup(url);
        }
    }
    fclose(f);
}
static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static const char *url_of(const char *track) {
    const char *url = strstr(track, "http://");
    if (!url) url = strstr(track, "https://");
    if (!url) return track;
    char *eq = strchr(track, '=');
    if (eq && eq < url) return eq + 1;
    return url;
}
static const char *title_of(const char *p, char *out, size_t n) {
    const char *url = strstr(p, "http://");
    if (!url) url = strstr(p, "https://");
    char *eq = strchr(p, '=');
    if (eq && url && eq < url) {
        size_t nlen = (size_t)(eq - p);
        if (nlen >= n) nlen = n - 1;
        memcpy(out, p, nlen);
        out[nlen] = 0;
        return out;
    }
    const char *b = strrchr(p, '/');
    snprintf(out, n, "%s", b ? b + 1 : p);
    char *dot = strrchr(out, '.');
    if (dot) *dot = 0;
    return out;
}

// ---------------- commands ----------------
enum { C_NONE, C_NEXT, C_PREV, C_STOP };
static int g_paused;
static int g_auto_pause;
static int g_custom_active;
static int g_inveh = -1;
static char g_title[256];
static double g_start_time;
static int g_tracks_played;
static int g_stream_errors;
static int g_decode_errors;
static int g_svc_lost;
static int g_game_ok;
static double g_gpoll, g_vpoll;
static void apply_pause(void) {
    int eff = g_user_pause || g_auto_pause;
    if (eff == g_paused) return;
    g_paused = eff;
    L("apply_pause: %s (user=%d auto=%d)", eff ? "PAUSE" : "RESUME", g_user_pause, g_auto_pause);
    pkt(eff ? 6 : 7, NULL, 0);
    if (eff) {
        char empty[64] = {0};
        pkt(10, empty, 64);
        game_update_name(NULL);
    } else if (g_title[0]) {
        write_nowplaying(g_title);
        game_update_name(g_title);
    }
}
static void apply_mode(void) {
    if (g_game_ok) {
        int c = game_poll_custom();
        g_custom_active = c == 1;
        if (c == 0) {
            g_auto_pause = 1;
        } else if (c == 1) {
            g_auto_pause = g_mode_car && g_inveh != 1;
        } else {
            g_auto_pause = g_mode_car;
        }
    } else {
        g_auto_pause = g_mode_car && g_inveh != 1;
    }
    apply_pause();
}
static double g_readd_t;
static int poll_game(void) {
    double t = now_s();
    if (t - g_gpoll < 0.25) return C_NONE;
    g_gpoll = t;
    if (g_game_ok && t - g_vpoll >= 0.25) {
        g_vpoll = t;
        int v = game_in_vehicle();
        if (v >= 0 && v != g_inveh) { L("vehicle: %s", v ? "in" : "out"); g_inveh = v; }
    }
    int was_custom = g_custom_active;
    apply_mode();
    if (g_custom_active && !was_custom) {
        L("Custom station selected -> resume");
        notify("Custom radio playing");
    } else if (!g_custom_active && was_custom) {
        L("Custom station deselected -> pause");
    }
    if (g_game_ok && g_custom_active) {
        game_update_name(g_title);
        int pad = game_poll_pad();
        if (pad == 1) return C_NEXT;
        if (pad == -1) return C_PREV;
    }
    if (g_game_ok && t - g_readd_t >= 10.0) {
        g_readd_t = t;
        if (game_check_readd()) {
            for (int retry = 0; retry < 15; retry++) {
                if (game_add_custom() == 0) break;
                usleep(2000000);
            }
        }
    }
    return C_NONE;
}
static double g_cmd_t;
static int g_ctl = -1;
static int g_cur;
static int do_cmd(const char *c) {
    if (!strncmp(c, "mode", 4)) {
        const char *m = c + 4; while (*m == ' ') m++;
        g_mode_car = strncmp(m, "always", 6) != 0;
        apply_mode();
        notify("mode: %s", g_mode_car ? "in vehicles" : "everywhere");
        return C_NONE;
    }
    if (!strncmp(c, "next", 4)) return C_NEXT;
    if (!strncmp(c, "prev", 4)) return C_PREV;
    if (!strncmp(c, "stop", 4)) return C_STOP;
    if (!strncmp(c, "pause", 5)) { g_user_pause = 1; apply_pause(); notify("paused"); }
    else if (!strncmp(c, "resume", 6)) {
        g_user_pause = 0; g_auto_pause = 0; g_mode_car = 0;
        g_paused = 0; pkt(7, NULL, 0);
        notify("playing (always-on)");
    }
    else if (!strncmp(c, "vol", 3)) { g_volume = atoi(c + 3); set_volume(g_volume); notify("volume %d", g_volume); }
    return C_NONE;
}
static void do_diag(struct sockaddr_in *from, socklen_t fl) {
    long svc_q = ping();
    double up = now_s() - g_start_time;
    int ns = 0;
    for (int j = 0; j < g_nt; j++)
        if (vr_is_stream(url_of(g_tracks[j]))) ns++;
    char d[2048];
    int n = snprintf(d, sizeof d,
        "=== GTA6-FM diag ===\n"
        "uptime: %.0fs\n"
        "state: %s (user_pause=%d auto_pause=%d)\n"
        "mode: %s\n"
        "track: %d/%d  \"%s\"\n"
        "playlist: %d total (%d local, %d streams), shuffle=%d\n"
        "volume: %d\n"
        "game: pid %d, vehicle=%s, custom=%s, caves=%s\n"
        "svc ping: %s (buf=%ld frames)\n"
        "tracks played: %d\n"
        "stream errors: %d\n"
        "decode errors: %d\n"
        "svc lost count: %d\n",
        up,
        g_paused ? "paused" : "playing", g_user_pause, g_auto_pause,
        g_mode_car ? "car" : "always",
        g_cur + 1, g_nt, g_title,
        g_nt, g_nt - ns, ns, g_shuffle,
        g_volume,
        (int)game_get_pid(),
        g_inveh == 1 ? "yes" : g_inveh == 0 ? "no" : "unknown",
        g_custom_active ? "ACTIVE" : "no",
        g_game_ok ? "installed" : "none",
        svc_q >= 0 ? "OK" : "FAIL", svc_q,
        g_tracks_played,
        g_stream_errors,
        g_decode_errors,
        g_svc_lost);
    sendto(g_ctl, d, n, 0, (struct sockaddr *)from, fl);
    L("diag requested, replied %d bytes", n);
}
static int poll_cmd(void) {
    int r = C_NONE;
    char c[128];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n;
    while (r == C_NONE && g_ctl >= 0 && (n = recvfrom(g_ctl, c, sizeof c - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &fl)) > 0) {
        c[n] = 0;
        while (n && (c[n - 1] == '\n' || c[n - 1] == '\r')) c[--n] = 0;
        L("ctl: %s", c);
        if (!strncmp(c, "status", 6)) {
            char a[400];
            int m = snprintf(a, sizeof a, "%s %d/%d vol %d mode %s %s",
                             g_paused ? "paused" : "playing", g_cur + 1, g_nt,
                             g_volume, g_mode_car ? "car" : "always", g_title);
            sendto(g_ctl, a, m, 0, (struct sockaddr *)&from, fl);
            continue;
        }
        if (!strncmp(c, "diag", 4)) {
            do_diag(&from, fl);
            continue;
        }
        r = do_cmd(c);
    }
    if (r != C_NONE || now_s() - g_cmd_t < 0.5) return r;
    g_cmd_t = now_s();
    drain_service_log();
    FILE *f = fopen(DIR_ "/cmd.txt", "r");
    if (!f) return C_NONE;
    if (!fgets(c, sizeof c, f)) c[0] = 0;
    fclose(f);
    unlink(DIR_ "/cmd.txt");
    return do_cmd(c);
}

static int wait_room(void) {
    for (;;) {
        int c = poll_cmd();
        if (!c) c = poll_game();
        if (c) return c;
        if (g_paused) { usleep(20000); continue; }
        long q = ping();
        if (q < 0) {
            g_svc_lost++;
            if (g_svc_lost <= 3 || (g_svc_lost % 100) == 0)
                L("ping failed (svc_lost=%d)", g_svc_lost);
            return C_NONE;
        }
        if (q < HIGH) return C_NONE;
        usleep(20000);
    }
}

static int play(const char *path) {
    unsigned rate = 0, ch = 0;
    vr_dec *d = vr_open(path, &rate, &ch);
    if (!d) {
        L("cannot open %s", path);
        g_decode_errors++;
        usleep(500000);
        int pending = poll_cmd();
        return pending ? pending : C_NEXT;
    }
    g_tracks_played++;
    title_of(path, g_title, sizeof g_title);
    if (!g_paused)
        write_nowplaying(g_title);
    L("playing %s (%u Hz, %u ch)", path, rate, ch);
    static int16_t in[CHUNK * 8];
    static int16_t src[(CHUNK + 1) * 2];
    static int16_t out[PKT * 2];
    double step = rate / 48000.0, pos = 0;
    int k = 0, have_last = 0, cmd = C_NONE;
    for (;;) {
        long got = vr_read(d, in, CHUNK);
        if (got <= 0) break;
        if (!have_last) { src[0] = 0; src[1] = 0; }
        for (long i = 0; i < got; i++) {
            int l = in[i * ch], r = ch > 1 ? in[i * ch + 1] : l;
            src[2 * (i + 1)] = (int16_t)l;
            src[2 * (i + 1) + 1] = (int16_t)r;
        }
        if (!have_last) { src[0] = src[2]; src[1] = src[3]; have_last = 1; }
        for (; pos < (double)got; pos += step) {
            int i = (int)pos;
            double f = pos - i;
            out[2 * k] = (int16_t)((1 - f) * src[2 * i] + f * src[2 * i + 2]);
            out[2 * k + 1] = (int16_t)((1 - f) * src[2 * i + 1] + f * src[2 * i + 3]);
            if (++k == PKT) {
                if ((cmd = wait_room())) goto done;
                pkt(2, out, PKT * 4);
                k = 0;
            }
        }
        pos -= (double)got;
        src[0] = src[2 * got];
        src[1] = src[2 * got + 1];
    }
    if (k) pkt(2, out, k * 4);
done:
    vr_close(d);
    return cmd;
}

static int play_stream(const char *url) {
    unsigned rate = 0, ch = 0;
    char stitle[256];
    vr_stream *s = vr_stream_open(url, &rate, &ch, stitle, sizeof stitle);
    if (!s) {
        L("cannot open stream %s", url);
        g_stream_errors++;
        usleep(500000);
        int pending = poll_cmd();
        return pending ? pending : C_NEXT;
    }
    g_tracks_played++;
    if (!g_title[0])
        snprintf(g_title, sizeof g_title, "%s", stitle);
    if (!g_paused)
        write_nowplaying(g_title);
    L("streaming %s (%u Hz, %u ch)", url, rate, ch);
    static int16_t in[CHUNK * 8];
    static int16_t src[(CHUNK + 1) * 2];
    static int16_t out[PKT * 2];
    double step = rate / 48000.0, pos = 0;
    int k = 0, have_last = 0, cmd = C_NONE;
    int title_cnt = 0;
    for (;;) {
        long got = vr_stream_read(s, in, CHUNK);
        if (got <= 0) break;
        if (!have_last) { src[0] = 0; src[1] = 0; }
        for (long i = 0; i < got; i++) {
            int l = in[i * ch], r = ch > 1 ? in[i * ch + 1] : l;
            src[2 * (i + 1)] = (int16_t)l;
            src[2 * (i + 1) + 1] = (int16_t)r;
        }
        if (!have_last) { src[0] = src[2]; src[1] = src[3]; have_last = 1; }
        for (; pos < (double)got; pos += step) {
            int i = (int)pos;
            double f = pos - i;
            out[2 * k] = (int16_t)((1 - f) * src[2 * i] + f * src[2 * i + 2]);
            out[2 * k + 1] = (int16_t)((1 - f) * src[2 * i + 1] + f * src[2 * i + 3]);
            if (++k == PKT) {
                if ((cmd = wait_room())) goto done;
                pkt(2, out, PKT * 4);
                k = 0;
            }
        }
        pos -= (double)got;
        src[0] = src[2 * got];
        src[1] = src[2 * got + 1];
        if (++title_cnt >= 50) {
            title_cnt = 0;
            const char *t = vr_stream_title(s);
            if (strcmp(g_title, t)) {
                snprintf(g_title, sizeof g_title, "%s", t);
                if (!g_paused)
                    write_nowplaying(g_title);
                L("now playing: %s", g_title);
            }
        }
    }
    if (k) pkt(2, out, k * 4);
done:
    L("stream ended (%s)", vr_stream_alive(s) ? "command" : "disconnected");
    vr_stream_close(s);
    return cmd;
}

int main(void) {
    mkdir(DIR_, 0777);
    g_log = fopen(DIR_ "/radio.log", "w");
    g_start_time = now_s();
    L("GTA6-FM v2.0");
    notify("GTA6-FM loaded — waiting for GTA VI");

    int lock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in la;
    memset(&la, 0, sizeof la);
    la.sin_family = AF_INET;
    la.sin_port = htons(LOCK_PORT);
    la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (lock < 0 || bind(lock, (struct sockaddr *)&la, sizeof la)) { notify("radio already running"); return 1; }

    g_logsock = socket(AF_INET, SOCK_DGRAM, 0);
    la.sin_port = htons(9119);
    if (bind(g_logsock, (struct sockaddr *)&la, sizeof la)) { close(g_logsock); g_logsock = -1; }

    g_ctl = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ca;
    memset(&ca, 0, sizeof ca);
    ca.sin_family = AF_INET;
    ca.sin_port = htons(9112);
    ca.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(g_ctl, (struct sockaddr *)&ca, sizeof ca)) { L("control port 9112 busy: cmd.txt only"); close(g_ctl); g_ctl = -1; }

    load_settings();
    scan(DIR_);
    for (int u = 0; u < 8; u++) { char p[32]; snprintf(p, sizeof p, "/mnt/usb%d/radio", u); scan(p); }
    load_stations();
    if (!g_nt) { notify("no music or stations found in " DIR_); return 1; }
    qsort(g_tracks, g_nt, sizeof g_tracks[0], cmp);
    if (g_shuffle) {
        srand((unsigned)time(NULL));
        for (int i = g_nt - 1; i > 0; i--) { int j = rand() % (i + 1); char *x = g_tracks[i]; g_tracks[i] = g_tracks[j]; g_tracks[j] = x; }
    }
    { int ns = 0; for (int j = 0; j < g_nt; j++) if (vr_is_stream(url_of(g_tracks[j]))) ns++;
      L("%d tracks (%d local, %d stations), shuffle %d, volume %d",
        g_nt, g_nt - ns, ns, g_shuffle, g_volume);
      for (int j = 0; j < g_nt; j++) {
          char tb[128];
          title_of(g_tracks[j], tb, sizeof tb);
          L("  [%d] %s %s", j, vr_is_stream(url_of(g_tracks[j])) ? "STREAM" : "LOCAL ", tb);
      }
    }

    if (vr_inject_service(Ls) < 0) { notify("speaker service could not start (radio.log)"); return 1; }

    // game integration: wait for GTA VI, inject Custom station, install caves
    L("waiting for GTA VI...");
    for (;;) {
        if (game_init(L) == 0) break;
        L("game: GTA VI not running, retrying in 5s...");
        sleep(5);
    }
    L("game: waiting for radio wheel to be ready...");
    for (int retry = 0; retry < 30; retry++) {
        if (game_add_custom() == 0) break;
        if (retry == 29) L("game: could not inject Custom station after 60s");
        usleep(2000000);
    }
    if (game_install_caves() == 0) {
        g_game_ok = 1;
        int co = game_coexist_info();
        if (co & 1) L("game: coexistence — VI-Patch detected, reusing caves");
        if (co & 2) L("game: coexistence — MVFG detected, clone relocated, caves skipped");
        L("game: radio wheel + caves installed");
        notify(co ? "FM injected (coexist)" : "FM injected");
    } else {
        L("game: caves failed, playing without auto-switch");
        notify("FM injected");
    }

    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200 * 1000};
    setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    memset(&g_to, 0, sizeof g_to);
    g_to.sin_family = AF_INET;
    g_to.sin_port = htons(9110);
    g_to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    set_volume(g_volume);
    pkt_begin(game_get_pid() > 0 ? game_get_pid() : 0);
    L("BEGIN sent with game pid %d", (int)game_get_pid());
    apply_mode();

    int i = 0;
    for (;;) {
        g_cur = i;
        const char *turl = url_of(g_tracks[i]);
        title_of(g_tracks[i], g_title, sizeof g_title);
        int c = vr_is_stream(turl) ? play_stream(turl) : play(turl);
        if (c == C_STOP) break;
        if (c == C_NEXT || c == C_PREV) pkt(8, NULL, 0);
        i = c == C_PREV ? (i + g_nt - 1) % g_nt : (i + 1) % g_nt;
    }
    pkt(8, NULL, 0);
    pkt(3, NULL, 0);
    if (g_game_ok) game_cleanup_caves();
    notify("radio stopped");
    drain_service_log();
    return 0;
}

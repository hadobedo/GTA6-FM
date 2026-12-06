#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <errno.h>
#include "wifi_remote.h"

static void *my_memmem(const void *hay, size_t hlen, const void *needle, size_t nlen) {
    if (nlen == 0) return (void *)hay;
    if (nlen > hlen) return NULL;
    const char *h = hay, *n = needle;
    for (size_t i = 0; i <= hlen - nlen; i++)
        if (h[i] == n[0] && memcmp(h + i, n, nlen) == 0) return (void *)(h + i);
    return NULL;
}

extern const char *radio_get_title(void);
extern const char *radio_get_artist(void);
extern const char *radio_get_track(void);
extern int  radio_get_paused(void);
extern int  radio_get_volume(void);
extern int  radio_get_shuffle(void);
extern int  radio_get_cur(void);
extern int  radio_get_total(void);
extern const char *radio_get_track_path(int i);
extern int  radio_do_cmd(const char *c);
extern void radio_set_cur(int idx);

static volatile int g_running;
static int g_sock = -1;
static pthread_t g_th;
static char g_ip[48];

#define PORT 8080
#define UPLOAD_DIR "/data/gta6-fm/uploads"
#define MAX_UPLOAD (64 * 1024 * 1024)

static void detect_ip(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) { snprintf(g_ip, sizeof g_ip, "?.?.?.?"); return; }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &a.sin_addr);
    connect(s, (struct sockaddr *)&a, sizeof a);
    struct sockaddr_in local;
    socklen_t len = sizeof local;
    getsockname(s, (struct sockaddr *)&local, &len);
    inet_ntop(AF_INET, &local.sin_addr, g_ip, sizeof g_ip);
    close(s);
}

static const char PAGE[] =
"<!DOCTYPE html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1,user-scalable=no'>"
"<title>GTA6-FM Remote</title><style>"
"*{margin:0;padding:0;box-sizing:border-box}"
"body{font-family:-apple-system,system-ui,sans-serif;background:#0a0a0f;color:#e0e0e0;"
"min-height:100vh;display:flex;flex-direction:column;overflow-x:hidden}"
".hdr{background:linear-gradient(135deg,#1a1a2e,#16213e);padding:16px 20px;"
"display:flex;align-items:center;gap:12px;border-bottom:1px solid #333}"
".hdr .dot{width:10px;height:10px;border-radius:50%;background:#0f0;animation:pulse 2s infinite}"
"@keyframes pulse{0%,100%{opacity:1}50%{opacity:.4}}"
".hdr h1{font-size:18px;font-weight:700;background:linear-gradient(90deg,#ff6b35,#f7c948);"
"-webkit-background-clip:text;-webkit-text-fill-color:transparent}"
".hdr .ip{font-size:11px;color:#888;margin-left:auto}"
".np{background:#111;padding:20px;text-align:center;border-bottom:1px solid #222}"
".np .art{width:120px;height:120px;border-radius:12px;background:#1a1a2e;margin:0 auto 12px;"
"display:flex;align-items:center;justify-content:center;font-size:40px}"
".np .ti{font-size:16px;font-weight:600;margin-bottom:4px}"
".np .ar{font-size:13px;color:#999}"
".np .st{font-size:11px;color:#666;margin-top:4px}"
".ctrl{display:flex;justify-content:center;align-items:center;gap:24px;padding:16px;"
"background:#0d0d14;border-bottom:1px solid #222}"
".ctrl button{background:none;border:none;color:#e0e0e0;font-size:28px;cursor:pointer;"
"width:52px;height:52px;border-radius:50%;display:flex;align-items:center;justify-content:center}"
".ctrl button:active{background:#333}"
".ctrl .play{background:#ff6b35;color:#fff;width:60px;height:60px;font-size:24px}"
".ctrl .play:active{background:#e55a2b}"
".vol{display:flex;align-items:center;gap:10px;padding:12px 20px;background:#0d0d14}"
".vol label{font-size:12px;color:#888;min-width:30px}"
".vol input{flex:1;accent-color:#ff6b35}"
".vol .vn{font-size:12px;color:#ff6b35;min-width:30px;text-align:right}"
".upl{padding:12px 20px;background:#0d0d14;border-bottom:1px solid #222;"
"display:flex;gap:10px;align-items:center}"
".upl label{flex:1;text-align:center;padding:10px;border-radius:12px;"
"background:linear-gradient(135deg,#1a3a1a,#0d2d0d);border:1px dashed #2a5a2a;"
"color:#5c5;font-size:13px;font-weight:600;cursor:pointer}"
".upl label:active{background:#1a4a1a}"
".upl input{display:none}"
".upl .prog{font-size:11px;color:#888}"
"#upstat{font-size:12px;color:#888;text-align:center;padding:4px;display:none}"
".tracks{flex:1;overflow-y:auto;padding:8px 0}"
".tracks .th{padding:8px 20px;font-size:11px;color:#666;text-transform:uppercase;letter-spacing:1px}"
".tr{padding:12px 20px;display:flex;align-items:center;gap:12px;cursor:pointer;"
"border-bottom:1px solid #161620}"
".tr:active{background:#1a1a2e}"
".tr.cur{background:#1a1a2e}"
".tr .idx{font-size:11px;color:#555;min-width:24px}"
".tr.cur .idx{color:#ff6b35}"
".tr .tn{font-size:14px;flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
".tr.cur .tn{color:#ff6b35;font-weight:600}"
".shuf{padding:8px 20px;display:flex;gap:8px}"
".shuf button{padding:6px 14px;border-radius:16px;border:1px solid #333;background:none;color:#aaa;"
"font-size:12px;cursor:pointer}"
".shuf button.on{border-color:#ff6b35;color:#ff6b35;background:#ff6b3515}"
"</style></head><body>"
"<div class=hdr><div class=dot></div><h1>GTA6-FM</h1><span class=ip id=ip></span></div>"
"<div class=np><div class=art id=art>&#127925;</div>"
"<div class=ti id=ti>---</div><div class=ar id=ar></div>"
"<div class=st id=st></div></div>"
"<div class=ctrl>"
"<button onclick=cmd('prev')>&#9198;</button>"
"<button class=play id=pp onclick=cmd(paused?'resume':'pause')>&#9654;</button>"
"<button onclick=cmd('next')>&#9197;</button>"
"</div>"
"<div class=vol><label>VOL</label>"
"<input type=range id=vr min=0 max=100 oninput='cmd(\"vol \"+this.value)'>"
"<span class=vn id=vn>35</span></div>"
"<div class=upl>"
"<label for=uf>&#128229; Upload Music From Phone</label>"
"<input type=file id=uf multiple accept='audio/*,.mp3,.flac,.ogg,.wav,.m4a,.aac,.opus'"
" onchange=doUpload(this.files)>"
"</div>"
"<div id=upstat></div>"
"<div class=shuf>"
"<button id=sb onclick=togShuf()>SHUFFLE</button>"
"</div>"
"<div class=tracks><div class=th id=cnt>TRACKS</div><div id=tl></div></div>"
"<script>"
"let paused=1,cur=-1;"
"function cmd(c){fetch('/api/cmd?c='+encodeURIComponent(c))}"
"function togShuf(){cmd(document.getElementById('sb').classList.contains('on')?'shuffle 0':'shuffle 1');"
"setTimeout(poll,300)}"
"function poll(){"
"fetch('/api/status').then(r=>r.json()).then(d=>{"
"document.getElementById('ti').textContent=d.title||'---';"
"document.getElementById('ar').textContent=d.artist||'';"
"document.getElementById('st').textContent='Track '+(d.cur+1)+' / '+d.total;"
"paused=d.paused;document.getElementById('pp').innerHTML=d.paused?'&#9654;':'&#9646;&#9646;';"
"document.getElementById('vr').value=d.volume;document.getElementById('vn').textContent=d.volume;"
"let sb=document.getElementById('sb');d.shuffle?sb.classList.add('on'):sb.classList.remove('on');"
"if(cur!=d.cur){cur=d.cur;updList()}"
"}).catch(()=>{})}"
"function updList(){"
"fetch('/api/tracks').then(r=>r.json()).then(d=>{"
"document.getElementById('cnt').textContent=d.length+' TRACKS';"
"let h='';for(let i=0;i<d.length;i++){"
"let c=i==cur?' cur':'';"
"h+='<div class=\"tr'+c+'\" onclick=\"play('+i+')\"><span class=idx>'+(i+1)"
"+'</span><span class=tn>'+esc(d[i])+'</span></div>'}"
"document.getElementById('tl').innerHTML=h"
"}).catch(()=>{})}"
"function play(i){fetch('/api/play?i='+i);setTimeout(poll,500)}"
"function esc(s){let d=document.createElement('div');d.textContent=s;return d.innerHTML}"
"async function doUpload(files){"
"let st=document.getElementById('upstat');st.style.display='block';"
"let ok=0,fail=0;"
"for(let i=0;i<files.length;i++){"
"st.textContent='Uploading '+(i+1)+'/'+files.length+': '+files[i].name;"
"st.style.color='#ff6b35';"
"let fd=new FormData();fd.append('file',files[i]);"
"try{let r=await fetch('/api/upload',{method:'POST',body:fd});"
"let j=await r.json();if(j.ok)ok++;else fail++}catch(e){fail++}}"
"st.textContent=ok+' uploaded'+(fail?' ('+fail+' failed)':'')+ ' — refreshing...';"
"st.style.color='#5c5';"
"cmd('refresh');setTimeout(()=>{poll();updList();st.style.display='none'},2000)}"
"document.getElementById('ip').textContent=location.host;"
"poll();setInterval(poll,2000);"
"</script></body></html>";

static void json_escape(char *out, int max, const char *s) {
    int o = 0;
    out[o++] = '"';
    while (*s && o < max - 2) {
        if (*s == '"' || *s == '\\') { out[o++] = '\\'; }
        else if (*s == '\n') { if (o + 1 < max - 2) { out[o++] = '\\'; out[o++] = 'n'; s++; continue; } }
        out[o++] = *s++;
    }
    out[o++] = '"';
    out[o] = 0;
}

static const char *basename_of(const char *p) {
    const char *b = strrchr(p, '/');
    return b ? b + 1 : p;
}

static void strip_ext(char *s) {
    char *d = strrchr(s, '.');
    if (d) *d = 0;
}

static int recv_full(int fd, char *buf, int need, int have) {
    int got = have;
    while (got < need) {
        int r = (int)recv(fd, buf + got, need - got, 0);
        if (r <= 0) break;
        got += r;
    }
    return got;
}

static int parse_content_length(const char *hdr) {
    const char *p = hdr;
    while (*p) {
        if ((p[0]=='C'||p[0]=='c') && strncasecmp(p, "Content-Length:", 15) == 0) {
            return atoi(p + 15);
        }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    return -1;
}

static void sanitize_filename(char *out, int sz, const char *in) {
    int o = 0;
    while (*in && o < sz - 1) {
        char c = *in++;
        if (c == '/' || c == '\\' || c == '\0' || c == '\n' || c == '\r') continue;
        if (c == '.' && o == 0) continue;
        out[o++] = c;
    }
    out[o] = 0;
}

static void handle_upload(int fd, const char *hdr, int hdr_len, int content_length) {
    char resp[512];
    mkdir(UPLOAD_DIR, 0755);

    if (content_length <= 0 || content_length > MAX_UPLOAD) {
        const char *e = "{\"ok\":0,\"error\":\"too large\"}";
        int rl = snprintf(resp, sizeof resp,
            "HTTP/1.1 413 Too Large\r\nContent-Type:application/json\r\n"
            "Content-Length:%d\r\nConnection:close\r\n\r\n%s", (int)strlen(e), e);
        send(fd, resp, rl, 0);
        return;
    }

    const char *hdr_end = strstr(hdr, "\r\n\r\n");
    if (!hdr_end) { close(fd); return; }
    hdr_end += 4;
    int body_offset = (int)(hdr_end - hdr);
    int body_have = hdr_len - body_offset;

    char *body = malloc(content_length + 1);
    if (!body) { close(fd); return; }
    if (body_have > 0) memcpy(body, hdr_end, body_have);

    struct timeval tv = { .tv_sec = 30 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int total = recv_full(fd, body, content_length, body_have);
    body[total] = 0;

    char boundary[128] = "";
    {
        const char *ct = hdr;
        while (*ct) {
            if (strncasecmp(ct, "Content-Type:", 13) == 0) {
                const char *b = strstr(ct, "boundary=");
                if (b) {
                    b += 9;
                    int bi = 0;
                    while (*b && *b != '\r' && *b != '\n' && *b != ' ' && *b != ';' && bi < 126)
                        boundary[bi++] = *b++;
                    boundary[bi] = 0;
                }
                break;
            }
            while (*ct && *ct != '\n') ct++;
            if (*ct) ct++;
        }
    }

    if (!boundary[0]) {
        const char *e = "{\"ok\":0,\"error\":\"no boundary\"}";
        int rl = snprintf(resp, sizeof resp,
            "HTTP/1.1 400 Bad Request\r\nContent-Type:application/json\r\n"
            "Content-Length:%d\r\nConnection:close\r\n\r\n%s", (int)strlen(e), e);
        send(fd, resp, rl, 0);
        free(body);
        return;
    }

    char *file_start = NULL;
    int file_len = 0;
    char filename[256] = "";

    char sep[140];
    snprintf(sep, sizeof sep, "--%s", boundary);
    int seplen = (int)strlen(sep);

    char *part = body;
    while (part < body + total) {
        char *ps = my_memmem(part, total - (int)(part - body), sep, seplen);
        if (!ps) break;
        ps += seplen;
        if (*ps == '-' && *(ps+1) == '-') break;
        while (*ps == '\r' || *ps == '\n') ps++;

        char *pend = my_memmem(ps, total - (int)(ps - body), sep, seplen);
        if (!pend) break;

        char *dh = ps;
        char *data_start = strstr(dh, "\r\n\r\n");
        if (!data_start || data_start >= pend) { part = pend; continue; }
        data_start += 4;

        char *fn = strstr(dh, "filename=\"");
        if (fn && fn < data_start) {
            fn += 10;
            char *fne = strchr(fn, '"');
            if (fne) {
                int fl = (int)(fne - fn);
                if (fl > 255) fl = 255;
                char raw[256];
                memcpy(raw, fn, fl); raw[fl] = 0;
                const char *bn = strrchr(raw, '/');
                if (!bn) bn = strrchr(raw, '\\');
                sanitize_filename(filename, sizeof filename, bn ? bn + 1 : raw);
            }
        }

        int dlen = (int)(pend - data_start);
        while (dlen > 0 && (data_start[dlen-1] == '\r' || data_start[dlen-1] == '\n')) dlen--;
        file_start = data_start;
        file_len = dlen;
        break;
    }

    if (file_start && filename[0] && file_len > 0) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", UPLOAD_DIR, filename);
        int out_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd >= 0) {
            write(out_fd, file_start, file_len);
            close(out_fd);
            char ok_msg[512];
            int bl = snprintf(ok_msg, sizeof ok_msg,
                "{\"ok\":1,\"name\":\"%s\",\"size\":%d}", filename, file_len);
            int rl = snprintf(resp, sizeof resp,
                "HTTP/1.1 200 OK\r\nContent-Type:application/json\r\n"
                "Content-Length:%d\r\nConnection:close\r\n\r\n%s", bl, ok_msg);
            send(fd, resp, rl, 0);
        } else {
            const char *e = "{\"ok\":0,\"error\":\"write failed\"}";
            int rl = snprintf(resp, sizeof resp,
                "HTTP/1.1 500 Error\r\nContent-Type:application/json\r\n"
                "Content-Length:%d\r\nConnection:close\r\n\r\n%s", (int)strlen(e), e);
            send(fd, resp, rl, 0);
        }
    } else {
        const char *e = "{\"ok\":0,\"error\":\"no file found\"}";
        int rl = snprintf(resp, sizeof resp,
            "HTTP/1.1 400 Bad Request\r\nContent-Type:application/json\r\n"
            "Content-Length:%d\r\nConnection:close\r\n\r\n%s", (int)strlen(e), e);
        send(fd, resp, rl, 0);
    }
    free(body);
}

static void handle_client(int fd) {
    char buf[8192];
    int n = (int)recv(fd, buf, sizeof buf - 1, 0);
    if (n <= 0) { close(fd); return; }
    buf[n] = 0;

    char method[8] = "", path[256] = "";
    sscanf(buf, "%7s %255s", method, path);

    if (strcmp(method, "POST") == 0 && strncmp(path, "/api/upload", 11) == 0) {
        int cl = parse_content_length(buf);
        handle_upload(fd, buf, n, cl);
        close(fd);
        return;
    }

    char resp[65536];
    int rlen = 0;

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        rlen = snprintf(resp, sizeof resp,
            "HTTP/1.1 200 OK\r\nContent-Type:text/html\r\nContent-Length:%d\r\n"
            "Connection:close\r\nCache-Control:no-cache\r\n\r\n%s",
            (int)(sizeof(PAGE) - 1), PAGE);
    } else if (strncmp(path, "/api/status", 11) == 0) {
        char ti[256], ar[256];
        json_escape(ti, sizeof ti, radio_get_track() ? radio_get_track() : "");
        json_escape(ar, sizeof ar, radio_get_artist() ? radio_get_artist() : "");
        char body[1024];
        int bl = snprintf(body, sizeof body,
            "{\"title\":%s,\"artist\":%s,\"paused\":%d,\"volume\":%d,"
            "\"shuffle\":%d,\"cur\":%d,\"total\":%d}",
            ti, ar, radio_get_paused(), radio_get_volume(),
            radio_get_shuffle(), radio_get_cur(), radio_get_total());
        rlen = snprintf(resp, sizeof resp,
            "HTTP/1.1 200 OK\r\nContent-Type:application/json\r\nContent-Length:%d\r\n"
            "Connection:close\r\n\r\n%s", bl, body);
    } else if (strncmp(path, "/api/cmd", 8) == 0) {
        char *q = strchr(path, '?');
        if (q && strncmp(q, "?c=", 3) == 0) {
            char cmd[128];
            strncpy(cmd, q + 3, sizeof cmd - 1); cmd[sizeof cmd - 1] = 0;
            for (char *p = cmd; *p; p++) {
                if (*p == '+') *p = ' ';
                if (*p == '%' && p[1] && p[2]) {
                    int hi = p[1] >= 'a' ? p[1]-'a'+10 : p[1] >= 'A' ? p[1]-'A'+10 : p[1]-'0';
                    int lo = p[2] >= 'a' ? p[2]-'a'+10 : p[2] >= 'A' ? p[2]-'A'+10 : p[2]-'0';
                    *p = (char)(hi*16+lo); memmove(p+1,p+3,strlen(p+3)+1);
                }
            }
            radio_do_cmd(cmd);
        }
        const char *ok = "{\"ok\":1}";
        rlen = snprintf(resp, sizeof resp,
            "HTTP/1.1 200 OK\r\nContent-Type:application/json\r\nContent-Length:%d\r\n"
            "Connection:close\r\n\r\n%s", (int)strlen(ok), ok);
    } else if (strncmp(path, "/api/play", 9) == 0) {
        char *q = strchr(path, '?');
        if (q && strncmp(q, "?i=", 3) == 0) {
            int idx = atoi(q + 3);
            radio_set_cur(idx);
            radio_do_cmd("next");
        }
        const char *ok = "{\"ok\":1}";
        rlen = snprintf(resp, sizeof resp,
            "HTTP/1.1 200 OK\r\nContent-Type:application/json\r\nContent-Length:%d\r\n"
            "Connection:close\r\n\r\n%s", (int)strlen(ok), ok);
    } else if (strncmp(path, "/api/tracks", 11) == 0) {
        int total = radio_get_total();
        char *body = malloc(total * 160 + 32);
        if (!body) { close(fd); return; }
        int bl = 0;
        body[bl++] = '[';
        for (int i = 0; i < total; i++) {
            const char *tp = radio_get_track_path(i);
            char name[128];
            if (tp) {
                strncpy(name, basename_of(tp), sizeof name - 1);
                name[sizeof name - 1] = 0;
                strip_ext(name);
            } else {
                snprintf(name, sizeof name, "Track %d", i + 1);
            }
            char esc[256];
            json_escape(esc, sizeof esc, name);
            if (i > 0) body[bl++] = ',';
            int el = (int)strlen(esc);
            memcpy(body + bl, esc, el);
            bl += el;
        }
        body[bl++] = ']';
        body[bl] = 0;
        rlen = snprintf(resp, sizeof resp,
            "HTTP/1.1 200 OK\r\nContent-Type:application/json\r\nContent-Length:%d\r\n"
            "Connection:close\r\n\r\n", bl);
        send(fd, resp, rlen, 0);
        send(fd, body, bl, 0);
        free(body);
        close(fd);
        return;
    } else {
        const char *nf = "Not Found";
        rlen = snprintf(resp, sizeof resp,
            "HTTP/1.1 404 Not Found\r\nContent-Length:%d\r\nConnection:close\r\n\r\n%s",
            (int)strlen(nf), nf);
    }

    if (rlen > 0) send(fd, resp, rlen, 0);
    close(fd);
}

static void *server_thread(void *arg) {
    (void)arg;
    detect_ip();
    g_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (g_sock < 0) { g_running = 0; return NULL; }

    int yes = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(PORT),
        .sin_addr.s_addr = INADDR_ANY
    };
    if (bind(g_sock, (struct sockaddr *)&addr, sizeof addr) < 0) {
        close(g_sock); g_sock = -1; g_running = 0; return NULL;
    }
    listen(g_sock, 4);

    while (g_running) {
        struct sockaddr_in cli;
        socklen_t cl = sizeof cli;
        int cfd = accept(g_sock, (struct sockaddr *)&cli, &cl);
        if (cfd < 0) continue;
        struct timeval tv = { .tv_sec = 2 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        handle_client(cfd);
    }
    close(g_sock);
    g_sock = -1;
    return NULL;
}

void wr_start(void) {
    if (g_running) return;
    g_running = 1;
    pthread_create(&g_th, NULL, server_thread, NULL);
}

void wr_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_sock >= 0) { shutdown(g_sock, SHUT_RDWR); close(g_sock); g_sock = -1; }
    pthread_join(g_th, NULL);
}

int wr_running(void) { return g_running; }

const char *wr_get_ip(void) { return g_ip[0] ? g_ip : "0.0.0.0"; }

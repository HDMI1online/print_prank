/*
 * Printer Prank - findet Netzwerkdrucker per mDNS und druckt "YOU GOT PRANKED".
 * Pro Lauf waehlbar: 1x oder 100x, und der Druck-Modus:
 *   IPP  - HTTP-POST an :631/ipp/print mit erzeugtem Mini-PDF (AirPrint/IPP-
 *          Everywhere; das druckt auf modernen Netzwerkdruckern). Default.
 *   PS   - PostScript roh auf Port 9100
 *   PCL  - PCL (ESC E + Text) roh auf Port 9100
 *   Txt  - reiner Klartext roh auf Port 9100
 * Nicht jeder Drucker nimmt alles - durchprobieren. IPP ist fuer die per
 * _ipp._tcp gefundenen (AirPrint-)Drucker der richtige Weg.
 *
 * WLAN NICHT in der App: zuerst ueber das WLAN-Menue der Firmware verbinden.
 * Die App nutzt die bestehende STA-Verbindung (IP ueber esp_netif).
 *
 * Ziel-Firmware: STABILES v2.0.0 des Flipper-Zero-ESP32-Ports (Sor3nt) auf dem
 * LilyGo T-Embed CC1101 (Plus).
 *
 * Bedienung (Rad = Up/Down, Klick = OK, Seitentaste = Back):
 *   "kein WLAN"   OK = pruefen, Back = beenden
 *   Druckerliste  Rad waehlt Kopien/Modus/Drucker/Rescan; OK handelt; Back = Ende
 *
 * Nur im eigenen oder ausdruecklich autorisierten Netzwerk benutzen.
 */

#include <furi.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/view.h>
#include <gui/elements.h>
#include <input/input.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_netif.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <errno.h>

#define TAG "print_prank"

#define PP_MAX_PRINTERS 16
#define PP_NAME_MAX     42
#define PP_RP_MAX       48
#define PP_RAW_PORT     9100
#define PP_SCAN_MS      3500

#define VIEW_MAIN 0

/* mDNS */
#define MDNS_PORT     5353
#define DNS_T_PTR     12
#define DNS_T_TXT     16
#define DNS_T_SRV     33
#define MDNS_RECV_SZ  1500

typedef struct {
    char name[PP_NAME_MAX];
    uint32_t ip; /* network byte order */
    uint16_t ipp_port; /* aus SRV, Default 631 */
    char rp[PP_RP_MAX]; /* IPP-Resource-Pfad aus TXT rp=, Default "ipp/print" */
} Printer;

typedef enum {
    StCheck,
    StNoWifi,
    StScanPrinters,
    StReady,
    StEditText,
} PpState;

typedef struct {
    FuriMutex* mutex;
    ViewDispatcher* vd;
    View* view;
    Gui* gui;

    volatile bool running;
    volatile bool worker_alive;
    TaskHandle_t worker;

    /* ── alles ab hier unter mutex ── */
    PpState state;
    uint32_t ip;

    Printer printers[PP_MAX_PRINTERS];
    uint8_t printer_count;

    uint32_t sel;
    uint32_t top;
    uint16_t copies; /* 1 oder 100 */
    uint8_t mode; /* 0=IPP, 1=PS, 2=PCL, 3=Txt, 4=Info, 5=URF */

    char print_text[40]; /* was gedruckt wird */
    char edit_buf[40]; /* Arbeitspuffer der Texteingabe */
    uint8_t edit_len;
    int edit_sel; /* Index im Zeichensatz */

    bool req_recheck;
    bool req_print;
    bool req_printer_rescan;
    Printer req_printer;
    uint16_t req_copies;
    uint8_t req_mode;
    char req_text[40];

    bool printing;
    uint16_t sent;
    uint8_t scan_pct;
    char result[48];

    bool info_view;
    char info_mm[40];
    char info_fmt[48];
    char info_ep[28];
} App;

static void fmt_ip(uint32_t ip, char* out, size_t len);

/* ── Helfer ──────────────────────────────────────────────────────────── */
static void pp_set_state(App* app, PpState st) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->state = st;
    furi_mutex_release(app->mutex);
}

static uint32_t pp_sta_ip(void) {
    esp_netif_t* sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if(!sta) return 0;
    esp_netif_ip_info_t info;
    if(esp_netif_get_ip_info(sta, &info) != ESP_OK) return 0;
    return info.ip.addr;
}

/* ── mDNS-Druckerscan ────────────────────────────────────────────────── */
static int dns_read_name(const uint8_t* pkt, int len, int pos, char* out, int outsz) {
    int outlen = 0, jumped = 0, next = -1, hops = 0;
    while(pos >= 0 && pos < len) {
        uint8_t l = pkt[pos];
        if((l & 0xC0) == 0xC0) {
            if(pos + 1 >= len) return -1;
            int ptr = ((l & 0x3F) << 8) | pkt[pos + 1];
            if(!jumped) next = pos + 2;
            jumped = 1;
            pos = ptr;
            if(++hops > 32) return -1;
            continue;
        } else if(l == 0) {
            if(!jumped) next = pos + 1;
            break;
        } else {
            pos++;
            if(pos + l > len) return -1;
            if(outlen && outlen < outsz - 1) out[outlen++] = '.';
            for(int i = 0; i < l; i++)
                if(outlen < outsz - 1) out[outlen++] = (char)pkt[pos + i];
            pos += l;
        }
    }
    out[(outlen < outsz) ? outlen : (outsz - 1)] = '\0';
    return next;
}

static void extract_name(const char* fqdn, char* out, int outsz) {
    char inst[128];
    strncpy(inst, fqdn, sizeof(inst) - 1);
    inst[sizeof(inst) - 1] = '\0';
    char* svc = strstr(inst, "._ipp");
    if(!svc) svc = strstr(inst, "._pdl");
    if(!svc) svc = strstr(inst, "._printer");
    if(svc) *svc = '\0';
    for(char* p = inst; *p; p++)
        if(*p < 0x20 || (uint8_t)*p >= 0x7f) *p = '?';
    strncpy(out, inst, outsz - 1);
    out[outsz - 1] = '\0';
}

static int printer_find_or_add(App* app, uint32_t ip) {
    for(int i = 0; i < app->printer_count; i++)
        if(app->printers[i].ip == ip) return i;
    if(app->printer_count >= PP_MAX_PRINTERS) return -1;
    int idx = app->printer_count++;
    memset(&app->printers[idx], 0, sizeof(Printer));
    app->printers[idx].ip = ip;
    app->printers[idx].ipp_port = 631;
    strcpy(app->printers[idx].rp, "ipp/print");
    return idx;
}

/* TXT-rdata nach "rp=" durchsuchen (Serie laengen-praefixierter Strings). */
static void txt_find_rp(const uint8_t* pkt, int rdata, int rdlen, char* out, int outsz) {
    int p = rdata;
    int end = rdata + rdlen;
    while(p < end) {
        int l = pkt[p++];
        if(l <= 0 || p + l > end) break;
        if(l > 3 && strncmp((const char*)&pkt[p], "rp=", 3) == 0) {
            int vlen = l - 3;
            if(vlen > outsz - 1) vlen = outsz - 1;
            memcpy(out, &pkt[p + 3], vlen);
            out[vlen] = 0;
            return;
        }
        p += l;
    }
}

static void mdns_parse(App* app, const uint8_t* pkt, int len, uint32_t src_ip) {
    if(len < 12) return;
    int an = (pkt[6] << 8) | pkt[7];
    int ns = (pkt[8] << 8) | pkt[9];
    int ar = (pkt[10] << 8) | pkt[11];
    int total = an + ns + ar;
    int qd = (pkt[4] << 8) | pkt[5];
    int pos = 12;
    char name[128];

    for(int i = 0; i < qd; i++) {
        pos = dns_read_name(pkt, len, pos, name, sizeof(name));
        if(pos < 0 || pos + 4 > len) return;
        pos += 4;
    }
    for(int i = 0; i < total; i++) {
        pos = dns_read_name(pkt, len, pos, name, sizeof(name));
        if(pos < 0 || pos + 10 > len) return;
        int type = (pkt[pos] << 8) | pkt[pos + 1];
        int rdlen = (pkt[pos + 8] << 8) | pkt[pos + 9];
        int rdata = pos + 10;
        if(rdata + rdlen > len) return;

        if(type == DNS_T_SRV && rdlen >= 6) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            int idx = printer_find_or_add(app, src_ip);
            if(idx >= 0) {
                app->printers[idx].ipp_port = (pkt[rdata + 4] << 8) | pkt[rdata + 5];
                if(app->printers[idx].name[0] == '\0')
                    extract_name(name, app->printers[idx].name, PP_NAME_MAX);
            }
            furi_mutex_release(app->mutex);
        } else if(type == DNS_T_PTR) {
            char inst[128];
            if(dns_read_name(pkt, len, rdata, inst, sizeof(inst)) > 0) {
                furi_mutex_acquire(app->mutex, FuriWaitForever);
                int idx = printer_find_or_add(app, src_ip);
                if(idx >= 0 && app->printers[idx].name[0] == '\0')
                    extract_name(inst, app->printers[idx].name, PP_NAME_MAX);
                furi_mutex_release(app->mutex);
            }
        } else if(type == DNS_T_TXT) {
            char rp[PP_RP_MAX];
            rp[0] = 0;
            txt_find_rp(pkt, rdata, rdlen, rp, sizeof(rp));
            if(rp[0]) {
                furi_mutex_acquire(app->mutex, FuriWaitForever);
                int idx = printer_find_or_add(app, src_ip);
                if(idx >= 0) {
                    strncpy(app->printers[idx].rp, rp, PP_RP_MAX - 1);
                    app->printers[idx].rp[PP_RP_MAX - 1] = 0;
                }
                furi_mutex_release(app->mutex);
            }
        }
        pos = rdata + rdlen;
    }
}

static int mdns_build_query(uint8_t* buf, const char* const* labels, int nlabels) {
    int p = 0;
    buf[p++] = 0; buf[p++] = 0;
    buf[p++] = 0; buf[p++] = 0;
    buf[p++] = 0; buf[p++] = 1;
    buf[p++] = 0; buf[p++] = 0;
    buf[p++] = 0; buf[p++] = 0;
    buf[p++] = 0; buf[p++] = 0;
    for(int i = 0; i < nlabels; i++) {
        int ll = strlen(labels[i]);
        buf[p++] = (uint8_t)ll;
        memcpy(&buf[p], labels[i], ll);
        p += ll;
    }
    buf[p++] = 0;
    buf[p++] = 0; buf[p++] = DNS_T_PTR;
    buf[p++] = 0x80; buf[p++] = 0x01;
    return p;
}

/* Aktiver Subnetz-Scan (/24): non-blocking connect auf einen Port, in Batches.
 * Zuverlaessiger als mDNS (haengt nicht am QU-Unicast-Verhalten des Druckers).
 * raw_only=true markiert Treffer als reine 9100-Drucker (fuer PS/PCL/Txt). */
#define PP_SCAN_BATCH 10
#define PP_SCAN_TMO_MS 500

static void pp_scan_subnet(App* app, uint32_t own_ip, uint16_t port, bool raw_only) {
    for(int start = 1; start <= 254 && app->running; start += PP_SCAN_BATCH) {
        int socks[PP_SCAN_BATCH];
        uint32_t ips[PP_SCAN_BATCH];
        bool done[PP_SCAN_BATCH];
        bool open[PP_SCAN_BATCH];
        int n = 0;

        for(int k = 0; k < PP_SCAN_BATCH && start + k <= 254; k++) {
            uint32_t host = (own_ip & 0x00FFFFFFu) | ((uint32_t)(start + k) << 24);
            if(host == own_ip) continue;
            int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if(s < 0) continue;
            int one = 1;
            lwip_ioctl(s, FIONBIO, &one);
            struct sockaddr_in d = {0};
            d.sin_family = AF_INET;
            d.sin_port = htons(port);
            d.sin_addr.s_addr = host;
            connect(s, (struct sockaddr*)&d, sizeof(d)); /* -> EINPROGRESS */
            socks[n] = s;
            ips[n] = host;
            done[n] = false;
            open[n] = false;
            n++;
        }

        int remaining = n;
        for(int waited = 0; waited < PP_SCAN_TMO_MS && remaining > 0 && app->running; waited += 25) {
            vTaskDelay(pdMS_TO_TICKS(25));
            for(int j = 0; j < n; j++) {
                if(done[j]) continue;
                struct sockaddr_in d = {0};
                d.sin_family = AF_INET;
                d.sin_port = htons(port);
                d.sin_addr.s_addr = ips[j];
                int r = connect(socks[j], (struct sockaddr*)&d, sizeof(d));
                if(r == 0 || errno == EISCONN) {
                    open[j] = true;
                    done[j] = true;
                    remaining--;
                } else if(errno == EALREADY || errno == EINPROGRESS) {
                    /* noch offen */
                } else {
                    done[j] = true; /* refused/unreachable */
                    remaining--;
                }
            }
        }

        for(int j = 0; j < n; j++) {
            if(open[j]) {
                furi_mutex_acquire(app->mutex, FuriWaitForever);
                int idx = printer_find_or_add(app, ips[j]);
                if(idx >= 0 && app->printers[idx].name[0] == '\0') {
                    char ips_s[16];
                    fmt_ip(ips[j], ips_s, sizeof(ips_s));
                    snprintf(
                        app->printers[idx].name, PP_NAME_MAX, "%s%s", raw_only ? "RAW " : "",
                        ips_s);
                }
                furi_mutex_release(app->mutex);
            }
            close(socks[j]);
        }

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->scan_pct = (uint8_t)((start * 100) / 254);
        furi_mutex_release(app->mutex);
    }
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->scan_pct = 100;
    furi_mutex_release(app->mutex);
}

/* mDNS-Durchlauf: liefert Namen/rp/Port, wenn der Drucker unicast antwortet.
 * Best effort - bei Socketfehler kein Problem, der Subnetz-Scan traegt. */
static void pp_mdns_pass(App* app, uint32_t own_ip) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if(s < 0) return;

    /* An 5353 binden und der Multicast-Gruppe 224.0.0.251 beitreten, damit wir
     * die (viel haeufigeren) Multicast-Antworten der Drucker ueberhaupt sehen.
     * Klappt das nicht, Fallback auf ephemeren Port (nur QU-Unicast). */
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));

    struct sockaddr_in local = {0};
    local.sin_family = AF_INET;
    local.sin_port = htons(MDNS_PORT);
    local.sin_addr.s_addr = 0; /* INADDR_ANY */
    bool bound_mc = (bind(s, (struct sockaddr*)&local, sizeof(local)) == 0);

    if(!bound_mc) {
        close(s);
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if(s < 0) return;
        struct sockaddr_in loc2 = {0};
        loc2.sin_family = AF_INET;
        loc2.sin_port = 0;
        loc2.sin_addr.s_addr = own_ip;
        if(bind(s, (struct sockaddr*)&loc2, sizeof(loc2)) < 0) {
            close(s);
            return;
        }
    } else {
        struct ip_mreq mreq;
        mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
        mreq.imr_interface.s_addr = own_ip;
        setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
        struct in_addr mif = {.s_addr = own_ip};
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &mif, sizeof(mif));
    }
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200 * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(MDNS_PORT);
    dst.sin_addr.s_addr = inet_addr("224.0.0.251");

    static const char* q_ipp[] = {"_ipp", "_tcp", "local"};
    static const char* q_pdl[] = {"_pdl-datastream", "_tcp", "local"};
    uint8_t q[80];
    int qn;

    qn = mdns_build_query(q, q_ipp, 3);
    sendto(s, q, qn, 0, (struct sockaddr*)&dst, sizeof(dst));
    qn = mdns_build_query(q, q_pdl, 3);
    sendto(s, q, qn, 0, (struct sockaddr*)&dst, sizeof(dst));

    uint8_t* buf = malloc(MDNS_RECV_SZ);
    if(!buf) {
        close(s);
        return;
    }
    uint32_t elapsed = 0;
    bool requeried = false;
    while(elapsed < PP_SCAN_MS && app->running) {
        struct sockaddr_in src;
        socklen_t sl = sizeof(src);
        int n = recvfrom(s, buf, MDNS_RECV_SZ, 0, (struct sockaddr*)&src, &sl);
        if(n > 0) mdns_parse(app, buf, n, src.sin_addr.s_addr);
        elapsed += 200;
        if(!requeried && elapsed >= PP_SCAN_MS / 2) {
            qn = mdns_build_query(q, q_ipp, 3);
            sendto(s, q, qn, 0, (struct sockaddr*)&dst, sizeof(dst));
            qn = mdns_build_query(q, q_pdl, 3);
            sendto(s, q, qn, 0, (struct sockaddr*)&dst, sizeof(dst));
            requeried = true;
        }
    }
    free(buf);
    close(s);
}

static void pp_scan_printers(App* app, uint32_t own_ip) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->printer_count = 0;
    memset(app->printers, 0, sizeof(app->printers));
    app->sel = 0;
    app->top = 0;
    app->scan_pct = 0;
    furi_mutex_release(app->mutex);

    /* 1) mDNS (schnell, liefert Namen/rp/Port wenn er antwortet) */
    pp_mdns_pass(app, own_ip);

    /* 2) Subnetz aktiv auf IPP (631) scannen - das ist der verlaessliche Teil */
    pp_scan_subnet(app, own_ip, 631, false);

    /* 3) Fallback: nichts auf 631? Dann 9100 (reine RAW-Drucker) */
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    bool empty = (app->printer_count == 0);
    furi_mutex_release(app->mutex);
    if(empty && app->running) pp_scan_subnet(app, own_ip, PP_RAW_PORT, true);
}

/* ── Socket I/O ─────────────────────────────────────────────────────── */
static bool pp_send_all(int sock, const char* b, size_t len) {
    size_t off = 0;
    while(off < len) {
        int n = send(sock, b + off, len - off, 0);
        if(n <= 0) return false;
        off += n;
    }
    return true;
}

static int pp_tcp_connect(uint32_t ip, uint16_t port) {
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    dst.sin_addr.s_addr = ip;
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if(sock < 0) return -1;
    struct timeval tv = {.tv_sec = 10, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if(connect(sock, (struct sockaddr*)&dst, sizeof(dst)) != 0) {
        close(sock);
        return -1;
    }
    return sock;
}

/* Sendet einen HTTP-POST (Content-Type application/ipp) und liest die GANZE
 * Antwort. Schreibt den Body (nach den Headern, bei Bedarf de-chunked) nach
 * resp_body und liefert dessen Laenge, oder -1 bei Verbindungsfehler.
 * *http_status bekommt den HTTP-Statuscode. */
static int pp_http_post(
    uint32_t ip,
    uint16_t port,
    const char* path,
    const uint8_t* body,
    int body_len,
    uint8_t* resp_body,
    int resp_cap,
    int* http_status) {
    *http_status = 0;
    unsigned a = ip & 0xFF, b = (ip >> 8) & 0xFF, c = (ip >> 16) & 0xFF, d = (ip >> 24) & 0xFF;

    char hdr[256];
    int hl = snprintf(
        hdr,
        sizeof(hdr),
        "POST /%s HTTP/1.1\r\nHost: %u.%u.%u.%u:%u\r\n"
        "Content-Type: application/ipp\r\nAccept: application/ipp\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n",
        path, a, b, c, d, port, body_len);

    int sock = pp_tcp_connect(ip, port);
    if(sock < 0) return -1;
    struct timeval rtv = {.tv_sec = 4, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    if(!pp_send_all(sock, hdr, hl) || !pp_send_all(sock, (const char*)body, body_len)) {
        close(sock);
        return -1;
    }

    int cap = 8192;
    uint8_t* raw = malloc(cap);
    if(!raw) {
        close(sock);
        return -1;
    }
    int rn = 0, n;
    while(rn < cap - 1 && (n = recv(sock, raw + rn, cap - 1 - rn, 0)) > 0) rn += n;
    close(sock);
    raw[rn] = 0;

    if(rn > 12 && memcmp(raw, "HTTP/1.", 7) == 0) *http_status = atoi((char*)raw + 9);

    int hdr_end = -1;
    for(int i = 0; i + 3 < rn; i++)
        if(raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
            hdr_end = i + 4;
            break;
        }
    if(hdr_end < 0) {
        free(raw);
        return 0;
    }

    bool chunked = false;
    for(int i = 0; i + 6 < hdr_end; i++)
        if((raw[i] | 0x20) == 'c' && (raw[i + 1] | 0x20) == 'h' && (raw[i + 2] | 0x20) == 'u' &&
           (raw[i + 3] | 0x20) == 'n' && (raw[i + 4] | 0x20) == 'k' && (raw[i + 5] | 0x20) == 'e' &&
           (raw[i + 6] | 0x20) == 'd') {
            chunked = true;
            break;
        }

    int out = 0;
    if(chunked) {
        int p = hdr_end;
        while(p < rn && out < resp_cap) {
            int sz = 0, got = 0;
            while(p < rn && raw[p] != '\r') {
                char ch = raw[p++];
                int v = (ch >= '0' && ch <= '9') ? ch - '0'
                        : (ch >= 'a' && ch <= 'f') ? ch - 'a' + 10
                        : (ch >= 'A' && ch <= 'F') ? ch - 'A' + 10
                                                   : -1;
                if(v < 0) break;
                sz = sz * 16 + v;
                got = 1;
            }
            while(p < rn && raw[p] != '\n') p++;
            if(p < rn) p++;
            if(!got || sz == 0) break;
            for(int i = 0; i < sz && p < rn && out < resp_cap; i++) resp_body[out++] = raw[p++];
            if(p + 1 < rn && raw[p] == '\r' && raw[p + 1] == '\n') p += 2;
        }
    } else {
        for(int i = hdr_end; i < rn && out < resp_cap; i++) resp_body[out++] = raw[i];
    }
    free(raw);
    return out;
}

/* Probiert den IPP-Request an mehreren Endpunkten (der vom Drucker gemeldete rp
 * zuerst, dann gaengige Pfade). Erste HTTP-2xx-Antwort gewinnt; sonst wird der
 * erste echte HTTP-Fehlercode gemeldet. port_out/path_out = benutzter Endpunkt. */
static int pp_ipp_transact(
    const Printer* pr,
    const uint8_t* body,
    int body_len,
    uint8_t* resp,
    int resp_cap,
    int* status_out,
    uint16_t* port_out,
    char* path_out) {
    struct {
        uint16_t port;
        char path[PP_RP_MAX];
    } cand[5];
    int nc = 0;
    uint16_t pp = pr->ipp_port ? pr->ipp_port : 631;
    cand[nc].port = pp;
    strncpy(cand[nc].path, pr->rp[0] ? pr->rp : "ipp/print", PP_RP_MAX - 1);
    cand[nc].path[PP_RP_MAX - 1] = 0;
    nc++;

    static const char* fallback[] = {"ipp/print", "ipp/printer", "ipp/lp", "ipp"};
    for(int i = 0; i < 4 && nc < 5; i++) {
        bool dup = false;
        for(int j = 0; j < nc; j++)
            if(cand[j].port == 631 && strcmp(cand[j].path, fallback[i]) == 0) dup = true;
        if(dup) continue;
        cand[nc].port = 631;
        strncpy(cand[nc].path, fallback[i], PP_RP_MAX - 1);
        cand[nc].path[PP_RP_MAX - 1] = 0;
        nc++;
    }

    *status_out = 0;
    *port_out = pp;
    if(path_out) {
        strncpy(path_out, cand[0].path, PP_RP_MAX - 1);
        path_out[PP_RP_MAX - 1] = 0;
    }

    bool remembered = false;
    for(int i = 0; i < nc; i++) {
        int st = 0;
        int rl = pp_http_post(pr->ip, cand[i].port, cand[i].path, body, body_len, resp, resp_cap, &st);
        if(rl >= 0 && st >= 200 && st < 300) {
            *status_out = st;
            *port_out = cand[i].port;
            if(path_out) {
                strncpy(path_out, cand[i].path, PP_RP_MAX - 1);
                path_out[PP_RP_MAX - 1] = 0;
            }
            return rl;
        }
        if(rl >= 0 && st != 0 && !remembered) {
            *status_out = st;
            *port_out = cand[i].port;
            if(path_out) {
                strncpy(path_out, cand[i].path, PP_RP_MAX - 1);
                path_out[PP_RP_MAX - 1] = 0;
            }
            remembered = true;
        }
    }
    return -1;
}

/* ── IPP-Druck (PDF) ────────────────────────────────────────────────── */

/* Minimales einseitiges PDF mit grossem "YOU GOT PRANKED". xref-Offsets werden
 * zur Laufzeit korrekt berechnet (sonst verwerfen strenge Interpreter die Datei). */
static int build_pdf(char* o, int cap) {
    int off[6];
    int p = 0;
    p += snprintf(o + p, cap - p, "%%PDF-1.4\n");
    off[1] = p;
    p += snprintf(o + p, cap - p, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = p;
    p += snprintf(o + p, cap - p, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = p;
    p += snprintf(
        o + p,
        cap - p,
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] "
        "/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>\nendobj\n");
    off[4] = p;
    p += snprintf(
        o + p, cap - p, "4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>\nendobj\n");

    char stream[160];
    int slen = snprintf(
        stream,
        sizeof(stream),
        "BT /F1 34 Tf 70 560 Td (YOU GOT PRANKED) Tj ET\n"
        "BT /F1 12 Tf 70 525 Td (============================) Tj ET\n");
    off[5] = p;
    p += snprintf(o + p, cap - p, "5 0 obj\n<< /Length %d >>\nstream\n", slen);
    memcpy(o + p, stream, slen);
    p += slen;
    p += snprintf(o + p, cap - p, "endstream\nendobj\n");

    int xref = p;
    p += snprintf(o + p, cap - p, "xref\n0 6\n0000000000 65535 f \n");
    for(int i = 1; i <= 5; i++) p += snprintf(o + p, cap - p, "%010d 00000 n \n", off[i]);
    p += snprintf(o + p, cap - p, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n", xref);
    return p;
}

static int ipp_attr(uint8_t* b, int p, uint8_t tag, const char* name, const char* val) {
    int nl = strlen(name), vl = strlen(val);
    b[p++] = tag;
    b[p++] = (nl >> 8) & 0xFF; b[p++] = nl & 0xFF;
    memcpy(&b[p], name, nl); p += nl;
    b[p++] = (vl >> 8) & 0xFF; b[p++] = vl & 0xFF;
    memcpy(&b[p], val, vl); p += vl;
    return p;
}

/* Baut die IPP-Print-Job-Nachricht (inkl. PDF) nach msg, liefert die Laenge. */
static int build_ipp(uint8_t* msg, const char* uri, uint16_t copies, const char* pdf, int pdf_len) {
    int p = 0;
    msg[p++] = 1; msg[p++] = 1; /* version 1.1 */
    msg[p++] = 0; msg[p++] = 2; /* operation-id: Print-Job */
    msg[p++] = 0; msg[p++] = 0; msg[p++] = 0; msg[p++] = 1; /* request-id */
    msg[p++] = 0x01; /* operation-attributes-tag */
    p = ipp_attr(msg, p, 0x47, "attributes-charset", "utf-8");
    p = ipp_attr(msg, p, 0x48, "attributes-natural-language", "en");
    p = ipp_attr(msg, p, 0x45, "printer-uri", uri);
    p = ipp_attr(msg, p, 0x42, "requesting-user-name", "prank");
    p = ipp_attr(msg, p, 0x42, "job-name", "YOU GOT PRANKED");
    p = ipp_attr(msg, p, 0x49, "document-format", "application/pdf");
    msg[p++] = 0x02; /* job-attributes-tag */
    /* copies (integer, tag 0x21) */
    const char* cn = "copies";
    int cnl = strlen(cn);
    msg[p++] = 0x21;
    msg[p++] = 0; msg[p++] = cnl;
    memcpy(&msg[p], cn, cnl); p += cnl;
    msg[p++] = 0; msg[p++] = 4;
    msg[p++] = (copies >> 24) & 0xFF; msg[p++] = (copies >> 16) & 0xFF;
    msg[p++] = (copies >> 8) & 0xFF; msg[p++] = copies & 0xFF;
    msg[p++] = 0x03; /* end-of-attributes-tag */
    memcpy(&msg[p], pdf, pdf_len); p += pdf_len;
    return p;
}

static void pp_print_ipp(App* app, const Printer* pr, uint16_t copies) {
    char result[48];
    result[0] = 0;

    char* pdf = malloc(1024);
    uint8_t* msg = malloc(4096);
    uint8_t* resp = malloc(512);
    if(!pdf || !msg || !resp) {
        snprintf(result, sizeof(result), "Kein Speicher");
    } else {
        int pdf_len = build_pdf(pdf, 1024);
        const char* rp = pr->rp[0] ? pr->rp : "ipp/print";
        unsigned a = pr->ip & 0xFF, b = (pr->ip >> 8) & 0xFF, c = (pr->ip >> 16) & 0xFF,
                 d = (pr->ip >> 24) & 0xFF;
        char uri[96];
        snprintf(uri, sizeof(uri), "ipp://%u.%u.%u.%u:%u/%s", a, b, c, d, pr->ipp_port, rp);

        int ipp_len = build_ipp(msg, uri, copies, pdf, pdf_len);
        int status = 0;
        uint16_t uport = 0;
        char upath[PP_RP_MAX];
        int rl = pp_ipp_transact(pr, msg, ipp_len, resp, 512, &status, &uport, upath);

        if(rl < 0 && status == 0) {
            snprintf(result, sizeof(result), "IPP: keine Antwort (TLS/Port?)");
        } else if(status < 200 || status >= 300) {
            snprintf(result, sizeof(result), "IPP HTTP %d @%u/%s", status, uport, upath);
        } else {
            int ic = (rl >= 4) ? ((resp[2] << 8) | resp[3]) : -1;
            if(ic >= 0 && ic <= 0x00FF)
                snprintf(result, sizeof(result), "IPP ok (0x%04X) %ux", ic, (unsigned)copies);
            else
                snprintf(result, sizeof(result), "IPP-Fehler 0x%04X", ic);
        }
    }

    if(pdf) free(pdf);
    if(msg) free(msg);
    if(resp) free(resp);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    strncpy(app->result, result, sizeof(app->result) - 1);
    app->result[sizeof(app->result) - 1] = 0;
    furi_mutex_release(app->mutex);
}

/* ── IPP Get-Printer-Attributes: fragt Modell + unterstuetzte Formate ab ── */
static int build_ipp_getattr(uint8_t* msg, const char* uri) {
    int p = 0;
    msg[p++] = 1;
    msg[p++] = 1;
    msg[p++] = 0;
    msg[p++] = 0x0B; /* Get-Printer-Attributes */
    msg[p++] = 0;
    msg[p++] = 0;
    msg[p++] = 0;
    msg[p++] = 1;
    msg[p++] = 0x01; /* operation-attributes-tag */
    p = ipp_attr(msg, p, 0x47, "attributes-charset", "utf-8");
    p = ipp_attr(msg, p, 0x48, "attributes-natural-language", "en");
    p = ipp_attr(msg, p, 0x45, "printer-uri", uri);
    /* requested-attributes (keyword, 1setOf) */
    p = ipp_attr(msg, p, 0x44, "requested-attributes", "printer-make-and-model");
    static const char* more[] = {"document-format-supported", "urf-supported"};
    for(unsigned k = 0; k < 2; k++) {
        int vl = strlen(more[k]);
        msg[p++] = 0x44;
        msg[p++] = 0;
        msg[p++] = 0; /* Namenslaenge 0 => 1setOf-Fortsetzung */
        msg[p++] = (vl >> 8) & 0xFF;
        msg[p++] = vl & 0xFF;
        memcpy(&msg[p], more[k], vl);
        p += vl;
    }
    msg[p++] = 0x03; /* end-of-attributes-tag */
    return p;
}

static void pp_query_ipp(App* app, const Printer* pr) {
    char mm[40] = "?";
    char fmt[48] = "";
    char ep[28] = "-";
    char result[48];
    result[0] = 0;

    uint8_t* msg = malloc(1024);
    uint8_t* resp = malloc(8192);
    if(!msg || !resp) {
        snprintf(result, sizeof(result), "Kein Speicher");
    } else {
        const char* rp = pr->rp[0] ? pr->rp : "ipp/print";
        unsigned a = pr->ip & 0xFF, b = (pr->ip >> 8) & 0xFF, c = (pr->ip >> 16) & 0xFF,
                 d = (pr->ip >> 24) & 0xFF;
        char uri[96];
        snprintf(uri, sizeof(uri), "ipp://%u.%u.%u.%u:%u/%s", a, b, c, d, pr->ipp_port, rp);

        int len = build_ipp_getattr(msg, uri);
        int status = 0;
        uint16_t uport = 0;
        char upath[PP_RP_MAX];
        int rl = pp_ipp_transact(pr, msg, len, resp, 8192, &status, &uport, upath);
        snprintf(ep, sizeof(ep), "%u/%s", uport, upath);

        if(rl < 0 && status == 0) {
            snprintf(result, sizeof(result), "Info: keine Antwort (TLS/Port?)");
        } else if(status < 200 || status >= 300) {
            snprintf(result, sizeof(result), "Info HTTP %d", status);
        } else {
            bool pdf = false, urf = false, pwg = false, jpg = false, ps = false, pcl = false;
            char lastname[48] = "";
            int p = 8;
            while(p < rl) {
                uint8_t tag = resp[p++];
                if(tag <= 0x05) {
                    if(tag == 0x03) break; /* end-of-attributes */
                    continue; /* Gruppen-Delimiter */
                }
                if(p + 2 > rl) break;
                int nl = (resp[p] << 8) | resp[p + 1];
                p += 2;
                if(p + nl > rl) break;
                char nm[48];
                int cn = nl < 47 ? nl : 47;
                memcpy(nm, &resp[p], cn);
                nm[cn] = 0;
                p += nl;
                if(p + 2 > rl) break;
                int vl = (resp[p] << 8) | resp[p + 1];
                p += 2;
                if(p + vl > rl) break;

                const char* name = nl ? nm : lastname;
                if(nl) {
                    strncpy(lastname, nm, sizeof(lastname) - 1);
                    lastname[sizeof(lastname) - 1] = 0;
                }

                if(!strcmp(name, "printer-make-and-model")) {
                    int cv = vl < 39 ? vl : 39;
                    memcpy(mm, &resp[p], cv);
                    mm[cv] = 0;
                } else if(
                    !strcmp(name, "document-format-supported") ||
                    !strcmp(name, "urf-supported")) {
                    char v[80];
                    int cv = vl < 79 ? vl : 79;
                    memcpy(v, &resp[p], cv);
                    v[cv] = 0;
                    if(strstr(v, "application/pdf")) pdf = true;
                    if(strstr(v, "image/urf") || !strcmp(name, "urf-supported")) urf = true;
                    if(strstr(v, "image/pwg-raster")) pwg = true;
                    if(strstr(v, "image/jpeg")) jpg = true;
                    if(strstr(v, "postscript")) ps = true;
                    if(strstr(v, "pcl") || strstr(v, "PCL")) pcl = true;
                }
                p += vl;
            }
            snprintf(
                fmt,
                sizeof(fmt),
                "%s%s%s%s%s%s",
                pdf ? "PDF " : "",
                urf ? "URF " : "",
                pwg ? "PWG " : "",
                jpg ? "JPG " : "",
                ps ? "PS " : "",
                pcl ? "PCL " : "");
            if(!fmt[0]) strcpy(fmt, "(keine erkannt)");
            snprintf(
                result, sizeof(result), "Info geholt (IPP 0x%04X)", (resp[2] << 8) | resp[3]);
        }
    }

    if(msg) free(msg);
    if(resp) free(resp);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    strncpy(app->info_mm, mm, sizeof(app->info_mm) - 1);
    app->info_mm[sizeof(app->info_mm) - 1] = 0;
    strncpy(app->info_fmt, fmt, sizeof(app->info_fmt) - 1);
    app->info_fmt[sizeof(app->info_fmt) - 1] = 0;
    strncpy(app->info_ep, ep, sizeof(app->info_ep) - 1);
    app->info_ep[sizeof(app->info_ep) - 1] = 0;
    app->info_view = true;
    strncpy(app->result, result, sizeof(app->result) - 1);
    app->result[sizeof(app->result) - 1] = 0;
    furi_mutex_release(app->mutex);
}

/* ── URF-Raster (image/urf): echtes Bitmap, das der Brother rendert ───── */

/* 5x7-Font. 7 Zeilen pro Glyph, je 5 Bit (Bit4 = linke Spalte). */
static const uint8_t PP_FONT_AZ[26][7] = {
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* A */
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, /* B */
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, /* C */
    {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}, /* D */
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, /* E */
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, /* F */
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E}, /* G */
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* H */
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* I */
    {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C}, /* J */
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, /* L */
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, /* M */
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, /* N */
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* O */
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, /* P */
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, /* Q */
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, /* R */
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, /* S */
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* U */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, /* V */
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, /* W */
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, /* X */
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, /* Y */
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, /* Z */
};
static const uint8_t PP_FONT_09[10][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, /* 0 */
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* 1 */
    {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}, /* 2 */
    {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, /* 3 */
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, /* 4 */
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, /* 5 */
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, /* 6 */
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, /* 7 */
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, /* 8 */
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, /* 9 */
};

static const uint8_t* pp_glyph(char ch) {
    static const uint8_t SP[7] = {0, 0, 0, 0, 0, 0, 0};
    static const uint8_t EXCL[7] = {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04};
    static const uint8_t QUES[7] = {0x0E, 0x11, 0x01, 0x06, 0x04, 0x00, 0x04};
    static const uint8_t DOT[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06};
    static const uint8_t COMMA[7] = {0x00, 0x00, 0x00, 0x00, 0x06, 0x04, 0x08};
    static const uint8_t DASH[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    static const uint8_t COLON[7] = {0x00, 0x06, 0x06, 0x00, 0x06, 0x06, 0x00};
    if(ch >= 'A' && ch <= 'Z') return PP_FONT_AZ[ch - 'A'];
    if(ch >= 'a' && ch <= 'z') return PP_FONT_AZ[ch - 'a'];
    if(ch >= '0' && ch <= '9') return PP_FONT_09[ch - '0'];
    switch(ch) {
        case '!': return EXCL;
        case '?': return QUES;
        case '.': return DOT;
        case ',': return COMMA;
        case '-': return DASH;
        case ':': return COLON;
        default: return SP;
    }
}

/* HTTP-chunked-Writer: puffert und schickt als chunks, damit das grosse Raster
 * nicht komplett in den RAM muss. */
typedef struct {
    int sock;
    uint8_t* buf;
    int len;
    int cap;
    bool ok;
} ChunkW;

static void cw_flush(ChunkW* w) {
    if(!w->ok || w->len == 0) return;
    char h[16];
    int hl = snprintf(h, sizeof(h), "%x\r\n", (unsigned)w->len);
    if(!pp_send_all(w->sock, h, hl) || !pp_send_all(w->sock, (char*)w->buf, w->len) ||
       !pp_send_all(w->sock, "\r\n", 2)) {
        w->ok = false;
        return;
    }
    w->len = 0;
}

static void cw_push(ChunkW* w, const uint8_t* d, int n) {
    while(w->ok && n > 0) {
        int space = w->cap - w->len;
        int c = n < space ? n : space;
        memcpy(w->buf + w->len, d, c);
        w->len += c;
        d += c;
        n -= c;
        if(w->len == w->cap) cw_flush(w);
    }
}

static void cw_end(ChunkW* w) {
    cw_flush(w);
    if(w->ok) pp_send_all(w->sock, "0\r\n\r\n", 5);
}

/* Eine Rasterzeile nach CUPS-PackBits komprimieren (out: >= bytesPerLine*2+2). */
static void pp_emit_line(
    ChunkW* w, const uint8_t* pixels, int bytesPerLine, int rep, int bpp, uint8_t* out) {
    int o = 0;
    out[o++] = (uint8_t)(rep - 1);
    const uint8_t* pend = pixels + bytesPerLine;
    const uint8_t* plast = pend - bpp;
    const uint8_t* ptr = pixels;
    while(ptr < pend) {
        const uint8_t* start = ptr;
        ptr += bpp;
        if(ptr == pend) {
            out[o++] = 0;
            for(int k = 0; k < bpp; k++) out[o++] = start[k];
        } else if(memcmp(start, ptr, bpp) == 0) {
            int count = 2;
            for(; count < 128 && ptr < plast; count++, ptr += bpp)
                if(memcmp(ptr, ptr + bpp, bpp)) break;
            out[o++] = (uint8_t)(count - 1);
            for(int k = 0; k < bpp; k++) out[o++] = ptr[k];
            ptr += bpp;
        } else {
            int count = 1;
            for(; count < 128 && ptr < plast; count++, ptr += bpp)
                if(memcmp(ptr, ptr + bpp, bpp) == 0) break;
            if(ptr >= plast && count < 128) {
                count++;
                ptr += bpp;
            }
            out[o++] = (uint8_t)(257 - count);
            int nb = count * bpp;
            memcpy(out + o, start, nb);
            o += nb;
        }
    }
    cw_push(w, out, o);
}

static void pp_print_urf(App* app, const Printer* pr, uint16_t copies, const char* text) {
    char result[48];
    result[0] = 0;
    if(!text || !text[0]) text = "YOU GOT PRANKED";

    const int DPI = 300, W = 2480, H = 3508, BPP = 3; /* A4 @300dpi, sRGB */
    const int BPL = W * BPP;

    uint8_t* row = malloc(BPL);
    uint8_t* prev = malloc(BPL);
    uint8_t* cbuf = malloc(BPL * 2 + 8);
    uint8_t* chunk = malloc(4096);
    int sock = -1;

    if(!row || !prev || !cbuf || !chunk) {
        snprintf(result, sizeof(result), "Kein Speicher (Raster)");
        goto done;
    }

    const char* rp = pr->rp[0] ? pr->rp : "ipp/print";
    uint16_t port = pr->ipp_port ? pr->ipp_port : 631;
    unsigned a = pr->ip & 0xFF, b = (pr->ip >> 8) & 0xFF, c = (pr->ip >> 16) & 0xFF,
             d = (pr->ip >> 24) & 0xFF;

    sock = pp_tcp_connect(pr->ip, port);
    if(sock < 0) {
        snprintf(result, sizeof(result), "URF: keine Verbindung :%u", port);
        goto done;
    }
    struct timeval rtv = {.tv_sec = 15, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

    char hdr[256];
    int hl = snprintf(
        hdr,
        sizeof(hdr),
        "POST /%s HTTP/1.1\r\nHost: %u.%u.%u.%u:%u\r\n"
        "Content-Type: application/ipp\r\nTransfer-Encoding: chunked\r\n"
        "Connection: close\r\n\r\n",
        rp, a, b, c, d, port);
    if(!pp_send_all(sock, hdr, hl)) {
        snprintf(result, sizeof(result), "URF: Senden fehlgeschlagen");
        goto done;
    }

    ChunkW w = {.sock = sock, .buf = chunk, .len = 0, .cap = 4096, .ok = true};

    /* IPP-Attribute (Print-Job, document-format image/urf, copies) */
    char uri[96];
    snprintf(uri, sizeof(uri), "ipp://%u.%u.%u.%u:%u/%s", a, b, c, d, port, rp);
    uint8_t ia[384];
    int ip = 0;
    ia[ip++] = 1;
    ia[ip++] = 1;
    ia[ip++] = 0;
    ia[ip++] = 2; /* Print-Job */
    ia[ip++] = 0;
    ia[ip++] = 0;
    ia[ip++] = 0;
    ia[ip++] = 1;
    ia[ip++] = 0x01;
    ip = ipp_attr(ia, ip, 0x47, "attributes-charset", "utf-8");
    ip = ipp_attr(ia, ip, 0x48, "attributes-natural-language", "en");
    ip = ipp_attr(ia, ip, 0x45, "printer-uri", uri);
    ip = ipp_attr(ia, ip, 0x42, "requesting-user-name", "prank");
    ip = ipp_attr(ia, ip, 0x42, "job-name", "YOU GOT PRANKED");
    ip = ipp_attr(ia, ip, 0x49, "document-format", "image/urf");
    ia[ip++] = 0x02; /* job-attributes */
    const char* cn = "copies";
    int cnl = strlen(cn);
    ia[ip++] = 0x21;
    ia[ip++] = 0;
    ia[ip++] = cnl;
    memcpy(&ia[ip], cn, cnl);
    ip += cnl;
    ia[ip++] = 0;
    ia[ip++] = 4;
    ia[ip++] = (copies >> 24) & 0xFF;
    ia[ip++] = (copies >> 16) & 0xFF;
    ia[ip++] = (copies >> 8) & 0xFF;
    ia[ip++] = copies & 0xFF;
    ia[ip++] = 0x03; /* end-of-attributes */
    cw_push(&w, ia, ip);

    /* URF-Dateikopf + Seitenkopf */
    uint8_t fh[12] = {'U', 'N', 'I', 'R', 'A', 'S', 'T', 0, 0, 0, 0, 1};
    cw_push(&w, fh, 12);
    uint8_t ph[32];
    memset(ph, 0, sizeof(ph));
    ph[0] = 24; /* bpp (sRGB) */
    ph[1] = 1; /* colorspace sRGB */
    ph[2] = 0; /* duplex none */
    ph[3] = 4; /* quality normal */
    ph[12] = (W >> 24) & 0xFF;
    ph[13] = (W >> 16) & 0xFF;
    ph[14] = (W >> 8) & 0xFF;
    ph[15] = W & 0xFF;
    ph[16] = (H >> 24) & 0xFF;
    ph[17] = (H >> 16) & 0xFF;
    ph[18] = (H >> 8) & 0xFF;
    ph[19] = H & 0xFF;
    ph[20] = (DPI >> 24) & 0xFF;
    ph[21] = (DPI >> 16) & 0xFF;
    ph[22] = (DPI >> 8) & 0xFF;
    ph[23] = DPI & 0xFF;
    cw_push(&w, ph, 32);

    /* Text-Layout: Skalierung so, dass der Text auf die Breite passt */
    int n = strlen(text);
    if(n < 1) n = 1;
    int S = (W - 60) / (6 * n); /* 6 Font-Spalten (5 + 1 Abstand) pro Zeichen */
    if(S > 44) S = 44;
    if(S < 3) S = 3;
    int gw = 6 * S;
    int tw = n * gw;
    int tleft = (W - tw) / 2;
    if(tleft < 0) tleft = 0;
    int th = 7 * S;
    int ttop = (H - th) / 2;

    int rep = 0;
    for(int y = 0; y < H && w.ok && app->running; y++) {
        memset(row, 0xFF, BPL);
        if(y >= ttop && y < ttop + th) {
            int frow = (y - ttop) / S;
            for(int ci = 0; ci < n; ci++) {
                const uint8_t* g = pp_glyph(text[ci]);
                uint8_t bits = g[frow];
                for(int fc = 0; fc < 5; fc++) {
                    if(bits & (1 << (4 - fc))) {
                        int x0 = tleft + ci * gw + fc * S;
                        for(int xx = 0; xx < S; xx++) {
                            int x = x0 + xx;
                            if(x >= 0 && x < W) {
                                row[x * 3] = 0;
                                row[x * 3 + 1] = 0;
                                row[x * 3 + 2] = 0;
                            }
                        }
                    }
                }
            }
        }
        if(y > 0 && rep < 256 && memcmp(row, prev, BPL) == 0) {
            rep++;
            continue;
        }
        if(y > 0) pp_emit_line(&w, prev, BPL, rep, BPP, cbuf);
        memcpy(prev, row, BPL);
        rep = 1;
    }
    if(w.ok && app->running) pp_emit_line(&w, prev, BPL, rep, BPP, cbuf);
    cw_end(&w);

    if(!w.ok) {
        snprintf(result, sizeof(result), "URF: Senden abgebrochen");
        goto done;
    }

    /* Antwort lesen + IPP-Status bestimmen */
    uint8_t rbuf[512];
    int rn = recv(sock, rbuf, sizeof(rbuf) - 1, 0);
    if(rn <= 0) {
        snprintf(result, sizeof(result), "URF gesendet (keine Antwort)");
        goto done;
    }
    rbuf[rn] = 0;
    int he = -1;
    for(int i = 0; i + 3 < rn; i++)
        if(rbuf[i] == '\r' && rbuf[i + 1] == '\n' && rbuf[i + 2] == '\r' && rbuf[i + 3] == '\n') {
            he = i + 4;
            break;
        }
    int http = (rn > 12 && memcmp(rbuf, "HTTP/1.", 7) == 0) ? atoi((char*)rbuf + 9) : 0;
    int body = he;
    if(he >= 0) {
        /* bei chunked: Hex-Groessenzeile ueberspringen */
        bool chunked = false;
        for(int i = 0; i + 6 < he; i++)
            if((rbuf[i] | 0x20) == 'c' && (rbuf[i + 1] | 0x20) == 'h' &&
               (rbuf[i + 2] | 0x20) == 'u' && (rbuf[i + 3] | 0x20) == 'n' &&
               (rbuf[i + 4] | 0x20) == 'k' && (rbuf[i + 5] | 0x20) == 'e' &&
               (rbuf[i + 6] | 0x20) == 'd') {
                chunked = true;
                break;
            }
        if(chunked) {
            while(body < rn && rbuf[body] != '\n') body++;
            body++;
        }
    }
    if(he >= 0 && body + 4 <= rn) {
        int ic = (rbuf[body + 2] << 8) | rbuf[body + 3];
        if(ic >= 0 && ic <= 0x00FF)
            snprintf(result, sizeof(result), "URF ok (0x%04X) %ux", ic, (unsigned)copies);
        else
            snprintf(result, sizeof(result), "URF IPP 0x%04X", ic);
    } else if(http >= 200 && http < 300) {
        snprintf(result, sizeof(result), "URF ok (HTTP %d) %ux", http, (unsigned)copies);
    } else {
        snprintf(result, sizeof(result), "URF HTTP %d", http);
    }

done:
    if(sock >= 0) close(sock);
    if(row) free(row);
    if(prev) free(prev);
    if(cbuf) free(cbuf);
    if(chunk) free(chunk);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    strncpy(app->result, result, sizeof(app->result) - 1);
    app->result[sizeof(app->result) - 1] = 0;
    furi_mutex_release(app->mutex);
}

/* ── Roh-Druck Port 9100 (PS/PCL/Txt) ───────────────────────────────── */
static const char PP_PS[] =
    "%!PS-Adobe-3.0\n"
    "/Helvetica-Bold findfont 30 scalefont setfont\n"
    "72 520 moveto (YOU GOT PRANKED) show\n"
    "showpage\n"
    "\x04";

static const char PP_PCL[] =
    "\x1B" "E"
    "\r\n\r\n\r\n       ============================\r\n\r\n"
    "              YOU GOT PRANKED\r\n\r\n"
    "       ============================\r\n"
    "\x0C" "\x1B" "E";

static const char PP_TXT[] =
    "\r\n\r\n  ============================\r\n\r\n"
    "        YOU GOT PRANKED\r\n\r\n"
    "  ============================\r\n\r\n\r\n"
    "\x0C";

static void pp_print_raw(App* app, uint32_t ip, uint16_t copies, uint8_t mode) {
    const char* page = mode == 1 ? PP_PS : mode == 2 ? PP_PCL : PP_TXT;
    size_t page_len = (mode == 1 ? sizeof(PP_PS) : mode == 2 ? sizeof(PP_PCL) : sizeof(PP_TXT)) - 1;

    char result[48];
    result[0] = 0;
    uint16_t sent = 0;

    int sock = pp_tcp_connect(ip, PP_RAW_PORT);
    if(sock < 0) {
        snprintf(result, sizeof(result), "Kein Port 9100 (kein RAW?)");
    } else {
        bool ok = true;
        for(uint16_t i = 0; i < copies && app->running; i++) {
            if(!pp_send_all(sock, page, page_len)) {
                ok = false;
                break;
            }
            sent = i + 1;
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            app->sent = sent;
            furi_mutex_release(app->mutex);
        }
        close(sock);
        snprintf(
            result, sizeof(result), ok ? "Gesendet: %u Seite(n)" : "Abbruch nach %u",
            (unsigned)sent);
    }
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    strncpy(app->result, result, sizeof(app->result) - 1);
    app->result[sizeof(app->result) - 1] = 0;
    furi_mutex_release(app->mutex);
}

static void pp_print(App* app, const Printer* pr, uint16_t copies, uint8_t mode, const char* text) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->printing = true;
    app->sent = 0;
    app->result[0] = 0;
    furi_mutex_release(app->mutex);

    if(mode == 0)
        pp_print_ipp(app, pr, copies);
    else if(mode == 4)
        pp_query_ipp(app, pr);
    else if(mode == 5)
        pp_print_urf(app, pr, copies, text);
    else
        pp_print_raw(app, pr->ip, copies, mode);

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->printing = false;
    furi_mutex_release(app->mutex);
}

/* ── Worker ─────────────────────────────────────────────────────────── */
static void pp_worker(void* ctx) {
    App* app = ctx;

    while(app->running) {
        pp_set_state(app, StCheck);
        uint32_t ip = pp_sta_ip();
        if(ip == 0) {
            pp_set_state(app, StNoWifi);
            while(app->running) {
                furi_mutex_acquire(app->mutex, FuriWaitForever);
                bool rc = app->req_recheck;
                app->req_recheck = false;
                furi_mutex_release(app->mutex);
                if(rc) break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->ip = ip;
        furi_mutex_release(app->mutex);

        pp_set_state(app, StScanPrinters);
        pp_scan_printers(app, ip);
        pp_set_state(app, StReady);

        bool leave = false;
        while(app->running && !leave) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            bool do_print = app->req_print;
            bool do_rescan = app->req_printer_rescan;
            bool recheck = app->req_recheck;
            Printer pr = app->req_printer;
            uint16_t pc = app->req_copies;
            uint8_t pm = app->req_mode;
            char txt[40];
            strncpy(txt, app->req_text, sizeof(txt));
            txt[sizeof(txt) - 1] = 0;
            app->req_print = false;
            app->req_printer_rescan = false;
            app->req_recheck = false;
            furi_mutex_release(app->mutex);

            if(recheck || do_rescan) {
                leave = true;
            } else if(do_print) {
                pp_print(app, &pr, pc, pm, txt);
            } else if(pp_sta_ip() == 0) {
                leave = true;
            } else {
                vTaskDelay(pdMS_TO_TICKS(80));
            }
        }
    }

    app->worker_alive = false;
    vTaskDelete(NULL);
}

/* ── GUI ─────────────────────────────────────────────────────────────── */
static void fmt_ip(uint32_t ip, char* out, size_t len) {
    snprintf(
        out,
        len,
        "%lu.%lu.%lu.%lu",
        (unsigned long)(ip & 0xFF),
        (unsigned long)((ip >> 8) & 0xFF),
        (unsigned long)((ip >> 16) & 0xFF),
        (unsigned long)((ip >> 24) & 0xFF));
}

static const char* pp_mode_name(uint8_t mode) {
    return mode == 0 ? "IPP" :
           mode == 1 ? "PS" :
           mode == 2 ? "PCL" :
           mode == 3 ? "Txt" :
           mode == 4 ? "Info" :
                       "URF";
}

/* Zeichensatz der Texteingabe: 0=FERTIG, 1=LOESCHEN, ab 2 druckbare Zeichen. */
#define PP_CS_DONE 0
#define PP_CS_DEL 1
#define PP_CS_N 43
static char pp_charset(int i) {
    if(i == 2) return ' ';
    if(i >= 3 && i <= 28) return (char)('A' + (i - 3));
    if(i >= 29 && i <= 38) return (char)('0' + (i - 29));
    if(i == 39) return '!';
    if(i == 40) return '?';
    if(i == 41) return '.';
    if(i == 42) return '-';
    return ' ';
}

static const int ROW_H = 11;
static const int FIRST_Y = 22;
static const int VISIBLE = 4;

static void pp_draw(Canvas* canvas, void* model) {
    App* app = *(App**)model;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    PpState state = app->state;
    uint32_t ip = app->ip;
    uint8_t pc = app->printer_count;
    uint32_t sel = app->sel;
    uint32_t top = app->top;
    uint16_t copies = app->copies;
    uint8_t mode = app->mode;
    bool printing = app->printing;
    uint16_t sent = app->sent;
    uint8_t scan_pct = app->scan_pct;
    bool info_view = app->info_view;
    char info_mm[40], info_fmt[48], info_ep[28];
    strncpy(info_mm, app->info_mm, sizeof(info_mm));
    info_mm[sizeof(info_mm) - 1] = 0;
    strncpy(info_fmt, app->info_fmt, sizeof(info_fmt));
    info_fmt[sizeof(info_fmt) - 1] = 0;
    strncpy(info_ep, app->info_ep, sizeof(info_ep));
    info_ep[sizeof(info_ep) - 1] = 0;
    char print_text[40], edit_buf[40];
    strncpy(print_text, app->print_text, sizeof(print_text));
    print_text[sizeof(print_text) - 1] = 0;
    strncpy(edit_buf, app->edit_buf, sizeof(edit_buf));
    edit_buf[sizeof(edit_buf) - 1] = 0;
    uint8_t edit_len = app->edit_len;
    int edit_sel = app->edit_sel;
    char result[48];
    strncpy(result, app->result, sizeof(result));
    result[sizeof(result) - 1] = 0;
    Printer prs[PP_MAX_PRINTERS];
    memcpy(prs, app->printers, sizeof(prs));
    furi_mutex_release(app->mutex);

    char buf[64];
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "Printer Prank");
    canvas_set_font(canvas, FontSecondary);

    if(state == StCheck) {
        canvas_draw_str(canvas, 2, 30, "Pruefe WLAN...");
        return;
    }
    if(state == StNoWifi) {
        canvas_draw_str(canvas, 2, 26, "Nicht im WLAN.");
        canvas_draw_str(canvas, 2, 38, "Erst per Firmware-WLAN");
        canvas_draw_str(canvas, 2, 48, "verbinden, dann OK.");
        elements_button_center(canvas, "Pruefen");
        return;
    }
    if(state == StScanPrinters) {
        if(scan_pct == 0)
            canvas_draw_str(canvas, 2, 30, "Suche Drucker (mDNS)...");
        else {
            snprintf(buf, sizeof(buf), "Scanne Subnetz %u%%", (unsigned)scan_pct);
            canvas_draw_str(canvas, 2, 30, buf);
        }
        snprintf(buf, sizeof(buf), "gefunden: %u", (unsigned)pc);
        canvas_draw_str(canvas, 2, 42, buf);
        return;
    }

    if(state == StEditText) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str(canvas, 2, 10, "Text eingeben");
        canvas_set_font(canvas, FontSecondary);
        /* aktueller Text mit Cursor, hinten abgeschnitten wenn zu lang */
        char line[32];
        const char* src = edit_buf;
        if(edit_len > 26) src = edit_buf + (edit_len - 26);
        snprintf(line, sizeof(line), "%s_", src);
        canvas_draw_str(canvas, 2, 26, line);
        /* aktuelle Auswahl gross in der Mitte */
        char selbuf[20];
        if(edit_sel == PP_CS_DONE)
            snprintf(selbuf, sizeof(selbuf), ">> FERTIG <<");
        else if(edit_sel == PP_CS_DEL)
            snprintf(selbuf, sizeof(selbuf), ">> LOESCHEN <<");
        else {
            char ch = pp_charset(edit_sel);
            snprintf(selbuf, sizeof(selbuf), ">  %c  <", ch == ' ' ? '_' : ch);
        }
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str(canvas, 20, 46, selbuf);
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, 2, 62, "Rad=Zeichen OK=waehlen");
        return;
    }

    if(printing) {
        if(mode == 4)
            snprintf(buf, sizeof(buf), "Frage Drucker ab...");
        else if(mode == 5)
            snprintf(buf, sizeof(buf), "Sende Raster (URF)...");
        else if(mode == 0)
            snprintf(buf, sizeof(buf), "Drucke (IPP)...");
        else
            snprintf(buf, sizeof(buf), "Drucke... %u/%u", (unsigned)sent, (unsigned)copies);
        canvas_draw_str(canvas, 2, 24, buf);
        if(result[0]) canvas_draw_str(canvas, 2, 40, result);
        return;
    }

    if(info_view) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str(canvas, 2, 10, "Drucker-Info");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, 2, 24, "Modell:");
        char mmbuf[32];
        snprintf(mmbuf, sizeof(mmbuf), "%.30s", info_mm);
        canvas_draw_str(canvas, 2, 34, mmbuf);
        char fbuf[52];
        snprintf(fbuf, sizeof(fbuf), "Formate: %s", info_fmt);
        canvas_draw_str(canvas, 2, 46, fbuf);
        char ebuf[40];
        snprintf(ebuf, sizeof(ebuf), "via %s", info_ep);
        canvas_draw_str(canvas, 2, 56, ebuf);
        elements_button_center(canvas, "OK");
        return;
    }

    if(ip) {
        fmt_ip(ip, buf, sizeof(buf));
        canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, buf);
    }

    uint32_t total_rows = 3u + pc + 1u;
    for(uint32_t r = top; r < top + VISIBLE && r < total_rows; r++) {
        int y = FIRST_Y + (int)(r - top) * ROW_H;
        if(r == 0) {
            snprintf(buf, sizeof(buf), "Kopien: %s", copies >= 100 ? "100x" : "1x");
        } else if(r == 1) {
            snprintf(buf, sizeof(buf), "Modus: %s", pp_mode_name(mode));
        } else if(r == 2) {
            snprintf(buf, sizeof(buf), "Text: %.16s", print_text);
        } else if(r <= 2u + pc) {
            char ipbuf[16];
            fmt_ip(prs[r - 3].ip, ipbuf, sizeof(ipbuf));
            const char* nm = prs[r - 3].name[0] ? prs[r - 3].name : "Drucker";
            snprintf(buf, sizeof(buf), "%.18s %s", nm, ipbuf);
        } else {
            snprintf(buf, sizeof(buf), "Rescan");
        }
        if(r == sel) {
            canvas_draw_box(canvas, 0, y - 9, 128, ROW_H);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_str(canvas, 4, y, buf);
        canvas_set_color(canvas, ColorBlack);
    }
    if(pc == 0)
        canvas_draw_str(canvas, 4, FIRST_Y + VISIBLE * ROW_H, "(keine Drucker - Rescan)");
    else if(result[0])
        canvas_draw_str(canvas, 2, 62, result);
}

static void pp_move(App* app, int dir, uint32_t total) {
    if(dir < 0 && app->sel > 0) app->sel--;
    if(dir > 0 && app->sel + 1 < total) app->sel++;
    if(app->sel < app->top) app->top = app->sel;
    if(app->sel >= app->top + (uint32_t)VISIBLE) app->top = app->sel - VISIBLE + 1;
}

static bool pp_input(InputEvent* event, void* ctx) {
    App* app = ctx;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return true;

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    PpState st = app->state;
    bool busy = app->printing;
    uint8_t pc = app->printer_count;
    bool info_view = app->info_view;
    furi_mutex_release(app->mutex);

    int dir = 0;
    if(event->key == InputKeyUp || event->key == InputKeyLeft) dir = -1;
    else if(event->key == InputKeyDown || event->key == InputKeyRight) dir = 1;

    /* Info-Panel: jede Taste schliesst es wieder */
    if(info_view && event->type == InputTypeShort) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->info_view = false;
        furi_mutex_release(app->mutex);
        return true;
    }

    /* Texteingabe: Rad waehlt Zeichen, OK uebernimmt, Back/FERTIG beendet */
    if(st == StEditText) {
        if(dir) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            app->edit_sel = (app->edit_sel + (dir > 0 ? 1 : -1) + PP_CS_N) % PP_CS_N;
            furi_mutex_release(app->mutex);
        } else if(
            event->type == InputTypeShort &&
            (event->key == InputKeyBack ||
             (event->key == InputKeyOk && app->edit_sel == PP_CS_DONE))) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            app->edit_buf[app->edit_len] = 0;
            if(app->edit_buf[0] == 0) strcpy(app->edit_buf, "YOU GOT PRANKED");
            strncpy(app->print_text, app->edit_buf, sizeof(app->print_text) - 1);
            app->print_text[sizeof(app->print_text) - 1] = 0;
            app->state = StReady;
            furi_mutex_release(app->mutex);
        } else if(event->key == InputKeyOk && event->type == InputTypeShort) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            if(app->edit_sel == PP_CS_DEL) {
                if(app->edit_len > 0) app->edit_len--;
                app->edit_buf[app->edit_len] = 0;
            } else if(app->edit_len < sizeof(app->edit_buf) - 1) {
                app->edit_buf[app->edit_len++] = pp_charset(app->edit_sel);
                app->edit_buf[app->edit_len] = 0;
            }
            furi_mutex_release(app->mutex);
        }
        return true;
    }

    if(event->key == InputKeyBack && event->type == InputTypeShort) {
        view_dispatcher_stop(app->vd);
        return true;
    }

    if(st == StNoWifi && event->key == InputKeyOk && event->type == InputTypeShort) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->req_recheck = true;
        furi_mutex_release(app->mutex);
        return true;
    }

    if(st == StReady && !busy) {
        uint32_t total = 3u + pc + 1u;
        if(dir) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            pp_move(app, dir, total);
            furi_mutex_release(app->mutex);
        } else if(event->key == InputKeyOk && event->type == InputTypeShort) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            if(app->sel == 0) {
                app->copies = (app->copies >= 100) ? 1 : 100;
            } else if(app->sel == 1) {
                app->mode = (app->mode + 1) % 6;
            } else if(app->sel == 2) {
                /* Texteingabe oeffnen */
                strncpy(app->edit_buf, app->print_text, sizeof(app->edit_buf) - 1);
                app->edit_buf[sizeof(app->edit_buf) - 1] = 0;
                app->edit_len = strlen(app->edit_buf);
                app->edit_sel = 3; /* 'A' */
                app->state = StEditText;
            } else if(app->sel <= 2u + app->printer_count) {
                app->req_printer = app->printers[app->sel - 3];
                app->req_copies = app->copies ? app->copies : 1;
                app->req_mode = app->mode;
                strncpy(app->req_text, app->print_text, sizeof(app->req_text) - 1);
                app->req_text[sizeof(app->req_text) - 1] = 0;
                app->result[0] = 0;
                app->req_print = true;
            } else {
                app->req_printer_rescan = true;
            }
            furi_mutex_release(app->mutex);
        }
        return true;
    }

    return true;
}

static void pp_tick(void* ctx) {
    App* app = ctx;
    with_view_model(app->view, App** m, { *m = app; }, true);
}

int32_t print_prank_app(void* p) {
    UNUSED(p);
    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(App));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->state = StCheck;
    app->copies = 1;
    app->mode = 5; /* URF-Raster: funktioniert auf Raster-Druckern wie dem Brother */
    strcpy(app->print_text, "YOU GOT PRANKED");

    app->gui = furi_record_open(RECORD_GUI);
    app->vd = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->vd, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_set_event_callback_context(app->vd, app);
    view_dispatcher_set_tick_event_callback(app->vd, pp_tick, 200);

    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLockFree, sizeof(App*));
    with_view_model(app->view, App** m, { *m = app; }, false);
    view_set_context(app->view, app);
    view_set_draw_callback(app->view, pp_draw);
    view_set_input_callback(app->view, pp_input);
    view_dispatcher_add_view(app->vd, VIEW_MAIN, app->view);
    view_dispatcher_switch_to_view(app->vd, VIEW_MAIN);

    app->running = true;
    app->worker_alive = true;
    if(xTaskCreate(pp_worker, "printprank", 8192, app, tskIDLE_PRIORITY + 4, &app->worker) !=
       pdPASS) {
        app->worker_alive = false;
    }

    view_dispatcher_run(app->vd);

    app->running = false;
    while(app->worker_alive) furi_delay_ms(20);

    view_dispatcher_remove_view(app->vd, VIEW_MAIN);
    view_free(app->view);
    view_dispatcher_free(app->vd);
    furi_record_close(RECORD_GUI);
    furi_mutex_free(app->mutex);
    free(app);
    return 0;
}

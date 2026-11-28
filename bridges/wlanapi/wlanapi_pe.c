#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wlanapi.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BAMBU_WLAN_REASON_MSMSEC_PSK_MISMATCH 0x00048002U
#define WLAN_CLIENT_MAGIC 0x574C414EU
#define MAX_IFACES 16

/* -------------------------------------------------------------------------- */
/* Dynamic buffer & JSON helpers                                              */
/* -------------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf_t;

static void sb_init(strbuf_t *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static void sb_free(strbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static bool sb_ensure(strbuf_t *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return true;
    size_t ncap = sb->cap ? sb->cap * 2 : 256;
    while (ncap < sb->len + extra + 1) ncap *= 2;
    char *nd = (char *)realloc(sb->data, ncap);
    if (!nd) return false;
    sb->data = nd;
    sb->cap = ncap;
    return true;
}

static bool sb_append_n(strbuf_t *sb, const char *s, size_t n) {
    if (!sb_ensure(sb, n)) return false;
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return true;
}

static bool sb_append(strbuf_t *sb, const char *s) {
    return sb_append_n(sb, s, strlen(s));
}

static bool sb_appendf(strbuf_t *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return false; }
    if (!sb_ensure(sb, (size_t)n)) { va_end(ap2); return false; }
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)n;
    return true;
}

static void sb_append_json_str(strbuf_t *sb, const char *s) {
    sb_append_n(sb, "\"", 1);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '"') sb_append(sb, "\\\"");
            else if (c == '\\') sb_append(sb, "\\\\");
            else if (c == '\b') sb_append(sb, "\\b");
            else if (c == '\f') sb_append(sb, "\\f");
            else if (c == '\n') sb_append(sb, "\\n");
            else if (c == '\r') sb_append(sb, "\\r");
            else if (c == '\t') sb_append(sb, "\\t");
            else if (c < 0x20) sb_appendf(sb, "\\u%04x", c);
            else sb_append_n(sb, (const char *)p, 1);
        }
    }
    sb_append_n(sb, "\"", 1);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[in[i] & 0xF];
    }
    out[len * 2] = '\0';
}

static size_t hex_decode(const char *s, uint8_t *out, size_t max_out) {
    if (!s) return 0;
    size_t slen = strlen(s);
    size_t n = 0;
    for (size_t i = 0; i + 1 < slen && n < max_out; i += 2) {
        int hi = hex_val(s[i]), lo = hex_val(s[i + 1]);
        if (hi < 0 || lo < 0) break;
        out[n++] = (uint8_t)((hi << 4) | lo);
    }
    return n;
}

/* Minimal JSON DOM */
typedef enum { J_NULL = 0, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype_t;

typedef struct jval {
    jtype_t type;
    bool bval;
    int64_t ival;
    char *sval;
    struct { char **keys; struct jval **vals; size_t count; } obj;
    struct { struct jval **items; size_t count; } arr;
} jval_t;

static void jval_free(jval_t *v) {
    if (!v) return;
    free(v->sval);
    for (size_t i = 0; i < v->obj.count; i++) {
        free(v->obj.keys[i]);
        jval_free(v->obj.vals[i]);
    }
    free(v->obj.keys);
    free(v->obj.vals);
    for (size_t i = 0; i < v->arr.count; i++) jval_free(v->arr.items[i]);
    free(v->arr.items);
    free(v);
}

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static char *parse_jstr_raw(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return NULL;
    p++;
    strbuf_t sb;
    sb_init(&sb);
    sb_append_n(&sb, "", 0);
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (!*p) { sb_free(&sb); return NULL; }
            switch (*p) {
                case '"': sb_append_n(&sb, "\"", 1); p++; break;
                case '\\': sb_append_n(&sb, "\\", 1); p++; break;
                case '/': sb_append_n(&sb, "/", 1); p++; break;
                case 'b': sb_append_n(&sb, "\b", 1); p++; break;
                case 'f': sb_append_n(&sb, "\f", 1); p++; break;
                case 'n': sb_append_n(&sb, "\n", 1); p++; break;
                case 'r': sb_append_n(&sb, "\r", 1); p++; break;
                case 't': sb_append_n(&sb, "\t", 1); p++; break;
                case 'u': {
                    p++;
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; i++) {
                        int d = hex_val(p[i]);
                        if (d < 0) { sb_free(&sb); return NULL; }
                        cp = (cp << 4) | (uint32_t)d;
                    }
                    p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                        uint32_t lo = 0;
                        bool ok = true;
                        for (int i = 0; i < 4; i++) {
                            int d = hex_val(p[2 + i]);
                            if (d < 0) { ok = false; break; }
                            lo = (lo << 4) | (uint32_t)d;
                        }
                        if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            p += 6;
                        }
                    }
                    char u8[4];
                    size_t ulen = 0;
                    if (cp < 0x80) { u8[0] = (char)cp; ulen = 1; }
                    else if (cp < 0x800) {
                        u8[0] = (char)(0xC0 | (cp >> 6));
                        u8[1] = (char)(0x80 | (cp & 0x3F));
                        ulen = 2;
                    } else if (cp < 0x10000) {
                        u8[0] = (char)(0xE0 | (cp >> 12));
                        u8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        u8[2] = (char)(0x80 | (cp & 0x3F));
                        ulen = 3;
                    } else {
                        u8[0] = (char)(0xF0 | (cp >> 18));
                        u8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                        u8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        u8[3] = (char)(0x80 | (cp & 0x3F));
                        ulen = 4;
                    }
                    sb_append_n(&sb, u8, ulen);
                    break;
                }
                default: sb_free(&sb); return NULL;
            }
        } else {
            sb_append_n(&sb, p, 1);
            p++;
        }
    }
    if (*p != '"') { sb_free(&sb); return NULL; }
    *pp = p + 1;
    return sb.data;
}

static jval_t *parse_jval(const char **pp, int depth) {
    if (depth > 32) return NULL;
    const char *p = skip_ws(*pp);
    jval_t *v = (jval_t *)calloc(1, sizeof(jval_t));
    if (!v) return NULL;
    if (*p == '"') {
        v->type = J_STR;
        v->sval = parse_jstr_raw(&p);
        if (!v->sval) { jval_free(v); return NULL; }
        *pp = p;
        return v;
    } else if (*p == '{') {
        v->type = J_OBJ;
        p = skip_ws(p + 1);
        if (*p == '}') { *pp = p + 1; return v; }
        while (1) {
            p = skip_ws(p);
            char *k = parse_jstr_raw(&p);
            if (!k) { jval_free(v); return NULL; }
            p = skip_ws(p);
            if (*p != ':') { free(k); jval_free(v); return NULL; }
            p++;
            jval_t *c = parse_jval(&p, depth + 1);
            if (!c) { free(k); jval_free(v); return NULL; }
            size_t idx = v->obj.count++;
            v->obj.keys = (char **)realloc(v->obj.keys, v->obj.count * sizeof(char *));
            v->obj.vals = (jval_t **)realloc(v->obj.vals, v->obj.count * sizeof(jval_t *));
            v->obj.keys[idx] = k;
            v->obj.vals[idx] = c;
            p = skip_ws(p);
            if (*p == '}') { *pp = p + 1; return v; }
            if (*p != ',') { jval_free(v); return NULL; }
            p++;
        }
    } else if (*p == '[') {
        v->type = J_ARR;
        p = skip_ws(p + 1);
        if (*p == ']') { *pp = p + 1; return v; }
        while (1) {
            jval_t *it = parse_jval(&p, depth + 1);
            if (!it) { jval_free(v); return NULL; }
            size_t idx = v->arr.count++;
            v->arr.items = (jval_t **)realloc(v->arr.items, v->arr.count * sizeof(jval_t *));
            v->arr.items[idx] = it;
            p = skip_ws(p);
            if (*p == ']') { *pp = p + 1; return v; }
            if (*p != ',') { jval_free(v); return NULL; }
            p++;
        }
    } else if (strncmp(p, "true", 4) == 0) {
        v->type = J_BOOL; v->bval = true; *pp = p + 4; return v;
    } else if (strncmp(p, "false", 5) == 0) {
        v->type = J_BOOL; v->bval = false; *pp = p + 5; return v;
    } else if (strncmp(p, "null", 4) == 0) {
        v->type = J_NULL; *pp = p + 4; return v;
    } else if (*p == '-' || (*p >= '0' && *p <= '9')) {
        v->type = J_NUM;
        char *end = NULL;
        v->ival = strtoll(p, &end, 10);
        strtod(p, &end);
        *pp = end;
        return v;
    }
    jval_free(v);
    return NULL;
}

static jval_t *j_parse(const char *s) {
    if (!s) return NULL;
    const char *p = s;
    jval_t *v = parse_jval(&p, 0);
    if (!v) return NULL;
    p = skip_ws(p);
    if (*p != '\0') { jval_free(v); return NULL; }
    return v;
}

static const jval_t *j_get(const jval_t *obj, const char *key) {
    if (!obj || obj->type != J_OBJ) return NULL;
    for (size_t i = 0; i < obj->obj.count; i++) {
        if (strcmp(obj->obj.keys[i], key) == 0) return obj->obj.vals[i];
    }
    return NULL;
}

static const char *j_str(const jval_t *obj, const char *key) {
    const jval_t *v = j_get(obj, key);
    return (v && v->type == J_STR) ? v->sval : NULL;
}

static bool j_bool(const jval_t *obj, const char *key, bool def) {
    const jval_t *v = j_get(obj, key);
    return (v && v->type == J_BOOL) ? v->bval : def;
}

static int64_t j_int(const jval_t *obj, const char *key, int64_t def) {
    const jval_t *v = j_get(obj, key);
    return (v && v->type == J_NUM) ? v->ival : def;
}

/* -------------------------------------------------------------------------- */
/* UTF-8 / UTF-16 & GUID helpers                                              */
/* -------------------------------------------------------------------------- */

static char *wide_to_utf8(LPCWSTR ws) {
    if (!ws) return NULL;
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (len <= 0) return NULL;
    char *out = (char *)malloc((size_t)len);
    if (!out) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out, len, NULL, NULL);
    return out;
}

static void utf8_to_wide_buf(const char *s, WCHAR *dst, size_t max_chars) {
    if (!dst || max_chars == 0) return;
    dst[0] = L'\0';
    if (!s || !s[0]) return;
    int r = MultiByteToWideChar(CP_UTF8, 0, s, -1, dst, (int)max_chars);
    if (r <= 0) dst[max_chars - 1] = L'\0';
}

static bool parse_guid_str(const char *s, GUID *out) {
    if (!s) return false;
    if (*s == '{') s++;
    unsigned d1 = 0, d2 = 0, d3 = 0;
    unsigned d4[8] = {0};
    int n = sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
                   &d1, &d2, &d3,
                   &d4[0], &d4[1], &d4[2], &d4[3],
                   &d4[4], &d4[5], &d4[6], &d4[7]);
    if (n != 11) return false;
    out->Data1 = (ULONG)d1;
    out->Data2 = (USHORT)d2;
    out->Data3 = (USHORT)d3;
    for (int i = 0; i < 8; i++) out->Data4[i] = (BYTE)d4[i];
    return true;
}

static void format_guid_upper(const GUID *g, char out[40]) {
    snprintf(out, 40,
             "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             (unsigned long)g->Data1, (unsigned)g->Data2, (unsigned)g->Data3,
             g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3],
             g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

static bool parse_mac_str(const char *s, uint8_t mac[6]) {
    if (!s || !s[0]) return false;
    unsigned b[6] = {0};
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)b[i];
    return true;
}

/* -------------------------------------------------------------------------- */
/* Global state, daemon connection & interface cache                          */
/* -------------------------------------------------------------------------- */

typedef struct {
    GUID guid;
    char ifname[64];
    char description[256];
    char dev_inst[160];
    uint8_t mac[6];
    bool has_mac;
    bool registry_synced;
} iface_map_t;

typedef struct wlan_client {
    DWORD magic;
    CRITICAL_SECTION lock;
    DWORD notif_source;
    WINBOOL ignore_dup;
    WLAN_NOTIFICATION_CALLBACK callback;
    PVOID context;
    HANDLE thread;
    SOCKET sub_sock;
    volatile LONG closing;
    struct wlan_client *next;
} wlan_client_t;

static CRITICAL_SECTION g_daemon_lock;
static CRITICAL_SECTION g_iface_lock;
static CRITICAL_SECTION g_clients_lock;
static bool g_cs_init = false;
static bool g_wsa_init = false;

static uint16_t g_daemon_port = 0;
static char g_daemon_token[128] = {0};

static iface_map_t g_ifaces[MAX_IFACES];
static size_t g_iface_count = 0;
static wlan_client_t *g_clients = NULL;

static void ensure_init(void) {
    if (!g_cs_init) {
        InitializeCriticalSection(&g_daemon_lock);
        InitializeCriticalSection(&g_iface_lock);
        InitializeCriticalSection(&g_clients_lock);
        g_cs_init = true;
    }
    if (!g_wsa_init) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            g_wsa_init = true;
        }
    }
}

static bool read_file_bytes(const char *win_path, char *out, size_t out_sz) {
    HANDLE h = CreateFileA(win_path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD rd = 0;
    BOOL ok = ReadFile(h, out, (DWORD)(out_sz - 1), &rd, NULL);
    CloseHandle(h);
    if (!ok || rd == 0) return false;
    out[rd] = '\0';
    return true;
}

static void win_path_from_env(char *win_out, size_t win_sz,
                              char *unix_out, size_t unix_sz) {
    char env[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableA("BAMBUSCAN_WIFI_STATE_FILE", env, sizeof(env));
    if (n > 0 && n < sizeof(env)) {
        if (env[0] == '/') {
            snprintf(unix_out, unix_sz, "%s", env);
            snprintf(win_out, win_sz, "Z:%s", env);
            for (char *p = win_out; *p; p++) if (*p == '/') *p = '\\';
            return;
        }
        snprintf(win_out, win_sz, "%s", env);
        if ((env[0] == 'Z' || env[0] == 'z') && env[1] == ':') {
            snprintf(unix_out, unix_sz, "%s", env + 2);
            for (char *p = unix_out; *p; p++) if (*p == '\\') *p = '/';
            return;
        }
        if ((env[0] == 'C' || env[0] == 'c') && env[1] == ':') {
            char wp[MAX_PATH] = {0};
            if (GetEnvironmentVariableA("WINEPREFIX", wp, sizeof(wp)) > 0) {
                snprintf(unix_out, unix_sz, "%s/drive_c%s", wp, env + 2);
                for (char *p = unix_out; *p; p++) if (*p == '\\') *p = '/';
                return;
            }
        }
        unix_out[0] = '\0';
        return;
    }

    snprintf(win_out, win_sz, "C:\\users\\Public\\bambuscan-wifi-bridge.json");
    char wp[MAX_PATH] = {0};
    if (GetEnvironmentVariableA("WINEPREFIX", wp, sizeof(wp)) > 0) {
        snprintf(unix_out, unix_sz, "%s/drive_c/users/Public/bambuscan-wifi-bridge.json", wp);
    } else {
        unix_out[0] = '\0';
    }
}

static SOCKET connect_daemon_tcp(uint16_t port) {
    if (port == 0) return INVALID_SOCKET;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    DWORD tv = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(port);
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

static bool send_all_sock(SOCKET s, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int r = send(s, buf + off, (int)(len - off), 0);
        if (r <= 0) return false;
        off += (size_t)r;
    }
    return true;
}

static char *recv_line_sock(SOCKET s) {
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    while (1) {
        if (len + 1 >= cap) {
            if (cap >= 2 * 1024 * 1024) { free(buf); return NULL; }
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        char c;
        int r = recv(s, &c, 1, 0);
        if (r <= 0) {
            if (len == 0) { free(buf); return NULL; }
            buf[len] = '\0';
            return buf;
        }
        if (c == '\n') {
            buf[len] = '\0';
            return buf;
        }
        if (c != '\r') buf[len++] = c;
    }
}

static bool try_load_and_ping_daemon(const char *win_state) {
    char content[512];
    if (!read_file_bytes(win_state, content, sizeof(content))) return false;
    jval_t *st = j_parse(content);
    if (!st) return false;
    int64_t port = j_int(st, "port", 0);
    const char *tok = j_str(st, "token");
    if (port <= 0 || port > 65535 || !tok || !tok[0]) {
        jval_free(st);
        return false;
    }
    uint16_t p = (uint16_t)port;
    char tok_copy[128];
    snprintf(tok_copy, sizeof(tok_copy), "%s", tok);
    jval_free(st);

    SOCKET s = connect_daemon_tcp(p);
    if (s == INVALID_SOCKET) return false;

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"token\":");
    sb_append_json_str(&sb, tok_copy);
    sb_append(&sb, ",\"cmd\":\"ping\"}\n");
    bool ok = send_all_sock(s, sb.data, sb.len);
    sb_free(&sb);
    char *line = ok ? recv_line_sock(s) : NULL;
    closesocket(s);
    if (!line) return false;
    jval_t *resp = j_parse(line);
    free(line);
    bool pong = resp && j_bool(resp, "ok", false);
    jval_free(resp);
    if (pong) {
        g_daemon_port = p;
        snprintf(g_daemon_token, sizeof(g_daemon_token), "%s", tok_copy);
    }
    return pong;
}

static bool ensure_daemon_connected(void) {
    ensure_init();
    EnterCriticalSection(&g_daemon_lock);

    char win_state[MAX_PATH], unix_state[MAX_PATH];
    win_path_from_env(win_state, sizeof(win_state), unix_state, sizeof(unix_state));

    if (g_daemon_port != 0 && g_daemon_token[0]) {
        SOCKET s = connect_daemon_tcp(g_daemon_port);
        if (s != INVALID_SOCKET) {
            closesocket(s);
            LeaveCriticalSection(&g_daemon_lock);
            return true;
        }
        g_daemon_port = 0;
    }

    if (try_load_and_ping_daemon(win_state)) {
        LeaveCriticalSection(&g_daemon_lock);
        return true;
    }

    /* Spawn daemon */
    char bridge_win[MAX_PATH] = {0};
    DWORD bn = GetEnvironmentVariableA("BAMBUSCAN_WIFI_BRIDGE_WINPATH", bridge_win, sizeof(bridge_win));
    if (bn == 0 || bn >= sizeof(bridge_win)) {
        snprintf(bridge_win, sizeof(bridge_win), "Z:\\app\\bin\\bambuscan-wifi-bridge");
    }

    char cmdline[MAX_PATH * 2 + 64];
    if (unix_state[0]) {
        snprintf(cmdline, sizeof(cmdline), "\"%s\" --state-file \"%s\"", bridge_win, unix_state);
    } else {
        snprintf(cmdline, sizeof(cmdline), "\"%s\"", bridge_win);
    }

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));

    BOOL spawned = CreateProcessA(bridge_win, cmdline, NULL, NULL, FALSE,
                                  DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                                  NULL, NULL, &si, &pi);
    if (spawned) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        for (int i = 0; i < 80; i++) { /* up to 2s */
            Sleep(25);
            if (try_load_and_ping_daemon(win_state)) {
                LeaveCriticalSection(&g_daemon_lock);
                return true;
            }
        }
    }

    LeaveCriticalSection(&g_daemon_lock);
    return false;
}

static jval_t *daemon_rpc(const char *cmd, const char *extra_fields_json) {
    if (!ensure_daemon_connected()) return NULL;

    uint16_t port;
    char tok[128];
    EnterCriticalSection(&g_daemon_lock);
    port = g_daemon_port;
    snprintf(tok, sizeof(tok), "%s", g_daemon_token);
    LeaveCriticalSection(&g_daemon_lock);

    SOCKET s = connect_daemon_tcp(port);
    if (s == INVALID_SOCKET) {
        /* Try re-reading state file once */
        EnterCriticalSection(&g_daemon_lock);
        g_daemon_port = 0;
        LeaveCriticalSection(&g_daemon_lock);
        if (!ensure_daemon_connected()) return NULL;
        EnterCriticalSection(&g_daemon_lock);
        port = g_daemon_port;
        snprintf(tok, sizeof(tok), "%s", g_daemon_token);
        LeaveCriticalSection(&g_daemon_lock);
        s = connect_daemon_tcp(port);
        if (s == INVALID_SOCKET) return NULL;
    }

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"token\":");
    sb_append_json_str(&sb, tok);
    sb_append(&sb, ",\"cmd\":");
    sb_append_json_str(&sb, cmd);
    if (extra_fields_json && extra_fields_json[0]) {
        sb_append_n(&sb, ",", 1);
        sb_append(&sb, extra_fields_json);
    }
    sb_append(&sb, "}\n");

    bool ok = send_all_sock(s, sb.data, sb.len);
    sb_free(&sb);
    char *line = ok ? recv_line_sock(s) : NULL;
    closesocket(s);
    if (!line) return NULL;
    jval_t *resp = j_parse(line);
    free(line);
    return resp;
}

/* -------------------------------------------------------------------------- */
/* Interface GUID & Registry Synchronization                                  */
/* -------------------------------------------------------------------------- */

static void sync_registry_for_iface(const iface_map_t *im) {
    char guid_str[40];
    format_guid_upper(&im->guid, guid_str);

    HKEY hClass = NULL;
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE,
                        "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e972-e325-11ce-bfc1-08002be10318}",
                        0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &hClass, NULL) != ERROR_SUCCESS) {
        return;
    }

    char target_sub[16] = {0};
    bool used[100] = {false};
    char sub[64];
    DWORD idx = 0, sz = sizeof(sub);
    while (RegEnumKeyExA(hClass, idx++, sub, &sz, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
        if (strlen(sub) == 4 && isdigit((unsigned char)sub[0]) && isdigit((unsigned char)sub[1]) &&
            isdigit((unsigned char)sub[2]) && isdigit((unsigned char)sub[3])) {
            int n = atoi(sub);
            if (n >= 0 && n < 100) used[n] = true;
            HKEY hSub = NULL;
            if (RegOpenKeyExA(hClass, sub, 0, KEY_READ, &hSub) == ERROR_SUCCESS) {
                char val[64] = {0};
                DWORD vsz = sizeof(val);
                if (RegQueryValueExA(hSub, "NetCfgInstanceId", NULL, NULL, (LPBYTE)val, &vsz) == ERROR_SUCCESS) {
                    if (_stricmp(val, guid_str) == 0) {
                        snprintf(target_sub, sizeof(target_sub), "%s", sub);
                        RegCloseKey(hSub);
                        break;
                    }
                }
                RegCloseKey(hSub);
            }
        }
        sz = sizeof(sub);
    }

    if (!target_sub[0]) {
        for (int i = 0; i < 100; i++) {
            if (!used[i]) {
                snprintf(target_sub, sizeof(target_sub), "%04d", i);
                break;
            }
        }
    }

    if (target_sub[0]) {
        HKEY hSub = NULL;
        if (RegCreateKeyExA(hClass, target_sub, 0, NULL, 0, KEY_WRITE, NULL, &hSub, NULL) == ERROR_SUCCESS) {
            RegSetValueExA(hSub, "NetCfgInstanceId", 0, REG_SZ,
                           (const BYTE *)guid_str, (DWORD)strlen(guid_str) + 1);
            RegSetValueExA(hSub, "DeviceInstanceID", 0, REG_SZ,
                           (const BYTE *)im->dev_inst, (DWORD)strlen(im->dev_inst) + 1);
            RegSetValueExA(hSub, "DriverDesc", 0, REG_SZ,
                           (const BYTE *)im->description, (DWORD)strlen(im->description) + 1);
            DWORD ift = 71;
            RegSetValueExA(hSub, "*IfType", 0, REG_DWORD, (const BYTE *)&ift, sizeof(ift));
            RegCloseKey(hSub);
        }
    }
    RegCloseKey(hClass);
}

static bool match_iphlpapi_guid(const char *ifname, const uint8_t *mac, bool has_mac, GUID *out_guid) {
    ULONG len = 0;
    DWORD r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_ALL_INTERFACES, NULL, NULL, &len);
    if (r != ERROR_BUFFER_OVERFLOW || len == 0) return false;
    PIP_ADAPTER_ADDRESSES addrs = (PIP_ADAPTER_ADDRESSES)malloc(len);
    if (!addrs) return false;

    bool matched = false;
    if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_ALL_INTERFACES, NULL, addrs, &len) == NO_ERROR) {
        /* Pass 1: MAC match */
        if (has_mac) {
            for (PIP_ADAPTER_ADDRESSES a = addrs; a; a = a->Next) {
                if (a->PhysicalAddressLength == 6 &&
                    memcmp(a->PhysicalAddress, mac, 6) == 0 &&
                    a->AdapterName &&
                    parse_guid_str(a->AdapterName, out_guid)) {
                    matched = true;
                    break;
                }
            }
        }
        /* Pass 2: FriendlyName / Description match */
        if (!matched) {
            for (PIP_ADAPTER_ADDRESSES a = addrs; a; a = a->Next) {
                char *fn = wide_to_utf8(a->FriendlyName);
                char *desc = wide_to_utf8(a->Description);
                bool name_ok = (fn && strcmp(fn, ifname) == 0) || (desc && strcmp(desc, ifname) == 0);
                free(fn);
                free(desc);
                if (name_ok && a->AdapterName && parse_guid_str(a->AdapterName, out_guid)) {
                    matched = true;
                    break;
                }
            }
        }
    }
    free(addrs);
    return matched;
}

static void update_iface_cache_from_json(const jval_t *if_arr) {
    if (!if_arr || if_arr->type != J_ARR) return;

    EnterCriticalSection(&g_iface_lock);
    for (size_t i = 0; i < if_arr->arr.count; i++) {
        const jval_t *it = if_arr->arr.items[i];
        const char *ifname = j_str(it, "ifname");
        const char *desc = j_str(it, "description");
        const char *mac_str = j_str(it, "mac");
        const char *dev_inst = j_str(it, "device_instance_id");
        if (!ifname || !ifname[0]) continue;

        uint8_t mac[6] = {0};
        bool has_mac = parse_mac_str(mac_str, mac);
        GUID guid;
        memset(&guid, 0, sizeof(guid));
        if (!match_iphlpapi_guid(ifname, mac, has_mac, &guid)) {
            /* Deterministic fallback GUID */
            guid.Data1 = 0x4253434EU;
            guid.Data2 = (USHORT)((mac[0] << 8) | mac[1]);
            guid.Data3 = (USHORT)((mac[2] << 8) | mac[3]);
            memcpy(guid.Data4, mac, 6);
        }

        size_t slot = g_iface_count;
        for (size_t k = 0; k < g_iface_count; k++) {
            if (strcmp(g_ifaces[k].ifname, ifname) == 0) { slot = k; break; }
        }
        if (slot == g_iface_count) {
            if (g_iface_count >= MAX_IFACES) continue;
            g_iface_count++;
            memset(&g_ifaces[slot], 0, sizeof(iface_map_t));
        }

        g_ifaces[slot].guid = guid;
        snprintf(g_ifaces[slot].ifname, sizeof(g_ifaces[slot].ifname), "%s", ifname);
        snprintf(g_ifaces[slot].description, sizeof(g_ifaces[slot].description), "%s",
                 (desc && desc[0]) ? desc : ifname);
        snprintf(g_ifaces[slot].dev_inst, sizeof(g_ifaces[slot].dev_inst), "%s",
                 (dev_inst && dev_inst[0]) ? dev_inst : "ROOT\\NET\\0000");
        if (has_mac) memcpy(g_ifaces[slot].mac, mac, 6);
        g_ifaces[slot].has_mac = has_mac;
        if (!g_ifaces[slot].registry_synced) {
            sync_registry_for_iface(&g_ifaces[slot]);
            g_ifaces[slot].registry_synced = true;
        }
    }
    LeaveCriticalSection(&g_iface_lock);
}

static bool lookup_ifname_by_guid(const GUID *guid, char *out_ifname, size_t out_sz) {
    if (!guid) return false;
    ensure_init();

    for (int pass = 0; pass < 2; pass++) {
        EnterCriticalSection(&g_iface_lock);
        for (size_t i = 0; i < g_iface_count; i++) {
            if (memcmp(&g_ifaces[i].guid, guid, sizeof(GUID)) == 0) {
                snprintf(out_ifname, out_sz, "%s", g_ifaces[i].ifname);
                LeaveCriticalSection(&g_iface_lock);
                return true;
            }
        }
        LeaveCriticalSection(&g_iface_lock);
        if (pass == 0) {
            jval_t *r = daemon_rpc("enum_interfaces", NULL);
            if (r) {
                update_iface_cache_from_json(j_get(r, "interfaces"));
                jval_free(r);
            }
        }
    }
    return false;
}

static bool lookup_guid_by_ifname(const char *ifname, GUID *out_guid) {
    if (!ifname || !ifname[0]) return false;
    ensure_init();
    for (int pass = 0; pass < 2; pass++) {
        EnterCriticalSection(&g_iface_lock);
        for (size_t i = 0; i < g_iface_count; i++) {
            if (strcmp(g_ifaces[i].ifname, ifname) == 0) {
                *out_guid = g_ifaces[i].guid;
                LeaveCriticalSection(&g_iface_lock);
                return true;
            }
        }
        LeaveCriticalSection(&g_iface_lock);
        if (pass == 0) {
            jval_t *r = daemon_rpc("enum_interfaces", NULL);
            if (r) {
                update_iface_cache_from_json(j_get(r, "interfaces"));
                jval_free(r);
            }
        }
    }
    return false;
}

static wlan_client_t *validate_client(HANDLE hClient) {
    if (!hClient || hClient == INVALID_HANDLE_VALUE) return NULL;
    ensure_init();
    EnterCriticalSection(&g_clients_lock);
    wlan_client_t *found = NULL;
    for (wlan_client_t *c = g_clients; c; c = c->next) {
        if ((HANDLE)c == hClient && c->magic == WLAN_CLIENT_MAGIC) {
            found = c;
            break;
        }
    }
    LeaveCriticalSection(&g_clients_lock);
    return found;
}

/* -------------------------------------------------------------------------- */
/* Notification Subscriber Thread                                             */
/* -------------------------------------------------------------------------- */

static DWORD WINAPI notif_thread_proc(LPVOID arg) {
    wlan_client_t *c = (wlan_client_t *)arg;

    while (!InterlockedCompareExchange(&c->closing, 0, 0)) {
        if (!ensure_daemon_connected()) {
            Sleep(200);
            continue;
        }
        uint16_t port;
        char tok[128];
        EnterCriticalSection(&g_daemon_lock);
        port = g_daemon_port;
        snprintf(tok, sizeof(tok), "%s", g_daemon_token);
        LeaveCriticalSection(&g_daemon_lock);

        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) { Sleep(200); continue; }
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons(port);
        if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            closesocket(s);
            Sleep(200);
            continue;
        }

        EnterCriticalSection(&c->lock);
        if (InterlockedCompareExchange(&c->closing, 0, 0)) {
            LeaveCriticalSection(&c->lock);
            closesocket(s);
            break;
        }
        c->sub_sock = s;
        LeaveCriticalSection(&c->lock);

        strbuf_t sb;
        sb_init(&sb);
        sb_append(&sb, "{\"token\":");
        sb_append_json_str(&sb, tok);
        sb_append(&sb, ",\"cmd\":\"subscribe\"}\n");
        bool sent = send_all_sock(s, sb.data, sb.len);
        sb_free(&sb);
        if (!sent) {
            closesocket(s);
            continue;
        }

        while (!InterlockedCompareExchange(&c->closing, 0, 0)) {
            char *line = recv_line_sock(s);
            if (!line) break;
            jval_t *ev = j_parse(line);
            free(line);
            if (!ev) continue;

            const char *ev_name = j_str(ev, "event");
            if (!ev_name) {
                jval_free(ev);
                continue;
            }

            const char *ifname = j_str(ev, "ifname");
            DWORD code = (DWORD)j_int(ev, "code", 0);
            DWORD reason = (DWORD)j_int(ev, "reason_code", 0);
            GUID guid;
            memset(&guid, 0, sizeof(guid));
            if (ifname) lookup_guid_by_ifname(ifname, &guid);

            EnterCriticalSection(&c->lock);
            DWORD nsrc = c->notif_source;
            WLAN_NOTIFICATION_CALLBACK cb = c->callback;
            PVOID ctx = c->context;
            LeaveCriticalSection(&c->lock);

            if (cb && (nsrc & WLAN_NOTIFICATION_SOURCE_ACM)) {
                WLAN_NOTIFICATION_DATA nd;
                memset(&nd, 0, sizeof(nd));
                nd.NotificationSource = WLAN_NOTIFICATION_SOURCE_ACM;
                nd.NotificationCode = code;
                nd.InterfaceGuid = guid;

                WLAN_CONNECTION_NOTIFICATION_DATA cnd;
                memset(&cnd, 0, sizeof(cnd));

                if (code == wlan_notification_acm_scan_complete) {
                    nd.dwDataSize = 0;
                    nd.pData = NULL;
                } else if (code == wlan_notification_acm_scan_fail) {
                    nd.dwDataSize = sizeof(DWORD);
                    nd.pData = &reason;
                } else if (code == wlan_notification_acm_connection_start ||
                           code == wlan_notification_acm_connection_complete ||
                           code == wlan_notification_acm_connection_attempt_fail ||
                           code == wlan_notification_acm_disconnecting ||
                           code == wlan_notification_acm_disconnected) {
                    cnd.wlanConnectionMode = (WLAN_CONNECTION_MODE)j_int(ev, "connection_mode", 0);
                    const char *pname = j_str(ev, "profile_name");
                    utf8_to_wide_buf(pname, cnd.strProfileName, WLAN_MAX_NAME_LENGTH);
                    const char *ssid_hex = j_str(ev, "ssid_hex");
                    if (ssid_hex && ssid_hex[0]) {
                        cnd.dot11Ssid.uSSIDLength = (ULONG)hex_decode(
                            ssid_hex, cnd.dot11Ssid.ucSSID, DOT11_SSID_MAX_LENGTH);
                    }
                    cnd.dot11BssType = dot11_BSS_type_infrastructure;
                    cnd.bSecurityEnabled = j_bool(ev, "security_enabled", false) ? TRUE : FALSE;
                    cnd.wlanReasonCode = reason;
                    cnd.dwFlags = 0;
                    cnd.strProfileXml[0] = L'\0';
                    nd.dwDataSize = sizeof(cnd);
                    nd.pData = &cnd;
                }

                cb(&nd, ctx);
            }
            jval_free(ev);
        }

        EnterCriticalSection(&c->lock);
        if (c->sub_sock == s) c->sub_sock = INVALID_SOCKET;
        LeaveCriticalSection(&c->lock);
        closesocket(s);
        if (!InterlockedCompareExchange(&c->closing, 0, 0)) Sleep(100);
    }
    return 0;
}

static void stop_notif_thread(wlan_client_t *c) {
    HANDLE th = NULL;
    SOCKET s = INVALID_SOCKET;
    InterlockedExchange(&c->closing, 1);

    EnterCriticalSection(&c->lock);
    th = c->thread;
    s = c->sub_sock;
    c->thread = NULL;
    c->sub_sock = INVALID_SOCKET;
    LeaveCriticalSection(&c->lock);

    if (s != INVALID_SOCKET) {
        shutdown(s, SD_BOTH);
        closesocket(s);
    }
    if (th) {
        WaitForSingleObject(th, 3000);
        CloseHandle(th);
    }
}

/* -------------------------------------------------------------------------- */
/* Exported Win32 WLAN API Functions                                          */
/* -------------------------------------------------------------------------- */

PVOID WINAPI WlanAllocateMemory(DWORD dwMemorySize) {
    if (dwMemorySize == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dwMemorySize);
}

VOID WINAPI WlanFreeMemory(PVOID pMemory) {
    if (pMemory) HeapFree(GetProcessHeap(), 0, pMemory);
}

DWORD WINAPI WlanOpenHandle(DWORD dwClientVersion, PVOID pReserved,
                            PDWORD pdwNegotiatedVersion, PHANDLE phClientHandle) {
    (void)pReserved;
    if (!pdwNegotiatedVersion || !phClientHandle) return ERROR_INVALID_PARAMETER;
    ensure_init();

    if (!ensure_daemon_connected()) return ERROR_SERVICE_NOT_ACTIVE;

    wlan_client_t *c = (wlan_client_t *)calloc(1, sizeof(wlan_client_t));
    if (!c) return ERROR_NOT_ENOUGH_MEMORY;
    c->magic = WLAN_CLIENT_MAGIC;
    InitializeCriticalSection(&c->lock);
    c->sub_sock = INVALID_SOCKET;

    EnterCriticalSection(&g_clients_lock);
    c->next = g_clients;
    g_clients = c;
    LeaveCriticalSection(&g_clients_lock);

    *pdwNegotiatedVersion = (dwClientVersion >= 2) ? 2 : 1;
    *phClientHandle = (HANDLE)c;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanCloseHandle(HANDLE hClientHandle, PVOID pReserved) {
    (void)pReserved;
    ensure_init();
    EnterCriticalSection(&g_clients_lock);
    wlan_client_t **pp = &g_clients;
    wlan_client_t *target = NULL;
    while (*pp) {
        if ((HANDLE)(*pp) == hClientHandle && (*pp)->magic == WLAN_CLIENT_MAGIC) {
            target = *pp;
            *pp = target->next;
            break;
        }
        pp = &(*pp)->next;
    }
    LeaveCriticalSection(&g_clients_lock);
    if (!target) return ERROR_INVALID_HANDLE;

    stop_notif_thread(target);
    target->magic = 0;
    DeleteCriticalSection(&target->lock);
    free(target);
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanEnumInterfaces(HANDLE hClientHandle, PVOID pReserved,
                                PWLAN_INTERFACE_INFO_LIST *ppInterfaceList) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!ppInterfaceList) return ERROR_INVALID_PARAMETER;
    *ppInterfaceList = NULL;

    jval_t *resp = daemon_rpc("enum_interfaces", NULL);
    if (!resp) return ERROR_GEN_FAILURE;

    const jval_t *arr = j_get(resp, "interfaces");
    update_iface_cache_from_json(arr);

    size_t count = (arr && arr->type == J_ARR) ? arr->arr.count : 0;
    size_t alloc_sz = offsetof(WLAN_INTERFACE_INFO_LIST, InterfaceInfo) +
                      (count ? count : 1) * sizeof(WLAN_INTERFACE_INFO);
    PWLAN_INTERFACE_INFO_LIST list = (PWLAN_INTERFACE_INFO_LIST)WlanAllocateMemory((DWORD)alloc_sz);
    if (!list) {
        jval_free(resp);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    list->dwNumberOfItems = (DWORD)count;
    list->dwIndex = 0;
    for (size_t i = 0; i < count; i++) {
        const jval_t *it = arr->arr.items[i];
        const char *ifname = j_str(it, "ifname");
        const char *desc = j_str(it, "description");
        GUID guid;
        memset(&guid, 0, sizeof(guid));
        if (ifname) lookup_guid_by_ifname(ifname, &guid);

        list->InterfaceInfo[i].InterfaceGuid = guid;
        utf8_to_wide_buf((desc && desc[0]) ? desc : (ifname ? ifname : "wlan"),
                         list->InterfaceInfo[i].strInterfaceDescription, WLAN_MAX_NAME_LENGTH);
        list->InterfaceInfo[i].isState = (WLAN_INTERFACE_STATE)j_int(it, "state", wlan_interface_state_disconnected);
    }

    jval_free(resp);
    *ppInterfaceList = list;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanQueryInterface(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                                WLAN_INTF_OPCODE OpCode, PVOID pReserved,
                                PDWORD pdwDataSize, PVOID *ppData,
                                PWLAN_OPCODE_VALUE_TYPE pWlanOpcodeValueType) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !pdwDataSize || !ppData) return ERROR_INVALID_PARAMETER;
    *ppData = NULL;
    *pdwDataSize = 0;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }
    if (pWlanOpcodeValueType) *pWlanOpcodeValueType = wlan_opcode_value_type_query_only;

    jval_t *resp = daemon_rpc("enum_interfaces", NULL);
    if (!resp) return ERROR_GEN_FAILURE;
    const jval_t *arr = j_get(resp, "interfaces");
    const jval_t *iface_obj = NULL;
    if (arr && arr->type == J_ARR) {
        for (size_t i = 0; i < arr->arr.count; i++) {
            const char *n = j_str(arr->arr.items[i], "ifname");
            if (n && strcmp(n, ifname) == 0) {
                iface_obj = arr->arr.items[i];
                break;
            }
        }
    }
    if (!iface_obj) {
        jval_free(resp);
        return ERROR_INVALID_PARAMETER;
    }

    DWORD rc = ERROR_SUCCESS;
    switch (OpCode) {
        case wlan_intf_opcode_autoconf_enabled:
        case wlan_intf_opcode_background_scan_enabled: {
            WINBOOL *v = (WINBOOL *)WlanAllocateMemory(sizeof(WINBOOL));
            if (!v) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            *v = TRUE;
            *ppData = v;
            *pdwDataSize = sizeof(WINBOOL);
            break;
        }
        case wlan_intf_opcode_media_streaming_mode: {
            WINBOOL *v = (WINBOOL *)WlanAllocateMemory(sizeof(WINBOOL));
            if (!v) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            *v = FALSE;
            *ppData = v;
            *pdwDataSize = sizeof(WINBOOL);
            break;
        }
        case wlan_intf_opcode_radio_state: {
            PWLAN_RADIO_STATE rs = (PWLAN_RADIO_STATE)WlanAllocateMemory(sizeof(WLAN_RADIO_STATE));
            if (!rs) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            rs->dwNumberOfPhys = 1;
            rs->PhyRadioState[0].dwPhyIndex = 0;
            rs->PhyRadioState[0].dot11SoftwareRadioState = dot11_radio_state_on;
            rs->PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
            *ppData = rs;
            *pdwDataSize = sizeof(WLAN_RADIO_STATE);
            break;
        }
        case wlan_intf_opcode_bss_type: {
            PDOT11_BSS_TYPE bt = (PDOT11_BSS_TYPE)WlanAllocateMemory(sizeof(DOT11_BSS_TYPE));
            if (!bt) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            *bt = dot11_BSS_type_infrastructure;
            *ppData = bt;
            *pdwDataSize = sizeof(DOT11_BSS_TYPE);
            break;
        }
        case wlan_intf_opcode_interface_state: {
            PWLAN_INTERFACE_STATE st = (PWLAN_INTERFACE_STATE)WlanAllocateMemory(sizeof(WLAN_INTERFACE_STATE));
            if (!st) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            *st = (WLAN_INTERFACE_STATE)j_int(iface_obj, "state", wlan_interface_state_disconnected);
            *ppData = st;
            *pdwDataSize = sizeof(WLAN_INTERFACE_STATE);
            break;
        }
        case wlan_intf_opcode_current_connection: {
            const jval_t *cc = j_get(iface_obj, "current_connection");
            if (!cc || cc->type != J_OBJ) {
                rc = ERROR_INVALID_STATE;
                break;
            }
            PWLAN_CONNECTION_ATTRIBUTES ca =
                (PWLAN_CONNECTION_ATTRIBUTES)WlanAllocateMemory(sizeof(WLAN_CONNECTION_ATTRIBUTES));
            if (!ca) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            ca->isState = wlan_interface_state_connected;
            ca->wlanConnectionMode = (WLAN_CONNECTION_MODE)j_int(cc, "connection_mode", 0);
            utf8_to_wide_buf(j_str(cc, "profile_name"), ca->strProfileName, WLAN_MAX_NAME_LENGTH);

            const char *ssid_hex = j_str(cc, "ssid_hex");
            if (ssid_hex) {
                ca->wlanAssociationAttributes.dot11Ssid.uSSIDLength = (ULONG)hex_decode(
                    ssid_hex, ca->wlanAssociationAttributes.dot11Ssid.ucSSID, DOT11_SSID_MAX_LENGTH);
            }
            ca->wlanAssociationAttributes.dot11BssType = dot11_BSS_type_infrastructure;
            parse_mac_str(j_str(cc, "bssid"), ca->wlanAssociationAttributes.dot11Bssid);
            ca->wlanAssociationAttributes.dot11PhyType = (DOT11_PHY_TYPE)j_int(cc, "phy_type", dot11_phy_type_ht);
            ca->wlanAssociationAttributes.uDot11PhyIndex = 0;
            ca->wlanAssociationAttributes.wlanSignalQuality = (WLAN_SIGNAL_QUALITY)j_int(cc, "signal", 0);
            ca->wlanAssociationAttributes.ulRxRate = (ULONG)j_int(cc, "rx_rate", 0);
            ca->wlanAssociationAttributes.ulTxRate = (ULONG)j_int(cc, "tx_rate", 0);

            ca->wlanSecurityAttributes.bSecurityEnabled = j_bool(cc, "security_enabled", false) ? TRUE : FALSE;
            ca->wlanSecurityAttributes.bOneXEnabled = FALSE;
            ca->wlanSecurityAttributes.dot11AuthAlgorithm =
                (DOT11_AUTH_ALGORITHM)j_int(cc, "auth_algo", DOT11_AUTH_ALGO_80211_OPEN);
            ca->wlanSecurityAttributes.dot11CipherAlgorithm =
                (DOT11_CIPHER_ALGORITHM)j_int(cc, "cipher_algo", DOT11_CIPHER_ALGO_NONE);

            *ppData = ca;
            *pdwDataSize = sizeof(WLAN_CONNECTION_ATTRIBUTES);
            break;
        }
        case wlan_intf_opcode_channel_number: {
            const jval_t *cc = j_get(iface_obj, "current_connection");
            if (!cc || cc->type != J_OBJ) { rc = ERROR_INVALID_STATE; break; }
            ULONG freq_mhz = (ULONG)(j_int(cc, "frequency_khz", 0) / 1000);
            ULONG ch = 0;
            if (freq_mhz >= 2412 && freq_mhz <= 2472) ch = (freq_mhz - 2407) / 5;
            else if (freq_mhz == 2484) ch = 14;
            else if (freq_mhz >= 5000 && freq_mhz < 5900) ch = (freq_mhz - 5000) / 5;
            ULONG *p = (ULONG *)WlanAllocateMemory(sizeof(ULONG));
            if (!p) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            *p = ch;
            *ppData = p;
            *pdwDataSize = sizeof(ULONG);
            break;
        }
        case wlan_intf_opcode_current_operation_mode: {
            ULONG *m = (ULONG *)WlanAllocateMemory(sizeof(ULONG));
            if (!m) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            *m = DOT11_OPERATION_MODE_EXTENSIBLE_STATION;
            *ppData = m;
            *pdwDataSize = sizeof(ULONG);
            break;
        }
        case wlan_intf_opcode_rssi: {
            const jval_t *cc = j_get(iface_obj, "current_connection");
            if (!cc || cc->type != J_OBJ) { rc = ERROR_INVALID_STATE; break; }
            LONG *r = (LONG *)WlanAllocateMemory(sizeof(LONG));
            if (!r) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            *r = (LONG)j_int(cc, "rssi", -60);
            *ppData = r;
            *pdwDataSize = sizeof(LONG);
            break;
        }
        case wlan_intf_opcode_supported_infrastructure_auth_cipher_pairs: {
            static const DOT11_AUTH_CIPHER_PAIR pairs[] = {
                { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
                { DOT11_AUTH_ALGO_WPA_PSK, DOT11_CIPHER_ALGO_TKIP },
                { DOT11_AUTH_ALGO_WPA_PSK, DOT11_CIPHER_ALGO_CCMP },
                { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_TKIP },
                { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
                { DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_CCMP },
            };
            size_t n = sizeof(pairs) / sizeof(pairs[0]);
            size_t sz = offsetof(WLAN_AUTH_CIPHER_PAIR_LIST, pAuthCipherPairList) +
                        n * sizeof(DOT11_AUTH_CIPHER_PAIR);
            PWLAN_AUTH_CIPHER_PAIR_LIST lst = (PWLAN_AUTH_CIPHER_PAIR_LIST)WlanAllocateMemory((DWORD)sz);
            if (!lst) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
            lst->dwNumberOfItems = (DWORD)n;
            memcpy(lst->pAuthCipherPairList, pairs, sizeof(pairs));
            *ppData = lst;
            *pdwDataSize = (DWORD)sz;
            break;
        }
        default:
            rc = ERROR_NOT_SUPPORTED;
            break;
    }

    jval_free(resp);
    return rc;
}

DWORD WINAPI WlanSetInterface(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                              WLAN_INTF_OPCODE OpCode, DWORD dwDataSize,
                              const PVOID pData, PVOID pReserved) {
    (void)OpCode; (void)dwDataSize; (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !pData) return ERROR_INVALID_PARAMETER;
    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanRegisterNotification(HANDLE hClientHandle, DWORD dwNotifSource,
                                      WINBOOL bIgnoreDuplicate,
                                      WLAN_NOTIFICATION_CALLBACK funcCallback,
                                      PVOID pCallbackContext, PVOID pReserved,
                                      PDWORD pdwPrevNotifSource) {
    (void)pReserved;
    wlan_client_t *c = validate_client(hClientHandle);
    if (!c) return ERROR_INVALID_HANDLE;
    if (dwNotifSource != WLAN_NOTIFICATION_SOURCE_NONE && !funcCallback) {
        return ERROR_INVALID_PARAMETER;
    }

    EnterCriticalSection(&c->lock);
    if (pdwPrevNotifSource) *pdwPrevNotifSource = c->notif_source;
    if (dwNotifSource == WLAN_NOTIFICATION_SOURCE_NONE) {
        c->notif_source = WLAN_NOTIFICATION_SOURCE_NONE;
        c->callback = NULL;
        c->context = NULL;
        LeaveCriticalSection(&c->lock);
        stop_notif_thread(c);
        return ERROR_SUCCESS;
    }

    c->notif_source = dwNotifSource;
    c->ignore_dup = bIgnoreDuplicate;
    c->callback = funcCallback;
    c->context = pCallbackContext;
    bool need_thread = (c->thread == NULL);
    if (need_thread) {
        InterlockedExchange(&c->closing, 0);
        c->thread = CreateThread(NULL, 0, notif_thread_proc, c, 0, NULL);
    }
    LeaveCriticalSection(&c->lock);

    return (need_thread && c->thread == NULL) ? ERROR_GEN_FAILURE : ERROR_SUCCESS;
}

DWORD WINAPI WlanScan(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                      const PDOT11_SSID pDot11Ssid, const PWLAN_RAW_DATA pIeData,
                      PVOID pReserved) {
    (void)pDot11Ssid; (void)pIeData; (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid) return ERROR_INVALID_PARAMETER;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    jval_t *resp = daemon_rpc("scan", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;
    bool ok = j_bool(resp, "ok", false);
    jval_free(resp);
    return ok ? ERROR_SUCCESS : ERROR_GEN_FAILURE;
}

DWORD WINAPI WlanGetAvailableNetworkList(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                                         DWORD dwFlags, PVOID pReserved,
                                         PWLAN_AVAILABLE_NETWORK_LIST *ppAvailableNetworkList) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !ppAvailableNetworkList) return ERROR_INVALID_PARAMETER;
    *ppAvailableNetworkList = NULL;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    bool include_hidden = (dwFlags & WLAN_AVAILABLE_NETWORK_INCLUDE_ALL_MANUAL_HIDDEN_PROFILES) != 0;
    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    sb_appendf(&extra, ",\"include_hidden\":%s", include_hidden ? "true" : "false");
    jval_t *resp = daemon_rpc("get_networks", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;
    if (!j_bool(resp, "ok", false)) {
        jval_free(resp);
        return ERROR_GEN_FAILURE;
    }

    const jval_t *arr = j_get(resp, "networks");
    size_t count = (arr && arr->type == J_ARR) ? arr->arr.count : 0;
    size_t alloc_sz = offsetof(WLAN_AVAILABLE_NETWORK_LIST, Network) +
                      (count ? count : 1) * sizeof(WLAN_AVAILABLE_NETWORK);
    PWLAN_AVAILABLE_NETWORK_LIST list = (PWLAN_AVAILABLE_NETWORK_LIST)WlanAllocateMemory((DWORD)alloc_sz);
    if (!list) {
        jval_free(resp);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    list->dwNumberOfItems = (DWORD)count;
    list->dwIndex = 0;
    for (size_t i = 0; i < count; i++) {
        const jval_t *it = arr->arr.items[i];
        PWLAN_AVAILABLE_NETWORK n = &list->Network[i];
        utf8_to_wide_buf(j_str(it, "profile_name"), n->strProfileName, WLAN_MAX_NAME_LENGTH);
        const char *ssid_hex = j_str(it, "ssid_hex");
        if (ssid_hex) {
            n->dot11Ssid.uSSIDLength = (ULONG)hex_decode(
                ssid_hex, n->dot11Ssid.ucSSID, DOT11_SSID_MAX_LENGTH);
        }
        n->dot11BssType = dot11_BSS_type_infrastructure;
        n->uNumberOfBssids = (ULONG)j_int(it, "num_bssids", 1);
        n->bNetworkConnectable = TRUE;
        n->wlanNotConnectableReason = WLAN_REASON_CODE_SUCCESS;

        const jval_t *phys = j_get(it, "phy_types");
        size_t pcnt = (phys && phys->type == J_ARR) ? phys->arr.count : 0;
        if (pcnt > WLAN_MAX_PHY_TYPE_NUMBER) {
            pcnt = WLAN_MAX_PHY_TYPE_NUMBER;
            n->bMorePhyTypes = TRUE;
        }
        n->uNumberOfPhyTypes = (ULONG)pcnt;
        for (size_t k = 0; k < pcnt; k++) {
            n->dot11PhyTypes[k] = (DOT11_PHY_TYPE)phys->arr.items[k]->ival;
        }
        n->wlanSignalQuality = (WLAN_SIGNAL_QUALITY)j_int(it, "signal", 0);
        n->bSecurityEnabled = j_bool(it, "security_enabled", false) ? TRUE : FALSE;
        n->dot11DefaultAuthAlgorithm =
            (DOT11_AUTH_ALGORITHM)j_int(it, "auth_algo", DOT11_AUTH_ALGO_80211_OPEN);
        n->dot11DefaultCipherAlgorithm =
            (DOT11_CIPHER_ALGORITHM)j_int(it, "cipher_algo", DOT11_CIPHER_ALGO_NONE);
        n->dwFlags = (DWORD)j_int(it, "flags", 0);
    }

    jval_free(resp);
    *ppAvailableNetworkList = list;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanGetNetworkBssList(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                                   const PDOT11_SSID pDot11Ssid, DOT11_BSS_TYPE dot11BssType,
                                   WINBOOL bSecurityEnabled, PVOID pReserved,
                                   PWLAN_BSS_LIST *ppWlanBssList) {
    (void)dot11BssType; (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !ppWlanBssList) return ERROR_INVALID_PARAMETER;
    *ppWlanBssList = NULL;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    if (pDot11Ssid) {
        char ssid_hex[65];
        size_t slen = pDot11Ssid->uSSIDLength > DOT11_SSID_MAX_LENGTH ?
                      DOT11_SSID_MAX_LENGTH : pDot11Ssid->uSSIDLength;
        hex_encode(pDot11Ssid->ucSSID, slen, ssid_hex);
        sb_append(&extra, ",\"ssid_hex\":");
        sb_append_json_str(&extra, ssid_hex);
        sb_appendf(&extra, ",\"security_enabled\":%d", bSecurityEnabled ? 1 : 0);
    }
    jval_t *resp = daemon_rpc("get_bss_list", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;
    if (!j_bool(resp, "ok", false)) {
        jval_free(resp);
        return ERROR_GEN_FAILURE;
    }

    const jval_t *arr = j_get(resp, "bss_list");
    size_t count = (arr && arr->type == J_ARR) ? arr->arr.count : 0;
    size_t alloc_sz = offsetof(WLAN_BSS_LIST, wlanBssEntries) +
                      (count ? count : 1) * sizeof(WLAN_BSS_ENTRY);
    PWLAN_BSS_LIST list = (PWLAN_BSS_LIST)WlanAllocateMemory((DWORD)alloc_sz);
    if (!list) {
        jval_free(resp);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    list->dwTotalSize = (DWORD)alloc_sz;
    list->dwNumberOfItems = (DWORD)count;
    for (size_t i = 0; i < count; i++) {
        const jval_t *it = arr->arr.items[i];
        PWLAN_BSS_ENTRY b = &list->wlanBssEntries[i];
        const char *ssid_hex = j_str(it, "ssid_hex");
        if (ssid_hex) {
            b->dot11Ssid.uSSIDLength = (ULONG)hex_decode(
                ssid_hex, b->dot11Ssid.ucSSID, DOT11_SSID_MAX_LENGTH);
        }
        b->uPhyId = 0;
        parse_mac_str(j_str(it, "bssid"), b->dot11Bssid);
        b->dot11BssType = dot11_BSS_type_infrastructure;
        b->dot11BssPhyType = (DOT11_PHY_TYPE)j_int(it, "phy_type", dot11_phy_type_ht);
        b->lRssi = (LONG)j_int(it, "rssi", -60);
        b->uLinkQuality = (ULONG)j_int(it, "signal", 0);
        b->bInRegDomain = TRUE;
        b->usBeaconPeriod = 100;
        b->usCapabilityInformation = j_bool(it, "security_enabled", false) ? 0x0011 : 0x0001;
        b->ulChCenterFrequency = (ULONG)j_int(it, "frequency_khz", 2437000);
        b->wlanRateSet.uRateSetLength = 4;
        b->wlanRateSet.usRateSet[0] = 2;
        b->wlanRateSet.usRateSet[1] = 11;
        b->wlanRateSet.usRateSet[2] = 22;
        b->wlanRateSet.usRateSet[3] = 108;
        b->ulIeOffset = 0;
        b->ulIeSize = 0;
    }

    jval_free(resp);
    *ppWlanBssList = list;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanSetProfile(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                            DWORD dwFlags, LPCWSTR strProfileXml,
                            LPCWSTR strAllUserProfileSecurity, WINBOOL bOverwrite,
                            PVOID pReserved, DWORD *pdwReasonCode) {
    (void)dwFlags; (void)strAllUserProfileSecurity; (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !strProfileXml) return ERROR_INVALID_PARAMETER;
    if (pdwReasonCode) *pdwReasonCode = WLAN_REASON_CODE_SUCCESS;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    char *xml_utf8 = wide_to_utf8(strProfileXml);
    if (!xml_utf8) return ERROR_NOT_ENOUGH_MEMORY;

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    sb_append(&extra, ",\"xml\":");
    sb_append_json_str(&extra, xml_utf8);
    sb_appendf(&extra, ",\"overwrite\":%s", bOverwrite ? "true" : "false");
    free(xml_utf8);

    jval_t *resp = daemon_rpc("set_profile", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;

    bool ok = j_bool(resp, "ok", false);
    DWORD reason = (DWORD)j_int(resp, "reason_code", 0);
    const char *err = j_str(resp, "error");
    if (pdwReasonCode) *pdwReasonCode = reason;

    DWORD ret = ERROR_SUCCESS;
    if (!ok) {
        if (err && strcmp(err, "already_exists") == 0) ret = ERROR_ALREADY_EXISTS;
        else if (err && strcmp(err, "invalid_profile") == 0) ret = ERROR_BAD_FORMAT;
        else ret = ERROR_GEN_FAILURE;
    }
    jval_free(resp);
    return ret;
}

DWORD WINAPI WlanGetProfile(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                            LPCWSTR strProfileName, PVOID pReserved,
                            LPWSTR *pstrProfileXml, DWORD *pdwFlags,
                            PDWORD pdwGrantedAccess) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !strProfileName || !pstrProfileXml) return ERROR_INVALID_PARAMETER;
    *pstrProfileXml = NULL;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    char *pname = wide_to_utf8(strProfileName);
    if (!pname) return ERROR_NOT_ENOUGH_MEMORY;

    DWORD in_flags = pdwFlags ? *pdwFlags : 0;
    bool plaintext = (in_flags & WLAN_PROFILE_GET_PLAINTEXT_KEY) != 0;

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    sb_append(&extra, ",\"profile_name\":");
    sb_append_json_str(&extra, pname);
    sb_appendf(&extra, ",\"plaintext\":%s", plaintext ? "true" : "false");
    free(pname);

    jval_t *resp = daemon_rpc("get_profile", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;
    if (!j_bool(resp, "ok", false)) {
        const char *err = j_str(resp, "error");
        DWORD rc = (err && strcmp(err, "not_found") == 0) ? ERROR_NOT_FOUND : ERROR_GEN_FAILURE;
        jval_free(resp);
        return rc;
    }

    const char *xml = j_str(resp, "xml");
    if (!xml) { jval_free(resp); return ERROR_NOT_FOUND; }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, xml, -1, NULL, 0);
    if (wlen <= 0) { jval_free(resp); return ERROR_GEN_FAILURE; }
    LPWSTR wxml = (LPWSTR)WlanAllocateMemory((DWORD)wlen * sizeof(WCHAR));
    if (!wxml) { jval_free(resp); return ERROR_NOT_ENOUGH_MEMORY; }
    MultiByteToWideChar(CP_UTF8, 0, xml, -1, wxml, wlen);

    if (pdwFlags) {
        *pdwFlags = WLAN_PROFILE_USER | (plaintext ? WLAN_PROFILE_GET_PLAINTEXT_KEY : 0);
    }
    if (pdwGrantedAccess) {
        *pdwGrantedAccess = WLAN_WRITE_ACCESS;
    }

    jval_free(resp);
    *pstrProfileXml = wxml;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanGetProfileList(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                                PVOID pReserved, PWLAN_PROFILE_INFO_LIST *ppProfileList) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !ppProfileList) return ERROR_INVALID_PARAMETER;
    *ppProfileList = NULL;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    jval_t *resp = daemon_rpc("get_profile_list", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;
    if (!j_bool(resp, "ok", false)) {
        jval_free(resp);
        return ERROR_GEN_FAILURE;
    }

    const jval_t *arr = j_get(resp, "profiles");
    size_t count = (arr && arr->type == J_ARR) ? arr->arr.count : 0;
    size_t alloc_sz = offsetof(WLAN_PROFILE_INFO_LIST, ProfileInfo) +
                      (count ? count : 1) * sizeof(WLAN_PROFILE_INFO);
    PWLAN_PROFILE_INFO_LIST list = (PWLAN_PROFILE_INFO_LIST)WlanAllocateMemory((DWORD)alloc_sz);
    if (!list) {
        jval_free(resp);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    list->dwNumberOfItems = (DWORD)count;
    list->dwIndex = 0;
    for (size_t i = 0; i < count; i++) {
        const jval_t *it = arr->arr.items[i];
        utf8_to_wide_buf(j_str(it, "name"), list->ProfileInfo[i].strProfileName, WLAN_MAX_NAME_LENGTH);
        list->ProfileInfo[i].dwFlags = (DWORD)j_int(it, "flags", 0);
    }

    jval_free(resp);
    *ppProfileList = list;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanDeleteProfile(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                               LPCWSTR strProfileName, PVOID pReserved) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !strProfileName) return ERROR_INVALID_PARAMETER;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    char *pname = wide_to_utf8(strProfileName);
    if (!pname) return ERROR_NOT_ENOUGH_MEMORY;

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    sb_append(&extra, ",\"profile_name\":");
    sb_append_json_str(&extra, pname);
    free(pname);

    jval_t *resp = daemon_rpc("delete_profile", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;

    bool ok = j_bool(resp, "ok", false);
    const char *err = j_str(resp, "error");
    DWORD rc = ERROR_SUCCESS;
    if (!ok) rc = (err && strcmp(err, "not_found") == 0) ? ERROR_NOT_FOUND : ERROR_GEN_FAILURE;
    jval_free(resp);
    return rc;
}

DWORD WINAPI WlanConnect(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                         const PWLAN_CONNECTION_PARAMETERS pConnectionParameters,
                         PVOID pReserved) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid || !pConnectionParameters) return ERROR_INVALID_PARAMETER;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    sb_appendf(&extra, ",\"connection_mode\":%d", (int)pConnectionParameters->wlanConnectionMode);

    if (pConnectionParameters->strProfile) {
        char *p_utf8 = wide_to_utf8(pConnectionParameters->strProfile);
        if (p_utf8) {
            sb_append(&extra, ",\"profile\":");
            sb_append_json_str(&extra, p_utf8);
            free(p_utf8);
        }
    }
    if (pConnectionParameters->pDot11Ssid) {
        char ssid_hex[65];
        size_t slen = pConnectionParameters->pDot11Ssid->uSSIDLength > DOT11_SSID_MAX_LENGTH ?
                      DOT11_SSID_MAX_LENGTH : pConnectionParameters->pDot11Ssid->uSSIDLength;
        hex_encode(pConnectionParameters->pDot11Ssid->ucSSID, slen, ssid_hex);
        sb_append(&extra, ",\"ssid_hex\":");
        sb_append_json_str(&extra, ssid_hex);
    }

    jval_t *resp = daemon_rpc("connect", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;

    bool ok = j_bool(resp, "ok", false);
    const char *err = j_str(resp, "error");
    DWORD rc = ERROR_SUCCESS;
    if (!ok) {
        if (err && strcmp(err, "profile_not_found") == 0) rc = ERROR_NOT_FOUND;
        else if (err && strcmp(err, "invalid_profile") == 0) rc = ERROR_BAD_FORMAT;
        else rc = ERROR_GEN_FAILURE;
    }
    jval_free(resp);
    return rc;
}

DWORD WINAPI WlanDisconnect(HANDLE hClientHandle, const GUID *pInterfaceGuid, PVOID pReserved) {
    (void)pReserved;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;
    if (!pInterfaceGuid) return ERROR_INVALID_PARAMETER;

    char ifname[64];
    if (!lookup_ifname_by_guid(pInterfaceGuid, ifname, sizeof(ifname))) {
        return ERROR_INVALID_PARAMETER;
    }

    strbuf_t extra;
    sb_init(&extra);
    sb_append(&extra, "\"ifname\":");
    sb_append_json_str(&extra, ifname);
    jval_t *resp = daemon_rpc("disconnect", extra.data);
    sb_free(&extra);
    if (!resp) return ERROR_GEN_FAILURE;
    bool ok = j_bool(resp, "ok", false);
    jval_free(resp);
    return ok ? ERROR_SUCCESS : ERROR_GEN_FAILURE;
}

DWORD WINAPI WlanReasonCodeToString(DWORD dwReasonCode, DWORD dwBufferSize,
                                    PWCHAR pStringBuffer, PVOID pReserved) {
    (void)pReserved;
    if (!pStringBuffer || dwBufferSize == 0) return ERROR_INVALID_PARAMETER;

    const char *msg = NULL;
    if (dwReasonCode == WLAN_REASON_CODE_SUCCESS) msg = "Success";
    else if (dwReasonCode == BAMBU_WLAN_REASON_MSMSEC_PSK_MISMATCH ||
             dwReasonCode == WLAN_REASON_CODE_MSMSEC_PSK_MISMATCH_SUSPECTED ||
             dwReasonCode == WLAN_REASON_CODE_KEY_MISMATCH) {
        msg = "The pre-shared key (password) did not match";
    } else if (dwReasonCode == WLAN_REASON_CODE_INVALID_PROFILE_SCHEMA) {
        msg = "The profile XML is invalid";
    } else if (dwReasonCode == WLAN_REASON_CODE_ASSOCIATION_FAILURE) {
        msg = "Failed to associate with the wireless network";
    } else if (dwReasonCode == WLAN_REASON_CODE_NETWORK_NOT_AVAILABLE) {
        msg = "The wireless network is not available";
    } else {
        char buf[64];
        snprintf(buf, sizeof(buf), "WLAN reason code 0x%08lx", (unsigned long)dwReasonCode);
        utf8_to_wide_buf(buf, pStringBuffer, dwBufferSize);
        return ERROR_SUCCESS;
    }

    utf8_to_wide_buf(msg, pStringBuffer, dwBufferSize);
    return ERROR_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved) {
    (void)hinstDLL; (void)lpReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        ensure_init();
    }
    return TRUE;
}

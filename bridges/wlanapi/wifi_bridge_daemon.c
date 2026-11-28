#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dbus/dbus.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Constants matching Windows wlanapi.h / windot11.h                          */
/* -------------------------------------------------------------------------- */

#define BAMBU_WLAN_REASON_SUCCESS                   0x00000000U
#define BAMBU_WLAN_REASON_UNKNOWN                   0x00010001U
#define BAMBU_WLAN_REASON_CONNECT_CALL_FAIL         0x00028009U
#define BAMBU_WLAN_REASON_NETWORK_NOT_AVAILABLE     0x0002800BU
#define BAMBU_WLAN_REASON_ASSOCIATION_FAILURE       0x00038002U
#define BAMBU_WLAN_REASON_MSMSEC_PSK_MISMATCH       0x00048002U
#define BAMBU_WLAN_REASON_INVALID_PROFILE_SCHEMA    0x00080001U

#define DOT11_AUTH_80211_OPEN       1U
#define DOT11_AUTH_80211_SHARED_KEY 2U
#define DOT11_AUTH_WPA              3U
#define DOT11_AUTH_WPA_PSK          4U
#define DOT11_AUTH_RSNA             6U
#define DOT11_AUTH_RSNA_PSK         7U
#define DOT11_AUTH_WPA3_SAE         9U
#define DOT11_AUTH_OWE              10U

#define DOT11_CIPHER_NONE           0x00U
#define DOT11_CIPHER_WEP40          0x01U
#define DOT11_CIPHER_TKIP           0x02U
#define DOT11_CIPHER_CCMP           0x04U
#define DOT11_CIPHER_WEP            0x101U

#define DOT11_PHY_OFDM              4U
#define DOT11_PHY_HRDSSS            5U
#define DOT11_PHY_ERP               6U
#define DOT11_PHY_HT                7U
#define DOT11_PHY_VHT               8U
#define DOT11_PHY_HE                10U

#define WLAN_IF_STATE_NOT_READY     0U
#define WLAN_IF_STATE_CONNECTED     1U
#define WLAN_IF_STATE_DISCONNECTING 3U
#define WLAN_IF_STATE_DISCONNECTED  4U
#define WLAN_IF_STATE_ASSOCIATING   5U
#define WLAN_IF_STATE_DISCOVERING   6U
#define WLAN_IF_STATE_AUTHENTICATING 7U

#define WLAN_NOTIF_ACM_SCAN_COMPLETE            7U
#define WLAN_NOTIF_ACM_SCAN_FAIL                8U
#define WLAN_NOTIF_ACM_CONNECTION_START         9U
#define WLAN_NOTIF_ACM_CONNECTION_COMPLETE      10U
#define WLAN_NOTIF_ACM_CONNECTION_ATTEMPT_FAIL  11U
#define WLAN_NOTIF_ACM_DISCONNECTING            20U
#define WLAN_NOTIF_ACM_DISCONNECTED             21U

/* NetworkManager constants */
#define NM_DEVICE_TYPE_WIFI         2U

#define NM_DEV_STATE_UNKNOWN        0U
#define NM_DEV_STATE_UNMANAGED      10U
#define NM_DEV_STATE_UNAVAILABLE    20U
#define NM_DEV_STATE_DISCONNECTED   30U
#define NM_DEV_STATE_PREPARE        40U
#define NM_DEV_STATE_CONFIG         50U
#define NM_DEV_STATE_NEED_AUTH      60U
#define NM_DEV_STATE_IP_CONFIG      70U
#define NM_DEV_STATE_IP_CHECK       80U
#define NM_DEV_STATE_SECONDARIES    90U
#define NM_DEV_STATE_ACTIVATED      100U
#define NM_DEV_STATE_DEACTIVATING   110U
#define NM_DEV_STATE_FAILED         120U

#define NM_AP_FLAG_PRIVACY          0x1U
#define NM_AP_SEC_PAIR_TKIP         0x4U
#define NM_AP_SEC_PAIR_CCMP         0x8U
#define NM_AP_SEC_KEY_MGMT_PSK      0x100U
#define NM_AP_SEC_KEY_MGMT_8021X    0x200U
#define NM_AP_SEC_KEY_MGMT_SAE      0x400U
#define NM_AP_SEC_KEY_MGMT_OWE      0x800U

#define MOCK_AP_SSID                "BAMBU_MOCK_S1_AP"
#define MOCK_AP_BSSID               "DE:AD:BE:EF:51:01"
#define MOCK_AP_PSK                 "BambuTest1234"
#define MOCK_AP_FREQ_MHZ            2437U
#define MOCK_AP_SIGNAL              94U
#define MOCK_AP_BITRATE_KBPS        150000U

/* -------------------------------------------------------------------------- */
/* Dynamic string buffer                                                      */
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
    char *nd = realloc(sb->data, ncap);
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
    if (n < 0) {
        va_end(ap2);
        return false;
    }
    if (!sb_ensure(sb, (size_t)n)) {
        va_end(ap2);
        return false;
    }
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

static void hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[in[i] & 0xF];
    }
    out[len * 2] = '\0';
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static ssize_t hex_decode(const char *hex_str, uint8_t *out, size_t max_out) {
    size_t slen = strlen(hex_str);
    if (slen % 2 != 0 || slen / 2 > max_out) return -1;
    for (size_t i = 0; i < slen; i += 2) {
        int hi = hex_val(hex_str[i]);
        int lo = hex_val(hex_str[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    return (ssize_t)(slen / 2);
}

/* -------------------------------------------------------------------------- */
/* Minimal JSON parser for request objects                                    */
/* -------------------------------------------------------------------------- */

typedef enum {
    J_NULL = 0,
    J_BOOL,
    J_NUM,
    J_STR,
    J_ARR,
    J_OBJ
} jtype_t;

typedef struct jval {
    jtype_t type;
    bool bval;
    double nval;
    int64_t ival;
    char *sval;
    struct {
        char **keys;
        struct jval **vals;
        size_t count;
    } obj;
    struct {
        struct jval **items;
        size_t count;
    } arr;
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
    for (size_t i = 0; i < v->arr.count; i++) {
        jval_free(v->arr.items[i]);
    }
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
                    if (cp < 0x80) {
                        u8[0] = (char)cp; ulen = 1;
                    } else if (cp < 0x800) {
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
                default:
                    sb_free(&sb);
                    return NULL;
            }
        } else {
            sb_append_n(&sb, p, 1);
            p++;
        }
    }
    if (*p != '"') {
        sb_free(&sb);
        return NULL;
    }
    *pp = p + 1;
    return sb.data;
}

static jval_t *parse_jval(const char **pp, int depth) {
    if (depth > 32) return NULL;
    const char *p = skip_ws(*pp);
    jval_t *v = calloc(1, sizeof(jval_t));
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
            jval_t *child = parse_jval(&p, depth + 1);
            if (!child) { free(k); jval_free(v); return NULL; }
            size_t idx = v->obj.count++;
            v->obj.keys = realloc(v->obj.keys, v->obj.count * sizeof(char *));
            v->obj.vals = realloc(v->obj.vals, v->obj.count * sizeof(jval_t *));
            v->obj.keys[idx] = k;
            v->obj.vals[idx] = child;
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
            jval_t *item = parse_jval(&p, depth + 1);
            if (!item) { jval_free(v); return NULL; }
            size_t idx = v->arr.count++;
            v->arr.items = realloc(v->arr.items, v->arr.count * sizeof(jval_t *));
            v->arr.items[idx] = item;
            p = skip_ws(p);
            if (*p == ']') { *pp = p + 1; return v; }
            if (*p != ',') { jval_free(v); return NULL; }
            p++;
        }
    } else if (strncmp(p, "true", 4) == 0) {
        v->type = J_BOOL;
        v->bval = true;
        *pp = p + 4;
        return v;
    } else if (strncmp(p, "false", 5) == 0) {
        v->type = J_BOOL;
        v->bval = false;
        *pp = p + 5;
        return v;
    } else if (strncmp(p, "null", 4) == 0) {
        v->type = J_NULL;
        *pp = p + 4;
        return v;
    } else if (*p == '-' || (*p >= '0' && *p <= '9')) {
        v->type = J_NUM;
        char *end = NULL;
        v->ival = strtoll(p, &end, 10);
        char *endd = NULL;
        v->nval = strtod(p, &endd);
        if (endd == p) { jval_free(v); return NULL; }
        *pp = endd;
        return v;
    }
    jval_free(v);
    return NULL;
}

static jval_t *j_parse(const char *line) {
    const char *p = line;
    jval_t *v = parse_jval(&p, 0);
    if (!v) return NULL;
    p = skip_ws(p);
    if (*p != '\0') {
        jval_free(v);
        return NULL;
    }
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
/* Global state                                                               */
/* -------------------------------------------------------------------------- */

static char g_token[65];
static volatile sig_atomic_t g_running = 1;
static int g_listen_fd = -1;
static char g_state_file[PATH_MAX];
static bool g_mock_ap = false;
static char g_pw_name[128] = "user";

static pthread_mutex_t g_dbus_lock = PTHREAD_MUTEX_INITIALIZER;
static DBusConnection *g_dbus_rpc = NULL;

typedef struct sub_client {
    int fd;
    pthread_mutex_t write_lock;
    struct sub_client *next;
} sub_client_t;

static pthread_mutex_t g_sub_lock = PTHREAD_MUTEX_INITIALIZER;
static sub_client_t *g_subs = NULL;

typedef struct dev_track {
    char dev_path[256];
    char ifname[64];
    uint32_t last_nm_state;
    bool pending_connect;
    bool disconnect_requested;
    char pending_profile[256];
    uint8_t pending_ssid[32];
    size_t pending_ssid_len;
    uint32_t pending_conn_mode;
    bool pending_security;
    bool mock_connected;
    char mock_profile[256];
    uint32_t mock_conn_mode;
    uint32_t mock_signal;
    struct dev_track *next;
} dev_track_t;

static pthread_mutex_t g_track_lock = PTHREAD_MUTEX_INITIALIZER;
static dev_track_t *g_tracks = NULL;

static dev_track_t *get_or_add_track_locked(const char *dev_path, const char *ifname) {
    for (dev_track_t *t = g_tracks; t; t = t->next) {
        if ((dev_path && dev_path[0] && strcmp(t->dev_path, dev_path) == 0) ||
            (ifname && ifname[0] && strcmp(t->ifname, ifname) == 0)) {
            if (dev_path && dev_path[0] && !t->dev_path[0])
                snprintf(t->dev_path, sizeof(t->dev_path), "%s", dev_path);
            if (ifname && ifname[0] && !t->ifname[0])
                snprintf(t->ifname, sizeof(t->ifname), "%s", ifname);
            return t;
        }
    }
    dev_track_t *t = calloc(1, sizeof(dev_track_t));
    if (!t) return NULL;
    if (dev_path) snprintf(t->dev_path, sizeof(t->dev_path), "%s", dev_path);
    if (ifname) snprintf(t->ifname, sizeof(t->ifname), "%s", ifname);
    t->last_nm_state = NM_DEV_STATE_DISCONNECTED;
    t->next = g_tracks;
    g_tracks = t;
    return t;
}

/* -------------------------------------------------------------------------- */
/* Helpers: I/O, directories, token, XML                                      */
/* -------------------------------------------------------------------------- */

static bool ct_streq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) return false;
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < la; i++) diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return diff == 0;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

static void mkdir_p(const char *dir) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    size_t len = strlen(tmp);
    if (len == 0) return;
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void mkdir_parent(const char *filepath) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", filepath);
    char *slash = strrchr(tmp, '/');
    if (slash && slash != tmp) {
        *slash = '\0';
        mkdir_p(tmp);
    }
}

static bool gen_random_bytes(uint8_t *buf, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, buf + off, n - off);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            close(fd);
            return false;
        }
        off += (size_t)r;
    }
    close(fd);
    return true;
}

static void gen_uuid_v4(char out[37]) {
    uint8_t b[16];
    if (!gen_random_bytes(b, sizeof(b))) {
        srand((unsigned)time(NULL) ^ (unsigned)getpid());
        for (int i = 0; i < 16; i++) b[i] = (uint8_t)(rand() & 0xFF);
    }
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    snprintf(out, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* -------------------------------------------------------------------------- */
/* Event Broadcasting                                                         */
/* -------------------------------------------------------------------------- */

static void broadcast_event_json(const char *json_line) {
    size_t len = strlen(json_line);
    pthread_mutex_lock(&g_sub_lock);
    sub_client_t **pp = &g_subs;
    while (*pp) {
        sub_client_t *c = *pp;
        pthread_mutex_lock(&c->write_lock);
        bool ok = write_all(c->fd, json_line, len) && write_all(c->fd, "\n", 1);
        pthread_mutex_unlock(&c->write_lock);
        if (!ok) {
            *pp = c->next;
            close(c->fd);
            pthread_mutex_destroy(&c->write_lock);
            free(c);
        } else {
            pp = &c->next;
        }
    }
    pthread_mutex_unlock(&g_sub_lock);
}

static void emit_scan_event(const char *ifname, uint32_t code, uint32_t reason) {
    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"event\":");
    sb_append_json_str(&sb, code == WLAN_NOTIF_ACM_SCAN_COMPLETE ? "scan_complete" : "scan_fail");
    sb_append(&sb, ",\"ifname\":");
    sb_append_json_str(&sb, ifname);
    sb_appendf(&sb, ",\"code\":%u,\"reason_code\":%u}", code, reason);
    broadcast_event_json(sb.data);
    sb_free(&sb);
}

static void emit_conn_event(const char *ev_name, const char *ifname, uint32_t code,
                            uint32_t reason_code, const uint8_t *ssid, size_t ssid_len,
                            const char *profile_name, uint32_t conn_mode, bool security) {
    char ssid_hex[65];
    char ssid_txt[33];
    if (ssid_len > 32) ssid_len = 32;
    hex_encode(ssid, ssid_len, ssid_hex);
    memcpy(ssid_txt, ssid, ssid_len);
    ssid_txt[ssid_len] = '\0';
    for (size_t i = 0; i < ssid_len; i++) {
        if ((unsigned char)ssid_txt[i] < 0x20) ssid_txt[i] = '?';
    }

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"event\":");
    sb_append_json_str(&sb, ev_name);
    sb_append(&sb, ",\"ifname\":");
    sb_append_json_str(&sb, ifname);
    sb_appendf(&sb, ",\"code\":%u,\"reason_code\":%u", code, reason_code);
    sb_append(&sb, ",\"ssid\":");
    sb_append_json_str(&sb, ssid_txt);
    sb_append(&sb, ",\"ssid_hex\":");
    sb_append_json_str(&sb, ssid_hex);
    sb_append(&sb, ",\"profile_name\":");
    sb_append_json_str(&sb, profile_name ? profile_name : "");
    sb_appendf(&sb, ",\"connection_mode\":%u,\"security_enabled\":%s}",
               conn_mode, security ? "true" : "false");
    broadcast_event_json(sb.data);
    sb_free(&sb);
}

/* -------------------------------------------------------------------------- */
/* Profile XML parsing & local cache                                          */
/* -------------------------------------------------------------------------- */

typedef struct {
    char profile_name[256];
    uint8_t ssid[32];
    size_t ssid_len;
    bool is_adhoc;
    bool autoconnect;
    char auth[64];
    char enc[64];
    char key_type[64];
    bool key_protected;
    char key_material[256];
    bool has_key_material;
} wlan_profile_parsed_t;

static void xml_unescape(const char *in, size_t len, char *out, size_t out_sz) {
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < out_sz; ) {
        if (in[i] == '&') {
            if (i + 5 <= len && strncmp(in + i, "&amp;", 5) == 0) { out[j++] = '&'; i += 5; continue; }
            if (i + 4 <= len && strncmp(in + i, "&lt;", 4) == 0) { out[j++] = '<'; i += 4; continue; }
            if (i + 4 <= len && strncmp(in + i, "&gt;", 4) == 0) { out[j++] = '>'; i += 4; continue; }
            if (i + 6 <= len && strncmp(in + i, "&quot;", 6) == 0) { out[j++] = '"'; i += 6; continue; }
            if (i + 6 <= len && strncmp(in + i, "&apos;", 6) == 0) { out[j++] = '\''; i += 6; continue; }
        }
        out[j++] = in[i++];
    }
    out[j] = '\0';
}

static bool xml_find_tag_in_range(const char *start, const char *end, const char *tag,
                                  const char **inner_s, const char **inner_e,
                                  const char **after_e) {
    char open_pat[96], close_pat[96];
    snprintf(open_pat, sizeof(open_pat), "<%s", tag);
    snprintf(close_pat, sizeof(close_pat), "</%s>", tag);
    size_t olen = strlen(open_pat);
    size_t clen = strlen(close_pat);

    const char *p = start;
    while (p < end) {
        const char *hit = strstr(p, open_pat);
        if (!hit || hit >= end) return false;
        char next = hit[olen];
        if (next != '>' && next != ' ' && next != '\t' && next != '\r' && next != '\n' && next != '/') {
            p = hit + olen;
            continue;
        }
        const char *gt = strchr(hit, '>');
        if (!gt || gt >= end) return false;
        if (gt > hit && *(gt - 1) == '/') {
            p = gt + 1;
            continue;
        }
        const char *close = strstr(gt + 1, close_pat);
        if (!close || close >= end) return false;
        *inner_s = gt + 1;
        *inner_e = close;
        if (after_e) *after_e = close + clen;
        return true;
    }
    return false;
}

static bool xml_extract_text(const char *start, const char *end, const char *tag, char *out, size_t out_sz) {
    const char *is, *ie;
    if (!xml_find_tag_in_range(start, end, tag, &is, &ie, NULL)) return false;
    while (is < ie && (*is == ' ' || *is == '\t' || *is == '\r' || *is == '\n')) is++;
    while (ie > is && (ie[-1] == ' ' || ie[-1] == '\t' || ie[-1] == '\r' || ie[-1] == '\n')) ie--;
    xml_unescape(is, (size_t)(ie - is), out, out_sz);
    return true;
}

static bool parse_wlan_profile_xml(const char *xml, wlan_profile_parsed_t *out) {
    memset(out, 0, sizeof(*out));
    if (!xml) return false;
    const char *root_s, *root_e;
    if (!xml_find_tag_in_range(xml, xml + strlen(xml), "WLANProfile", &root_s, &root_e, NULL)) {
        return false;
    }

    if (!xml_extract_text(root_s, root_e, "name", out->profile_name, sizeof(out->profile_name)) ||
        out->profile_name[0] == '\0') {
        return false;
    }

    const char *sc_s, *sc_e;
    if (!xml_find_tag_in_range(root_s, root_e, "SSIDConfig", &sc_s, &sc_e, NULL)) {
        return false;
    }
    const char *ssid_s, *ssid_e;
    if (!xml_find_tag_in_range(sc_s, sc_e, "SSID", &ssid_s, &ssid_e, NULL)) {
        return false;
    }

    char hex_buf[128] = {0};
    char name_buf[128] = {0};
    bool has_hex = xml_extract_text(ssid_s, ssid_e, "hex", hex_buf, sizeof(hex_buf));
    bool has_name = xml_extract_text(ssid_s, ssid_e, "name", name_buf, sizeof(name_buf));
    if (has_hex && hex_buf[0] != '\0') {
        ssize_t n = hex_decode(hex_buf, out->ssid, sizeof(out->ssid));
        if (n <= 0) return false;
        out->ssid_len = (size_t)n;
    } else if (has_name && name_buf[0] != '\0') {
        size_t n = strlen(name_buf);
        if (n > 32) return false;
        memcpy(out->ssid, name_buf, n);
        out->ssid_len = n;
    } else {
        return false;
    }

    char ctype[64] = {0};
    if (xml_extract_text(root_s, root_e, "connectionType", ctype, sizeof(ctype))) {
        out->is_adhoc = (strcasecmp(ctype, "IBSS") == 0);
    }
    char cmode[64] = {0};
    if (xml_extract_text(root_s, root_e, "connectionMode", cmode, sizeof(cmode))) {
        out->autoconnect = (strcasecmp(cmode, "auto") == 0);
    }

    snprintf(out->auth, sizeof(out->auth), "open");
    snprintf(out->enc, sizeof(out->enc), "none");

    const char *msm_s, *msm_e;
    if (xml_find_tag_in_range(root_s, root_e, "MSM", &msm_s, &msm_e, NULL)) {
        const char *sec_s, *sec_e;
        if (xml_find_tag_in_range(msm_s, msm_e, "security", &sec_s, &sec_e, NULL)) {
            const char *ae_s, *ae_e;
            if (xml_find_tag_in_range(sec_s, sec_e, "authEncryption", &ae_s, &ae_e, NULL)) {
                xml_extract_text(ae_s, ae_e, "authentication", out->auth, sizeof(out->auth));
                xml_extract_text(ae_s, ae_e, "encryption", out->enc, sizeof(out->enc));
            }
            const char *sk_s, *sk_e;
            if (xml_find_tag_in_range(sec_s, sec_e, "sharedKey", &sk_s, &sk_e, NULL)) {
                xml_extract_text(sk_s, sk_e, "keyType", out->key_type, sizeof(out->key_type));
                char prot[32] = {0};
                if (xml_extract_text(sk_s, sk_e, "protected", prot, sizeof(prot))) {
                    out->key_protected = (strcasecmp(prot, "true") == 0);
                }
                if (xml_extract_text(sk_s, sk_e, "keyMaterial", out->key_material, sizeof(out->key_material))) {
                    out->has_key_material = true;
                }
            }
        }
    }
    return true;
}

static void get_profile_cache_dir(const char *ifname, char *out, size_t out_sz) {
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && xdg[0]) {
        snprintf(out, out_sz, "%s/bambuscan/wlan-profiles/%s", xdg, ifname);
        return;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, out_sz, "%s/.local/share/bambuscan/wlan-profiles/%s", home, ifname);
        return;
    }
    snprintf(out, out_sz, "/tmp/bambuscan-wlan-profiles/%s", ifname);
}

static void get_profile_cache_path(const char *ifname, const char *profile_name, char *out, size_t out_sz) {
    char dir[2048];
    get_profile_cache_dir(ifname, dir, sizeof(dir));
    size_t plen = strlen(profile_name);
    if (plen > 256) plen = 256;
    char hex_name[513];
    hex_encode((const uint8_t *)profile_name, plen, hex_name);
    snprintf(out, out_sz, "%s/%s.xml", dir, hex_name);
}

static bool save_cached_profile_xml(const char *ifname, const char *profile_name, const char *xml) {
    char path[PATH_MAX];
    get_profile_cache_path(ifname, profile_name, path, sizeof(path));
    mkdir_parent(path);
    char tmp[PATH_MAX + 32];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    bool ok = write_all(fd, xml, strlen(xml));
    close(fd);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static char *load_cached_profile_xml(const char *ifname, const char *profile_name) {
    char path[PATH_MAX];
    get_profile_cache_path(ifname, profile_name, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 1024 * 1024) {
        close(fd);
        return NULL;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0;
    while (off < (size_t)st.st_size) {
        ssize_t r = read(fd, buf + off, (size_t)st.st_size - off);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        off += (size_t)r;
    }
    buf[off] = '\0';
    close(fd);
    return buf;
}

static bool delete_cached_profile_xml(const char *ifname, const char *profile_name) {
    char path[PATH_MAX];
    get_profile_cache_path(ifname, profile_name, path, sizeof(path));
    return unlink(path) == 0;
}

static void xml_escape_append(strbuf_t *sb, const char *s) {
    for (const char *p = s; *p; p++) {
        if (*p == '&') sb_append(sb, "&amp;");
        else if (*p == '<') sb_append(sb, "&lt;");
        else if (*p == '>') sb_append(sb, "&gt;");
        else if (*p == '"') sb_append(sb, "&quot;");
        else if (*p == '\'') sb_append(sb, "&apos;");
        else sb_append_n(sb, p, 1);
    }
}

static char *synthesize_profile_xml(const char *profile_name, const uint8_t *ssid, size_t ssid_len,
                                    const char *auth, const char *enc, const char *psk) {
    char ssid_hex[65];
    char ssid_txt[33];
    if (ssid_len > 32) ssid_len = 32;
    hex_encode(ssid, ssid_len, ssid_hex);
    memcpy(ssid_txt, ssid, ssid_len);
    ssid_txt[ssid_len] = '\0';
    for (size_t i = 0; i < ssid_len; i++) {
        if ((unsigned char)ssid_txt[i] < 0x20) ssid_txt[i] = '?';
    }

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "<?xml version=\"1.0\"?>\n"
                   "<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\n"
                   "  <name>");
    xml_escape_append(&sb, profile_name);
    sb_append(&sb, "</name>\n  <SSIDConfig>\n    <SSID>\n      <hex>");
    sb_append(&sb, ssid_hex);
    sb_append(&sb, "</hex>\n      <name>");
    xml_escape_append(&sb, ssid_txt);
    sb_append(&sb, "</name>\n    </SSID>\n  </SSIDConfig>\n"
                   "  <connectionType>ESS</connectionType>\n"
                   "  <connectionMode>manual</connectionMode>\n"
                   "  <MSM>\n    <security>\n      <authEncryption>\n"
                   "        <authentication>");
    sb_append(&sb, auth ? auth : "open");
    sb_append(&sb, "</authentication>\n        <encryption>");
    sb_append(&sb, enc ? enc : "none");
    sb_append(&sb, "</encryption>\n        <useOneX>false</useOneX>\n"
                   "      </authEncryption>\n");
    if (psk && psk[0]) {
        sb_append(&sb, "      <sharedKey>\n        <keyType>passPhrase</keyType>\n"
                       "        <protected>false</protected>\n        <keyMaterial>");
        xml_escape_append(&sb, psk);
        sb_append(&sb, "</keyMaterial>\n      </sharedKey>\n");
    }
    sb_append(&sb, "    </security>\n  </MSM>\n</WLANProfile>\n");
    return sb.data;
}

static char *mask_profile_xml_key(const char *xml) {
    const char *sk_s, *sk_e;
    if (!xml_find_tag_in_range(xml, xml + strlen(xml), "sharedKey", &sk_s, &sk_e, NULL)) {
        return strdup(xml);
    }
    const char *km_s, *km_e, *km_after;
    if (!xml_find_tag_in_range(sk_s, sk_e, "keyMaterial", &km_s, &km_e, &km_after)) {
        return strdup(xml);
    }
    strbuf_t sb;
    sb_init(&sb);
    sb_append_n(&sb, xml, (size_t)(km_s - xml));
    sb_append(&sb, "********");
    sb_append(&sb, km_e);
    return sb.data;
}

/* -------------------------------------------------------------------------- */
/* D-Bus helpers                                                              */
/* -------------------------------------------------------------------------- */

static DBusConnection *dbus_get_rpc(void) {
    if (g_dbus_rpc && dbus_connection_get_is_connected(g_dbus_rpc)) return g_dbus_rpc;
    if (g_dbus_rpc) {
        dbus_connection_unref(g_dbus_rpc);
        g_dbus_rpc = NULL;
    }
    DBusError err;
    dbus_error_init(&err);
    g_dbus_rpc = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
    if (dbus_error_is_set(&err)) {
        dbus_error_free(&err);
        g_dbus_rpc = NULL;
    }
    return g_dbus_rpc;
}

static DBusMessage *nm_call(const char *path, const char *iface, const char *method,
                            int timeout_ms, DBusMessage *req_to_send, DBusError *out_err) {
    DBusError local_err;
    dbus_error_init(&local_err);
    DBusConnection *conn = dbus_get_rpc();
    if (!conn) {
        if (out_err) dbus_set_error(out_err, DBUS_ERROR_FAILED, "D-Bus unavailable");
        if (req_to_send) dbus_message_unref(req_to_send);
        return NULL;
    }
    DBusMessage *msg = req_to_send ? req_to_send :
        dbus_message_new_method_call("org.freedesktop.NetworkManager", path, iface, method);
    if (!msg) return NULL;
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, msg, timeout_ms, &local_err);
    dbus_message_unref(msg);
    if (dbus_error_is_set(&local_err)) {
        if (out_err) dbus_move_error(&local_err, out_err);
        else dbus_error_free(&local_err);
        return NULL;
    }
    return reply;
}

static bool nm_get_prop_iter(const char *path, const char *iface, const char *prop,
                             DBusMessage **out_reply, DBusMessageIter *out_var) {
    DBusMessage *msg = dbus_message_new_method_call(
        "org.freedesktop.NetworkManager", path, "org.freedesktop.DBus.Properties", "Get");
    if (!msg) return false;
    dbus_message_append_args(msg, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID);
    DBusMessage *reply = nm_call(path, "org.freedesktop.DBus.Properties", "Get", 5000, msg, NULL);
    if (!reply) return false;
    DBusMessageIter iter;
    if (!dbus_message_iter_init(reply, &iter) ||
        dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_VARIANT) {
        dbus_message_unref(reply);
        return false;
    }
    dbus_message_iter_recurse(&iter, out_var);
    *out_reply = reply;
    return true;
}

static bool nm_get_u32(const char *path, const char *iface, const char *prop, uint32_t *val) {
    DBusMessage *r = NULL;
    DBusMessageIter var;
    if (!nm_get_prop_iter(path, iface, prop, &r, &var)) return false;
    bool ok = dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_UINT32;
    if (ok) dbus_message_iter_get_basic(&var, val);
    dbus_message_unref(r);
    return ok;
}

static bool nm_get_i64(const char *path, const char *iface, const char *prop, int64_t *val) {
    DBusMessage *r = NULL;
    DBusMessageIter var;
    if (!nm_get_prop_iter(path, iface, prop, &r, &var)) return false;
    bool ok = dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_INT64;
    if (ok) dbus_message_iter_get_basic(&var, val);
    dbus_message_unref(r);
    return ok;
}

static bool nm_get_byte(const char *path, const char *iface, const char *prop, uint8_t *val) {
    DBusMessage *r = NULL;
    DBusMessageIter var;
    if (!nm_get_prop_iter(path, iface, prop, &r, &var)) return false;
    bool ok = dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BYTE;
    if (ok) dbus_message_iter_get_basic(&var, val);
    dbus_message_unref(r);
    return ok;
}

static bool nm_get_str(const char *path, const char *iface, const char *prop, char *out, size_t out_sz) {
    DBusMessage *r = NULL;
    DBusMessageIter var;
    if (!nm_get_prop_iter(path, iface, prop, &r, &var)) return false;
    int t = dbus_message_iter_get_arg_type(&var);
    bool ok = (t == DBUS_TYPE_STRING || t == DBUS_TYPE_OBJECT_PATH);
    if (ok) {
        const char *s = NULL;
        dbus_message_iter_get_basic(&var, &s);
        snprintf(out, out_sz, "%s", s ? s : "");
    }
    dbus_message_unref(r);
    return ok;
}

static bool nm_get_bytes(const char *path, const char *iface, const char *prop,
                         uint8_t *out, size_t max_len, size_t *out_len) {
    DBusMessage *r = NULL;
    DBusMessageIter var;
    if (!nm_get_prop_iter(path, iface, prop, &r, &var)) return false;
    bool ok = false;
    if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY &&
        dbus_message_iter_get_element_type(&var) == DBUS_TYPE_BYTE) {
        DBusMessageIter sub;
        dbus_message_iter_recurse(&var, &sub);
        const uint8_t *bytes = NULL;
        int n = 0;
        dbus_message_iter_get_fixed_array(&sub, &bytes, &n);
        if (n >= 0) {
            size_t copy = (size_t)n > max_len ? max_len : (size_t)n;
            if (copy > 0 && bytes) memcpy(out, bytes, copy);
            *out_len = copy;
            ok = true;
        }
    }
    dbus_message_unref(r);
    return ok;
}

static bool nm_find_wifi_device_locked(const char *ifname, char *out_path, size_t out_sz) {
    DBusMessage *reply = nm_call("/org/freedesktop/NetworkManager",
                                 "org.freedesktop.NetworkManager", "GetDevices", 5000, NULL, NULL);
    if (!reply) return false;
    DBusMessageIter iter, arr;
    bool found = false;
    if (dbus_message_iter_init(reply, &iter) &&
        dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY) {
        dbus_message_iter_recurse(&iter, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_OBJECT_PATH) {
            const char *p = NULL;
            dbus_message_iter_get_basic(&arr, &p);
            uint32_t dtype = 0;
            if (p && nm_get_u32(p, "org.freedesktop.NetworkManager.Device", "DeviceType", &dtype) &&
                dtype == NM_DEVICE_TYPE_WIFI) {
                char iface[64] = {0};
                if (nm_get_str(p, "org.freedesktop.NetworkManager.Device", "Interface", iface, sizeof(iface))) {
                    if (!ifname || !ifname[0] || strcmp(iface, ifname) == 0) {
                        snprintf(out_path, out_sz, "%s", p);
                        found = true;
                        break;
                    }
                }
            }
            dbus_message_iter_next(&arr);
        }
    }
    dbus_message_unref(reply);
    return found;
}

static void read_device_instance_id(const char *ifname, char *out, size_t out_sz) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "/sys/class/net/%s/device/uevent", ifname);
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(out, out_sz, "ROOT\\NET\\0000");
        return;
    }
    char line[256];
    char pci_id[256] = {0}, pci_sub[256] = {0}, pci_slot[256] = {0};
    char usb_prod[256] = {0}, modalias[256] = {0};
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (strncmp(line, "PCI_ID=", 7) == 0) snprintf(pci_id, sizeof(pci_id), "%s", line + 7);
        else if (strncmp(line, "PCI_SUBSYS_ID=", 14) == 0) snprintf(pci_sub, sizeof(pci_sub), "%s", line + 14);
        else if (strncmp(line, "PCI_SLOT_NAME=", 14) == 0) snprintf(pci_slot, sizeof(pci_slot), "%s", line + 14);
        else if (strncmp(line, "PRODUCT=", 8) == 0) snprintf(usb_prod, sizeof(usb_prod), "%s", line + 8);
        else if (strncmp(line, "MODALIAS=", 9) == 0) snprintf(modalias, sizeof(modalias), "%s", line + 9);
    }
    fclose(f);

    if (pci_id[0]) {
        char *colon = strchr(pci_id, ':');
        if (colon) {
            *colon = '\0';
            const char *ven = pci_id;
            const char *dev = colon + 1;
            char slot_clean[64] = {0};
            size_t si = 0;
            for (size_t i = 0; pci_slot[i] && si + 1 < sizeof(slot_clean); i++) {
                if (isalnum((unsigned char)pci_slot[i]))
                    slot_clean[si++] = (char)toupper((unsigned char)pci_slot[i]);
            }
            if (pci_sub[0]) {
                char *sc = strchr(pci_sub, ':');
                if (sc) {
                    *sc = '\0';
                    snprintf(out, out_sz, "PCI\\VEN_%.16s&DEV_%.16s&SUBSYS_%.16s%.16s\\%.32s",
                             ven, dev, sc + 1, pci_sub, slot_clean[0] ? slot_clean : "0000");
                } else {
                    snprintf(out, out_sz, "PCI\\VEN_%.16s&DEV_%.16s\\%.32s",
                             ven, dev, slot_clean[0] ? slot_clean : "0000");
                }
            } else {
                snprintf(out, out_sz, "PCI\\VEN_%.16s&DEV_%.16s\\%.32s",
                         ven, dev, slot_clean[0] ? slot_clean : "0000");
            }
            for (char *p = out; *p; p++) *p = (char)toupper((unsigned char)*p);
            return;
        }
    }

    if (usb_prod[0]) {
        unsigned vid = 0, pid = 0;
        if (sscanf(usb_prod, "%x/%x", &vid, &pid) == 2) {
            snprintf(out, out_sz, "USB\\VID_%04X&PID_%04X", vid & 0xFFFF, pid & 0xFFFF);
            return;
        }
    }

    if (strncmp(modalias, "usb:v", 5) == 0 && strlen(modalias) >= 14) {
        char vid[5] = {0}, pid[5] = {0};
        memcpy(vid, modalias + 5, 4);
        if (modalias[9] == 'p') {
            memcpy(pid, modalias + 10, 4);
            snprintf(out, out_sz, "USB\\VID_%s&PID_%s", vid, pid);
            for (char *p = out; *p; p++) *p = (char)toupper((unsigned char)*p);
            return;
        }
    }

    snprintf(out, out_sz, "ROOT\\NET\\0000");
}

static uint32_t nm_state_to_wlan_state(uint32_t nm_state) {
    switch (nm_state) {
        case NM_DEV_STATE_ACTIVATED: return WLAN_IF_STATE_CONNECTED;
        case NM_DEV_STATE_DEACTIVATING: return WLAN_IF_STATE_DISCONNECTING;
        case NM_DEV_STATE_DISCONNECTED: return WLAN_IF_STATE_DISCONNECTED;
        case NM_DEV_STATE_PREPARE:
        case NM_DEV_STATE_CONFIG: return WLAN_IF_STATE_ASSOCIATING;
        case NM_DEV_STATE_NEED_AUTH:
        case NM_DEV_STATE_IP_CONFIG:
        case NM_DEV_STATE_IP_CHECK:
        case NM_DEV_STATE_SECONDARIES: return WLAN_IF_STATE_AUTHENTICATING;
        default: return WLAN_IF_STATE_NOT_READY;
    }
}

static void nm_ap_sec_to_win(uint32_t flags, uint32_t wpa_flags, uint32_t rsn_flags,
                             bool *sec_enabled, uint32_t *auth, uint32_t *cipher) {
    if ((flags & NM_AP_FLAG_PRIVACY) == 0 && wpa_flags == 0 && rsn_flags == 0) {
        *sec_enabled = false;
        *auth = DOT11_AUTH_80211_OPEN;
        *cipher = DOT11_CIPHER_NONE;
        return;
    }
    *sec_enabled = true;
    if (rsn_flags != 0) {
        if (rsn_flags & NM_AP_SEC_KEY_MGMT_PSK) *auth = DOT11_AUTH_RSNA_PSK;
        else if (rsn_flags & NM_AP_SEC_KEY_MGMT_SAE) *auth = DOT11_AUTH_WPA3_SAE;
        else if (rsn_flags & NM_AP_SEC_KEY_MGMT_8021X) *auth = DOT11_AUTH_RSNA;
        else if (rsn_flags & NM_AP_SEC_KEY_MGMT_OWE) *auth = DOT11_AUTH_OWE;
        else *auth = DOT11_AUTH_RSNA_PSK;

        if (rsn_flags & NM_AP_SEC_PAIR_CCMP) *cipher = DOT11_CIPHER_CCMP;
        else if (rsn_flags & NM_AP_SEC_PAIR_TKIP) *cipher = DOT11_CIPHER_TKIP;
        else *cipher = DOT11_CIPHER_CCMP;
        return;
    }
    if (wpa_flags != 0) {
        if (wpa_flags & NM_AP_SEC_KEY_MGMT_PSK) *auth = DOT11_AUTH_WPA_PSK;
        else *auth = DOT11_AUTH_WPA;

        if (wpa_flags & NM_AP_SEC_PAIR_CCMP) *cipher = DOT11_CIPHER_CCMP;
        else if (wpa_flags & NM_AP_SEC_PAIR_TKIP) *cipher = DOT11_CIPHER_TKIP;
        else *cipher = DOT11_CIPHER_TKIP;
        return;
    }
    *auth = DOT11_AUTH_80211_OPEN;
    *cipher = DOT11_CIPHER_WEP;
}

static uint32_t freq_to_phy(uint32_t freq_mhz, uint32_t max_bitrate_kbps) {
    if (freq_mhz >= 5925) return DOT11_PHY_HE;
    if (freq_mhz >= 4900) return (max_bitrate_kbps > 300000) ? DOT11_PHY_VHT : DOT11_PHY_HT;
    if (max_bitrate_kbps >= 65000) return DOT11_PHY_HT;
    if (max_bitrate_kbps > 11000) return DOT11_PHY_ERP;
    return DOT11_PHY_HT;
}

static uint32_t map_nm_fail_reason(uint32_t nm_reason) {
    /* NM device state reasons 7, 8, 9, 10:
     * NO_SECRETS, SUPPLICANT_DISCONNECTED, SUPPLICANT_CONFIG_FAILED, SUPPLICANT_FAILED */
    if (nm_reason == 7 || nm_reason == 8 || nm_reason == 9 || nm_reason == 10) {
        return BAMBU_WLAN_REASON_MSMSEC_PSK_MISMATCH;
    }
    return BAMBU_WLAN_REASON_ASSOCIATION_FAILURE;
}

/* -------------------------------------------------------------------------- */
/* NM Settings dict reader/writer                                             */
/* -------------------------------------------------------------------------- */

typedef struct {
    char conn_path[256];
    char id[256];
    char uuid[64];
    char ifname[64];
    char type[64];
    uint8_t ssid[32];
    size_t ssid_len;
    char key_mgmt[64];
    bool owned_by_user;
} nm_conn_info_t;

static bool read_nm_conn_info(const char *conn_path, nm_conn_info_t *info) {
    memset(info, 0, sizeof(*info));
    snprintf(info->conn_path, sizeof(info->conn_path), "%s", conn_path);
    DBusMessage *reply = nm_call(conn_path, "org.freedesktop.NetworkManager.Settings.Connection",
                                 "GetSettings", 5000, NULL, NULL);
    if (!reply) return false;

    DBusMessageIter iter, outer;
    if (!dbus_message_iter_init(reply, &iter) ||
        dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        dbus_message_unref(reply);
        return false;
    }

    char user_perm[160];
    snprintf(user_perm, sizeof(user_perm), "user:%s:", g_pw_name);

    dbus_message_iter_recurse(&iter, &outer);
    while (dbus_message_iter_get_arg_type(&outer) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry, inner;
        const char *sec_name = NULL;
        dbus_message_iter_recurse(&outer, &entry);
        dbus_message_iter_get_basic(&entry, &sec_name);
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, &inner);

        while (dbus_message_iter_get_arg_type(&inner) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter prop_entry, var;
            const char *pname = NULL;
            dbus_message_iter_recurse(&inner, &prop_entry);
            dbus_message_iter_get_basic(&prop_entry, &pname);
            dbus_message_iter_next(&prop_entry);
            dbus_message_iter_recurse(&prop_entry, &var);

            if (strcmp(sec_name, "connection") == 0) {
                if (strcmp(pname, "id") == 0 && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    snprintf(info->id, sizeof(info->id), "%s", s ? s : "");
                } else if (strcmp(pname, "uuid") == 0 && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    snprintf(info->uuid, sizeof(info->uuid), "%s", s ? s : "");
                } else if (strcmp(pname, "interface-name") == 0 && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    snprintf(info->ifname, sizeof(info->ifname), "%s", s ? s : "");
                } else if (strcmp(pname, "type") == 0 && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    snprintf(info->type, sizeof(info->type), "%s", s ? s : "");
                } else if (strcmp(pname, "permissions") == 0 && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY) {
                    DBusMessageIter parr;
                    dbus_message_iter_recurse(&var, &parr);
                    while (dbus_message_iter_get_arg_type(&parr) == DBUS_TYPE_STRING) {
                        const char *ps = NULL;
                        dbus_message_iter_get_basic(&parr, &ps);
                        if (ps && strcmp(ps, user_perm) == 0) info->owned_by_user = true;
                        dbus_message_iter_next(&parr);
                    }
                }
            } else if (strcmp(sec_name, "802-11-wireless") == 0) {
                if (strcmp(pname, "ssid") == 0 &&
                    dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY &&
                    dbus_message_iter_get_element_type(&var) == DBUS_TYPE_BYTE) {
                    DBusMessageIter barr;
                    dbus_message_iter_recurse(&var, &barr);
                    const uint8_t *b = NULL;
                    int n = 0;
                    dbus_message_iter_get_fixed_array(&barr, &b, &n);
                    if (n > 0 && b) {
                        size_t cpy = (size_t)n > 32 ? 32 : (size_t)n;
                        memcpy(info->ssid, b, cpy);
                        info->ssid_len = cpy;
                    }
                }
            } else if (strcmp(sec_name, "802-11-wireless-security") == 0) {
                if (strcmp(pname, "key-mgmt") == 0 && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    snprintf(info->key_mgmt, sizeof(info->key_mgmt), "%s", s ? s : "");
                }
            }
            dbus_message_iter_next(&inner);
        }
        dbus_message_iter_next(&outer);
    }
    dbus_message_unref(reply);
    return info->type[0] != '\0';
}

static bool find_nm_conn_for_profile_locked(const char *ifname, const char *profile_name,
                                             bool require_owned, nm_conn_info_t *out) {
    DBusMessage *reply = nm_call("/org/freedesktop/NetworkManager/Settings",
                                 "org.freedesktop.NetworkManager.Settings",
                                 "ListConnections", 5000, NULL, NULL);
    if (!reply) return false;
    DBusMessageIter iter, arr;
    bool found = false;
    if (dbus_message_iter_init(reply, &iter) &&
        dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY) {
        dbus_message_iter_recurse(&iter, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_OBJECT_PATH) {
            const char *cpath = NULL;
            dbus_message_iter_get_basic(&arr, &cpath);
            nm_conn_info_t info;
            if (cpath && read_nm_conn_info(cpath, &info) &&
                strcmp(info.type, "802-11-wireless") == 0 &&
                strcmp(info.id, profile_name) == 0 &&
                (info.ifname[0] == '\0' || strcmp(info.ifname, ifname) == 0)) {
                if (!require_owned || info.owned_by_user) {
                    *out = info;
                    found = true;
                    break;
                }
            }
            dbus_message_iter_next(&arr);
        }
    }
    dbus_message_unref(reply);
    return found;
}

static bool find_nm_conn_by_ssid_locked(const char *ifname, const uint8_t *ssid, size_t ssid_len,
                                        nm_conn_info_t *out) {
    DBusMessage *reply = nm_call("/org/freedesktop/NetworkManager/Settings",
                                 "org.freedesktop.NetworkManager.Settings",
                                 "ListConnections", 5000, NULL, NULL);
    if (!reply) return false;
    DBusMessageIter iter, arr;
    bool found = false;
    if (dbus_message_iter_init(reply, &iter) &&
        dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY) {
        dbus_message_iter_recurse(&iter, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_OBJECT_PATH) {
            const char *cpath = NULL;
            dbus_message_iter_get_basic(&arr, &cpath);
            nm_conn_info_t info;
            if (cpath && read_nm_conn_info(cpath, &info) &&
                strcmp(info.type, "802-11-wireless") == 0 &&
                info.ssid_len == ssid_len &&
                memcmp(info.ssid, ssid, ssid_len) == 0 &&
                (info.ifname[0] == '\0' || strcmp(info.ifname, ifname) == 0)) {
                *out = info;
                found = true;
                if (info.owned_by_user) break;
            }
            dbus_message_iter_next(&arr);
        }
    }
    dbus_message_unref(reply);
    return found;
}

static void dict_add_str(DBusMessageIter *dict, const char *key, const char *val) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &val);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

static void dict_add_bool(DBusMessageIter *dict, const char *key, dbus_bool_t val) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &val);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

static void dict_add_u32(DBusMessageIter *dict, const char *key, uint32_t val) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &val);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

static void dict_add_bytes(DBusMessageIter *dict, const char *key, const uint8_t *bytes, int len) {
    DBusMessageIter entry, var, arr;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "ay", &var);
    dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "y", &arr);
    dbus_message_iter_append_fixed_array(&arr, DBUS_TYPE_BYTE, &bytes, len);
    dbus_message_iter_close_container(&var, &arr);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

static void dict_add_str_array1(DBusMessageIter *dict, const char *key, const char *elem) {
    DBusMessageIter entry, var, arr;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &var);
    dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "s", &arr);
    dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &elem);
    dbus_message_iter_close_container(&var, &arr);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

static void build_nm_connection_dict(DBusMessage *msg, const char *ifname, const char *uuid,
                                     const wlan_profile_parsed_t *prof) {
    DBusMessageIter root, outer, sec_dict;
    dbus_message_iter_init_append(msg, &root);
    dbus_message_iter_open_container(&root, DBUS_TYPE_ARRAY, "{sa{sv}}", &outer);

    /* [connection] */
    {
        const char *sname = "connection";
        char perm[160];
        snprintf(perm, sizeof(perm), "user:%s:", g_pw_name);
        dbus_message_iter_open_container(&outer, DBUS_TYPE_DICT_ENTRY, NULL, &sec_dict);
        dbus_message_iter_append_basic(&sec_dict, DBUS_TYPE_STRING, &sname);
        DBusMessageIter props;
        dbus_message_iter_open_container(&sec_dict, DBUS_TYPE_ARRAY, "{sv}", &props);
        dict_add_str(&props, "id", prof->profile_name);
        dict_add_str(&props, "uuid", uuid);
        dict_add_str(&props, "type", "802-11-wireless");
        dict_add_str(&props, "interface-name", ifname);
        dict_add_str_array1(&props, "permissions", perm);
        dict_add_bool(&props, "autoconnect", FALSE);
        dbus_message_iter_close_container(&sec_dict, &props);
        dbus_message_iter_close_container(&outer, &sec_dict);
    }

    bool need_sec = false;
    const char *key_mgmt = NULL;
    if (strcasecmp(prof->auth, "WPA2PSK") == 0 || strcasecmp(prof->auth, "WPAPSK") == 0) {
        need_sec = true;
        key_mgmt = "wpa-psk";
    } else if (strcasecmp(prof->auth, "WPA3SAE") == 0) {
        need_sec = true;
        key_mgmt = "sae";
    } else if (strcasecmp(prof->enc, "WEP") == 0) {
        need_sec = true;
        key_mgmt = "none";
    }

    /* [802-11-wireless] */
    {
        const char *sname = "802-11-wireless";
        dbus_message_iter_open_container(&outer, DBUS_TYPE_DICT_ENTRY, NULL, &sec_dict);
        dbus_message_iter_append_basic(&sec_dict, DBUS_TYPE_STRING, &sname);
        DBusMessageIter props;
        dbus_message_iter_open_container(&sec_dict, DBUS_TYPE_ARRAY, "{sv}", &props);
        dict_add_bytes(&props, "ssid", prof->ssid, (int)prof->ssid_len);
        dict_add_str(&props, "mode", prof->is_adhoc ? "adhoc" : "infrastructure");
        if (need_sec) dict_add_str(&props, "security", "802-11-wireless-security");
        dbus_message_iter_close_container(&sec_dict, &props);
        dbus_message_iter_close_container(&outer, &sec_dict);
    }

    /* [802-11-wireless-security] */
    if (need_sec) {
        const char *sname = "802-11-wireless-security";
        dbus_message_iter_open_container(&outer, DBUS_TYPE_DICT_ENTRY, NULL, &sec_dict);
        dbus_message_iter_append_basic(&sec_dict, DBUS_TYPE_STRING, &sname);
        DBusMessageIter props;
        dbus_message_iter_open_container(&sec_dict, DBUS_TYPE_ARRAY, "{sv}", &props);
        dict_add_str(&props, "key-mgmt", key_mgmt);
        if (strcmp(key_mgmt, "none") == 0) {
            if (prof->has_key_material) dict_add_str(&props, "wep-key0", prof->key_material);
        } else {
            if (prof->has_key_material) dict_add_str(&props, "psk", prof->key_material);
        }
        dbus_message_iter_close_container(&sec_dict, &props);
        dbus_message_iter_close_container(&outer, &sec_dict);
    }

    /* [ipv4] */
    {
        const char *sname = "ipv4";
        dbus_message_iter_open_container(&outer, DBUS_TYPE_DICT_ENTRY, NULL, &sec_dict);
        dbus_message_iter_append_basic(&sec_dict, DBUS_TYPE_STRING, &sname);
        DBusMessageIter props;
        dbus_message_iter_open_container(&sec_dict, DBUS_TYPE_ARRAY, "{sv}", &props);
        dict_add_str(&props, "method", "auto");
        dict_add_u32(&props, "route-metric", 20000U);
        dbus_message_iter_close_container(&sec_dict, &props);
        dbus_message_iter_close_container(&outer, &sec_dict);
    }

    /* [ipv6] */
    {
        const char *sname = "ipv6";
        dbus_message_iter_open_container(&outer, DBUS_TYPE_DICT_ENTRY, NULL, &sec_dict);
        dbus_message_iter_append_basic(&sec_dict, DBUS_TYPE_STRING, &sname);
        DBusMessageIter props;
        dbus_message_iter_open_container(&sec_dict, DBUS_TYPE_ARRAY, "{sv}", &props);
        dict_add_str(&props, "method", "auto");
        dict_add_u32(&props, "route-metric", 20000U);
        dbus_message_iter_close_container(&sec_dict, &props);
        dbus_message_iter_close_container(&outer, &sec_dict);
    }

    dbus_message_iter_close_container(&root, &outer);
}

/* -------------------------------------------------------------------------- */
/* Command implementations                                                    */
/* -------------------------------------------------------------------------- */

static void cmd_enum_interfaces(strbuf_t *resp) {
    pthread_mutex_lock(&g_dbus_lock);
    DBusMessage *reply = nm_call("/org/freedesktop/NetworkManager",
                                 "org.freedesktop.NetworkManager", "GetDevices", 5000, NULL, NULL);
    if (!reply) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":true,\"interfaces\":[]}");
        return;
    }

    sb_append(resp, "{\"ok\":true,\"interfaces\":[");
    bool first = true;

    DBusMessageIter iter, arr;
    if (dbus_message_iter_init(reply, &iter) &&
        dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY) {
        dbus_message_iter_recurse(&iter, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_OBJECT_PATH) {
            const char *dev_path = NULL;
            dbus_message_iter_get_basic(&arr, &dev_path);
            uint32_t dtype = 0;
            if (dev_path && nm_get_u32(dev_path, "org.freedesktop.NetworkManager.Device", "DeviceType", &dtype) &&
                dtype == NM_DEVICE_TYPE_WIFI) {
                char ifname[64] = {0}, mac[32] = {0}, driver[64] = {0};
                char active_conn[256] = {0}, active_ap[256] = {0};
                uint32_t nm_state = NM_DEV_STATE_DISCONNECTED;
                uint32_t bitrate = 0;

                nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", ifname, sizeof(ifname));
                nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "HwAddress", mac, sizeof(mac));
                if (!mac[0]) {
                    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device.Wireless", "HwAddress", mac, sizeof(mac));
                }
                nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Driver", driver, sizeof(driver));
                nm_get_u32(dev_path, "org.freedesktop.NetworkManager.Device", "State", &nm_state);
                nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "ActiveConnection", active_conn, sizeof(active_conn));
                nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device.Wireless", "ActiveAccessPoint", active_ap, sizeof(active_ap));
                nm_get_u32(dev_path, "org.freedesktop.NetworkManager.Device.Wireless", "Bitrate", &bitrate);

                char dev_inst[160] = {0};
                read_device_instance_id(ifname, dev_inst, sizeof(dev_inst));

                uint32_t wlan_state = nm_state_to_wlan_state(nm_state);
                bool has_conn = false;
                uint8_t cur_ssid[32] = {0};
                size_t cur_ssid_len = 0;
                char cur_bssid[32] = {0};
                char cur_profile[256] = {0};
                uint32_t cur_freq = 0, cur_bitrate = bitrate, cur_signal = 0;
                uint32_t cur_auth = DOT11_AUTH_80211_OPEN, cur_cipher = DOT11_CIPHER_NONE;
                bool cur_sec = false;
                uint32_t cur_conn_mode = 0;

                pthread_mutex_lock(&g_track_lock);
                dev_track_t *trk = get_or_add_track_locked(dev_path, ifname);
                if (trk) {
                    trk->last_nm_state = nm_state;
                    if (g_mock_ap && trk->mock_connected) {
                        has_conn = true;
                        wlan_state = WLAN_IF_STATE_CONNECTED;
                        cur_ssid_len = strlen(MOCK_AP_SSID);
                        memcpy(cur_ssid, MOCK_AP_SSID, cur_ssid_len);
                        snprintf(cur_bssid, sizeof(cur_bssid), "%s", MOCK_AP_BSSID);
                        snprintf(cur_profile, sizeof(cur_profile), "%s", trk->mock_profile);
                        cur_freq = MOCK_AP_FREQ_MHZ;
                        cur_bitrate = MOCK_AP_BITRATE_KBPS;
                        cur_signal = trk->mock_signal;
                        cur_auth = DOT11_AUTH_RSNA_PSK;
                        cur_cipher = DOT11_CIPHER_CCMP;
                        cur_sec = true;
                        cur_conn_mode = trk->mock_conn_mode;
                    }
                }
                pthread_mutex_unlock(&g_track_lock);

                if (!has_conn && nm_state == NM_DEV_STATE_ACTIVATED && active_ap[0] && strcmp(active_ap, "/") != 0) {
                    has_conn = true;
                    nm_get_bytes(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "Ssid",
                                 cur_ssid, sizeof(cur_ssid), &cur_ssid_len);
                    nm_get_str(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "HwAddress",
                               cur_bssid, sizeof(cur_bssid));
                    uint8_t sbyte = 0;
                    nm_get_byte(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "Strength", &sbyte);
                    cur_signal = sbyte;
                    nm_get_u32(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "Frequency", &cur_freq);
                    if (cur_bitrate == 0) {
                        nm_get_u32(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "MaxBitrate", &cur_bitrate);
                    }
                    uint32_t af = 0, wf = 0, rf = 0;
                    nm_get_u32(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "Flags", &af);
                    nm_get_u32(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "WpaFlags", &wf);
                    nm_get_u32(active_ap, "org.freedesktop.NetworkManager.AccessPoint", "RsnFlags", &rf);
                    nm_ap_sec_to_win(af, wf, rf, &cur_sec, &cur_auth, &cur_cipher);

                    if (active_conn[0] && strcmp(active_conn, "/") != 0) {
                        nm_get_str(active_conn, "org.freedesktop.NetworkManager.Connection.Active",
                                   "Id", cur_profile, sizeof(cur_profile));
                    }
                }

                if (!first) sb_append_n(resp, ",", 1);
                first = false;

                sb_append(resp, "{\"ifname\":");
                sb_append_json_str(resp, ifname);
                sb_append(resp, ",\"description\":");
                sb_append_json_str(resp, ifname);
                sb_append(resp, ",\"driver\":");
                sb_append_json_str(resp, driver);
                sb_append(resp, ",\"mac\":");
                sb_append_json_str(resp, mac);
                sb_append(resp, ",\"device_instance_id\":");
                sb_append_json_str(resp, dev_inst);
                sb_appendf(resp, ",\"state\":%u,\"nm_state\":%u,\"bitrate\":%u",
                           wlan_state, nm_state, cur_bitrate);

                if (has_conn) {
                    char ssid_hex[65];
                    char ssid_txt[33];
                    hex_encode(cur_ssid, cur_ssid_len, ssid_hex);
                    memcpy(ssid_txt, cur_ssid, cur_ssid_len);
                    ssid_txt[cur_ssid_len] = '\0';
                    for (size_t i = 0; i < cur_ssid_len; i++) {
                        if ((unsigned char)ssid_txt[i] < 0x20) ssid_txt[i] = '?';
                    }
                    uint32_t phy = freq_to_phy(cur_freq, cur_bitrate);
                    int32_t rssi = -100 + (int32_t)(cur_signal / 2);
                    sb_append(resp, ",\"current_connection\":{\"profile_name\":");
                    sb_append_json_str(resp, cur_profile);
                    sb_append(resp, ",\"ssid\":");
                    sb_append_json_str(resp, ssid_txt);
                    sb_append(resp, ",\"ssid_hex\":");
                    sb_append_json_str(resp, ssid_hex);
                    sb_append(resp, ",\"bssid\":");
                    sb_append_json_str(resp, cur_bssid);
                    sb_appendf(resp,
                               ",\"connection_mode\":%u,\"phy_type\":%u,\"signal\":%u,\"rssi\":%d,"
                               "\"frequency_khz\":%u,\"rx_rate\":%u,\"tx_rate\":%u,"
                               "\"security_enabled\":%s,\"auth_algo\":%u,\"cipher_algo\":%u}",
                               cur_conn_mode, phy, cur_signal, rssi,
                               cur_freq * 1000U, cur_bitrate, cur_bitrate,
                               cur_sec ? "true" : "false", cur_auth, cur_cipher);
                } else {
                    sb_append(resp, ",\"current_connection\":null");
                }
                sb_append_n(resp, "}", 1);
            }
            dbus_message_iter_next(&arr);
        }
    }
    dbus_message_unref(reply);
    pthread_mutex_unlock(&g_dbus_lock);
    sb_append(resp, "]}");
}

typedef struct {
    char ifname[64];
    char dev_path[256];
} scan_job_t;

static void *scan_worker_fn(void *arg) {
    scan_job_t *job = (scan_job_t *)arg;

    pthread_mutex_lock(&g_dbus_lock);
    int64_t before_scan = 0;
    nm_get_i64(job->dev_path, "org.freedesktop.NetworkManager.Device.Wireless", "LastScan", &before_scan);

    DBusMessage *msg = dbus_message_new_method_call(
        "org.freedesktop.NetworkManager", job->dev_path,
        "org.freedesktop.NetworkManager.Device.Wireless", "RequestScan");
    DBusMessageIter iter, dict;
    dbus_message_iter_init_append(msg, &iter);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &dict);
    dbus_message_iter_close_container(&iter, &dict);

    DBusError derr;
    dbus_error_init(&derr);
    DBusMessage *reply = nm_call(job->dev_path, "org.freedesktop.NetworkManager.Device.Wireless",
                                 "RequestScan", 5000, msg, &derr);
    bool scan_started = (reply != NULL);
    if (reply) dbus_message_unref(reply);
    if (dbus_error_is_set(&derr)) dbus_error_free(&derr);
    pthread_mutex_unlock(&g_dbus_lock);

    if (scan_started) {
        struct timespec ts = {0, 150000000L}; /* 150ms */
        for (int i = 0; i < 53; i++) { /* up to ~8s */
            nanosleep(&ts, NULL);
            int64_t cur_scan = before_scan;
            pthread_mutex_lock(&g_dbus_lock);
            nm_get_i64(job->dev_path, "org.freedesktop.NetworkManager.Device.Wireless", "LastScan", &cur_scan);
            pthread_mutex_unlock(&g_dbus_lock);
            if (cur_scan != before_scan) break;
        }
    } else {
        /* NM throttled RequestScan; brief yield so caller sees async notification */
        struct timespec ts = {0, 50000000L};
        nanosleep(&ts, NULL);
    }

    emit_scan_event(job->ifname, WLAN_NOTIF_ACM_SCAN_COMPLETE, 0);
    free(job);
    return NULL;
}

static void cmd_scan(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    char dev_path[256] = {0};
    char resolved_if[64] = {0};

    pthread_mutex_lock(&g_dbus_lock);
    bool ok = nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path));
    if (ok) {
        nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface",
                   resolved_if, sizeof(resolved_if));
    }
    pthread_mutex_unlock(&g_dbus_lock);

    if (!ok) {
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }

    scan_job_t *job = calloc(1, sizeof(scan_job_t));
    if (!job) {
        sb_append(resp, "{\"ok\":false,\"error\":\"oom\"}");
        return;
    }
    snprintf(job->ifname, sizeof(job->ifname), "%s", resolved_if);
    snprintf(job->dev_path, sizeof(job->dev_path), "%s", dev_path);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, scan_worker_fn, job) != 0) {
        pthread_attr_destroy(&attr);
        free(job);
        sb_append(resp, "{\"ok\":false,\"error\":\"thread_failed\"}");
        return;
    }
    pthread_attr_destroy(&attr);
    sb_append(resp, "{\"ok\":true}");
}

typedef struct {
    uint8_t ssid[32];
    size_t ssid_len;
    char bssid[32];
    uint32_t strength;
    uint32_t freq_mhz;
    uint32_t max_bitrate;
    uint32_t phy_type;
    bool security_enabled;
    uint32_t auth_algo;
    uint32_t cipher_algo;
    bool connected;
} ap_item_t;

static void collect_aps_locked(const char *dev_path, const char *ifname,
                               ap_item_t **out_items, size_t *out_count) {
    *out_items = NULL;
    *out_count = 0;

    char active_ap[256] = {0};
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device.Wireless",
               "ActiveAccessPoint", active_ap, sizeof(active_ap));

    DBusMessage *reply = nm_call(dev_path, "org.freedesktop.NetworkManager.Device.Wireless",
                                 "GetAllAccessPoints", 5000, NULL, NULL);
    ap_item_t *items = NULL;
    size_t count = 0;
    size_t cap = 0;

    if (reply) {
        DBusMessageIter iter, arr;
        if (dbus_message_iter_init(reply, &iter) &&
            dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY) {
            dbus_message_iter_recurse(&iter, &arr);
            while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_OBJECT_PATH) {
                const char *ap_path = NULL;
                dbus_message_iter_get_basic(&arr, &ap_path);
                if (ap_path) {
                    ap_item_t it;
                    memset(&it, 0, sizeof(it));
                    nm_get_bytes(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "Ssid",
                                 it.ssid, sizeof(it.ssid), &it.ssid_len);
                    nm_get_str(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "HwAddress",
                               it.bssid, sizeof(it.bssid));
                    uint8_t sb = 0;
                    nm_get_byte(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "Strength", &sb);
                    it.strength = sb;
                    nm_get_u32(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "Frequency", &it.freq_mhz);
                    nm_get_u32(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "MaxBitrate", &it.max_bitrate);
                    uint32_t fl = 0, wf = 0, rf = 0;
                    nm_get_u32(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "Flags", &fl);
                    nm_get_u32(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "WpaFlags", &wf);
                    nm_get_u32(ap_path, "org.freedesktop.NetworkManager.AccessPoint", "RsnFlags", &rf);
                    nm_ap_sec_to_win(fl, wf, rf, &it.security_enabled, &it.auth_algo, &it.cipher_algo);
                    it.phy_type = freq_to_phy(it.freq_mhz, it.max_bitrate);
                    it.connected = (active_ap[0] && strcmp(ap_path, active_ap) == 0);

                    if (count == cap) {
                        cap = cap ? cap * 2 : 32;
                        items = realloc(items, cap * sizeof(ap_item_t));
                    }
                    items[count++] = it;
                }
                dbus_message_iter_next(&arr);
            }
        }
        dbus_message_unref(reply);
    }

    if (g_mock_ap) {
        ap_item_t mock;
        memset(&mock, 0, sizeof(mock));
        mock.ssid_len = strlen(MOCK_AP_SSID);
        memcpy(mock.ssid, MOCK_AP_SSID, mock.ssid_len);
        snprintf(mock.bssid, sizeof(mock.bssid), "%s", MOCK_AP_BSSID);
        mock.strength = MOCK_AP_SIGNAL;
        mock.freq_mhz = MOCK_AP_FREQ_MHZ;
        mock.max_bitrate = MOCK_AP_BITRATE_KBPS;
        mock.phy_type = DOT11_PHY_HT;
        mock.security_enabled = true;
        mock.auth_algo = DOT11_AUTH_RSNA_PSK;
        mock.cipher_algo = DOT11_CIPHER_CCMP;

        pthread_mutex_lock(&g_track_lock);
        dev_track_t *trk = get_or_add_track_locked(dev_path, ifname);
        if (trk && trk->mock_connected) mock.connected = true;
        pthread_mutex_unlock(&g_track_lock);

        if (count == cap) {
            cap = cap ? cap * 2 : 8;
            items = realloc(items, cap * sizeof(ap_item_t));
        }
        items[count++] = mock;
    }

    *out_items = items;
    *out_count = count;
}

typedef struct {
    uint8_t ssid[32];
    size_t ssid_len;
    uint32_t bss_count;
    uint32_t signal;
    bool security_enabled;
    uint32_t auth_algo;
    uint32_t cipher_algo;
    uint32_t phy_types[8];
    size_t phy_count;
    bool connected;
    char profile_name[256];
    bool has_profile;
} net_agg_t;

static void cmd_get_networks(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    bool include_hidden = j_bool(req, "include_hidden", false);
    char dev_path[256] = {0}, resolved_if[64] = {0};

    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));

    ap_item_t *aps = NULL;
    size_t ap_count = 0;
    collect_aps_locked(dev_path, resolved_if, &aps, &ap_count);

    net_agg_t *nets = calloc(ap_count ? ap_count : 1, sizeof(net_agg_t));
    size_t net_count = 0;

    for (size_t i = 0; i < ap_count; i++) {
        ap_item_t *a = &aps[i];
        if (a->ssid_len == 0 && !include_hidden) continue;

        size_t match = net_count;
        for (size_t j = 0; j < net_count; j++) {
            if (nets[j].ssid_len == a->ssid_len &&
                memcmp(nets[j].ssid, a->ssid, a->ssid_len) == 0 &&
                nets[j].security_enabled == a->security_enabled &&
                nets[j].auth_algo == a->auth_algo) {
                match = j;
                break;
            }
        }
        if (match == net_count) {
            net_agg_t *n = &nets[net_count++];
            memcpy(n->ssid, a->ssid, a->ssid_len);
            n->ssid_len = a->ssid_len;
            n->bss_count = 1;
            n->signal = a->strength;
            n->security_enabled = a->security_enabled;
            n->auth_algo = a->auth_algo;
            n->cipher_algo = a->cipher_algo;
            n->phy_types[0] = a->phy_type;
            n->phy_count = 1;
            n->connected = a->connected;

            nm_conn_info_t cinfo;
            if (find_nm_conn_by_ssid_locked(resolved_if, n->ssid, n->ssid_len, &cinfo)) {
                snprintf(n->profile_name, sizeof(n->profile_name), "%s", cinfo.id);
                n->has_profile = true;
            }
        } else {
            net_agg_t *n = &nets[match];
            n->bss_count++;
            if (a->strength > n->signal) n->signal = a->strength;
            if (a->connected) n->connected = true;
            bool seen_phy = false;
            for (size_t k = 0; k < n->phy_count; k++) {
                if (n->phy_types[k] == a->phy_type) { seen_phy = true; break; }
            }
            if (!seen_phy && n->phy_count < 8) n->phy_types[n->phy_count++] = a->phy_type;
        }
    }
    pthread_mutex_unlock(&g_dbus_lock);

    sb_append(resp, "{\"ok\":true,\"networks\":[");
    for (size_t i = 0; i < net_count; i++) {
        net_agg_t *n = &nets[i];
        char ssid_hex[65], ssid_txt[33];
        hex_encode(n->ssid, n->ssid_len, ssid_hex);
        memcpy(ssid_txt, n->ssid, n->ssid_len);
        ssid_txt[n->ssid_len] = '\0';
        for (size_t k = 0; k < n->ssid_len; k++) {
            if ((unsigned char)ssid_txt[k] < 0x20) ssid_txt[k] = '?';
        }
        uint32_t flags = 0;
        if (n->connected) flags |= 0x1; /* WLAN_AVAILABLE_NETWORK_CONNECTED */
        if (n->has_profile) flags |= 0x2; /* WLAN_AVAILABLE_NETWORK_HAS_PROFILE */

        if (i > 0) sb_append_n(resp, ",", 1);
        sb_append(resp, "{\"profile_name\":");
        sb_append_json_str(resp, n->has_profile ? n->profile_name : "");
        sb_append(resp, ",\"ssid\":");
        sb_append_json_str(resp, ssid_txt);
        sb_append(resp, ",\"ssid_hex\":");
        sb_append_json_str(resp, ssid_hex);
        sb_appendf(resp, ",\"num_bssids\":%u,\"signal\":%u,\"security_enabled\":%s,"
                         "\"auth_algo\":%u,\"cipher_algo\":%u,\"flags\":%u,\"phy_types\":[",
                   n->bss_count, n->signal, n->security_enabled ? "true" : "false",
                   n->auth_algo, n->cipher_algo, flags);
        for (size_t k = 0; k < n->phy_count; k++) {
            sb_appendf(resp, "%s%u", k ? "," : "", n->phy_types[k]);
        }
        sb_append(resp, "]}");
    }
    sb_append(resp, "]}");

    free(nets);
    free(aps);
}

static void cmd_get_bss_list(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    const char *filter_ssid_hex = j_str(req, "ssid_hex");
    int64_t filter_sec = j_int(req, "security_enabled", -1);

    uint8_t fssid[32] = {0};
    ssize_t fssid_len = -1;
    if (filter_ssid_hex && filter_ssid_hex[0]) {
        fssid_len = hex_decode(filter_ssid_hex, fssid, sizeof(fssid));
    }

    char dev_path[256] = {0}, resolved_if[64] = {0};
    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));
    ap_item_t *aps = NULL;
    size_t ap_count = 0;
    collect_aps_locked(dev_path, resolved_if, &aps, &ap_count);
    pthread_mutex_unlock(&g_dbus_lock);

    sb_append(resp, "{\"ok\":true,\"bss_list\":[");
    bool first = true;
    for (size_t i = 0; i < ap_count; i++) {
        ap_item_t *a = &aps[i];
        if (fssid_len >= 0 && ((size_t)fssid_len != a->ssid_len || memcmp(a->ssid, fssid, a->ssid_len) != 0))
            continue;
        if (filter_sec >= 0 && ((bool)filter_sec != a->security_enabled))
            continue;

        char ssid_hex[65];
        hex_encode(a->ssid, a->ssid_len, ssid_hex);
        int32_t rssi = -100 + (int32_t)(a->strength / 2);

        if (!first) sb_append_n(resp, ",", 1);
        first = false;
        sb_append(resp, "{\"ssid_hex\":");
        sb_append_json_str(resp, ssid_hex);
        sb_append(resp, ",\"bssid\":");
        sb_append_json_str(resp, a->bssid);
        sb_appendf(resp, ",\"phy_type\":%u,\"rssi\":%d,\"signal\":%u,\"frequency_khz\":%u,"
                         "\"max_bitrate\":%u,\"security_enabled\":%s}",
                   a->phy_type, rssi, a->strength, a->freq_mhz * 1000U,
                   a->max_bitrate, a->security_enabled ? "true" : "false");
    }
    sb_append(resp, "]}");
    free(aps);
}

static void cmd_set_profile(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    const char *xml = j_str(req, "xml");
    bool overwrite = j_bool(req, "overwrite", true);

    wlan_profile_parsed_t prof;
    if (!parse_wlan_profile_xml(xml, &prof)) {
        sb_appendf(resp, "{\"ok\":false,\"error\":\"invalid_profile\",\"reason_code\":%u}",
                   BAMBU_WLAN_REASON_INVALID_PROFILE_SCHEMA);
        return;
    }

    char dev_path[256] = {0}, resolved_if[64] = {0};
    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\",\"reason_code\":0}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));

    nm_conn_info_t existing;
    bool has_existing = find_nm_conn_for_profile_locked(resolved_if, prof.profile_name, true, &existing);
    if (has_existing && !overwrite) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"already_exists\",\"reason_code\":0}");
        return;
    }

    DBusError derr;
    dbus_error_init(&derr);
    bool nm_ok = false;

    if (has_existing) {
        DBusMessage *msg = dbus_message_new_method_call(
            "org.freedesktop.NetworkManager", existing.conn_path,
            "org.freedesktop.NetworkManager.Settings.Connection", "Update");
        build_nm_connection_dict(msg, resolved_if, existing.uuid, &prof);
        DBusMessage *r = nm_call(existing.conn_path,
                                 "org.freedesktop.NetworkManager.Settings.Connection",
                                 "Update", 5000, msg, &derr);
        if (r) {
            dbus_message_unref(r);
            nm_ok = true;
        }
    } else {
        char uuid[37];
        gen_uuid_v4(uuid);
        DBusMessage *msg = dbus_message_new_method_call(
            "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager/Settings",
            "org.freedesktop.NetworkManager.Settings", "AddConnection");
        build_nm_connection_dict(msg, resolved_if, uuid, &prof);
        DBusMessage *r = nm_call("/org/freedesktop/NetworkManager/Settings",
                                 "org.freedesktop.NetworkManager.Settings",
                                 "AddConnection", 5000, msg, &derr);
        if (r) {
            dbus_message_unref(r);
            nm_ok = true;
        }
    }
    pthread_mutex_unlock(&g_dbus_lock);

    if (!nm_ok) {
        sb_append(resp, "{\"ok\":false,\"error\":");
        sb_append_json_str(resp, dbus_error_is_set(&derr) ? derr.message : "nm_add_failed");
        sb_append(resp, ",\"reason_code\":0}");
        if (dbus_error_is_set(&derr)) dbus_error_free(&derr);
        return;
    }

    save_cached_profile_xml(resolved_if, prof.profile_name, xml);
    sb_append(resp, "{\"ok\":true,\"profile_name\":");
    sb_append_json_str(resp, prof.profile_name);
    sb_append(resp, ",\"reason_code\":0}");
}

static void cmd_get_profile(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    const char *profile_name = j_str(req, "profile_name");
    bool plaintext = j_bool(req, "plaintext", false);
    if (!profile_name || !profile_name[0]) {
        sb_append(resp, "{\"ok\":false,\"error\":\"invalid_parameter\"}");
        return;
    }

    char dev_path[256] = {0}, resolved_if[64] = {0};
    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));

    nm_conn_info_t info;
    bool in_nm = find_nm_conn_for_profile_locked(resolved_if, profile_name, false, &info);
    pthread_mutex_unlock(&g_dbus_lock);

    char *cached = load_cached_profile_xml(resolved_if, profile_name);
    if (cached) {
        char *out_xml = plaintext ? cached : mask_profile_xml_key(cached);
        if (!plaintext) free(cached);
        sb_append(resp, "{\"ok\":true,\"xml\":");
        sb_append_json_str(resp, out_xml);
        sb_append(resp, ",\"flags\":2}");
        free(out_xml);
        return;
    }

    if (in_nm) {
        const char *auth = "open", *enc = "none";
        if (strcmp(info.key_mgmt, "wpa-psk") == 0) { auth = "WPA2PSK"; enc = "AES"; }
        else if (strcmp(info.key_mgmt, "sae") == 0) { auth = "WPA3SAE"; enc = "AES"; }
        char *syn = synthesize_profile_xml(info.id, info.ssid, info.ssid_len, auth, enc, NULL);
        sb_append(resp, "{\"ok\":true,\"xml\":");
        sb_append_json_str(resp, syn);
        sb_append(resp, ",\"flags\":2}");
        free(syn);
        return;
    }

    sb_append(resp, "{\"ok\":false,\"error\":\"not_found\"}");
}

static void cmd_get_profile_list(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    char dev_path[256] = {0}, resolved_if[64] = {0};

    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));

    DBusMessage *reply = nm_call("/org/freedesktop/NetworkManager/Settings",
                                 "org.freedesktop.NetworkManager.Settings",
                                 "ListConnections", 5000, NULL, NULL);
    sb_append(resp, "{\"ok\":true,\"profiles\":[");
    bool first = true;
    if (reply) {
        DBusMessageIter iter, arr;
        if (dbus_message_iter_init(reply, &iter) &&
            dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY) {
            dbus_message_iter_recurse(&iter, &arr);
            while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_OBJECT_PATH) {
                const char *cpath = NULL;
                dbus_message_iter_get_basic(&arr, &cpath);
                nm_conn_info_t info;
                if (cpath && read_nm_conn_info(cpath, &info) &&
                    strcmp(info.type, "802-11-wireless") == 0 &&
                    (info.ifname[0] == '\0' || strcmp(info.ifname, resolved_if) == 0)) {
                    if (!first) sb_append_n(resp, ",", 1);
                    first = false;
                    sb_append(resp, "{\"name\":");
                    sb_append_json_str(resp, info.id);
                    sb_appendf(resp, ",\"flags\":%u}", info.owned_by_user ? 2U : 0U);
                }
                dbus_message_iter_next(&arr);
            }
        }
        dbus_message_unref(reply);
    }
    pthread_mutex_unlock(&g_dbus_lock);
    sb_append(resp, "]}");
}

static void cmd_delete_profile(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    const char *profile_name = j_str(req, "profile_name");
    if (!profile_name || !profile_name[0]) {
        sb_append(resp, "{\"ok\":false,\"error\":\"invalid_parameter\"}");
        return;
    }

    char dev_path[256] = {0}, resolved_if[64] = {0};
    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));

    nm_conn_info_t info;
    bool found = find_nm_conn_for_profile_locked(resolved_if, profile_name, true, &info);
    if (!found) found = find_nm_conn_for_profile_locked(resolved_if, profile_name, false, &info);

    bool deleted = false;
    if (found) {
        DBusMessage *r = nm_call(info.conn_path,
                                 "org.freedesktop.NetworkManager.Settings.Connection",
                                 "Delete", 5000, NULL, NULL);
        if (r) {
            dbus_message_unref(r);
            deleted = true;
        }
    }
    pthread_mutex_unlock(&g_dbus_lock);

    bool del_cache = delete_cached_profile_xml(resolved_if, profile_name);
    if (!deleted && !del_cache) {
        sb_append(resp, "{\"ok\":false,\"error\":\"not_found\"}");
        return;
    }
    sb_append(resp, "{\"ok\":true}");
}

typedef struct {
    char ifname[64];
    char dev_path[256];
    char profile_name[256];
    uint8_t ssid[32];
    size_t ssid_len;
    uint32_t conn_mode;
    char psk[256];
    bool security_enabled;
} mock_connect_job_t;

static void *mock_connect_worker_fn(void *arg) {
    mock_connect_job_t *job = (mock_connect_job_t *)arg;
    struct timespec ts = {0, 50000000L}; /* 50ms realistic async transition */
    nanosleep(&ts, NULL);

    bool ok = (strcmp(job->psk, MOCK_AP_PSK) == 0);
    pthread_mutex_lock(&g_track_lock);
    dev_track_t *trk = get_or_add_track_locked(job->dev_path, job->ifname);
    if (trk) {
        trk->pending_connect = false;
        if (ok) {
            trk->mock_connected = true;
            snprintf(trk->mock_profile, sizeof(trk->mock_profile), "%s", job->profile_name);
            trk->mock_conn_mode = job->conn_mode;
            trk->mock_signal = MOCK_AP_SIGNAL;
        } else {
            trk->mock_connected = false;
        }
    }
    pthread_mutex_unlock(&g_track_lock);

    if (ok) {
        emit_conn_event("connection_complete", job->ifname, WLAN_NOTIF_ACM_CONNECTION_COMPLETE,
                        0, job->ssid, job->ssid_len, job->profile_name, job->conn_mode, true);
    } else {
        emit_conn_event("connection_complete", job->ifname, WLAN_NOTIF_ACM_CONNECTION_COMPLETE,
                        BAMBU_WLAN_REASON_MSMSEC_PSK_MISMATCH, job->ssid, job->ssid_len,
                        job->profile_name, job->conn_mode, true);
        emit_conn_event("connection_attempt_fail", job->ifname, WLAN_NOTIF_ACM_CONNECTION_ATTEMPT_FAIL,
                        BAMBU_WLAN_REASON_MSMSEC_PSK_MISMATCH, job->ssid, job->ssid_len,
                        job->profile_name, job->conn_mode, true);
    }
    free(job);
    return NULL;
}

static void cmd_connect(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    int64_t conn_mode = j_int(req, "connection_mode", 0);
    const char *profile_or_xml = j_str(req, "profile");
    const char *ssid_hex = j_str(req, "ssid_hex");

    char dev_path[256] = {0}, resolved_if[64] = {0};
    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));

    wlan_profile_parsed_t prof;
    memset(&prof, 0, sizeof(prof));
    bool have_prof = false;
    bool temp_profile = (conn_mode == 1); /* wlan_connection_mode_temporary_profile */

    if (temp_profile) {
        if (!parse_wlan_profile_xml(profile_or_xml, &prof)) {
            pthread_mutex_unlock(&g_dbus_lock);
            sb_append(resp, "{\"ok\":false,\"error\":\"invalid_profile\"}");
            return;
        }
        have_prof = true;
    } else if (conn_mode == 0 && profile_or_xml && profile_or_xml[0]) {
        snprintf(prof.profile_name, sizeof(prof.profile_name), "%s", profile_or_xml);
        char *cached = load_cached_profile_xml(resolved_if, profile_or_xml);
        if (cached) {
            have_prof = parse_wlan_profile_xml(cached, &prof);
            free(cached);
        }
    }

    uint8_t req_ssid[32] = {0};
    size_t req_ssid_len = 0;
    if (have_prof) {
        memcpy(req_ssid, prof.ssid, prof.ssid_len);
        req_ssid_len = prof.ssid_len;
    } else if (ssid_hex && ssid_hex[0]) {
        ssize_t n = hex_decode(ssid_hex, req_ssid, sizeof(req_ssid));
        if (n > 0) req_ssid_len = (size_t)n;
    }

    /* Check if targeting Virtual S1 Mock AP */
    bool is_mock_target = false;
    if (g_mock_ap && req_ssid_len == strlen(MOCK_AP_SSID) &&
        memcmp(req_ssid, MOCK_AP_SSID, req_ssid_len) == 0) {
        is_mock_target = true;
    }
    /* Also check saved NM connection's SSID if conn_mode==0 and cache missed */
    nm_conn_info_t saved_conn;
    bool has_saved_conn = false;
    if (!temp_profile && profile_or_xml && profile_or_xml[0]) {
        has_saved_conn = find_nm_conn_for_profile_locked(resolved_if, profile_or_xml, false, &saved_conn);
        if (has_saved_conn && req_ssid_len == 0) {
            memcpy(req_ssid, saved_conn.ssid, saved_conn.ssid_len);
            req_ssid_len = saved_conn.ssid_len;
            if (g_mock_ap && req_ssid_len == strlen(MOCK_AP_SSID) &&
                memcmp(req_ssid, MOCK_AP_SSID, req_ssid_len) == 0) {
                is_mock_target = true;
            }
        }
    }

    if (is_mock_target) {
        pthread_mutex_unlock(&g_dbus_lock);
        pthread_mutex_lock(&g_track_lock);
        dev_track_t *trk = get_or_add_track_locked(dev_path, resolved_if);
        if (trk) {
            trk->pending_connect = true;
            trk->disconnect_requested = false;
        }
        pthread_mutex_unlock(&g_track_lock);

        emit_conn_event("connection_start", resolved_if, WLAN_NOTIF_ACM_CONNECTION_START,
                        0, req_ssid, req_ssid_len, prof.profile_name, (uint32_t)conn_mode, true);

        mock_connect_job_t *job = calloc(1, sizeof(mock_connect_job_t));
        snprintf(job->ifname, sizeof(job->ifname), "%s", resolved_if);
        snprintf(job->dev_path, sizeof(job->dev_path), "%s", dev_path);
        snprintf(job->profile_name, sizeof(job->profile_name), "%s", prof.profile_name);
        memcpy(job->ssid, req_ssid, req_ssid_len);
        job->ssid_len = req_ssid_len;
        job->conn_mode = (uint32_t)conn_mode;
        snprintf(job->psk, sizeof(job->psk), "%s", prof.key_material);
        job->security_enabled = true;

        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, mock_connect_worker_fn, job) != 0) {
            pthread_attr_destroy(&attr);
            free(job);
            sb_append(resp, "{\"ok\":false,\"error\":\"thread_failed\"}");
            return;
        }
        pthread_attr_destroy(&attr);
        sb_append(resp, "{\"ok\":true}");
        return;
    }

    /* Real NetworkManager connection */
    char conn_path[256] = {0};
    bool sec_enabled = false;
    if (temp_profile) {
        char uuid[37];
        gen_uuid_v4(uuid);
        DBusMessage *msg = dbus_message_new_method_call(
            "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager/Settings",
            "org.freedesktop.NetworkManager.Settings", "AddConnectionUnsaved");
        build_nm_connection_dict(msg, resolved_if, uuid, &prof);
        DBusMessage *r = nm_call("/org/freedesktop/NetworkManager/Settings",
                                 "org.freedesktop.NetworkManager.Settings",
                                 "AddConnectionUnsaved", 5000, msg, NULL);
        if (r) {
            DBusMessageIter it;
            if (dbus_message_iter_init(r, &it) &&
                dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_OBJECT_PATH) {
                const char *cp = NULL;
                dbus_message_iter_get_basic(&it, &cp);
                snprintf(conn_path, sizeof(conn_path), "%s", cp ? cp : "");
            }
            dbus_message_unref(r);
        }
        sec_enabled = (strcasecmp(prof.auth, "open") != 0);
    } else if (has_saved_conn) {
        snprintf(conn_path, sizeof(conn_path), "%s", saved_conn.conn_path);
        sec_enabled = (saved_conn.key_mgmt[0] != '\0');
    } else if (req_ssid_len > 0) {
        if (find_nm_conn_by_ssid_locked(resolved_if, req_ssid, req_ssid_len, &saved_conn)) {
            snprintf(conn_path, sizeof(conn_path), "%s", saved_conn.conn_path);
            snprintf(prof.profile_name, sizeof(prof.profile_name), "%s", saved_conn.id);
            sec_enabled = (saved_conn.key_mgmt[0] != '\0');
        }
    }

    if (!conn_path[0]) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"profile_not_found\"}");
        return;
    }

    pthread_mutex_lock(&g_track_lock);
    dev_track_t *trk = get_or_add_track_locked(dev_path, resolved_if);
    if (trk) {
        trk->pending_connect = true;
        trk->disconnect_requested = false;
        snprintf(trk->pending_profile, sizeof(trk->pending_profile), "%s", prof.profile_name);
        memcpy(trk->pending_ssid, req_ssid, req_ssid_len);
        trk->pending_ssid_len = req_ssid_len;
        trk->pending_conn_mode = (uint32_t)conn_mode;
        trk->pending_security = sec_enabled;
    }
    pthread_mutex_unlock(&g_track_lock);

    emit_conn_event("connection_start", resolved_if, WLAN_NOTIF_ACM_CONNECTION_START,
                    0, req_ssid, req_ssid_len, prof.profile_name, (uint32_t)conn_mode, sec_enabled);

    const char *c_p = conn_path;
    const char *d_p = dev_path;
    const char *s_p = "/";
    DBusMessage *amsg = dbus_message_new_method_call(
        "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
        "org.freedesktop.NetworkManager", "ActivateConnection");
    dbus_message_append_args(amsg, DBUS_TYPE_OBJECT_PATH, &c_p,
                             DBUS_TYPE_OBJECT_PATH, &d_p,
                             DBUS_TYPE_OBJECT_PATH, &s_p, DBUS_TYPE_INVALID);
    DBusError derr;
    dbus_error_init(&derr);
    DBusMessage *ar = nm_call("/org/freedesktop/NetworkManager",
                              "org.freedesktop.NetworkManager", "ActivateConnection",
                              5000, amsg, &derr);
    bool act_ok = (ar != NULL);
    if (ar) dbus_message_unref(ar);
    pthread_mutex_unlock(&g_dbus_lock);

    if (!act_ok) {
        pthread_mutex_lock(&g_track_lock);
        if (trk) trk->pending_connect = false;
        pthread_mutex_unlock(&g_track_lock);
        emit_conn_event("connection_attempt_fail", resolved_if, WLAN_NOTIF_ACM_CONNECTION_ATTEMPT_FAIL,
                        BAMBU_WLAN_REASON_CONNECT_CALL_FAIL, req_ssid, req_ssid_len,
                        prof.profile_name, (uint32_t)conn_mode, sec_enabled);
        sb_append(resp, "{\"ok\":false,\"error\":");
        sb_append_json_str(resp, dbus_error_is_set(&derr) ? derr.message : "activate_failed");
        sb_append_n(resp, "}", 1);
        if (dbus_error_is_set(&derr)) dbus_error_free(&derr);
        return;
    }

    sb_append(resp, "{\"ok\":true}");
}

static void cmd_disconnect(const jval_t *req, strbuf_t *resp) {
    const char *ifname = j_str(req, "ifname");
    char dev_path[256] = {0}, resolved_if[64] = {0};

    pthread_mutex_lock(&g_dbus_lock);
    if (!nm_find_wifi_device_locked(ifname, dev_path, sizeof(dev_path))) {
        pthread_mutex_unlock(&g_dbus_lock);
        sb_append(resp, "{\"ok\":false,\"error\":\"interface_not_found\"}");
        return;
    }
    nm_get_str(dev_path, "org.freedesktop.NetworkManager.Device", "Interface", resolved_if, sizeof(resolved_if));

    bool was_mock = false;
    char mock_prof[256] = {0};
    uint32_t mock_mode = 0;

    pthread_mutex_lock(&g_track_lock);
    dev_track_t *trk = get_or_add_track_locked(dev_path, resolved_if);
    if (trk && trk->mock_connected) {
        was_mock = true;
        snprintf(mock_prof, sizeof(mock_prof), "%s", trk->mock_profile);
        mock_mode = trk->mock_conn_mode;
        trk->mock_connected = false;
        trk->pending_connect = false;
    } else if (trk) {
        trk->disconnect_requested = true;
    }
    pthread_mutex_unlock(&g_track_lock);

    if (was_mock) {
        pthread_mutex_unlock(&g_dbus_lock);
        const uint8_t *mssid = (const uint8_t *)MOCK_AP_SSID;
        size_t mlen = strlen(MOCK_AP_SSID);
        emit_conn_event("disconnecting", resolved_if, WLAN_NOTIF_ACM_DISCONNECTING,
                        0, mssid, mlen, mock_prof, mock_mode, true);
        emit_conn_event("disconnected", resolved_if, WLAN_NOTIF_ACM_DISCONNECTED,
                        0, mssid, mlen, mock_prof, mock_mode, true);
        sb_append(resp, "{\"ok\":true}");
        return;
    }

    uint32_t nm_state = NM_DEV_STATE_DISCONNECTED;
    nm_get_u32(dev_path, "org.freedesktop.NetworkManager.Device", "State", &nm_state);

    emit_conn_event("disconnecting", resolved_if, WLAN_NOTIF_ACM_DISCONNECTING,
                    0, (const uint8_t *)"", 0, "", 0, false);

    if (nm_state > NM_DEV_STATE_DISCONNECTED) {
        DBusMessage *r = nm_call(dev_path, "org.freedesktop.NetworkManager.Device",
                                 "Disconnect", 5000, NULL, NULL);
        if (r) dbus_message_unref(r);
    } else {
        pthread_mutex_lock(&g_track_lock);
        if (trk) trk->disconnect_requested = false;
        pthread_mutex_unlock(&g_track_lock);
        emit_conn_event("disconnected", resolved_if, WLAN_NOTIF_ACM_DISCONNECTED,
                        0, (const uint8_t *)"", 0, "", 0, false);
    }
    pthread_mutex_unlock(&g_dbus_lock);
    sb_append(resp, "{\"ok\":true}");
}

/* -------------------------------------------------------------------------- */
/* D-Bus Monitor Thread (unsolicited disconnects & async state changes)       */
/* -------------------------------------------------------------------------- */

static DBusHandlerResult dbus_mon_filter(DBusConnection *conn, DBusMessage *msg, void *user_data) {
    (void)conn;
    (void)user_data;
    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_SIGNAL)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if (dbus_message_is_signal(msg, "org.freedesktop.NetworkManager.Device", "StateChanged")) {
        const char *path = dbus_message_get_path(msg);
        uint32_t new_s = 0, old_s = 0, reason = 0;
        if (path && dbus_message_get_args(msg, NULL,
                                          DBUS_TYPE_UINT32, &new_s,
                                          DBUS_TYPE_UINT32, &old_s,
                                          DBUS_TYPE_UINT32, &reason,
                                          DBUS_TYPE_INVALID)) {
            bool emit_complete = false, emit_fail = false, emit_discing = false, emit_disc = false;
            uint32_t out_reason = 0;
            char ifname[64] = {0}, prof[256] = {0};
            uint8_t ssid[32] = {0};
            size_t ssid_len = 0;
            uint32_t conn_mode = 0;
            bool sec = false;

            pthread_mutex_lock(&g_track_lock);
            dev_track_t *trk = NULL;
            for (dev_track_t *t = g_tracks; t; t = t->next) {
                if (strcmp(t->dev_path, path) == 0) { trk = t; break; }
            }
            if (trk) {
                snprintf(ifname, sizeof(ifname), "%s", trk->ifname);
                snprintf(prof, sizeof(prof), "%s", trk->pending_profile);
                memcpy(ssid, trk->pending_ssid, trk->pending_ssid_len);
                ssid_len = trk->pending_ssid_len;
                conn_mode = trk->pending_conn_mode;
                sec = trk->pending_security;
                trk->last_nm_state = new_s;

                if (new_s == NM_DEV_STATE_ACTIVATED) {
                    if (trk->pending_connect) {
                        trk->pending_connect = false;
                        emit_complete = true;
                        out_reason = 0;
                    }
                } else if (new_s == NM_DEV_STATE_FAILED) {
                    if (trk->pending_connect) {
                        trk->pending_connect = false;
                        out_reason = map_nm_fail_reason(reason);
                        emit_complete = true;
                        emit_fail = true;
                    }
                } else if (new_s == NM_DEV_STATE_DEACTIVATING && old_s == NM_DEV_STATE_ACTIVATED) {
                    if (!trk->disconnect_requested) emit_discing = true;
                } else if (new_s == NM_DEV_STATE_DISCONNECTED) {
                    if (trk->pending_connect && !trk->disconnect_requested) {
                        trk->pending_connect = false;
                        out_reason = map_nm_fail_reason(reason);
                        emit_complete = true;
                        emit_fail = true;
                    } else if (old_s >= NM_DEV_STATE_ACTIVATED || trk->disconnect_requested) {
                        bool user_req = trk->disconnect_requested;
                        trk->disconnect_requested = false;
                        emit_disc = true;
                        out_reason = user_req ? 0 : (reason == 39 ? 0 : BAMBU_WLAN_REASON_ASSOCIATION_FAILURE);
                    }
                }
            }
            pthread_mutex_unlock(&g_track_lock);

            if (ifname[0]) {
                if (emit_complete) {
                    emit_conn_event("connection_complete", ifname, WLAN_NOTIF_ACM_CONNECTION_COMPLETE,
                                    out_reason, ssid, ssid_len, prof, conn_mode, sec);
                }
                if (emit_fail) {
                    emit_conn_event("connection_attempt_fail", ifname, WLAN_NOTIF_ACM_CONNECTION_ATTEMPT_FAIL,
                                    out_reason, ssid, ssid_len, prof, conn_mode, sec);
                }
                if (emit_discing) {
                    emit_conn_event("disconnecting", ifname, WLAN_NOTIF_ACM_DISCONNECTING,
                                    0, ssid, ssid_len, prof, conn_mode, sec);
                }
                if (emit_disc) {
                    emit_conn_event("disconnected", ifname, WLAN_NOTIF_ACM_DISCONNECTED,
                                    out_reason, ssid, ssid_len, prof, conn_mode, sec);
                }
            }
        }
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void *dbus_monitor_thread_fn(void *arg) {
    (void)arg;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *mon = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
    if (!mon || dbus_error_is_set(&err)) {
        if (dbus_error_is_set(&err)) dbus_error_free(&err);
        return NULL;
    }
    dbus_bus_add_match(mon,
                       "type='signal',sender='org.freedesktop.NetworkManager',"
                       "interface='org.freedesktop.NetworkManager.Device',member='StateChanged'",
                       &err);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    dbus_connection_add_filter(mon, dbus_mon_filter, NULL, NULL);

    while (g_running) {
        if (!dbus_connection_read_write_dispatch(mon, 200)) break;
    }
    dbus_connection_close(mon);
    dbus_connection_unref(mon);
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* TCP Client Handler                                                         */
/* -------------------------------------------------------------------------- */

static ssize_t read_line(int fd, char **buf, size_t *cap) {
    if (!*buf) {
        *cap = 4096;
        *buf = malloc(*cap);
        if (!*buf) return -1;
    }
    size_t len = 0;
    while (1) {
        if (len + 1 >= *cap) {
            if (*cap >= 2 * 1024 * 1024) return -1;
            *cap *= 2;
            char *nb = realloc(*buf, *cap);
            if (!nb) return -1;
            *buf = nb;
        }
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            if (len == 0) return 0;
            (*buf)[len] = '\0';
            return (ssize_t)len;
        }
        if (c == '\n') {
            (*buf)[len] = '\0';
            return (ssize_t)len;
        }
        if (c != '\r') (*buf)[len++] = c;
    }
}

static void *client_thread_fn(void *arg) {
    int fd = (int)(intptr_t)arg;
    char *line = NULL;
    size_t cap = 0;

    while (g_running) {
        ssize_t n = read_line(fd, &line, &cap);
        if (n <= 0) break;

        jval_t *req = j_parse(line);
        const char *tok = req ? j_str(req, "token") : NULL;
        if (!req || !ct_streq(tok, g_token)) {
            const char *unauth = "{\"ok\":false,\"error\":\"unauthorized\"}\n";
            write_all(fd, unauth, strlen(unauth));
            jval_free(req);
            break;
        }

        const char *cmd = j_str(req, "cmd");
        if (!cmd) cmd = "";

        if (strcmp(cmd, "subscribe") == 0) {
            sub_client_t *sub = calloc(1, sizeof(sub_client_t));
            if (!sub) {
                jval_free(req);
                break;
            }
            sub->fd = fd;
            pthread_mutex_init(&sub->write_lock, NULL);
            const char *ok_msg = "{\"ok\":true,\"subscribed\":true}\n";
            bool wrote = write_all(fd, ok_msg, strlen(ok_msg));
            jval_free(req);
            if (!wrote) {
                pthread_mutex_destroy(&sub->write_lock);
                free(sub);
                break;
            }
            pthread_mutex_lock(&g_sub_lock);
            sub->next = g_subs;
            g_subs = sub;
            pthread_mutex_unlock(&g_sub_lock);
            free(line);
            return NULL; /* fd now owned by subscriber list */
        }

        strbuf_t resp;
        sb_init(&resp);
        if (strcmp(cmd, "ping") == 0) {
            sb_append(&resp, "{\"ok\":true,\"pong\":true}");
        } else if (strcmp(cmd, "enum_interfaces") == 0) {
            cmd_enum_interfaces(&resp);
        } else if (strcmp(cmd, "scan") == 0) {
            cmd_scan(req, &resp);
        } else if (strcmp(cmd, "get_networks") == 0) {
            cmd_get_networks(req, &resp);
        } else if (strcmp(cmd, "get_bss_list") == 0) {
            cmd_get_bss_list(req, &resp);
        } else if (strcmp(cmd, "set_profile") == 0) {
            cmd_set_profile(req, &resp);
        } else if (strcmp(cmd, "get_profile") == 0) {
            cmd_get_profile(req, &resp);
        } else if (strcmp(cmd, "get_profile_list") == 0) {
            cmd_get_profile_list(req, &resp);
        } else if (strcmp(cmd, "delete_profile") == 0) {
            cmd_delete_profile(req, &resp);
        } else if (strcmp(cmd, "connect") == 0) {
            cmd_connect(req, &resp);
        } else if (strcmp(cmd, "disconnect") == 0) {
            cmd_disconnect(req, &resp);
        } else {
            sb_append(&resp, "{\"ok\":false,\"error\":\"unknown_cmd\"}");
        }
        sb_append_n(&resp, "\n", 1);
        bool ok = write_all(fd, resp.data, resp.len);
        sb_free(&resp);
        jval_free(req);
        if (!ok) break;
    }

    free(line);
    close(fd);
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* Startup & Main                                                             */
/* -------------------------------------------------------------------------- */

static void sig_handler(int sig) {
    (void)sig;
    g_running = 0;
    if (g_listen_fd >= 0) shutdown(g_listen_fd, SHUT_RDWR);
}

static void resolve_default_state_file(char *out, size_t out_sz) {
    const char *wp = getenv("WINEPREFIX");
    if (wp && wp[0]) {
        snprintf(out, out_sz, "%s/drive_c/users/Public/bambuscan-wifi-bridge.json", wp);
        return;
    }
    const char *wcd = getenv("WINECONFIGDIR");
    if (wcd && strncmp(wcd, "\\??\\Z:", 6) == 0) {
        char unix_wp[2048];
        snprintf(unix_wp, sizeof(unix_wp), "%s", wcd + 6);
        for (char *p = unix_wp; *p; p++) if (*p == '\\') *p = '/';
        snprintf(out, out_sz, "%s/drive_c/users/Public/bambuscan-wifi-bridge.json", unix_wp);
        return;
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0]) {
        snprintf(out, out_sz, "%s/bambuscan-wifi-bridge.json", xdg);
        return;
    }
    snprintf(out, out_sz, "/tmp/bambuscan-wifi-bridge-%d.json", (int)getuid());
}

static bool write_state_file_atomic(const char *path, uint16_t port, const char *token) {
    mkdir_parent(path);
    char tmp[PATH_MAX + 32];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "{\"port\":%u,\"token\":\"%s\",\"pid\":%d}\n",
                     (unsigned)port, token, (int)getpid());
    bool ok = (n > 0) && write_all(fd, buf, (size_t)n);
    fchmod(fd, 0600);
    close(fd);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    chmod(path, 0600);
    return true;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);
    dbus_threads_init_default();

    const char *mock_env = getenv("WLANAPI_MOCK_AP");
    g_mock_ap = (mock_env && strcmp(mock_env, "1") == 0);

    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_name && pw->pw_name[0]) {
        snprintf(g_pw_name, sizeof(g_pw_name), "%s", pw->pw_name);
    }

    resolve_default_state_file(g_state_file, sizeof(g_state_file));
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--state-file") == 0 && i + 1 < argc) {
            snprintf(g_state_file, sizeof(g_state_file), "%s", argv[++i]);
        }
    }

    uint8_t tok_bytes[16];
    if (!gen_random_bytes(tok_bytes, sizeof(tok_bytes))) {
        fprintf(stderr, "bambuscan-wifi-bridge: /dev/urandom failed\n");
        return 1;
    }
    hex_encode(tok_bytes, sizeof(tok_bytes), g_token);

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) {
        perror("socket");
        return 1;
    }
    int one = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(g_listen_fd, 32) != 0) {
        perror("bind/listen");
        close(g_listen_fd);
        return 1;
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(g_listen_fd, (struct sockaddr *)&addr, &alen) != 0) {
        perror("getsockname");
        close(g_listen_fd);
        return 1;
    }
    uint16_t port = ntohs(addr.sin_port);

    /* Pre-populate interface track list before starting monitor */
    strbuf_t init_sb;
    sb_init(&init_sb);
    cmd_enum_interfaces(&init_sb);
    sb_free(&init_sb);

    pthread_t mon_th;
    if (pthread_create(&mon_th, NULL, dbus_monitor_thread_fn, NULL) != 0) {
        fprintf(stderr, "bambuscan-wifi-bridge: monitor thread failed\n");
    }

    if (!write_state_file_atomic(g_state_file, port, g_token)) {
        fprintf(stderr, "bambuscan-wifi-bridge: failed to write state file %s\n", g_state_file);
        close(g_listen_fd);
        return 1;
    }

    while (g_running) {
        int cfd = accept(g_listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, client_thread_fn, (void *)(intptr_t)cfd) != 0) {
            close(cfd);
        }
        pthread_attr_destroy(&attr);
    }

    close(g_listen_fd);
    g_listen_fd = -1;
    pthread_join(mon_th, NULL);
    return 0;
}

/* Onkyo / Pioneer / Integra AV receivers over eISCP (TCP 60128).
 *
 * One persistent TCP connection per receiver: commands go out as eISCP packets
 * ("ISCP" header + "!1<CMD><ARG>\r"), and replies and unsolicited changes (power,
 * mute, volume, input selector, also from the physical remote) are applied to a
 * per-device state and reported to the Hub as device state (docs/API.md 13.4).
 * The receiver must have Network Control / Network Standby on to answer (and to
 * be powered on) over the network. One poll() loop, no threads. */
#include <stdarg.h>
#include "plugin.h"

#define ID "onkyo-eiscp"
#define DEFAULT_PORT 60128
#define MAX_DEVS 8
#define MAX_INPUTS 32
#define RX_BUF 2048
#define CONNECT_TIMEOUT_MS 1200
#define CONNECT_RETRY_MS 3000
#define CONNECT_FORCE_GAP_MS 1000
#define POLL_MS 15000
#define SILENCE_MS 40000
#define REPORT_INTERVAL_MS 25000
#define REPORT_MIN_GAP_MS 1100
#define REPORT_SETTLE_MS 400
#define REPORT_COALESCE_MS 2000
#define RELOAD_MS 60000

typedef struct {
    char device_id[64];
    char host[128];
    int port;
    char inputs[MAX_INPUTS][64];
    int ninputs;
    int from_file;
    int seen_in_file;
    int sock;                 /* -1 when not connected */
    int power;                /* -1 unknown, 0 off, 1 on */
    int muted;                /* -1 unknown, 0, 1 */
    int volume;               /* -1 unknown, 0..100 (MVL hex scale) */
    int selector;             /* -1 unknown, 0..127 (SLI code) */
    int toggle_pending;       /* PowerToggle waiting for the PWRQSTN answer */
    char rx[RX_BUF];
    size_t rx_len;
    uint64_t last_rx_ms;
    uint64_t last_poll_ms;
    uint64_t last_connect_try_ms;
} onkyo_dev_t;

static onkyo_dev_t s_devs[MAX_DEVS];
static int s_ndevs;
static int s_report_dirty;
static uint64_t s_dirty_first_ms;
static uint64_t s_dirty_last_ms;
static uint64_t s_last_report_ms;
static uint64_t s_last_reload_ms;
static uint64_t s_session;
static uint64_t s_seq;

PLG_FN void mark_dirty(void) {
    uint64_t now = plg_mono_ms();
    if (!s_report_dirty) s_dirty_first_ms = now;
    s_dirty_last_ms = now;
    s_report_dirty = 1;
}

PLG_FN void dev_reset_state(onkyo_dev_t *d) {
    d->power = -1;
    d->muted = -1;
    d->volume = -1;
    d->selector = -1;
    d->toggle_pending = 0;
    d->rx_len = 0;
}

PLG_FN void dev_close(onkyo_dev_t *d, int report) {
    if (d->sock >= 0) {
        close(d->sock);
        d->sock = -1;
        dev_reset_state(d);
        if (report) mark_dirty();
    }
}

/* ---------------------------------------------------------------- eISCP wire */

/* Packet: "ISCP" + big-endian header size (16) + data size + 01 00 00 00 + data */
PLG_FN size_t eiscp_packet(char *out, size_t out_sz, const char *msg) {
    char data[96];
    int dn = snprintf(data, sizeof(data), "!1%s\r", msg);
    if (dn < 0 || (size_t)dn >= sizeof(data) || (size_t)dn + 16 > out_sz) return 0;
    memcpy(out, "ISCP", 4);
    out[4] = 0; out[5] = 0; out[6] = 0; out[7] = 16;
    out[8] = (char)((dn >> 24) & 0xff);
    out[9] = (char)((dn >> 16) & 0xff);
    out[10] = (char)((dn >> 8) & 0xff);
    out[11] = (char)(dn & 0xff);
    out[12] = 1; out[13] = 0; out[14] = 0; out[15] = 0;
    memcpy(out + 16, data, (size_t)dn);
    return (size_t)dn + 16;
}

PLG_FN int dev_send(onkyo_dev_t *d, const char *msg) {
    if (d->sock < 0) return -1;
    char pkt[128];
    size_t n = eiscp_packet(pkt, sizeof(pkt), msg);
    if (!n || plg_send_all(d->sock, pkt, n) != 0) {
        printf("[-] " ID ": %s:%d closed while sending %s\n", d->host, d->port, msg);
        dev_close(d, 1);
        return -1;
    }
    return 0;
}

PLG_FN void dev_queries(onkyo_dev_t *d) {
    static const char *const q[] = {"PWRQSTN", "AMTQSTN", "MVLQSTN", "SLIQSTN"};
    for (size_t i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
        if (dev_send(d, q[i]) != 0) return;
    }
}

PLG_FN int dev_connect(onkyo_dev_t *d, int force) {
    if (d->sock >= 0) return 0;
    if (!d->host[0]) return -1;
    uint64_t now = plg_mono_ms();
    if (d->last_connect_try_ms) {
        uint64_t gap = force ? CONNECT_FORCE_GAP_MS : CONNECT_RETRY_MS;
        if (now - d->last_connect_try_ms < gap) return -1;
    }
    d->last_connect_try_ms = now;
    int port = d->port > 0 && d->port <= 65535 ? d->port : DEFAULT_PORT;
    int fd = plg_tcp_connect(d->host, port, CONNECT_TIMEOUT_MS);
    if (fd < 0) return -1;
    d->sock = fd;
    dev_reset_state(d);
    d->last_rx_ms = now;
    d->last_poll_ms = now;
    printf("[*] " ID ": connected to %s:%d\n", d->host, port);
    mark_dirty();
    dev_queries(d);
    return 0;
}

/* ---------------------------------------------------------------- input names */

typedef struct {
    int code;
    const char *name;
    const char *aliases; /* comma-separated, compared without case and punctuation */
} input_map_t;

static const input_map_t s_input_map[] = {
    {0x00, "VCR/DVR", "vcrdvr,vcr,dvr"},
    {0x01, "CBL/SAT", "cblsat,cbl,sat"},
    {0x02, "Game", "game"},
    {0x03, "AUX", "aux,aux1"},
    {0x04, "AUX2", "aux2"},
    {0x05, "PC", "pc"},
    {0x10, "BD/DVD", "bddvd,bd,dvd,bluray"},
    {0x11, "STRM BOX", "strmbox,strm"},
    {0x12, "TV", "tv"},
    {0x20, "TAPE", "tape"},
    {0x22, "PHONO", "phono"},
    {0x23, "TV/CD", "tvcd,tv,cd"},
    {0x24, "FM", "fm,tuner"},
    {0x25, "AM", "am,tuner"},
    {0x26, "TUNER", "tuner"},
    {0x27, "Music Server", "musicserver"},
    {0x28, "Internet Radio", "internetradio"},
    {0x29, "USB", "usb"},
    {0x2B, "NET", "net,network"},
    {0x2C, "Port", "port"},
    {0x2E, "Bluetooth", "bluetooth"},
};

PLG_FN void norm_name(const char *in, char *out, size_t out_sz) {
    size_t o = 0;
    for (; in && *in && o + 1 < out_sz; in++) {
        unsigned char c = (unsigned char)*in;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[o++] = (char)c;
    }
    out[o] = '\0';
}

PLG_FN const input_map_t *input_by_code(int code) {
    for (size_t i = 0; i < sizeof(s_input_map) / sizeof(s_input_map[0]); i++) {
        if (s_input_map[i].code == code) return &s_input_map[i];
    }
    return NULL;
}

/* The input name to report for an SLI code: the device's own spelling when its
 * configured input list has a matching entry (the Hub drops any other name),
 * else the canonical eISCP name when the device has no list. -1 to omit. */
PLG_FN int input_name_for(const onkyo_dev_t *d, int code, char *out, size_t out_sz) {
    const input_map_t *m = input_by_code(code);
    if (!m) return -1;
    if (d->ninputs <= 0) {
        snprintf(out, out_sz, "%s", m->name);
        return 0;
    }
    char canon[64], got[64];
    norm_name(m->name, canon, sizeof(canon));
    for (int i = 0; i < d->ninputs; i++) {
        norm_name(d->inputs[i], got, sizeof(got));
        if (strcmp(got, canon) == 0) {
            snprintf(out, out_sz, "%s", d->inputs[i]);
            return 0;
        }
    }
    char list[160];
    snprintf(list, sizeof(list), "%s", m->aliases ? m->aliases : "");
    for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
        char alias[64];
        norm_name(tok, alias, sizeof(alias));
        for (int i = 0; i < d->ninputs; i++) {
            norm_name(d->inputs[i], got, sizeof(got));
            if (strcmp(got, alias) == 0) {
                snprintf(out, out_sz, "%s", d->inputs[i]);
                return 0;
            }
        }
    }
    return -1;
}

/* ---------------------------------------------------------------- state */

/* The message that turns a known receiver state (1 on, 0 off) the other way */
PLG_FN const char *power_toggle_msg(int power) {
    return power == 1 ? "PWR00" : power == 0 ? "PWR01" : NULL;
}

PLG_FN void apply_message(onkyo_dev_t *d, const char *msg) {
    if (strlen(msg) < 3) return;
    const char *arg = msg + 3;
    int old_power = d->power, old_muted = d->muted, old_vol = d->volume, old_sel = d->selector;
    if (strncasecmp(msg, "PWR", 3) == 0) {
        d->power = strncmp(arg, "01", 2) == 0 ? 1 : strncmp(arg, "00", 2) == 0 ? 0 : -1;
        if (d->toggle_pending && d->power >= 0) {
            d->toggle_pending = 0;
            dev_send(d, power_toggle_msg(d->power));
        }
    } else if (strncasecmp(msg, "AMT", 3) == 0) {
        d->muted = strncmp(arg, "01", 2) == 0 ? 1 : strncmp(arg, "00", 2) == 0 ? 0 : -1;
    } else if (strncasecmp(msg, "MVL", 3) == 0) {
        if (!arg[0] || strcasecmp(arg, "N/A") == 0) {
            d->volume = -1;
        } else {
            char *end = NULL;
            long v = strtol(arg, &end, 16);
            if (end && end != arg && *end == '\0') {
                if (v < 0) v = -1;
                if (v > 100) v = 100;
                d->volume = (int)v;
            }
        }
    } else if (strncasecmp(msg, "SLI", 3) == 0) {
        char *end = NULL;
        long v = strtol(arg, &end, 16);
        if (end && end != arg && *end == '\0' && v >= 0 && v <= 127) d->selector = (int)v;
    }
    if (d->power != old_power || d->muted != old_muted || d->volume != old_vol || d->selector != old_sel) {
        mark_dirty();
    }
}

/* Parse complete packets from d->rx, keeping an incomplete tail for the next read. */
PLG_FN void process_rx(onkyo_dev_t *d) {
    for (;;) {
        size_t start = 0;
        while (start + 4 <= d->rx_len && memcmp(d->rx + start, "ISCP", 4) != 0) start++;
        if (start + 4 > d->rx_len) {
            size_t keep = d->rx_len < 3 ? d->rx_len : 3;
            if (keep && d->rx_len > keep) memmove(d->rx, d->rx + d->rx_len - keep, keep);
            d->rx_len = keep;
            return;
        }
        if (start > 0) {
            memmove(d->rx, d->rx + start, d->rx_len - start);
            d->rx_len -= start;
        }
        if (d->rx_len < 16) return;
        const unsigned char *h = (const unsigned char *)d->rx;
        uint32_t hdr = ((uint32_t)h[4] << 24) | ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7];
        uint32_t size = ((uint32_t)h[8] << 24) | ((uint32_t)h[9] << 16) | ((uint32_t)h[10] << 8) | h[11];
        if (hdr < 16 || hdr > 256 || size == 0 || size > 1024) {
            memmove(d->rx, d->rx + 4, d->rx_len - 4);
            d->rx_len -= 4;
            continue;
        }
        if (d->rx_len < (size_t)hdr + size) return;
        const char *data = d->rx + hdr;
        if (data[0] == '!') {
            char msg[128];
            size_t j = 0;
            for (size_t i = 2; i < size && j + 1 < sizeof(msg); i++) {
                unsigned char c = (unsigned char)data[i];
                if (c == 0x1a || c == '\r' || c == '\n' || c == 0) break;
                if (c >= 0x20) msg[j++] = (char)c;
            }
            msg[j] = '\0';
            if (j >= 3) apply_message(d, msg);
        }
        size_t total = (size_t)hdr + size;
        if (d->sock < 0) return; /* a send made while applying the message failed */
        memmove(d->rx, d->rx + total, d->rx_len - total);
        d->rx_len -= total;
    }
}

/* ---------------------------------------------------------------- devices.json */

typedef struct { const char *p; } jcur;

PLG_FN void j_ws(jcur *j) {
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n') j->p++;
}

PLG_FN void j_put(char *out, size_t out_sz, size_t *o, unsigned char c) {
    if (out && *o + 1 < out_sz) out[(*o)++] = (char)c;
}

PLG_FN int j_str(jcur *j, char *out, size_t out_sz) {
    j_ws(j);
    if (*j->p != '"') return -1;
    j->p++;
    size_t o = 0;
    while (*j->p && *j->p != '"') {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '\\' && *j->p) {
            char esc = *j->p++;
            switch (esc) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u': {
                    unsigned cp = 0;
                    for (int k = 0; k < 4; k++) {
                        char h = *j->p;
                        int v = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 :
                                h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                        if (v < 0) break;
                        cp = cp * 16 + (unsigned)v;
                        j->p++;
                    }
                    if (cp < 0x80) j_put(out, out_sz, &o, (unsigned char)cp);
                    else if (cp < 0x800) {
                        j_put(out, out_sz, &o, (unsigned char)(0xc0 | (cp >> 6)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | (cp & 0x3f)));
                    } else {
                        j_put(out, out_sz, &o, (unsigned char)(0xe0 | (cp >> 12)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | ((cp >> 6) & 0x3f)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | (cp & 0x3f)));
                    }
                    continue;
                }
                default: c = (unsigned char)esc; break;
            }
        }
        j_put(out, out_sz, &o, c);
    }
    if (*j->p != '"') return -1;
    j->p++;
    if (out && out_sz) out[o] = '\0';
    return 0;
}

PLG_FN int j_skip_value(jcur *j);

PLG_FN int j_skip_composite(jcur *j, char open, char close) {
    j->p++;
    j_ws(j);
    if (*j->p == close) {
        j->p++;
        return 0;
    }
    for (;;) {
        if (open == '{') {
            if (j_str(j, NULL, 0) != 0) return -1;
            j_ws(j);
            if (*j->p != ':') return -1;
            j->p++;
        }
        if (j_skip_value(j) != 0) return -1;
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == close) {
            j->p++;
            return 0;
        }
        return -1;
    }
}

PLG_FN int j_skip_value(jcur *j) {
    j_ws(j);
    char c = *j->p;
    if (c == '"') return j_str(j, NULL, 0);
    if (c == '{') return j_skip_composite(j, '{', '}');
    if (c == '[') return j_skip_composite(j, '[', ']');
    if (!c) return -1;
    while (*j->p && !strchr(",}] \t\r\n", *j->p)) j->p++;
    return 0;
}

PLG_FN int j_scalar_str(jcur *j, char *out, size_t out_sz) {
    j_ws(j);
    if (*j->p == '"') return j_str(j, out, out_sz);
    const char *s = j->p;
    while (*j->p && !strchr(",}] \t\r\n", *j->p)) j->p++;
    size_t len = (size_t)(j->p - s);
    if (out && out_sz) {
        if (len >= out_sz) len = out_sz - 1;
        memcpy(out, s, len);
        out[len] = '\0';
    }
    return j->p > s ? 0 : -1;
}

PLG_FN int j_int(jcur *j, int *out) {
    j_ws(j);
    if (*j->p == '"') {
        char t[32];
        if (j_str(j, t, sizeof(t)) != 0) return -1;
        *out = atoi(t);
        return 0;
    }
    char *end = NULL;
    long v = strtol(j->p, &end, 10);
    if (!end || end == j->p) return -1;
    j->p = end;
    *out = (int)v;
    return 0;
}

PLG_FN int parse_config_obj(jcur *j, char *host, size_t host_sz, int *port) {
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == '}') {
        j->p++;
        return 0;
    }
    for (;;) {
        char key[64];
        if (j_str(j, key, sizeof(key)) != 0) return -1;
        j_ws(j);
        if (*j->p != ':') return -1;
        j->p++;
        if (strcmp(key, "host") == 0 || strcmp(key, "ip_address") == 0 || strcmp(key, "address") == 0) {
            if (j_str(j, host, host_sz) != 0) return -1;
        } else if (strcmp(key, "port") == 0) {
            if (j_int(j, port) != 0) return -1;
        } else if (j_skip_value(j) != 0) {
            return -1;
        }
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == '}') {
            j->p++;
            return 0;
        }
        return -1;
    }
}

PLG_FN int parse_inputs_arr(jcur *j, onkyo_dev_t *d) {
    j_ws(j);
    if (*j->p != '[') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == ']') {
        j->p++;
        return 0;
    }
    for (;;) {
        j_ws(j);
        if (*j->p != '{') return -1;
        j->p++;
        j_ws(j);
        char name[64] = "";
        if (*j->p == '}') {
            j->p++;
        } else {
            for (;;) {
                char key[64];
                if (j_str(j, key, sizeof(key)) != 0) return -1;
                j_ws(j);
                if (*j->p != ':') return -1;
                j->p++;
                if (strcmp(key, "name") == 0) {
                    if (j_str(j, name, sizeof(name)) != 0) return -1;
                } else if (j_skip_value(j) != 0) {
                    return -1;
                }
                j_ws(j);
                if (*j->p == ',') {
                    j->p++;
                    continue;
                }
                if (*j->p == '}') {
                    j->p++;
                    break;
                }
                return -1;
            }
        }
        if (name[0] && d->ninputs < MAX_INPUTS) snprintf(d->inputs[d->ninputs++], 64, "%s", name);
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == ']') {
            j->p++;
            return 0;
        }
        return -1;
    }
}

/* 1 = a device of this plugin, 0 = another device (skip), -1 = malformed */
PLG_FN int parse_device_obj(jcur *j, onkyo_dev_t *d) {
    memset(d, 0, sizeof(*d));
    d->sock = -1;
    d->port = DEFAULT_PORT;
    d->power = d->muted = d->volume = d->selector = -1;
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    char plugin[64] = "", type[64] = "";
    if (*j->p != '}') {
        for (;;) {
            char key[64];
            if (j_str(j, key, sizeof(key)) != 0) return -1;
            j_ws(j);
            if (*j->p != ':') return -1;
            j->p++;
            if (strcmp(key, "id") == 0 || strcmp(key, "deviceId") == 0) {
                if (j_scalar_str(j, d->device_id, sizeof(d->device_id)) != 0) return -1;
            } else if (strcmp(key, "plugin") == 0) {
                if (j_str(j, plugin, sizeof(plugin)) != 0) return -1;
            } else if (strcmp(key, "type") == 0) {
                if (j_str(j, type, sizeof(type)) != 0) return -1;
            } else if (strcmp(key, "config") == 0) {
                if (parse_config_obj(j, d->host, sizeof(d->host), &d->port) != 0) return -1;
            } else if (strcmp(key, "inputs") == 0) {
                if (parse_inputs_arr(j, d) != 0) return -1;
            } else if (j_skip_value(j) != 0) {
                return -1;
            }
            j_ws(j);
            if (*j->p == ',') {
                j->p++;
                continue;
            }
            if (*j->p == '}') {
                j->p++;
                break;
            }
            return -1;
        }
    } else {
        j->p++;
    }
    if (d->port <= 0 || d->port > 65535) d->port = DEFAULT_PORT;
    return (strcasecmp(plugin, ID) == 0 || strcasecmp(type, "plugin:" ID) == 0) ? 1 : 0;
}

PLG_FN int parse_devices_json(const char *json, onkyo_dev_t *out, int max, int *count) {
    jcur j = {json};
    *count = 0;
    j_ws(&j);
    if (*j.p != '{') return -1;
    j.p++;
    j_ws(&j);
    if (*j.p == '}') {
        j.p++;
        return 0;
    }
    for (;;) {
        char key[64];
        if (j_str(&j, key, sizeof(key)) != 0) return -1;
        j_ws(&j);
        if (*j.p != ':') return -1;
        j.p++;
        if (strcmp(key, "devices") == 0) {
            j_ws(&j);
            if (*j.p != '[') return -1;
            j.p++;
            j_ws(&j);
            if (*j.p == ']') {
                j.p++;
            } else {
                for (;;) {
                    onkyo_dev_t tmp;
                    int r = parse_device_obj(&j, &tmp);
                    if (r < 0) return -1;
                    if (r == 1 && *count < max) out[(*count)++] = tmp;
                    j_ws(&j);
                    if (*j.p == ',') {
                        j.p++;
                        continue;
                    }
                    if (*j.p == ']') {
                        j.p++;
                        break;
                    }
                    return -1;
                }
            }
        } else if (j_skip_value(&j) != 0) {
            return -1;
        }
        j_ws(&j);
        if (*j.p == ',') {
            j.p++;
            continue;
        }
        if (*j.p == '}') {
            j.p++;
            return 0;
        }
        return -1;
    }
}

PLG_FN onkyo_dev_t *dev_find_by_id(const char *id) {
    if (!id || !id[0]) return NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].device_id, id) == 0) return &s_devs[i];
    }
    return NULL;
}

PLG_FN onkyo_dev_t *dev_find_by_host(const char *host, int port) {
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].host, host) == 0 && (port <= 0 || s_devs[i].port == port)) return &s_devs[i];
    }
    return NULL;
}

PLG_FN onkyo_dev_t *dev_add(void) {
    if (s_ndevs >= MAX_DEVS) return NULL;
    onkyo_dev_t *d = &s_devs[s_ndevs++];
    memset(d, 0, sizeof(*d));
    d->sock = -1;
    d->port = DEFAULT_PORT;
    d->power = d->muted = d->volume = d->selector = -1;
    return d;
}

/* Read devices.json (HARMONY_DEVICES_FILE in tests, /data/harmony/config/devices.json on
 * the Hub): every device of this plugin with its address and configured input names. */
PLG_FN void load_devices_file(void) {
    const char *env = getenv("HARMONY_DEVICES_FILE");
    const char *path = env && env[0] ? env : "/data/harmony/config/devices.json";
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return; }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return; }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';
    onkyo_dev_t tmp[MAX_DEVS];
    int nt = 0;
    int ok = parse_devices_json(buf, tmp, MAX_DEVS, &nt) == 0;
    free(buf);
    if (!ok) {
        printf("[-] " ID ": %s is not a valid devices file\n", path);
        return;
    }
    for (int i = 0; i < s_ndevs; i++) s_devs[i].seen_in_file = 0;
    for (int i = 0; i < nt; i++) {
        onkyo_dev_t *t = &tmp[i];
        if (!t->device_id[0]) continue;
        onkyo_dev_t *d = dev_find_by_id(t->device_id);
        if (!d) d = dev_add();
        if (!d) continue;
        int changed = !d->from_file || strcmp(d->host, t->host) != 0 || d->port != t->port;
        snprintf(d->device_id, sizeof(d->device_id), "%s", t->device_id);
        snprintf(d->host, sizeof(d->host), "%s", t->host);
        d->port = t->port;
        d->ninputs = t->ninputs;
        memcpy(d->inputs, t->inputs, sizeof(d->inputs));
        d->from_file = 1;
        d->seen_in_file = 1;
        if (changed) {
            dev_close(d, 1);
            d->last_connect_try_ms = 0;
        }
    }
    for (int i = 0; i < s_ndevs;) {
        if (s_devs[i].from_file && !s_devs[i].seen_in_file) {
            dev_close(&s_devs[i], 1);
            s_devs[i] = s_devs[s_ndevs - 1];
            s_ndevs--;
        } else {
            i++;
        }
    }
}

PLG_FN onkyo_dev_t *dev_upsert(const char *id, const char *host, int port) {
    onkyo_dev_t *d = id && id[0] ? dev_find_by_id(id) : NULL;
    if (!d && host && host[0]) d = dev_find_by_host(host, port);
    if (!d) {
        d = dev_add();
        if (!d) return NULL;
        snprintf(d->device_id, sizeof(d->device_id), "%s", id ? id : "");
        d->from_file = 0;
    }
    if (host && host[0]) {
        int newport = port > 0 && port <= 65535 ? port : (d->port > 0 ? d->port : DEFAULT_PORT);
        if (!d->host[0] || strcmp(d->host, host) != 0 || d->port != newport) {
            dev_close(d, 1);
            snprintf(d->host, sizeof(d->host), "%s", host);
            d->port = newport;
            d->last_connect_try_ms = 0;
            d->from_file = 0;
        }
    } else if (port > 0 && port <= 65535) {
        d->port = port;
    }
    return d;
}

/* ---------------------------------------------------------------- state reports */

PLG_FN void sb_add(char *b, size_t sz, size_t *pos, const char *fmt, ...) {
    if (*pos + 1 >= sz) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b + *pos, sz - *pos, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t left = sz - 1 - *pos;
    *pos += (size_t)n < left ? (size_t)n : left;
}

PLG_FN void send_state_report(int hub_fd, uint64_t now) {
    char states[3072];
    size_t pos = 0;
    sb_add(states, sizeof(states), &pos, "[");
    int first = 1;
    for (int i = 0; i < s_ndevs; i++) {
        onkyo_dev_t *d = &s_devs[i];
        if (!d->device_id[0]) continue;
        char id_esc[96];
        plg_json_escape(d->device_id, id_esc, sizeof(id_esc));
        const char *comma = first ? "" : ",";
        first = 0;
        if (d->sock < 0) {
            sb_add(states, sizeof(states), &pos,
                   "%s{\"device\":\"%s\",\"available\":false,\"power\":\"unknown\"}", comma, id_esc);
            continue;
        }
        const char *power = d->power == 1 ? "on" : d->power == 0 ? "off" : "unknown";
        sb_add(states, sizeof(states), &pos,
               "%s{\"device\":\"%s\",\"available\":true,\"power\":\"%s\"", comma, id_esc, power);
        if (d->volume >= 0) {
            sb_add(states, sizeof(states), &pos, ",\"volume\":%d.%02d", d->volume / 100, d->volume % 100);
        }
        if (d->muted >= 0) {
            sb_add(states, sizeof(states), &pos, ",\"muted\":%s", d->muted ? "true" : "false");
        }
        if (d->selector >= 0) {
            char name[64];
            if (input_name_for(d, d->selector, name, sizeof(name)) == 0) {
                char esc[128];
                plg_json_escape(name, esc, sizeof(esc));
                sb_add(states, sizeof(states), &pos, ",\"input\":\"%s\"", esc);
            }
        }
        sb_add(states, sizeof(states), &pos, "}");
    }
    sb_add(states, sizeof(states), &pos, "]");
    if (plg_state_send(hub_fd, ID, s_session, ++s_seq, states) == 0) {
        s_last_report_ms = now;
        s_report_dirty = 0;
    }
}

PLG_FN void maybe_report(int hub_fd) {
    if (s_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (!s_report_dirty) {
        if (s_last_report_ms && now - s_last_report_ms >= REPORT_INTERVAL_MS) send_state_report(hub_fd, now);
        return;
    }
    if (s_last_report_ms && now - s_last_report_ms < REPORT_MIN_GAP_MS) return;
    if (now - s_dirty_last_ms < REPORT_SETTLE_MS && now - s_dirty_first_ms < REPORT_COALESCE_MS) return;
    send_state_report(hub_fd, now);
}

/* ---------------------------------------------------------------- commands */

static const struct { const char *cmd; const char *msg; } s_cmd_map[] = {
    {"InputVcr/Dvr", "SLI00"},
    {"InputCbl/Sat", "SLI01"},
    {"InputGame", "SLI02"},
    {"InputAux", "SLI03"},
    {"InputAux2", "SLI04"},
    {"InputPc", "SLI05"},
    {"InputPC", "SLI05"},
    {"InputBd/Dvd", "SLI10"},
    {"InputBluRay", "SLI10"},
    {"InputStrmBox", "SLI11"},
    {"InputTV", "SLI12"},
    {"InputTape", "SLI20"},
    {"InputPhono", "SLI22"},
    {"InputTv/Cd", "SLI23"},
    {"InputCable", "SLI01"},
    {"InputFm", "SLI24"},
    {"InputAm", "SLI25"},
    {"InputTuner", "SLI24"},
    {"InputMusicServer", "SLI27"},
    {"InputInternetRadio", "SLI28"},
    {"InputUsb", "SLI29"},
    {"InputNet", "SLI2B"},
    {"InputNetwork", "SLI2B"},
    {"InputPort", "SLI2C"},
    {"InputBluetooth", "SLI2E"},
};

PLG_FN const char *cmd_to_eiscp(const char *cmd) {
    for (size_t i = 0; i < sizeof(s_cmd_map) / sizeof(s_cmd_map[0]); i++) {
        if (plg_streq(s_cmd_map[i].cmd, cmd)) return s_cmd_map[i].msg;
    }
    return NULL;
}

PLG_FN int raw_eiscp_ok(const char *s) {
    size_t n = strlen(s);
    if (n < 3 || n > 48) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7e) return 0;
    }
    return 1;
}

PLG_FN int dev_ready_for_command(onkyo_dev_t *d, int hub_fd, const plg_msg_t *m) {
    if (!d->host[0]) {
        plg_reply(hub_fd, m, 0, "no host configured");
        return 0;
    }
    if (d->sock < 0 && (dev_connect(d, 1) != 0 || d->sock < 0)) {
        plg_reply(hub_fd, m, 0, "receiver did not answer");
        return 0;
    }
    return 1;
}

PLG_FN void handle_datagram(int hub_fd, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.command[0]) return;
    if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "finish_pair")) return;
    int port = (int)plg_json_int(buf, "port", 0);
    if (port <= 0 || port > 65535) port = 0;
    onkyo_dev_t *d = dev_upsert(m.device_id, m.host, port);
    if (!d) {
        plg_reply(hub_fd, &m, 0, "no host configured");
        return;
    }
    const char *cmd = m.command;

    /* Volume steps repeat while the key is held; the release does nothing */
    if (plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown")) {
        if (m.is_release) return;
        if (m.is_repeat && m.stale) return;
        if (!dev_ready_for_command(d, hub_fd, &m)) return;
        int rc = dev_send(d, plg_streq(cmd, "VolumeUp") ? "MVLUP" : "MVLDOWN");
        plg_reply(hub_fd, &m, rc == 0, rc == 0 ? NULL : "receiver did not accept the command");
        return;
    }
    if (!plg_once(&m)) return;

    char local[64];
    const char *msg = NULL;
    int toggle = 0;
    if (plg_streq(cmd, "PowerOn")) {
        msg = "PWR01";
    } else if (plg_streq(cmd, "PowerOff")) {
        msg = "PWR00";
    } else if (plg_streq(cmd, "PowerToggle") || plg_streq(cmd, "Power")) {
        toggle = 1;
    } else if (plg_streq(cmd, "MuteOn") || plg_streq(cmd, "AudioMutingOn")) {
        msg = "AMT01";
    } else if (plg_streq(cmd, "MuteOff") || plg_streq(cmd, "AudioMutingOff")) {
        msg = "AMT00";
    } else if (plg_streq(cmd, "MuteToggle") || plg_streq(cmd, "Mute") || plg_streq(cmd, "VolumeMute") ||
               plg_streq(cmd, "AudioMutingToggle")) {
        msg = "AMTTG";
    } else if (plg_streq(cmd, "Volume") || plg_streq(cmd, "SetVolume")) {
        long v = m.value;
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        snprintf(local, sizeof(local), "MVL%02lX", v);
        msg = local;
    } else if ((msg = cmd_to_eiscp(cmd)) != NULL) {
        /* input selector */
    } else if (plg_prefix(cmd, "eiscp:")) {
        const char *raw = cmd + 6;
        if (!raw_eiscp_ok(raw)) {
            plg_reply(hub_fd, &m, 0, "invalid eISCP message");
            return;
        }
        snprintf(local, sizeof(local), "%s", raw);
        msg = local;
    } else {
        printf("[-] " ID ": unknown command '%s'\n", cmd);
        plg_reply(hub_fd, &m, 0, "unknown command");
        return;
    }

    if (!dev_ready_for_command(d, hub_fd, &m)) return;
    if (toggle) {
        if (d->power >= 0) {
            msg = power_toggle_msg(d->power);
        } else {
            /* power state not read yet: ask, and send the opposite when the answer arrives */
            if (dev_send(d, "PWRQSTN") != 0) {
                plg_reply(hub_fd, &m, 0, "receiver did not answer");
                return;
            }
            d->toggle_pending = 1;
            plg_reply(hub_fd, &m, 1, NULL);
            return;
        }
    }
    int rc = dev_send(d, msg);
    plg_reply(hub_fd, &m, rc == 0, rc == 0 ? NULL : "receiver did not accept the command");
    if (rc != 0) return;
    /* ask again for the state that the command changes: the receiver also notifies, but
     * some models only announce changes to all clients, not to the one that sent it */
    if (plg_streq(cmd, "PowerOn") || plg_streq(cmd, "PowerOff") || toggle) dev_send(d, "PWRQSTN");
    else if (plg_streq(cmd, "Volume") || plg_streq(cmd, "SetVolume")) dev_send(d, "MVLQSTN");
    else if (plg_streq(cmd, "MuteOn") || plg_streq(cmd, "MuteOff") || plg_streq(cmd, "MuteToggle") ||
             plg_streq(cmd, "Mute") || plg_streq(cmd, "VolumeMute")) dev_send(d, "AMTQSTN");
    else if (plg_prefix(cmd, "Input")) dev_send(d, "SLIQSTN");
}

/* ---------------------------------------------------------------- main loop */

PLG_FN void tick_devices(void) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        onkyo_dev_t *d = &s_devs[i];
        if (d->sock < 0) {
            if (!d->host[0]) continue;
            if (!d->last_connect_try_ms || now - d->last_connect_try_ms >= CONNECT_RETRY_MS) {
                if (dev_connect(d, 0) != 0) d->last_connect_try_ms = now;
            }
        } else {
            if (now - d->last_poll_ms >= POLL_MS) {
                d->last_poll_ms = now;
                dev_queries(d);
                if (d->sock < 0) continue;
            }
            if (now - d->last_rx_ms >= SILENCE_MS) {
                printf("[-] " ID ": %s:%d stopped answering\n", d->host, d->port);
                dev_close(d, 1);
            }
        }
    }
    if (!s_last_reload_ms || now - s_last_reload_ms >= RELOAD_MS) {
        s_last_reload_ms = now;
        load_devices_file();
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);
    load_devices_file();
    char buf[4096];
    while (plg_running) {
        struct pollfd pfds[1 + MAX_DEVS];
        int fd_to_dev[1 + MAX_DEVS];
        int nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        fd_to_dev[0] = -1;
        for (int i = 0; i < s_ndevs; i++) {
            if (s_devs[i].sock < 0) continue;
            pfds[nfds].fd = s_devs[i].sock;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            fd_to_dev[nfds] = i;
            nfds++;
        }
        int pr = poll(pfds, (nfds_t)nfds, 500);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0) {
            if (pfds[0].revents & POLLIN) {
                ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
                if (n > 0) {
                    buf[n] = '\0';
                    handle_datagram(fd, buf);
                }
            }
            for (int k = 1; k < nfds; k++) {
                if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                onkyo_dev_t *d = &s_devs[fd_to_dev[k]];
                if (d->sock != pfds[k].fd) continue;
                char chunk[1024];
                ssize_t n = recv(d->sock, chunk, sizeof(chunk), 0);
                if (n <= 0) {
                    if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                    printf("[-] " ID ": %s:%d closed the connection\n", d->host, d->port);
                    dev_close(d, 1);
                    continue;
                }
                d->last_rx_ms = plg_mono_ms();
                if (d->rx_len + (size_t)n >= sizeof(d->rx)) {
                    /* resynchronise: drop the unparseable tail */
                    d->rx_len = 0;
                }
                memcpy(d->rx + d->rx_len, chunk, (size_t)n);
                d->rx_len += (size_t)n;
                process_rx(d);
            }
        }
        tick_devices();
        maybe_report(fd);
    }
    for (int i = 0; i < s_ndevs; i++) dev_close(&s_devs[i], 0);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}

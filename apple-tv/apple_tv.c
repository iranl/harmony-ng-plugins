/* Apple TV Companion Link plugin daemon for Harmony-NG.
 *
 * Implements Apple's Companion Link protocol (_companion-link._tcp) over TCP using:
 * - mDNS (_companion-link._tcp.local.) automatic port discovery (or explicit port override)
 * - 4-digit PIN Pair-Setup (SRP-6a + Ed25519 + ChaCha20-Poly1305)
 * - Per-host Pair-Verify encrypted OPACK sessions (X25519 + Ed25519 + ChaCha20-Poly1305)
 * - Remote buttons with press/release holds, app/URL launch, PowerOn/Off/Toggle, and WoL fallback
 *
 * Protocol attribution: Based on pyatv documentation (https://pyatv.dev/documentation/, MIT License).
 * This is an independent C implementation; no upstream code is copied. */
#include "plugin.h"
#include "wol.h"
#include "atv_crypto.h"
#include "atv_srp.h"
#include "atv_proto.h"

#define ID "apple-tv"
#define MAX_SESSIONS 4
#define MAX_PORT_CACHE 8
#define CONNECT_BACKOFF_MS 3000
#define PAIR_TIMEOUT_MS 120000
#define RX_TIMEOUT_MS 2500

static const char *s_data_dir = NULL;
static int s_debug = 0;

/* =========================================================================
 * Hex & Credential Storage (per-host)
 * ========================================================================= */
typedef struct {
    char client_id[40];
    uint8_t client_ltsk[32];
    uint8_t client_ltpk[32];
    char atv_id[64];
    uint8_t atv_ltpk[32];
} atv_cred_t;

static void hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = hx[(in[i] >> 4) & 0xF];
        out[2 * i + 1] = hx[in[i] & 0xF];
    }
    out[2 * len] = '\0';
}

static int hex_decode(const char *hex, uint8_t *out, size_t len) {
    if (!hex || strlen(hex) != len * 2) return -1;
    for (size_t i = 0; i < len; i++) {
        int hi = plg_hex_nibble(hex[2 * i]);
        int lo = plg_hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static void sanitize_host(const char *host, char *out, size_t out_sz) {
    size_t i = 0;
    for (; host && host[i] && i + 1 < out_sz; i++) {
        char c = host[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            out[i] = c;
        } else {
            out[i] = '_';
        }
    }
    out[i] = '\0';
}

static void cred_path_for(const char *host, char *out, size_t sz) {
    char safe[80];
    sanitize_host(host, safe, sizeof(safe));
    snprintf(out, sz, "%s/cred-%s", s_data_dir, safe);
}

static int cred_load(const char *host, atv_cred_t *c) {
    char path[256], buf[1024];
    cred_path_for(host, path, sizeof(path));
    if (plg_read_file(path, buf, sizeof(buf)) < 0) return -1;
    memset(c, 0, sizeof(*c));
    char sk_hex[80] = {0}, pk_hex[80] = {0}, ap_hex[80] = {0};
    plg_json_str(buf, "client_id", c->client_id, sizeof(c->client_id));
    plg_json_str(buf, "client_ltsk", sk_hex, sizeof(sk_hex));
    plg_json_str(buf, "client_ltpk", pk_hex, sizeof(pk_hex));
    plg_json_str(buf, "atv_id", c->atv_id, sizeof(c->atv_id));
    plg_json_str(buf, "atv_ltpk", ap_hex, sizeof(ap_hex));
    if (!c->client_id[0] || !c->atv_id[0]) return -1;
    if (hex_decode(sk_hex, c->client_ltsk, 32) != 0) return -1;
    if (hex_decode(pk_hex, c->client_ltpk, 32) != 0) return -1;
    if (hex_decode(ap_hex, c->atv_ltpk, 32) != 0) return -1;
    return 0;
}

static int cred_save(const char *host, const atv_cred_t *c) {
    char path[256], sk_hex[65], pk_hex[65], ap_hex[65], cid_esc[96], aid_esc[128], json[768];
    cred_path_for(host, path, sizeof(path));
    hex_encode(c->client_ltsk, 32, sk_hex);
    hex_encode(c->client_ltpk, 32, pk_hex);
    hex_encode(c->atv_ltpk, 32, ap_hex);
    plg_json_escape(c->client_id, cid_esc, sizeof(cid_esc));
    plg_json_escape(c->atv_id, aid_esc, sizeof(aid_esc));
    snprintf(json, sizeof(json),
             "{\"client_id\":\"%s\",\"client_ltsk\":\"%s\",\"client_ltpk\":\"%s\","
             "\"atv_id\":\"%s\",\"atv_ltpk\":\"%s\"}\n",
             cid_esc, sk_hex, pk_hex, aid_esc, ap_hex);
    return plg_write_file(path, json, 0600);
}

static void make_uuid_str(char out[40]) {
    uint8_t r[16];
    if (plg_random(r, sizeof(r)) != 0) memset(r, 0x42, sizeof(r));
    r[6] = (uint8_t)((r[6] & 0x0F) | 0x40);
    r[8] = (uint8_t)((r[8] & 0x3F) | 0x80);
    snprintf(out, 40,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7],
             r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

/* =========================================================================
 * Port Cache (in-memory, zero flash wear)
 * ========================================================================= */
static struct {
    char host[64];
    int port;
} s_port_cache[MAX_PORT_CACHE];

static int port_cache_get(const char *host) {
    for (int i = 0; i < MAX_PORT_CACHE; i++) {
        if (s_port_cache[i].host[0] && plg_streq(s_port_cache[i].host, host)) {
            return s_port_cache[i].port;
        }
    }
    return 0;
}

static void port_cache_set(const char *host, int port) {
    int slot = -1;
    for (int i = 0; i < MAX_PORT_CACHE; i++) {
        if (s_port_cache[i].host[0] && plg_streq(s_port_cache[i].host, host)) {
            s_port_cache[i].port = port;
            return;
        }
        if (!s_port_cache[i].host[0] && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    snprintf(s_port_cache[slot].host, sizeof(s_port_cache[slot].host), "%s", host);
    s_port_cache[slot].port = port;
}

static int resolve_target_port(const char *host, int cfg_port, int force_mdns) {
    if (cfg_port > 0) return cfg_port;
    if (!force_mdns) {
        int cached = port_cache_get(host);
        if (cached > 0) return cached;
    }
    int discovered = atv_mdns_discover_port(host, 1200);
    if (discovered > 0) {
        port_cache_set(host, discovered);
        if (s_debug) printf("[d] %s: mDNS discovered %s:%d\n", ID, host, discovered);
    }
    return discovered;
}

/* =========================================================================
 * Companion Framing I/O
 * ========================================================================= */
static int recv_exact(int fd, uint8_t *buf, size_t len, int timeout_ms) {
    size_t got = 0;
    uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;
    while (got < len) {
        uint64_t now = plg_mono_ms();
        if (now >= deadline) return -1;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) return -1;
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int frame_send(int fd, uint8_t ftype, const uint8_t *payload, size_t len) {
    if (len > 0xFFFFFFU) return -1;
    uint8_t hdr[4] = {
        ftype,
        (uint8_t)((len >> 16) & 0xFFU),
        (uint8_t)((len >> 8) & 0xFFU),
        (uint8_t)(len & 0xFFU)
    };
    if (plg_send_all(fd, hdr, 4) != 0) return -1;
    if (len > 0 && plg_send_all(fd, payload, len) != 0) return -1;
    return 0;
}

static int frame_recv(int fd, uint8_t *ftype, uint8_t *buf, size_t buf_sz, size_t *out_len, int timeout_ms) {
    uint8_t hdr[4];
    if (recv_exact(fd, hdr, 4, timeout_ms) != 0) return -1;
    uint32_t len = ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
    if (len > buf_sz) return -1;
    if (len > 0 && recv_exact(fd, buf, len, timeout_ms) != 0) return -1;
    *ftype = hdr[0];
    *out_len = len;
    return 0;
}

/* Companion Link uses a 12-byte little-endian counter nonce (pyatv: Chacha20Cipher
 * nonce_length=12), so the counter occupies the first bytes, not the last 8. */
static void nonce_from_u64(uint8_t out[12], uint64_t ctr) {
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)((ctr >> (8 * i)) & 0xFFU);
    memset(out + 8, 0, 4);
}

static void nonce_from_str(uint8_t out[12], const char *tag8) {
    memset(out, 0, 4);
    memcpy(out + 4, tag8, 8);
}

/* =========================================================================
 * Active Sessions (Pair-Verify + E_OPACK)
 * ========================================================================= */
typedef struct {
    int used;
    char host[64];
    int port;
    int fd;
    uint64_t last_use_ms;
    uint64_t fail_until_ms;
    uint32_t next_xid;
    uint32_t local_sid;
    uint64_t combined_sid;
    uint8_t tx_key[32];
    uint8_t rx_key[32];
    uint64_t tx_ctr;
    uint64_t rx_ctr;
    atv_hid_cmd_t held_cmd;
    uint64_t held_last_ms;
} atv_sess_t;

static atv_sess_t s_sessions[MAX_SESSIONS];

static void sess_init_all(void) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        memset(&s_sessions[i], 0, sizeof(s_sessions[i]));
        s_sessions[i].fd = -1;
    }
}

static atv_sess_t *sess_find(const char *host) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].used && plg_streq(s_sessions[i].host, host)) return &s_sessions[i];
    }
    return NULL;
}

static atv_sess_t *sess_get_slot(const char *host) {
    atv_sess_t *s = sess_find(host);
    if (s) return s;
    int best = -1;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!s_sessions[i].used) { best = i; break; }
        if (s_sessions[i].last_use_ms < oldest) {
            oldest = s_sessions[i].last_use_ms;
            best = i;
        }
    }
    s = &s_sessions[best];
    if (s->fd >= 0) close(s->fd);
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->fd = -1;
    snprintf(s->host, sizeof(s->host), "%s", host);
    s->next_xid = 1;
    return s;
}

static int enc_send(atv_sess_t *s, const uint8_t *plain, size_t len) {
    if (s->fd < 0 || len + 16 > 4096) return -1;
    size_t flen = len + 16;
    uint8_t hdr[4] = {
        ATV_FRAME_E_OPACK,
        (uint8_t)((flen >> 16) & 0xFFU),
        (uint8_t)((flen >> 8) & 0xFFU),
        (uint8_t)(flen & 0xFFU)
    };
    uint8_t pkt[4 + 4096];
    uint8_t nonce[12], tag[16];
    nonce_from_u64(nonce, s->tx_ctr++);
    memcpy(pkt, hdr, 4);
    atv_aead_seal(s->tx_key, nonce, hdr, 4, plain, len, pkt + 4, tag);
    memcpy(pkt + 4 + len, tag, 16);
    return plg_send_all(s->fd, pkt, 4 + flen);
}

static int enc_recv(atv_sess_t *s, uint8_t *plain, size_t plain_sz, size_t *out_len, int timeout_ms) {
    uint8_t hdr[4];
    if (recv_exact(s->fd, hdr, 4, timeout_ms) != 0) return -1;
    uint32_t flen = ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
    if (hdr[0] == ATV_FRAME_NOOP && flen == 0) {
        *out_len = 0;
        return 1; /* keepalive noop */
    }
    if (hdr[0] != ATV_FRAME_E_OPACK || flen < 16 || flen - 16 > plain_sz || flen > 4096) return -1;
    uint8_t rx[4096];
    if (recv_exact(s->fd, rx, flen, timeout_ms) != 0) return -1;
    uint8_t nonce[12];
    nonce_from_u64(nonce, s->rx_ctr++);
    size_t plen = flen - 16;
    if (atv_aead_open(s->rx_key, nonce, hdr, 4, rx, plen, rx + plen, plain) != 0) {
        printf("[-] %s: E_OPACK authentication failed for %s\n", ID, s->host);
        return -1;
    }
    *out_len = plen;
    return 0;
}

static void sess_close(atv_sess_t *s) {
    if (!s) return;
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    s->held_cmd = HID_UNKNOWN;
    s->combined_sid = 0;
}

static int sess_send_opack_req(atv_sess_t *s, opack_buf_t *op, uint32_t xid,
                               opack_doc_t *resp_doc, int *resp_root, uint8_t *rx_plain, size_t rx_sz) {
    if (enc_send(s, op->buf, op->len) != 0) return -1;
    uint64_t deadline = plg_mono_ms() + RX_TIMEOUT_MS;
    while (plg_mono_ms() < deadline) {
        size_t rlen = 0;
        int rr = enc_recv(s, rx_plain, rx_sz, &rlen, (int)(deadline - plg_mono_ms()));
        if (rr < 0) return -1;
        if (rr == 1) continue; /* NoOp */
        int root = opack_parse(resp_doc, rx_plain, rlen);
        if (root < 0) continue;
        const opack_node_t *tn = opack_dict_get(resp_doc, root, "_t");
        const opack_node_t *xn = opack_dict_get(resp_doc, root, "_x");
        if (tn && tn->type == OPACK_INT && tn->ival == COMP_MSG_RESPONSE &&
            xn && xn->type == OPACK_INT && (uint32_t)xn->ival == xid) {
            if (resp_root) *resp_root = root;
            return 0;
        }
    }
    return -1;
}

static int sess_pair_verify(atv_sess_t *s, const atv_cred_t *cred) {
    uint8_t eph_sk[32], eph_pk[32];
    if (plg_random(eph_sk, sizeof(eph_sk)) != 0) return -1;
    atv_x25519_pub(eph_pk, eph_sk);

    /* M1: PV_Start */
    tlv_buf_t tlv;
    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 1);
    tlv_add(&tlv, TLV_PUBLIC_KEY, eph_pk, 32);

    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 2);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    opack_str(&op, "_auTy");
    opack_int(&op, 4);
    if (frame_send(s->fd, ATV_FRAME_PV_START, op.buf, op.len) != 0) return -1;

    /* M2: PV_Next */
    uint8_t ftype = 0, rbuf[2048];
    size_t rlen = 0;
    if (frame_recv(s->fd, &ftype, rbuf, sizeof(rbuf), &rlen, RX_TIMEOUT_MS) != 0 ||
        ftype != ATV_FRAME_PV_NEXT) return -1;

    opack_doc_t doc;
    int root = opack_parse(&doc, rbuf, rlen);
    const opack_node_t *pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) return -1;

    uint8_t state = 0, err = 0, srv_pk[32], enc_m2[512];
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) return -1;
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 2) return -1;
    if (tlv_get(pd->ptr, pd->len, TLV_PUBLIC_KEY, srv_pk, 32) != 32) return -1;
    int enc_len = tlv_get(pd->ptr, pd->len, TLV_ENCRYPTED_DATA, enc_m2, sizeof(enc_m2));
    if (enc_len < 16) return -1;

    uint8_t shared[32], pv_key[32], nonce[12], sub_m2[512];
    atv_x25519(shared, eph_sk, srv_pk);
    atv_hkdf_sha512(shared, 32, "Pair-Verify-Encrypt-Salt", 24,
                    "Pair-Verify-Encrypt-Info", 24, pv_key, 32);
    nonce_from_str(nonce, "PV-Msg02");
    size_t pt_len = (size_t)enc_len - 16;
    if (atv_aead_open(pv_key, nonce, NULL, 0, enc_m2, pt_len, enc_m2 + pt_len, sub_m2) != 0) return -1;

    uint8_t srv_id[64], srv_sig[64];
    int sid_len = tlv_get(sub_m2, pt_len, TLV_IDENTIFIER, srv_id, sizeof(srv_id));
    if (sid_len <= 0 || tlv_get(sub_m2, pt_len, TLV_SIGNATURE, srv_sig, 64) != 64) return -1;

    uint8_t srv_info[32 + 64 + 32];
    memcpy(srv_info, srv_pk, 32);
    memcpy(srv_info + 32, srv_id, (size_t)sid_len);
    memcpy(srv_info + 32 + sid_len, eph_pk, 32);
    if (atv_ed25519_verify(srv_sig, srv_info, 32 + (size_t)sid_len + 32, cred->atv_ltpk) != 0) {
        printf("[-] %s: Pair-Verify signature check failed for %s\n", ID, s->host);
        return -1;
    }

    /* M3: PV_Next */
    size_t cid_len = strlen(cred->client_id);
    uint8_t cli_info[32 + 40 + 32], cli_sig[64];
    memcpy(cli_info, eph_pk, 32);
    memcpy(cli_info + 32, cred->client_id, cid_len);
    memcpy(cli_info + 32 + cid_len, srv_pk, 32);
    atv_ed25519_sign(cli_sig, cli_info, 32 + cid_len + 32, cred->client_ltsk, cred->client_ltpk);

    tlv_init(&tlv);
    tlv_add(&tlv, TLV_IDENTIFIER, cred->client_id, cid_len);
    tlv_add(&tlv, TLV_SIGNATURE, cli_sig, 64);

    uint8_t enc_m3[512];
    size_t sub_len = tlv.len;
    if (sub_len + 16 > sizeof(enc_m3)) return -1;
    nonce_from_str(nonce, "PV-Msg03");
    atv_aead_seal(pv_key, nonce, NULL, 0, tlv.buf, sub_len, enc_m3, enc_m3 + sub_len);

    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 3);
    tlv_add(&tlv, TLV_ENCRYPTED_DATA, enc_m3, sub_len + 16);

    opack_init(&op);
    opack_dict_start(&op, 1);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    if (frame_send(s->fd, ATV_FRAME_PV_NEXT, op.buf, op.len) != 0) return -1;

    /* M4: PV_Next */
    if (frame_recv(s->fd, &ftype, rbuf, sizeof(rbuf), &rlen, RX_TIMEOUT_MS) != 0 ||
        ftype != ATV_FRAME_PV_NEXT) return -1;
    root = opack_parse(&doc, rbuf, rlen);
    pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) return -1;
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) return -1;
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 4) return -1;

    atv_hkdf_sha512(shared, 32, "", 0, "ClientEncrypt-main", 18, s->tx_key, 32);
    atv_hkdf_sha512(shared, 32, "", 0, "ServerEncrypt-main", 18, s->rx_key, 32);
    s->tx_ctr = 0;
    s->rx_ctr = 0;
    return 0;
}

static int sess_start_companion(atv_sess_t *s) {
    uint8_t rb[4];
    if (plg_random(rb, 4) != 0) memset(rb, 0x11, 4);
    s->local_sid = ((uint32_t)(rb[0] & 0x7F) << 24) | ((uint32_t)rb[1] << 16) |
                   ((uint32_t)rb[2] << 8) | rb[3];
    if (s->local_sid == 0) s->local_sid = 1;

    uint32_t xid = s->next_xid++;
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_sessionStart");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 2);
    opack_str(&op, "_srvT");
    opack_str(&op, "com.apple.tvremoteservices");
    opack_str(&op, "_sid");
    opack_int(&op, s->local_sid);

    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[2048];
    if (sess_send_opack_req(s, &op, xid, &doc, &root, rx_plain, sizeof(rx_plain)) != 0) return -1;

    int c_idx = opack_dict_get_idx(&doc, root, "_c");
    const opack_node_t *rsid = opack_dict_get(&doc, c_idx, "_sid");
    if (!rsid || rsid->type != OPACK_INT) return -1;
    uint32_t remote_sid = (uint32_t)rsid->ival;
    s->combined_sid = ((uint64_t)remote_sid << 32) | (uint64_t)s->local_sid;
    return 0;
}

static int sess_connect(const char *host, int cfg_port, atv_sess_t **out_sess) {
    atv_cred_t cred;
    if (cred_load(host, &cred) != 0) {
        printf("[-] %s: %s is not paired yet (run Pair with Apple TV first)\n", ID, host);
        return -1;
    }

    atv_sess_t *s = sess_get_slot(host);
    s->last_use_ms = plg_mono_ms();
    if (s->fd >= 0 && s->combined_sid != 0) {
        if (out_sess) *out_sess = s;
        return 0;
    }
    if (s->fail_until_ms && plg_mono_ms() < s->fail_until_ms) return -1;

    int port = resolve_target_port(host, cfg_port, 0);
    int fd = (port > 0) ? plg_tcp_connect(host, port, 2000) : -1;
    if (fd < 0 && cfg_port <= 0) {
        /* Apple TV may have rebooted onto a new ephemeral port: force fresh mDNS lookup */
        port = resolve_target_port(host, 0, 1);
        if (port > 0) fd = plg_tcp_connect(host, port, 2000);
    }
    if (fd < 0) {
        s->fail_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;
        return -1;
    }

    s->fd = fd;
    s->port = port;
    if (sess_pair_verify(s, &cred) != 0 || sess_start_companion(s) != 0) {
        sess_close(s);
        s->fail_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;
        return -1;
    }

    s->fail_until_ms = 0;
    wol_learn(s_data_dir, host);
    printf("[*] %s: connected to %s:%d\n", ID, host, port);
    if (out_sess) *out_sess = s;
    return 0;
}

/* =========================================================================
 * Companion Commands (_hidC, _launchApp, FetchAttentionState)
 * ========================================================================= */
static int send_hid_event(atv_sess_t *s, atv_hid_cmd_t cmd, int btn_state) {
    uint32_t xid = s->next_xid++;
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_hidC");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 3);
    opack_str(&op, "_hidC");
    opack_int(&op, (int64_t)cmd);
    opack_str(&op, "_hBtS");
    opack_int(&op, btn_state);
    opack_str(&op, "_sid");
    opack_int(&op, (int64_t)s->combined_sid);

    opack_doc_t doc;
    uint8_t rx_plain[1024];
    if (sess_send_opack_req(s, &op, xid, &doc, NULL, rx_plain, sizeof(rx_plain)) != 0) {
        sess_close(s);
        return -1;
    }
    return 0;
}

static int send_launch_app(atv_sess_t *s, const char *target, int is_url) {
    uint32_t xid = s->next_xid++;
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_launchApp");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 2);
    opack_str(&op, is_url ? "_urlS" : "_bundleID");
    opack_str(&op, target);
    opack_str(&op, "_sid");
    opack_int(&op, (int64_t)s->combined_sid);

    opack_doc_t doc;
    uint8_t rx_plain[1024];
    if (sess_send_opack_req(s, &op, xid, &doc, NULL, rx_plain, sizeof(rx_plain)) != 0) {
        sess_close(s);
        return -1;
    }
    return 0;
}

/* Query attention/power state: returns 1 (asleep), 2/3/4 (awake), or -1 on error. */
static int fetch_attention_state(atv_sess_t *s) {
    uint32_t xid = s->next_xid++;
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "FetchAttentionState");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 0);

    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[1024];
    if (sess_send_opack_req(s, &op, xid, &doc, &root, rx_plain, sizeof(rx_plain)) != 0) {
        sess_close(s);
        return -1;
    }
    int c_idx = opack_dict_get_idx(&doc, root, "_c");
    const opack_node_t *st = opack_dict_get(&doc, c_idx, "state");
    if (!st || st->type != OPACK_INT) return -1;
    return (int)st->ival;
}

/* =========================================================================
 * Pairing Flow (Pair-Setup M1..M6)
 * ========================================================================= */
static struct {
    int fd;
    char host[64];
    int port;
    uint8_t salt[32];
    size_t salt_len;
    uint8_t B[SRP_BYTES];
    size_t B_len;
    uint64_t until_ms;
} s_pair = { .fd = -1 };

static void pair_close(void) {
    if (s_pair.fd >= 0) {
        close(s_pair.fd);
        s_pair.fd = -1;
    }
    s_pair.until_ms = 0;
}

static void do_start_pair(const char *host, int cfg_port) {
    pair_close();
    if (!host || !host[0]) {
        plg_status(ID, 0, "start_pair", "error", "Apple TV IP address or host name is required.", "");
        return;
    }
    int port = resolve_target_port(host, cfg_port, cfg_port <= 0);
    if (port <= 0) {
        plg_status(ID, 0, "start_pair", "error",
                   "Could not find Apple TV Companion port via mDNS; enter Port manually or check network.", "");
        return;
    }
    int fd = plg_tcp_connect(host, port, 3000);
    if (fd < 0) {
        plg_status(ID, 0, "start_pair", "error", "Could not connect to Apple TV for pairing.", "");
        return;
    }

    tlv_buf_t tlv;
    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_METHOD, 0);
    tlv_add_u8(&tlv, TLV_STATE, 1);

    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 2);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    opack_str(&op, "_pwTy");
    opack_int(&op, 1);
    if (frame_send(fd, ATV_FRAME_PS_START, op.buf, op.len) != 0) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Failed to send Pair-Setup M1.", "");
        return;
    }

    uint8_t ftype = 0, rbuf[2048];
    size_t rlen = 0;
    if (frame_recv(fd, &ftype, rbuf, sizeof(rbuf), &rlen, 5000) != 0 || ftype != ATV_FRAME_PS_NEXT) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "No Pair-Setup M2 reply from Apple TV.", "");
        return;
    }

    opack_doc_t doc;
    int root = opack_parse(&doc, rbuf, rlen);
    const opack_node_t *pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Invalid Pair-Setup M2 payload.", "");
        return;
    }

    uint8_t err = 0, state = 0;
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Apple TV refused pairing (busy or backoff).", "");
        return;
    }
    int slen = tlv_get(pd->ptr, pd->len, TLV_SALT, s_pair.salt, sizeof(s_pair.salt));
    int blen = tlv_get(pd->ptr, pd->len, TLV_PUBLIC_KEY, s_pair.B, sizeof(s_pair.B));
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 2 || slen <= 0 || blen <= 0) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Incomplete Pair-Setup M2 response.", "");
        return;
    }

    s_pair.fd = fd;
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    s_pair.port = port;
    s_pair.salt_len = (size_t)slen;
    s_pair.B_len = (size_t)blen;
    s_pair.until_ms = plg_mono_ms() + PAIR_TIMEOUT_MS;
    plg_status(ID, 1, "start_pair", "pin", "Enter the 4-digit PIN shown on your Apple TV.", "");
}

static void do_finish_pair(const char *pin) {
    if (s_pair.fd < 0 || plg_mono_ms() > s_pair.until_ms) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Pairing session expired; start pairing again.", "");
        return;
    }
    if (!pin || !pin[0]) {
        plg_status(ID, 0, "finish_pair", "error", "PIN code is required.", "");
        return;
    }

    atv_srp_client_t srp;
    memset(&srp, 0, sizeof(srp));
    if (plg_random(srp.a_priv, sizeof(srp.a_priv)) != 0 ||
        atv_srp_client_step(&srp, s_pair.salt, s_pair.salt_len,
                            s_pair.B, s_pair.B_len, "Pair-Setup", pin) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "SRP computation failed.", "");
        return;
    }

    /* M3: PS_Next */
    tlv_buf_t tlv;
    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 3);
    tlv_add(&tlv, TLV_PUBLIC_KEY, srp.A, SRP_BYTES);
    tlv_add(&tlv, TLV_PROOF, srp.M1, 64);

    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 1);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    if (frame_send(s_pair.fd, ATV_FRAME_PS_NEXT, op.buf, op.len) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to send Pair-Setup M3.", "");
        return;
    }

    /* M4: PS_Next */
    uint8_t ftype = 0, rbuf[2048];
    size_t rlen = 0;
    if (frame_recv(s_pair.fd, &ftype, rbuf, sizeof(rbuf), &rlen, 5000) != 0 || ftype != ATV_FRAME_PS_NEXT) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "No Pair-Setup M4 reply from Apple TV.", "");
        return;
    }
    opack_doc_t doc;
    int root = opack_parse(&doc, rbuf, rlen);
    const opack_node_t *pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Invalid Pair-Setup M4 payload.", "");
        return;
    }
    uint8_t err = 0, state = 0, m2_srv[64];
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Invalid PIN code.", "");
        return;
    }
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 4 ||
        tlv_get(pd->ptr, pd->len, TLV_PROOF, m2_srv, 64) != 64 ||
        atv_ct_memcmp(m2_srv, srp.M2, 64) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Apple TV proof verification failed.", "");
        return;
    }

    /* M5: Exchange Ed25519 identity */
    atv_cred_t cred;
    memset(&cred, 0, sizeof(cred));
    make_uuid_str(cred.client_id);
    if (plg_random(cred.client_ltsk, 32) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "RNG failure.", "");
        return;
    }
    atv_ed25519_pubkey(cred.client_ltpk, cred.client_ltsk);

    uint8_t enc_key[32], sign_key[32], acc_sign_key[32];
    atv_hkdf_sha512(srp.K, 64, "Pair-Setup-Encrypt-Salt", 23,
                    "Pair-Setup-Encrypt-Info", 23, enc_key, 32);
    atv_hkdf_sha512(srp.K, 64, "Pair-Setup-Controller-Sign-Salt", 31,
                    "Pair-Setup-Controller-Sign-Info", 31, sign_key, 32);
    atv_hkdf_sha512(srp.K, 64, "Pair-Setup-Accessory-Sign-Salt", 30,
                    "Pair-Setup-Accessory-Sign-Info", 30, acc_sign_key, 32);

    size_t cid_len = strlen(cred.client_id);
    uint8_t dev_info[32 + 40 + 32], sig[64];
    memcpy(dev_info, sign_key, 32);
    memcpy(dev_info + 32, cred.client_id, cid_len);
    memcpy(dev_info + 32 + cid_len, cred.client_ltpk, 32);
    atv_ed25519_sign(sig, dev_info, 32 + cid_len + 32, cred.client_ltsk, cred.client_ltpk);

    tlv_init(&tlv);
    tlv_add(&tlv, TLV_IDENTIFIER, cred.client_id, cid_len);
    tlv_add(&tlv, TLV_PUBLIC_KEY, cred.client_ltpk, 32);
    tlv_add(&tlv, TLV_SIGNATURE, sig, 64);

    uint8_t nonce[12], enc_m5[512];
    size_t sub_len = tlv.len;
    if (sub_len + 16 > sizeof(enc_m5)) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Credential payload too large.", "");
        return;
    }
    nonce_from_str(nonce, "PS-Msg05");
    atv_aead_seal(enc_key, nonce, NULL, 0, tlv.buf, sub_len, enc_m5, enc_m5 + sub_len);

    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 5);
    tlv_add(&tlv, TLV_ENCRYPTED_DATA, enc_m5, sub_len + 16);

    opack_init(&op);
    opack_dict_start(&op, 1);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    if (frame_send(s_pair.fd, ATV_FRAME_PS_NEXT, op.buf, op.len) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to send Pair-Setup M5.", "");
        return;
    }

    /* M6: Receive accessory identity */
    if (frame_recv(s_pair.fd, &ftype, rbuf, sizeof(rbuf), &rlen, 5000) != 0 || ftype != ATV_FRAME_PS_NEXT) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "No Pair-Setup M6 reply from Apple TV.", "");
        return;
    }
    root = opack_parse(&doc, rbuf, rlen);
    pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Invalid Pair-Setup M6 payload.", "");
        return;
    }
    uint8_t enc_m6[512], sub_m6[512];
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Apple TV rejected credential exchange.", "");
        return;
    }
    int em6_len = tlv_get(pd->ptr, pd->len, TLV_ENCRYPTED_DATA, enc_m6, sizeof(enc_m6));
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 6 || em6_len < 16) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Incomplete Pair-Setup M6 response.", "");
        return;
    }

    nonce_from_str(nonce, "PS-Msg06");
    size_t pm6_len = (size_t)em6_len - 16;
    if (atv_aead_open(enc_key, nonce, NULL, 0, enc_m6, pm6_len, enc_m6 + pm6_len, sub_m6) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to decrypt Pair-Setup M6.", "");
        return;
    }

    int aid_len = tlv_get(sub_m6, pm6_len, TLV_IDENTIFIER, (uint8_t *)cred.atv_id, sizeof(cred.atv_id) - 1);
    uint8_t atv_sig[64];
    if (aid_len <= 0 || tlv_get(sub_m6, pm6_len, TLV_PUBLIC_KEY, cred.atv_ltpk, 32) != 32 ||
        tlv_get(sub_m6, pm6_len, TLV_SIGNATURE, atv_sig, 64) != 64) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Missing Apple TV credentials in M6.", "");
        return;
    }
    cred.atv_id[aid_len] = '\0';

    uint8_t acc_info[32 + 64 + 32];
    memcpy(acc_info, acc_sign_key, 32);
    memcpy(acc_info + 32, cred.atv_id, (size_t)aid_len);
    memcpy(acc_info + 32 + aid_len, cred.atv_ltpk, 32);
    if (atv_ed25519_verify(atv_sig, acc_info, 32 + (size_t)aid_len + 32, cred.atv_ltpk) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Apple TV signature verification failed.", "");
        return;
    }

    if (cred_save(s_pair.host, &cred) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to save pairing credentials.", "");
        return;
    }

    port_cache_set(s_pair.host, s_pair.port);
    sess_close(sess_find(s_pair.host));
    printf("[+] %s: paired with %s\n", ID, s_pair.host);
    pair_close();
    plg_status(ID, 1, "finish_pair", "done", "Paired with Apple TV.", "");
}

static int recv_poll_all(int sfd, char *buf, size_t sz, int timeout_ms) {
    struct pollfd pfds[1 + MAX_SESSIONS];
    int sess_map[1 + MAX_SESSIONS];
    pfds[0].fd = sfd;
    pfds[0].events = POLLIN;
    int nfds = 1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].used && s_sessions[i].fd >= 0) {
            pfds[nfds].fd = s_sessions[i].fd;
            pfds[nfds].events = POLLIN;
            sess_map[nfds] = i;
            nfds++;
        }
    }
    int pr = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (pr < 0) return errno == EINTR ? 0 : -1;
    if (pr == 0) return 0;

    for (int k = 1; k < nfds; k++) {
        if (pfds[k].revents & (POLLIN | POLLERR | POLLHUP)) {
            atv_sess_t *s = &s_sessions[sess_map[k]];
            uint8_t plain[2048];
            size_t plen = 0;
            if ((pfds[k].revents & (POLLERR | POLLHUP)) && !(pfds[k].revents & POLLIN)) {
                sess_close(s);
            } else if (enc_recv(s, plain, sizeof(plain), &plen, 200) < 0) {
                if (s_debug) printf("[d] %s: session closed by %s\n", ID, s->host);
                sess_close(s);
            }
        }
    }

    if (!(pfds[0].revents & POLLIN)) return 0;
    ssize_t n = recv(sfd, buf, sz - 1, 0);
    if (n < 0) return errno == EINTR ? 0 : -1;
    buf[n] = '\0';
    return 1;
}

/* =========================================================================
 * Main Daemon Loop
 * ========================================================================= */
int main(int argc, char **argv) {
    char sock_path[128];
    int sfd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (sfd < 0) return 1;

    s_debug = getenv("ATV_DEBUG") != NULL;
    s_data_dir = plg_data_dir(ID);
    sess_init_all();

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        int has_held = 0;
        for (int i = 0; i < MAX_SESSIONS; i++) {
            atv_sess_t *s = &s_sessions[i];
            if (!s->used || s->held_cmd == HID_UNKNOWN) continue;
            if (now - s->held_last_ms > PLG_HOLD_DEADLINE_MS) {
                atv_hid_cmd_t cmd = s->held_cmd;
                s->held_cmd = HID_UNKNOWN;
                if (s->fd >= 0) send_hid_event(s, cmd, COMP_BTN_UP);
            } else {
                has_held = 1;
            }
        }
        if (s_pair.fd >= 0 && now > s_pair.until_ms) pair_close();

        int rr = recv_poll_all(sfd, buf, sizeof(buf), has_held ? 100 : 1000);
        if (rr < 0) break;
        if (rr == 0) continue;

        plg_msg_t m;
        plg_parse(buf, &m);
        if (m.stale) continue;

        int cfg_port = (int)plg_json_int(buf, "port", 0);

        if (plg_streq(m.action, "finish_pair") || plg_streq(m.action, "pin")) {
            char pin[32] = {0};
            plg_json_str(buf, "pin", pin, sizeof(pin));
            if (!pin[0]) plg_json_str(buf, "value", pin, sizeof(pin));
            do_finish_pair(pin);
            continue;
        }
        if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "start") || plg_streq(m.command, "Pair")) {
            do_start_pair(m.host, cfg_port);
            continue;
        }

        if (!m.host[0]) continue;

        /* One-shot commands: power, connect/disconnect, apps */
        int is_conn = plg_streq(m.command, "Connect") || plg_streq(m.command, "Disconnect");
        int is_power = plg_streq(m.command, "PowerOn") || plg_streq(m.command, "PowerOff") ||
                       plg_streq(m.command, "PowerToggle") || plg_streq(m.command, "WakeOnLan");
        int is_app = plg_prefix(m.command, "app:") || plg_prefix(m.command, "launch:") ||
                     plg_prefix(m.command, "http://") || plg_prefix(m.command, "https://");

        if ((is_conn || is_power || is_app) && !plg_once(&m)) continue;

        if (plg_streq(m.command, "Disconnect")) {
            sess_close(sess_find(m.host));
            continue;
        }
        if (plg_streq(m.command, "Connect")) {
            atv_sess_t *s = NULL;
            sess_connect(m.host, cfg_port, &s);
            continue;
        }

        if (is_power) {
            char mac[32] = {0};
            plg_json_str(buf, "mac", mac, sizeof(mac));
            if (plg_streq(m.command, "WakeOnLan")) {
                wol_wake(s_data_dir, m.host, mac, "", 0);
                continue;
            }
            atv_sess_t *s = NULL;
            if (sess_connect(m.host, cfg_port, &s) == 0) {
                if (plg_streq(m.command, "PowerOn")) {
                    send_hid_event(s, HID_WAKE, COMP_BTN_DOWN);
                    send_hid_event(s, HID_WAKE, COMP_BTN_UP);
                } else if (plg_streq(m.command, "PowerOff")) {
                    send_hid_event(s, HID_SLEEP, COMP_BTN_DOWN);
                    send_hid_event(s, HID_SLEEP, COMP_BTN_UP);
                } else {
                    int att = fetch_attention_state(s);
                    atv_hid_cmd_t pcmd = (att == 1) ? HID_WAKE : HID_SLEEP;
                    send_hid_event(s, pcmd, COMP_BTN_DOWN);
                    send_hid_event(s, pcmd, COMP_BTN_UP);
                }
            } else if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "PowerToggle")) {
                if (wol_wake(s_data_dir, m.host, mac, "", 0) != 0) {
                    printf("[-] %s: %s unreachable and no MAC known for Wake-on-LAN\n", ID, m.host);
                }
            }
            continue;
        }

        if (is_app) {
            atv_sess_t *s = NULL;
            if (sess_connect(m.host, cfg_port, &s) != 0) continue;
            if (plg_prefix(m.command, "http://") || plg_prefix(m.command, "https://")) {
                send_launch_app(s, m.command, 1);
            } else {
                const char *arg = plg_prefix(m.command, "app:") ? m.command + 4 : m.command + 7;
                const char *bundle = atv_resolve_app(arg);
                if (bundle) send_launch_app(s, bundle, 0);
                else printf("[-] %s: unknown app '%s'\n", ID, arg);
            }
            continue;
        }

        atv_hid_cmd_t hcmd = atv_map_command(m.command);
        if (hcmd == HID_UNKNOWN) {
            printf("[-] %s: unknown command '%s'\n", ID, m.command);
            continue;
        }

        atv_sess_t *s = NULL;
        if (sess_connect(m.host, cfg_port, &s) != 0) continue;

        if (m.is_press) {
            if (s->held_cmd != HID_UNKNOWN && s->held_cmd != hcmd) {
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
            }
            s->held_cmd = hcmd;
            s->held_last_ms = plg_mono_ms();
            send_hid_event(s, hcmd, COMP_BTN_DOWN);
        } else if (m.is_repeat) {
            if (s->held_cmd != hcmd) {
                if (s->held_cmd != HID_UNKNOWN) send_hid_event(s, s->held_cmd, COMP_BTN_UP);
                s->held_cmd = hcmd;
                send_hid_event(s, hcmd, COMP_BTN_DOWN);
            }
            s->held_last_ms = plg_mono_ms();
        } else if (m.is_release) {
            if (s->held_cmd == hcmd) s->held_cmd = HID_UNKNOWN;
            send_hid_event(s, hcmd, COMP_BTN_UP);
        } else {
            if (s->held_cmd != HID_UNKNOWN) {
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
                s->held_cmd = HID_UNKNOWN;
            }
            if (send_hid_event(s, hcmd, COMP_BTN_DOWN) == 0) {
                send_hid_event(s, hcmd, COMP_BTN_UP);
            }
        }
    }

    pair_close();
    for (int i = 0; i < MAX_SESSIONS; i++) sess_close(&s_sessions[i]);
    close(sfd);
    unlink(sock_path);
    printf("[*] %s: stopped\n", ID);
    return 0;
}

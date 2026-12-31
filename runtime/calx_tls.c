/* TLS 1.3 servers, RFC 8446, behind std.net (CLX-374): the server's side of a connection that
 * `listen_tls` accepted or `start_tls` started, worked out from the bytes calx_net.c hands it, and
 * handed back as records to send and plaintext to read. Linked only into programs that make a
 * `Certificate`. calx_net.c reaches it through the ops at the start of each certificate, so a
 * program with sockets and no TLS links none of it.
 *
 * It's one implementation on every system, on the runtime's own primitives, which are
 * constant-time: X25519 from calx_ed25519.c, P-256's ECDH and ECDSA from calx_p256.c, AES-GCM and
 * ChaCha20-Poly1305 from calx_aead.c, and SHA-256, SHA-384 and their HMACs from calx_digest.c. The
 * key exchange is X25519 or secp256r1, the first of those the client sent a share for, or asked
 * for with a HelloRetryRequest when it sent a share for neither. The cipher suite is the first
 * the client lists of TLS_AES_128_GCM_SHA256, TLS_AES_256_GCM_SHA384 and
 * TLS_CHACHA20_POLY1305_SHA256. The certificate's key signs CertificateVerify with the one scheme
 * it has, which the client must offer: a P-256 key with ecdsa_secp256r1_sha256, an RSA key, of
 * 2048 to 4096 bits, with rsa_pss_rsae_sha256 (CLX-554), on calx_crypto.c's private operation,
 * and an Ed25519 key with ed25519, from calx_ed25519.c. There's no resumption, so no session
 * tickets, no 0-RTT, and no client certificates. A client that offers only TLS 1.2 or older gets
 * a protocol_version alert.
 *
 * Application data waits until the client's Finished has been checked, so nothing the program
 * writes goes before the handshake is done. The client's close_notify ends what it sends, not what
 * the server sends, as RFC 8446 6.1 has it. The client's keys are updated at each KeyUpdate it
 * sends, and the server's before its next record once one asked it to, however many did, and
 * after 2^24 records, as AES-GCM's limits ask. */
#include "calx_rt.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "calx_probe.h"

CX_COLD void cx_panic_text(const char* at, const char* message);

enum { CT_CCS = 20, CT_ALERT = 21, CT_HANDSHAKE = 22, CT_DATA = 23 };
enum {
    HS_CLIENT_HELLO = 1,
    HS_SERVER_HELLO = 2,
    HS_ENCRYPTED_EXTENSIONS = 8,
    HS_CERTIFICATE = 11,
    HS_CERTIFICATE_VERIFY = 15,
    HS_FINISHED = 20,
    HS_KEY_UPDATE = 24,
    HS_MESSAGE_HASH = 254
};
enum {
    AL_CLOSE_NOTIFY = 0,
    AL_UNEXPECTED_MESSAGE = 10,
    AL_BAD_RECORD_MAC = 20,
    AL_RECORD_OVERFLOW = 22,
    AL_HANDSHAKE_FAILURE = 40,
    AL_ILLEGAL_PARAMETER = 47,
    AL_DECODE_ERROR = 50,
    AL_DECRYPT_ERROR = 51,
    AL_PROTOCOL_VERSION = 70,
    AL_INTERNAL_ERROR = 80,
    AL_USER_CANCELED = 90,
    AL_MISSING_EXTENSION = 109,
    AL_NO_APPLICATION_PROTOCOL = 120
};
enum {
    EXT_SUPPORTED_GROUPS = 10,
    EXT_SIGNATURE_ALGORITHMS = 13,
    EXT_ALPN = 16,
    EXT_EARLY_DATA = 42,
    EXT_SUPPORTED_VERSIONS = 43,
    EXT_KEY_SHARE = 51
};
enum { GROUP_P256 = 0x0017, GROUP_X25519 = 0x001d };
enum { SIG_ECDSA_P256_SHA256 = 0x0403, SIG_RSA_PSS_RSAE_SHA256 = 0x0804, SIG_ED25519 = 0x0807, TLS13 = 0x0304 };
/* The kinds of key `cx_tls_cert_new` takes. */
enum { KEY_P256 = 1, KEY_RSA = 2, KEY_ED25519 = 3 };
enum { SHA256 = 2, SHA384 = 4 };

#define RECORD_MAX 16384           /* plaintext in a record, at most */
#define CIPHERTEXT_MAX (RECORD_MAX + 256)
#define HANDSHAKE_MAX 65536        /* the longest handshake message taken */
#define EARLY_SKIP_MAX (1 << 20)   /* bytes of 0-RTT data skipped, at most */
#define UPDATE_AFTER ((cx_u64)1 << 24) /* records sealed with one key before it's updated */

/* A cipher suite: its number, hash, the hash's length, the key's length, and whether it's
 * ChaCha20-Poly1305 rather than AES-GCM. */
typedef struct {
    cx_u16 id;
    int hash;
    cx_usize hlen, klen;
    int chacha;
} suite;

static const suite SUITES[] = {
    {0x1301, SHA256, 32, 16, 0},
    {0x1302, SHA384, 48, 32, 0},
    {0x1303, SHA256, 32, 32, 1},
};

/* What a ServerHello's random is in a HelloRetryRequest: SHA-256 of "HelloRetryRequest". */
static const cx_u8 RETRY_RANDOM[32] = {0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11, 0xBE, 0x1D, 0x8C,
                                       0x02, 0x1E, 0x65, 0xB8, 0x91, 0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB,
                                       0x8C, 0x5E, 0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C};

/* A certificate chain and its key: the Certificate message it's sent as, whole, the first
 * certificate's private key, and the scheme it signs with. */
typedef struct {
    const cx_tls_ops_t* ops; /* first, as calx_net.c reads it */
    cx_u8* message;
    cx_usize message_len;
    cx_u16 scheme;
    cx_u32 rsa_bits; /* the RSA modulus's bits */
    cx_u8 key[32]; /* P-256's private number, or Ed25519's seed */
    cx_u8 ed_public[32]; /* Ed25519's public key */
    cx_u8 rsa[CX_RSA_CTX]; /* an RSA key pair, as calx_crypto.c keeps it */
} cert;

/* One direction's keys: the traffic secret they're from, the AEAD's key and IV, and the next
 * record's number. `on` once records that way are encrypted. */
typedef struct {
    cx_u8 secret[48];
    cx_u8 key[32];
    cx_u8 iv[12];
    cx_u64 seq;
    int on;
    cx_u8 gcm[CX_GCM_CTX];
} direction;

/* Waiting for the ClientHello, for the second one after a HelloRetryRequest, for the client's
 * Finished, then open; closed once either side has closed or it failed. */
enum { ST_HELLO, ST_HELLO_AGAIN, ST_FINISHED, ST_OPEN, ST_CLOSED };

typedef struct {
    const cert* cert;
    int state;
    const suite* suite;
    cx_u16 group;  /* the group a HelloRetryRequest asked for */
    int finished;  /* the server sent its last record: a fatal alert or close_notify */
    int compat;    /* the client sent a legacy session id, so a change_cipher_spec follows the hello */
    int ccs_sent;
    int early;     /* the client offered 0-RTT data, which is skipped */
    cx_usize early_skipped;
    int peer_closed;    /* the client sent close_notify: what it sends after is ignored */
    int update_pending; /* the client asked for a KeyUpdate, which goes before the next record */
    cx_u8 session_id[32]; /* the first ClientHello's legacy session id, which the second repeats */
    cx_usize session_id_len;
    cx_u8 transcript[CX_DIGEST_CTX];
    cx_u8 client_app[48]; /* the client's application traffic secret, once its Finished is checked */
    cx_u8 expected[48];   /* the client's Finished */
    direction rd, wr;
    cx_tls_buf rx; /* bytes from the socket that aren't a whole record yet */
    cx_tls_buf hs; /* handshake bytes that aren't a whole message yet */
    cx_u8* alpn;   /* the protocols the server offers, as ALPN lists them */
    cx_usize alpn_len;
    cx_u8 chosen[256]; /* the protocol chosen, `chosen_len` bytes */
    cx_usize chosen_len;
} conn;

/* A record's plaintext, opened or about to be sealed. Each poller is one thread's at a time, and
 * nothing here calls back out, so one per thread does. */
static _Thread_local cx_u8 scratch[CIPHERTEXT_MAX];

static void wipe(void* p, cx_usize n) {
    volatile cx_u8* v = (volatile cx_u8*)p;
    while (n--) *v++ = 0;
}

static CX_COLD void out_of_memory(void) { cx_panic_text("<memory>", "out of memory"); }

/* Room for `n` more bytes at the end of `b`, which the caller fills and counts. */
static cx_u8* reserve(cx_tls_buf* b, cx_usize n) {
    if (b->at && b->at == b->len) b->at = b->len = 0;
    /* As buf_append in calx_net.c does: a queue that's never empty makes room of what has gone. */
    if (b->at >= 65536 && b->at >= b->len - b->at) {
        memmove(b->p, b->p + b->at, b->len - b->at);
        b->len -= b->at;
        b->at = 0;
    }
    if (b->len + n > b->cap) {
        cx_usize c = b->cap ? b->cap : 256;
        while (c < b->len + n) c *= 2;
        cx_u8* q = (cx_u8*)realloc(b->p, c);
        if (!q) out_of_memory();
        b->p = q;
        b->cap = c;
    }
    return b->p + b->len;
}

static void put(cx_tls_buf* b, const cx_u8* p, cx_usize n) {
    if (!n) return;
    memcpy(reserve(b, n), p, n);
    b->len += n;
}

/* Drops the bytes before `at`, once they're a good part of what's held. */
static void compact(cx_tls_buf* b) {
    if (b->at == b->len) {
        b->at = b->len = 0;
    } else if (b->at > 4096 && b->at * 2 > b->len) {
        memmove(b->p, b->p + b->at, b->len - b->at);
        b->len -= b->at;
        b->at = 0;
    }
}

static void drop(cx_tls_buf* b) {
    if (b->p) wipe(b->p, b->cap);
    free(b->p);
    memset(b, 0, sizeof *b);
}

/* --- hashes and the key schedule ----------------------------------------------------------- */

static void hash(int kind, const cx_u8* p, cx_usize n, cx_u8* out) {
    cx_u8 ctx[CX_DIGEST_CTX];
    cx_digest_start(ctx, (cx_u32)kind);
    if (n) cx_digest_add(ctx, p, n);
    cx_digest_finish(ctx, out);
}

/* HMAC, RFC 2104, of a and then b, under `key`, which is never longer than a block here. */
static void hmac(const suite* s, const cx_u8* key, cx_usize klen, const cx_u8* a, cx_usize alen, const cx_u8* b,
                 cx_usize blen, cx_u8* out) {
    cx_usize block = s->hash == SHA384 ? 128 : 64;
    cx_u8 k[128], pad[128], inner[48], ctx[CX_DIGEST_CTX];
    memset(k, 0, sizeof k);
    memcpy(k, key, klen);
    for (cx_usize i = 0; i < block; i++) pad[i] = k[i] ^ 0x36;
    cx_digest_start(ctx, (cx_u32)s->hash);
    cx_digest_add(ctx, pad, block);
    if (alen) cx_digest_add(ctx, a, alen);
    if (blen) cx_digest_add(ctx, b, blen);
    cx_digest_finish(ctx, inner);
    for (cx_usize i = 0; i < block; i++) pad[i] = k[i] ^ 0x5c;
    cx_digest_start(ctx, (cx_u32)s->hash);
    cx_digest_add(ctx, pad, block);
    cx_digest_add(ctx, inner, s->hlen);
    cx_digest_finish(ctx, out);
    wipe(k, sizeof k);
    wipe(pad, sizeof pad);
    wipe(inner, sizeof inner);
}

/* HKDF-Expand-Label, RFC 8446 7.1, for at most a hash's length, which is all TLS asks of it:
 * HKDF-Expand's first block, HMAC(secret, info || 1). */
static void expand_label(const suite* s, const cx_u8* secret, const char* label, const cx_u8* ctx, cx_usize ctx_len,
                         cx_u8* out, cx_usize len) {
    cx_u8 info[2 + 1 + 255 + 1 + 64], t[48];
    cx_usize ll = strlen(label), at = 0;
    info[at++] = (cx_u8)(len >> 8);
    info[at++] = (cx_u8)len;
    info[at++] = (cx_u8)(6 + ll);
    memcpy(info + at, "tls13 ", 6);
    at += 6;
    memcpy(info + at, label, ll);
    at += ll;
    info[at++] = (cx_u8)ctx_len;
    if (ctx_len) memcpy(info + at, ctx, ctx_len);
    at += ctx_len;
    static const cx_u8 one = 1;
    hmac(s, secret, s->hlen, info, at, &one, 1, t);
    memcpy(out, t, len);
    wipe(t, sizeof t);
}

/* The transcript's hash so far. */
static void transcript_hash(const conn* c, cx_u8* out) {
    cx_u8 ctx[CX_DIGEST_CTX];
    memcpy(ctx, c->transcript, sizeof ctx);
    cx_digest_finish(ctx, out);
}

/* A direction's keys from its traffic secret, RFC 8446 7.3. */
static void set_keys(const suite* s, direction* d, const cx_u8* secret) {
    if (d->secret != secret) memcpy(d->secret, secret, s->hlen);
    expand_label(s, d->secret, "key", NULL, 0, d->key, s->klen);
    expand_label(s, d->secret, "iv", NULL, 0, d->iv, 12);
    if (!s->chacha) cx_gcm_start(d->gcm, d->key, s->klen);
    d->seq = 0;
    d->on = 1;
}

/* The next traffic secret, after a KeyUpdate. */
static void update_keys(const suite* s, direction* d) {
    cx_u8 next[48];
    expand_label(s, d->secret, "traffic upd", NULL, 0, next, s->hlen);
    memcpy(d->secret, next, s->hlen);
    wipe(next, sizeof next);
    set_keys(s, d, d->secret);
}

/* --- records ------------------------------------------------------------------------------- */

static void record_nonce(const direction* d, cx_u8 nonce[12]) {
    memcpy(nonce, d->iv, 12);
    for (int i = 0; i < 8; i++) nonce[11 - i] ^= (cx_u8)(d->seq >> (8 * i));
}

/* A record of `type` holding `n` bytes, at most RECORD_MAX, sealed with the server's keys, or as
 * it is before there are any. */
static void record(conn* c, int type, const cx_u8* p, cx_usize n, cx_tls_buf* wire) {
    if (!c->wr.on) {
        cx_u8* h = reserve(wire, 5 + n);
        h[0] = (cx_u8)type;
        h[1] = 3;
        h[2] = 3;
        h[3] = (cx_u8)(n >> 8);
        h[4] = (cx_u8)n;
        memcpy(h + 5, p, n);
        wire->len += 5 + n;
        return;
    }
    cx_usize sealed = n + 1 + 16;
    cx_u8* h = reserve(wire, 5 + sealed);
    h[0] = CT_DATA;
    h[1] = 3;
    h[2] = 3;
    h[3] = (cx_u8)(sealed >> 8);
    h[4] = (cx_u8)sealed;
    memcpy(scratch, p, n);
    scratch[n] = (cx_u8)type;
    cx_u8 nonce[12];
    record_nonce(&c->wr, nonce);
    if (c->suite->chacha) {
        cx_aead_chacha_seal(c->wr.key, nonce, 12, scratch, n + 1, h, 5, h + 5);
    } else {
        cx_gcm_seal(c->wr.gcm, nonce, 12, scratch, n + 1, h, 5, h + 5);
    }
    wire->len += 5 + sealed;
    c->wr.seq++;
}

/* `n` bytes of `type` as records, each as full as it can be. */
static void records(conn* c, int type, const cx_u8* p, cx_usize n, cx_tls_buf* wire) {
    while (n) {
        cx_usize part = n > RECORD_MAX ? RECORD_MAX : n;
        record(c, type, p, part, wire);
        p += part;
        n -= part;
    }
}

/* Sends an alert that ends the connection, and says it failed. */
static cx_i32 fail(conn* c, int alert, cx_tls_buf* wire) {
    if (!c->finished) {
        cx_u8 a[2] = {2, (cx_u8)alert};
        record(c, CT_ALERT, a, 2, wire);
        c->finished = 1;
    }
    c->state = ST_CLOSED;
    return CX_TLS_FAIL;
}

/* --- reading what the client sends --------------------------------------------------------- */

typedef struct {
    const cx_u8* p;
    cx_usize n;
    int bad; /* something read ran past the end */
} reader;

static cx_u32 rd_int(reader* r, int bytes) {
    if (r->n < (cx_usize)bytes) {
        r->bad = 1;
        r->n = 0;
        return 0;
    }
    cx_u32 v = 0;
    for (int i = 0; i < bytes; i++) v = v << 8 | r->p[i];
    r->p += bytes;
    r->n -= (cx_usize)bytes;
    return v;
}

/* A vector whose length is in `bytes` bytes, as a reader of its own. */
static reader rd_vec(reader* r, int bytes) {
    reader v = {NULL, 0, 0};
    cx_usize len = rd_int(r, bytes);
    if (r->bad || r->n < len) {
        r->bad = 1;
        r->n = 0;
        v.bad = 1;
        return v;
    }
    v.p = r->p;
    v.n = len;
    r->p += len;
    r->n -= len;
    return v;
}

/* --- writing handshake messages ------------------------------------------------------------ */

static void put8(cx_tls_buf* b, cx_u32 v) {
    cx_u8 x = (cx_u8)v;
    put(b, &x, 1);
}

static void put16(cx_tls_buf* b, cx_u32 v) {
    cx_u8 x[2] = {(cx_u8)(v >> 8), (cx_u8)v};
    put(b, x, 2);
}

/* Starts a length of `bytes` bytes, which `end_len` fills in once what it covers is written. */
static cx_usize start_len(cx_tls_buf* b, int bytes) {
    cx_usize at = b->len;
    memset(reserve(b, (cx_usize)bytes), 0, (cx_usize)bytes);
    b->len += (cx_usize)bytes;
    return at;
}

static void end_len(cx_tls_buf* b, cx_usize at, int bytes) {
    cx_usize len = b->len - at - (cx_usize)bytes;
    for (int i = 0; i < bytes; i++) b->p[at + (cx_usize)i] = (cx_u8)(len >> (8 * (bytes - 1 - i)));
}

/* --- the handshake ------------------------------------------------------------------------- */

/* What a ClientHello offers that the server looks at. */
typedef struct {
    reader session_id;
    reader suites;
    int tls13;
    int has_versions, has_groups, has_shares, has_sigs, has_alpn;
    reader sigs; /* the signature schemes it takes, 2 bytes each */
    int groups_x25519, groups_p256;
    reader x25519, p256; /* the client's shares, if it sent them */
    reader alpn;
    int early;
} hello;

static int read_hello(reader* r, hello* h) {
    memset(h, 0, sizeof *h);
    rd_int(r, 2); /* legacy_version, which a TLS 1.3 client sets to 1.2 */
    if (r->n < 32) return AL_DECODE_ERROR;
    r->p += 32; /* random */
    r->n -= 32;
    h->session_id = rd_vec(r, 1);
    h->suites = rd_vec(r, 2);
    reader comp = rd_vec(r, 1);
    if (r->bad || h->session_id.n > 32 || h->suites.n < 2 || h->suites.n % 2) return AL_DECODE_ERROR;
    if (comp.n != 1 || comp.p[0] != 0) return AL_ILLEGAL_PARAMETER;
    if (!r->n) return AL_PROTOCOL_VERSION; /* no extensions: TLS 1.2 or older */
    reader exts = rd_vec(r, 2);
    if (r->bad || r->n) return AL_DECODE_ERROR;
    while (exts.n) {
        cx_u32 type = rd_int(&exts, 2);
        reader e = rd_vec(&exts, 2);
        if (exts.bad) return AL_DECODE_ERROR;
        switch (type) {
            case EXT_SUPPORTED_VERSIONS: {
                if (h->has_versions) return AL_ILLEGAL_PARAMETER;
                h->has_versions = 1;
                reader v = rd_vec(&e, 1);
                if (e.bad || e.n || v.n < 2 || v.n % 2) return AL_DECODE_ERROR;
                while (v.n) h->tls13 |= rd_int(&v, 2) == TLS13;
                break;
            }
            case EXT_SUPPORTED_GROUPS: {
                if (h->has_groups) return AL_ILLEGAL_PARAMETER;
                h->has_groups = 1;
                reader g = rd_vec(&e, 2);
                if (e.bad || e.n || g.n < 2 || g.n % 2) return AL_DECODE_ERROR;
                while (g.n) {
                    cx_u32 group = rd_int(&g, 2);
                    h->groups_x25519 |= group == GROUP_X25519;
                    h->groups_p256 |= group == GROUP_P256;
                }
                break;
            }
            case EXT_KEY_SHARE: {
                if (h->has_shares) return AL_ILLEGAL_PARAMETER;
                h->has_shares = 1;
                reader shares = rd_vec(&e, 2);
                if (e.bad || e.n) return AL_DECODE_ERROR;
                while (shares.n) {
                    cx_u32 group = rd_int(&shares, 2);
                    reader key = rd_vec(&shares, 2);
                    if (shares.bad || !key.n) return AL_DECODE_ERROR;
                    reader* mine = group == GROUP_X25519 ? &h->x25519 : group == GROUP_P256 ? &h->p256 : NULL;
                    if (!mine) continue;
                    if (mine->p) return AL_ILLEGAL_PARAMETER; /* two shares for one group */
                    *mine = key;
                }
                break;
            }
            case EXT_SIGNATURE_ALGORITHMS: {
                if (h->has_sigs) return AL_ILLEGAL_PARAMETER;
                h->has_sigs = 1;
                h->sigs = rd_vec(&e, 2);
                if (e.bad || e.n || h->sigs.n < 2 || h->sigs.n % 2) return AL_DECODE_ERROR;
                break;
            }
            case EXT_ALPN: {
                if (h->has_alpn) return AL_ILLEGAL_PARAMETER;
                h->has_alpn = 1;
                h->alpn = rd_vec(&e, 2);
                if (e.bad || e.n || h->alpn.n < 2) return AL_DECODE_ERROR;
                /* Each name is at least a byte. */
                reader names = h->alpn;
                while (names.n) {
                    reader name = rd_vec(&names, 1);
                    if (names.bad || !name.n) return AL_DECODE_ERROR;
                }
                break;
            }
            case EXT_EARLY_DATA: h->early = 1; break;
            default: break;
        }
    }
    return 0;
}

/* Whether the client takes signatures of the scheme. */
static int offers_scheme(const hello* h, cx_u16 scheme) {
    for (cx_usize i = 0; i + 1 < h->sigs.n; i += 2) {
        if ((cx_u16)(h->sigs.p[i] << 8 | h->sigs.p[i + 1]) == scheme) return 1;
    }
    return 0;
}

static int offers_suite(const hello* h, cx_u16 id) {
    for (cx_usize i = 0; i + 1 < h->suites.n; i += 2) {
        if ((cx_u16)(h->suites.p[i] << 8 | h->suites.p[i + 1]) == id) return 1;
    }
    return 0;
}

/* The first suite the client lists that the server has. */
static const suite* pick_suite(const hello* h) {
    for (cx_usize i = 0; i + 1 < h->suites.n; i += 2) {
        cx_u16 id = (cx_u16)(h->suites.p[i] << 8 | h->suites.p[i + 1]);
        for (cx_usize j = 0; j < sizeof SUITES / sizeof SUITES[0]; j++) {
            if (SUITES[j].id == id) return &SUITES[j];
        }
    }
    return NULL;
}

/* The first of the server's protocols that the client offers too, into `chosen`; 0 if none is. */
static int pick_protocol(conn* c, const hello* h) {
    reader mine = {c->alpn, c->alpn_len, 0};
    while (mine.n) {
        reader want = rd_vec(&mine, 1);
        reader theirs = h->alpn;
        while (theirs.n) {
            reader name = rd_vec(&theirs, 1);
            if (name.n == want.n && memcmp(name.p, want.p, want.n) == 0) {
                memcpy(c->chosen, want.p, want.n);
                c->chosen_len = want.n;
                return 1;
            }
        }
    }
    return 0;
}

/* A handshake message's type and length, which `end_len` finishes. */
static cx_usize start_message(cx_tls_buf* b, int type) {
    put8(b, (cx_u32)type);
    return start_len(b, 3);
}

/* The handshake messages in `m` onto the transcript and out as records, and `m` emptied. */
static void send_messages(conn* c, cx_tls_buf* m, cx_tls_buf* wire) {
    cx_digest_add(c->transcript, m->p, m->len);
    records(c, CT_HANDSHAKE, m->p, m->len, wire);
    m->len = m->at = 0;
}

static void send_ccs(conn* c, cx_tls_buf* wire) {
    if (!c->compat || c->ccs_sent) return;
    static const cx_u8 ccs[6] = {CT_CCS, 3, 3, 0, 1, 1};
    put(wire, ccs, sizeof ccs);
    c->ccs_sent = 1;
}

/* A ServerHello, or a HelloRetryRequest, which is one with a random of its own and the group it
 * asks for in place of a share. */
static void server_hello(conn* c, const hello* h, const cx_u8* random, cx_u16 group, const cx_u8* share,
                         cx_usize share_len, cx_tls_buf* m) {
    cx_usize msg = start_message(m, HS_SERVER_HELLO);
    put16(m, 0x0303);
    put(m, random, 32);
    put8(m, (cx_u32)h->session_id.n);
    put(m, h->session_id.p, h->session_id.n);
    put16(m, c->suite->id);
    put8(m, 0);
    cx_usize exts = start_len(m, 2);
    put16(m, EXT_SUPPORTED_VERSIONS);
    put16(m, 2);
    put16(m, TLS13);
    put16(m, EXT_KEY_SHARE);
    if (share) {
        put16(m, (cx_u32)(4 + share_len));
        put16(m, group);
        put16(m, (cx_u32)share_len);
        put(m, share, share_len);
    } else {
        put16(m, 2);
        put16(m, group);
    }
    end_len(m, exts, 2);
    end_len(m, msg, 3);
}

/* r and s, 32 bytes each, as ECDSA-Sig-Value's DER. */
static cx_usize der_int(cx_u8* out, const cx_u8* v) {
    cx_usize skip = 0;
    while (skip < 31 && v[skip] == 0) skip++;
    cx_usize len = 32 - skip, pad = v[skip] >> 7, at = 0;
    out[at++] = 0x02;
    out[at++] = (cx_u8)(len + pad);
    if (pad) out[at++] = 0;
    memcpy(out + at, v + skip, len);
    return at + len;
}

static cx_usize ecdsa_der(const cx_u8 rs[64], cx_u8 out[72]) {
    cx_usize at = 2;
    at += der_int(out + at, rs);
    at += der_int(out + at, rs + 32);
    out[0] = 0x30;
    out[1] = (cx_u8)(at - 2);
    return at;
}

/* rsa_pss_rsae_sha256's signature of `msg` with the certificate's RSA key, RFC 8446 4.2.3:
 * RFC 8017 8.1.1's RSASSA-PSS, with SHA-256 for the hash and for MGF1, a random salt as long as
 * the hash, and the message encoded as 9.1.1's EMSA-PSS-ENCODE has it, then the private operation
 * on it. Writes the modulus's bytes to `out` and returns their number, or 0 if the private
 * operation's check failed. */
static cx_usize pss_sign(const cert* k, const cx_u8* msg, cx_usize len, cx_u8* out) {
    enum { HLEN = 32 };
    cx_usize size = (k->rsa_bits + 7) / 8;
    cx_u32 em_bits = k->rsa_bits - 1;
    cx_usize em_len = (em_bits + 7) / 8; /* the modulus's bytes, or one fewer when its bits are 8k + 1 */
    cx_usize db_len = em_len - HLEN - 1;
    /* M' = 8 zeros, the message's hash and the salt; H is its hash. */
    cx_u8 prime[8 + 2 * HLEN], h[HLEN];
    memset(prime, 0, 8);
    hash(SHA256, msg, len, prime + 8);
    cx_crypto_random(prime + 8 + HLEN, HLEN);
    hash(SHA256, prime, sizeof prime, h);
    /* DB = zeros, 1 and the salt, masked with MGF1(H): SHA-256 of H and a counter, joined. */
    cx_u8 em[512];
    memset(em, 0, sizeof em);
    cx_u8* db = em + (size - em_len); /* a 0 first if EM is a byte shorter than the modulus */
    db[db_len - HLEN - 1] = 1;
    memcpy(db + db_len - HLEN, prime + 8 + HLEN, HLEN);
    for (cx_u32 counter = 0; counter * HLEN < db_len; counter++) {
        cx_u8 seed[HLEN + 4], mask[HLEN];
        memcpy(seed, h, HLEN);
        seed[HLEN] = (cx_u8)(counter >> 24);
        seed[HLEN + 1] = (cx_u8)(counter >> 16);
        seed[HLEN + 2] = (cx_u8)(counter >> 8);
        seed[HLEN + 3] = (cx_u8)counter;
        hash(SHA256, seed, sizeof seed, mask);
        for (cx_usize i = 0; i < HLEN && counter * HLEN + i < db_len; i++) db[counter * HLEN + i] ^= mask[i];
    }
    /* The bits above em_bits are 0, so EM is below the modulus. */
    db[0] &= (cx_u8)(0xFF >> (8 * em_len - em_bits));
    memcpy(db + db_len, h, HLEN);
    db[db_len + HLEN] = 0xBC;
    cx_bool ok = cx_rsa_private_op(k->rsa, em, size, out);
    wipe(prime, sizeof prime);
    return ok ? size : 0;
}

/* The ClientHello, the first or the one after a HelloRetryRequest: the server's whole flight in
 * answer, ServerHello to Finished, or a HelloRetryRequest. */
static cx_i32 client_hello(conn* c, const cx_u8* msg, cx_usize len, cx_tls_buf* wire) {
    hello h;
    reader r = {msg + 4, len - 4, 0};
    int alert = read_hello(&r, &h);
    if (alert) return fail(c, alert, wire);
    if (!h.tls13) return fail(c, AL_PROTOCOL_VERSION, wire);
    int again = c->state == ST_HELLO_AGAIN;
    if (!again) {
        c->suite = pick_suite(&h);
        if (!c->suite) return fail(c, AL_HANDSHAKE_FAILURE, wire);
        c->compat = h.session_id.n != 0;
        memcpy(c->session_id, h.session_id.p, h.session_id.n);
        c->session_id_len = h.session_id.n;
        c->early = h.early;
        cx_digest_start(c->transcript, (cx_u32)c->suite->hash);
    } else if (!offers_suite(&h, c->suite->id) || h.early || h.session_id.n != c->session_id_len ||
               memcmp(h.session_id.p, c->session_id, c->session_id_len) != 0) {
        return fail(c, AL_ILLEGAL_PARAMETER, wire);
    } else {
        /* The 0-RTT data the first hello was sent with came before this one, and no more follows. */
        c->early = 0;
    }
    if (!h.has_sigs) return fail(c, AL_MISSING_EXTENSION, wire);
    /* RFC 8446 4.4.3: CertificateVerify's scheme is one the client offered, and the key has one. */
    if (!offers_scheme(&h, c->cert->scheme)) return fail(c, AL_HANDSHAKE_FAILURE, wire);
    if (!h.has_groups || !h.has_shares) return fail(c, AL_MISSING_EXTENSION, wire);
    c->chosen_len = 0;
    if (c->alpn_len && h.has_alpn && !pick_protocol(c, &h)) return fail(c, AL_NO_APPLICATION_PROTOCOL, wire);

    cx_u16 group;
    if (again) {
        group = c->group;
        if (!(group == GROUP_X25519 ? h.x25519.p : h.p256.p)) return fail(c, AL_ILLEGAL_PARAMETER, wire);
    } else if (h.x25519.p) {
        group = GROUP_X25519;
    } else if (h.p256.p) {
        group = GROUP_P256;
    } else {
        /* No share the server can use: ask again for one of the groups it can. */
        if (!h.groups_x25519 && !h.groups_p256) return fail(c, AL_HANDSHAKE_FAILURE, wire);
        c->group = h.groups_x25519 ? GROUP_X25519 : GROUP_P256;
        cx_u8 first[48], wrapped[4 + 48];
        cx_digest_add(c->transcript, msg, len);
        transcript_hash(c, first);
        /* The transcript starts again from a message_hash of the first ClientHello. */
        wrapped[0] = HS_MESSAGE_HASH;
        wrapped[1] = wrapped[2] = 0;
        wrapped[3] = (cx_u8)c->suite->hlen;
        memcpy(wrapped + 4, first, c->suite->hlen);
        cx_digest_start(c->transcript, (cx_u32)c->suite->hash);
        cx_digest_add(c->transcript, wrapped, 4 + c->suite->hlen);
        cx_tls_buf m = {0};
        server_hello(c, &h, RETRY_RANDOM, c->group, NULL, 0, &m);
        send_messages(c, &m, wire);
        drop(&m);
        send_ccs(c, wire);
        c->state = ST_HELLO_AGAIN;
        return CX_TLS_GO;
    }

    /* The key exchange. */
    cx_u8 secret[32], share[65], shared[32];
    cx_usize share_len;
    if (group == GROUP_X25519) {
        if (h.x25519.n != 32) return fail(c, AL_ILLEGAL_PARAMETER, wire);
        cx_crypto_random(secret, 32);
        cx_x25519_public(secret, share);
        share_len = 32;
        int ok = cx_x25519(secret, h.x25519.p, shared);
        wipe(secret, sizeof secret);
        if (!ok) {
            wipe(shared, sizeof shared);
            return fail(c, AL_ILLEGAL_PARAMETER, wire);
        }
    } else {
        if (h.p256.n != 65 || h.p256.p[0] != 4) return fail(c, AL_ILLEGAL_PARAMETER, wire);
        do cx_crypto_random(secret, 32);
        while (!cx_p256_scalar_check(secret));
        share[0] = 4;
        cx_p256_public(secret, share + 1);
        share_len = 65;
        int ok = cx_p256_ecdh(secret, h.p256.p + 1, shared);
        wipe(secret, sizeof secret);
        if (!ok) {
            wipe(shared, sizeof shared);
            return fail(c, AL_ILLEGAL_PARAMETER, wire);
        }
    }
    cx_digest_add(c->transcript, msg, len);

    const suite* s = c->suite;
    cx_usize hl = s->hlen;
    cx_u8 random[32], zero[48], empty[48], early[48], derived[48], hs[48], master[48], th[48];
    cx_u8 c_hs[48], s_hs[48], s_ap[48], fk[48];
    memset(zero, 0, sizeof zero);
    cx_tls_buf m = {0};
    cx_crypto_random(random, 32);
    server_hello(c, &h, random, group, share, share_len, &m);
    send_messages(c, &m, wire);
    send_ccs(c, wire);

    /* RFC 8446 7.1: the early secret from nothing, the handshake secret from the shared one,
     * and its traffic secrets from the hellos. */
    hash(s->hash, NULL, 0, empty);
    hmac(s, zero, hl, zero, hl, NULL, 0, early);
    expand_label(s, early, "derived", empty, hl, derived, hl);
    hmac(s, derived, hl, shared, 32, NULL, 0, hs);
    wipe(shared, sizeof shared);
    transcript_hash(c, th);
    expand_label(s, hs, "c hs traffic", th, hl, c_hs, hl);
    expand_label(s, hs, "s hs traffic", th, hl, s_hs, hl);
    expand_label(s, hs, "derived", empty, hl, derived, hl);
    hmac(s, derived, hl, zero, hl, NULL, 0, master);
    set_keys(s, &c->wr, s_hs);
    set_keys(s, &c->rd, c_hs);

    /* EncryptedExtensions, with the protocol chosen if one was. */
    cx_usize msg_at = start_message(&m, HS_ENCRYPTED_EXTENSIONS);
    cx_usize exts = start_len(&m, 2);
    if (c->chosen_len) {
        put16(&m, EXT_ALPN);
        put16(&m, (cx_u32)(3 + c->chosen_len));
        put16(&m, (cx_u32)(1 + c->chosen_len));
        put8(&m, (cx_u32)c->chosen_len);
        put(&m, c->chosen, c->chosen_len);
    }
    end_len(&m, exts, 2);
    end_len(&m, msg_at, 3);
    put(&m, c->cert->message, c->cert->message_len);
    cx_digest_add(c->transcript, m.p, m.len);

    /* CertificateVerify: the key signs 64 spaces, the context string, a 0 and the transcript's
     * hash. */
    const cert* k = c->cert;
    cx_u8 content[64 + 33 + 1 + 48], rs[64], sig[512];
    memset(content, 0x20, 64);
    memcpy(content + 64, "TLS 1.3, server CertificateVerify", 33);
    content[97] = 0;
    transcript_hash(c, th);
    memcpy(content + 98, th, hl);
    cx_usize sig_len;
    if (k->scheme == SIG_ECDSA_P256_SHA256) {
        cx_p256_sign(k->key, content, 98 + hl, rs);
        sig_len = ecdsa_der(rs, sig);
    } else if (k->scheme == SIG_ED25519) {
        cx_ed25519_sign(k->key, k->ed_public, content, 98 + hl, sig);
        sig_len = 64;
    } else {
        sig_len = pss_sign(k, content, 98 + hl, sig);
        if (!sig_len) {
            drop(&m);
            return fail(c, AL_INTERNAL_ERROR, wire);
        }
    }
    cx_usize verify_at = m.len;
    msg_at = start_message(&m, HS_CERTIFICATE_VERIFY);
    put16(&m, k->scheme);
    put16(&m, (cx_u32)sig_len);
    put(&m, sig, sig_len);
    end_len(&m, msg_at, 3);
    cx_digest_add(c->transcript, m.p + verify_at, m.len - verify_at);

    /* Finished: HMAC of the transcript under a key from the server's handshake secret. */
    cx_usize finished_at = m.len;
    expand_label(s, s_hs, "finished", NULL, 0, fk, hl);
    transcript_hash(c, th);
    msg_at = start_message(&m, HS_FINISHED);
    hmac(s, fk, hl, th, hl, NULL, 0, reserve(&m, hl));
    m.len += hl;
    end_len(&m, msg_at, 3);
    cx_digest_add(c->transcript, m.p + finished_at, m.len - finished_at);
    records(c, CT_HANDSHAKE, m.p, m.len, wire);
    drop(&m);

    /* The application secrets from the transcript up to the server's Finished, and what the
     * client's Finished must be. */
    transcript_hash(c, th);
    expand_label(s, master, "c ap traffic", th, hl, c->client_app, hl);
    expand_label(s, master, "s ap traffic", th, hl, s_ap, hl);
    expand_label(s, c_hs, "finished", NULL, 0, fk, hl);
    hmac(s, fk, hl, th, hl, NULL, 0, c->expected);
    set_keys(s, &c->wr, s_ap);
    c->state = ST_FINISHED;

    wipe(early, sizeof early);
    wipe(derived, sizeof derived);
    wipe(hs, sizeof hs);
    wipe(master, sizeof master);
    wipe(c_hs, sizeof c_hs);
    wipe(s_hs, sizeof s_hs);
    wipe(s_ap, sizeof s_ap);
    wipe(fk, sizeof fk);
    return CX_TLS_GO;
}

static cx_i32 client_finished(conn* c, const cx_u8* body, cx_usize len, cx_tls_buf* wire) {
    if (len != c->suite->hlen) return fail(c, AL_DECODE_ERROR, wire);
    cx_u8 diff = 0;
    for (cx_usize i = 0; i < len; i++) diff |= body[i] ^ c->expected[i];
    if (diff) return fail(c, AL_DECRYPT_ERROR, wire);
    set_keys(c->suite, &c->rd, c->client_app);
    wipe(c->client_app, sizeof c->client_app);
    wipe(c->expected, sizeof c->expected);
    c->early = 0;
    c->state = ST_OPEN;
    return CX_TLS_GO;
}

static void send_key_update(conn* c, cx_tls_buf* wire) {
    static const cx_u8 update[5] = {HS_KEY_UPDATE, 0, 0, 1, 0};
    record(c, CT_HANDSHAKE, update, sizeof update, wire);
    update_keys(c->suite, &c->wr);
    c->update_pending = 0;
}

/* A KeyUpdate that asks for the server's goes before its next record, RFC 8446 4.6.3, so any
 * number of them between two of its records cost one. */
static cx_i32 key_update(conn* c, const cx_u8* body, cx_usize len, cx_tls_buf* wire) {
    if (len != 1) return fail(c, AL_DECODE_ERROR, wire);
    if (body[0] > 1) return fail(c, AL_ILLEGAL_PARAMETER, wire);
    update_keys(c->suite, &c->rd);
    if (body[0] == 1) c->update_pending = 1;
    return CX_TLS_GO;
}

/* A whole handshake message, header and all. A message after which the client's keys change must
 * end its record, since the next record is under the new keys. */
static cx_i32 message(conn* c, const cx_u8* msg, cx_usize len, cx_tls_buf* wire) {
    int type = msg[0];
    cx_i32 r;
    switch (c->state) {
        case ST_HELLO:
        case ST_HELLO_AGAIN:
            if (type != HS_CLIENT_HELLO) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
            r = client_hello(c, msg, len, wire);
            break;
        case ST_FINISHED:
            if (type != HS_FINISHED) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
            r = client_finished(c, msg + 4, len - 4, wire);
            break;
        case ST_OPEN:
            if (type != HS_KEY_UPDATE) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
            r = key_update(c, msg + 4, len - 4, wire);
            break;
        default: return CX_TLS_FAIL;
    }
    if (r == CX_TLS_GO && type != HS_CLIENT_HELLO && c->hs.len != c->hs.at) {
        return fail(c, AL_UNEXPECTED_MESSAGE, wire);
    }
    return r;
}

/* Handshake bytes from a record, which hold messages or parts of them. */
static cx_i32 handshake(conn* c, const cx_u8* p, cx_usize n, cx_tls_buf* wire) {
    put(&c->hs, p, n);
    for (;;) {
        cx_usize live = c->hs.len - c->hs.at;
        if (live < 4) break;
        const cx_u8* h = c->hs.p + c->hs.at;
        cx_usize len = (cx_usize)h[1] << 16 | (cx_usize)h[2] << 8 | h[3];
        if (len > HANDSHAKE_MAX) return fail(c, AL_DECODE_ERROR, wire);
        if (live < 4 + len) break;
        c->hs.at += 4 + len;
        int was = c->state;
        cx_i32 r = message(c, h, 4 + len, wire);
        if (r != CX_TLS_GO) return r;
        /* The ClientHello's record must end with it, as the next is under new keys. */
        if (was != ST_HELLO_AGAIN && was != ST_HELLO) continue;
        if (c->state == ST_FINISHED && c->hs.len != c->hs.at) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
    }
    compact(&c->hs);
    return CX_TLS_GO;
}

/* An alert from the client. Its close_notify ends what it sends, and the server may go on
 * sending until it closes too, once the handshake is done; before then nothing can go, so it's
 * closed. */
static cx_i32 alert(conn* c, const cx_u8* p, cx_usize n, cx_tls_buf* wire) {
    if (n != 2) return fail(c, AL_DECODE_ERROR, wire);
    if (p[1] == AL_USER_CANCELED) return CX_TLS_GO;
    if (p[1] == AL_CLOSE_NOTIFY) {
        if (c->state == ST_OPEN) c->peer_closed = 1;
        else c->state = ST_CLOSED;
        return CX_TLS_END;
    }
    c->state = ST_CLOSED;
    c->finished = 1; /* the client's alert ended it: nothing more goes to it */
    return CX_TLS_FAIL;
}

/* A whole record, its header first. */
static cx_i32 take_record(conn* c, const cx_u8* rec, cx_usize len, cx_tls_buf* plain, cx_tls_buf* wire) {
    int type = rec[0];
    const cx_u8* body = rec + 5;
    /* A change_cipher_spec of one byte, 1, may come between the ClientHello and the client's
     * Finished, for middleboxes, and is dropped, though not inside a handshake message. */
    if (type == CT_CCS) {
        if (len != 1 || body[0] != 1 || c->state == ST_HELLO || c->state == ST_OPEN || c->hs.len != c->hs.at) {
            return fail(c, AL_UNEXPECTED_MESSAGE, wire);
        }
        return CX_TLS_GO;
    }
    if (!c->rd.on) {
        /* 0-RTT data the client sent after its first hello, which a HelloRetryRequest turned
         * down, is skipped until its second hello, RFC 8446 4.2.10. */
        if (type == CT_DATA && c->early && c->state == ST_HELLO_AGAIN && c->early_skipped + len <= EARLY_SKIP_MAX) {
            c->early_skipped += len;
            return CX_TLS_GO;
        }
        if (type == CT_ALERT) return alert(c, body, len, wire);
        if (type != CT_HANDSHAKE || !len) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
        return handshake(c, body, len, wire);
    }
    if (type != CT_DATA) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
    cx_u8 nonce[12];
    record_nonce(&c->rd, nonce);
    int ok = len >= 17 && (c->suite->chacha ? cx_aead_chacha_open(c->rd.key, nonce, 12, body, len, rec, 5, scratch)
                                            : cx_gcm_open(c->rd.gcm, nonce, 12, body, len, rec, 5, scratch));
    if (!ok) {
        /* 0-RTT data the client sent on a ticket it had, which this server can't read, is
         * skipped until the client's handshake records come. */
        if (c->early && c->state == ST_FINISHED && c->early_skipped + len <= EARLY_SKIP_MAX) {
            c->early_skipped += len;
            return CX_TLS_GO;
        }
        return fail(c, AL_BAD_RECORD_MAC, wire);
    }
    c->early = 0;
    c->rd.seq++;
    cx_usize n = len - 16;
    while (n && scratch[n - 1] == 0) n--;
    if (!n) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
    int inner = scratch[--n];
    if (n > RECORD_MAX) return fail(c, AL_RECORD_OVERFLOW, wire);
    /* Handshake messages aren't split by records of other types. */
    if (inner != CT_HANDSHAKE && c->hs.len != c->hs.at) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
    switch (inner) {
        case CT_ALERT: return alert(c, scratch, n, wire);
        case CT_HANDSHAKE:
            if (!n) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
            return handshake(c, scratch, n, wire);
        case CT_DATA:
            if (c->state != ST_OPEN) return fail(c, AL_UNEXPECTED_MESSAGE, wire);
            put(plain, scratch, n);
            return CX_TLS_GO;
        default: return fail(c, AL_UNEXPECTED_MESSAGE, wire);
    }
}

/* --- what calx_net.c calls ----------------------------------------------------------------- */

static void* tls_open(void* cert_, const cx_u8* alpn, cx_usize alpn_len) {
    conn* c = (conn*)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->cert = (const cert*)cert_;
    if (alpn_len) {
        c->alpn = (cx_u8*)malloc(alpn_len);
        if (!c->alpn) {
            free(c);
            return NULL;
        }
        memcpy(c->alpn, alpn, alpn_len);
        c->alpn_len = alpn_len;
    }
    return c;
}

static cx_i32 tls_input(void* c_, const cx_u8* p, cx_usize n, cx_tls_buf* plain, cx_tls_buf* wire) {
    conn* c = (conn*)c_;
    if (c->state == ST_CLOSED || c->peer_closed) return CX_TLS_GO;
    put(&c->rx, p, n);
    for (;;) {
        cx_usize live = c->rx.len - c->rx.at;
        if (live < 5) break;
        const cx_u8* h = c->rx.p + c->rx.at;
        cx_usize len = (cx_usize)h[3] << 8 | h[4];
        /* An encrypted record is application_data outside; any other is plaintext, at most 2^14. */
        if (len > (h[0] == CT_DATA ? CIPHERTEXT_MAX : RECORD_MAX)) return fail(c, AL_RECORD_OVERFLOW, wire);
        if (live < 5 + len) break;
        c->rx.at += 5 + len;
        cx_i32 r = take_record(c, h, len, plain, wire);
        if (r != CX_TLS_GO) return r;
        if (c->state == ST_CLOSED) return CX_TLS_FAIL;
    }
    compact(&c->rx);
    return CX_TLS_GO;
}

static void tls_seal(void* c_, const cx_u8* p, cx_usize n, cx_tls_buf* wire) {
    conn* c = (conn*)c_;
    if (c->state != ST_OPEN) return;
    while (n) {
        if (c->update_pending || c->wr.seq >= UPDATE_AFTER) send_key_update(c, wire);
        cx_usize part = n > RECORD_MAX ? RECORD_MAX : n;
        record(c, CT_DATA, p, part, wire);
        p += part;
        n -= part;
    }
}

static void tls_close(void* c_, cx_tls_buf* wire) {
    conn* c = (conn*)c_;
    if (c->finished) return;
    static const cx_u8 notify[2] = {1, AL_CLOSE_NOTIFY};
    record(c, CT_ALERT, notify, 2, wire);
    c->finished = 1;
    c->state = ST_CLOSED;
}

static cx_bool tls_ready(void* c_) { return ((conn*)c_)->state == ST_OPEN; }

static cx_usize tls_protocol(void* c_, const cx_u8** name) {
    conn* c = (conn*)c_;
    *name = c->chosen;
    return c->chosen_len;
}

static void tls_free(void* c_) {
    conn* c = (conn*)c_;
    if (!c) return;
    drop(&c->rx);
    drop(&c->hs);
    free(c->alpn);
    wipe(c, sizeof *c);
    free(c);
}

static const cx_tls_ops_t tls_ops = {tls_open, tls_input, tls_seal, tls_close, tls_ready, tls_protocol, tls_free};

/* Zeroes `n` bytes a secret was in, which its owner is done with, in a way the compiler keeps. */
void cx_tls_wipe(const cx_u8* p, cx_usize n) {
    if (p) wipe((void*)(uintptr_t)p, n);
}

/* The content of the DER element at `r`'s start, whose tag must be `tag`, and `r` moved past it.
 * `r` is bad if it isn't one, with a length of up to 2 bytes. */
static reader der_take(reader* r, cx_u8 tag) {
    reader out = {NULL, 0, 0};
    if (r->bad || r->n < 2 || r->p[0] != tag) {
        r->bad = 1;
        return out;
    }
    cx_usize n = r->p[1], head = 2;
    if (n & 0x80) {
        cx_usize bytes = n & 0x7F;
        if (bytes < 1 || bytes > 2 || r->n < 2 + bytes) {
            r->bad = 1;
            return out;
        }
        n = 0;
        for (cx_usize i = 0; i < bytes; i++) n = n << 8 | r->p[2 + i];
        head += bytes;
    }
    if (r->n - head < n) {
        r->bad = 1;
        return out;
    }
    out.p = r->p + head;
    out.n = n;
    r->p += head + n;
    r->n -= head + n;
    return out;
}

/* The bits of the modulus in an RSA SubjectPublicKeyInfo, as calx_crypto.c writes it, or 0. */
static cx_u32 rsa_modulus_bits(const cx_u8* spki, cx_usize len) {
    reader r = {spki, len, 0};
    reader info = der_take(&r, 0x30);
    der_take(&info, 0x30);
    reader bits = der_take(&info, 0x03);
    if (info.bad || bits.n < 1) return 0;
    bits.p++;
    bits.n--;
    reader key = der_take(&bits, 0x30);
    reader n = der_take(&key, 0x02);
    if (key.bad || n.n < 1) return 0;
    while (n.n > 1 && n.p[0] == 0) {
        n.p++;
        n.n--;
    }
    return (cx_u32)(8 * (n.n - 1)) + (cx_u32)(32 - __builtin_clz(n.p[0]));
}

/* The SubjectPublicKeyInfo prefixes of a P-256 key, id-ecPublicKey with prime256v1, before its
 * uncompressed point's x and y, and of an Ed25519 key, before its 32 bytes, RFC 5480's and 8410's. */
static const cx_u8 P256_SPKI[27] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01, 0x06,
                                    0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00, 0x04};
static const cx_u8 ED25519_SPKI[12] = {0x30, 0x2A, 0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70, 0x03, 0x21, 0x00};

/* The Certificate message for the chain: no request context, and each certificate with no
 * extensions, and the first certificate's private key: a P-256 key's private number, 32 bytes,
 * for KEY_P256, a key pair's context from calx_crypto.c, CX_RSA_CTX bytes, of 2048 to 4096 bits,
 * for KEY_RSA, and an Ed25519 key's seed, 32 bytes, for KEY_ED25519. 0 unless the key's public
 * key is in the first certificate as its SubjectPublicKeyInfo, in DER, as every certificate
 * authority writes it: an RSA key's with NULL parameters and the numbers in their shortest form,
 * as RFC 3279 has it. */
cx_u64 cx_tls_cert_new(const cx_u8* chain, cx_usize len, cx_u32 kind, const cx_u8* key, cx_usize key_len) {
    cert* c = (cert*)calloc(1, sizeof *c);
    if (!c) out_of_memory();
    cx_u8 spki[1100];
    cx_usize spki_len = 0;
    if (kind == KEY_P256 && key_len == 32) {
        c->scheme = SIG_ECDSA_P256_SHA256;
        memcpy(c->key, key, 32);
        memcpy(spki, P256_SPKI, sizeof P256_SPKI);
        cx_p256_public(key, spki + sizeof P256_SPKI);
        spki_len = sizeof P256_SPKI + 64;
    } else if (kind == KEY_ED25519 && key_len == 32) {
        c->scheme = SIG_ED25519;
        memcpy(c->key, key, 32);
        cx_ed25519_public(key, c->ed_public);
        memcpy(spki, ED25519_SPKI, sizeof ED25519_SPKI);
        memcpy(spki + sizeof ED25519_SPKI, c->ed_public, 32);
        spki_len = sizeof ED25519_SPKI + 32;
    } else if (kind == KEY_RSA && key_len == CX_RSA_CTX) {
        c->scheme = SIG_RSA_PSS_RSAE_SHA256;
        memcpy(c->rsa, key, CX_RSA_CTX);
        spki_len = cx_rsa_public_der(key, spki);
        c->rsa_bits = rsa_modulus_bits(spki, spki_len);
        if (c->rsa_bits < 2048 || c->rsa_bits > 4096) spki_len = 0;
    }
    reader r = {chain, len, 0};
    cx_tls_buf m = {0};
    cx_usize msg = start_message(&m, HS_CERTIFICATE);
    put8(&m, 0);
    cx_usize list = start_len(&m, 3);
    int first = 1, found = 0;
    while (r.n && spki_len) {
        reader der = rd_vec(&r, 3);
        if (r.bad || !der.n) break;
        if (first) {
            for (cx_usize i = 0; !found && i + spki_len <= der.n; i++) {
                found = memcmp(der.p + i, spki, spki_len) == 0;
            }
            first = 0;
        }
        cx_usize entry = start_len(&m, 3);
        put(&m, der.p, der.n);
        end_len(&m, entry, 3);
        put16(&m, 0);
    }
    if (!found || r.n || r.bad || m.len - 4 > 0xFFFFFF) {
        drop(&m);
        wipe(c, sizeof *c);
        free(c);
        return 0;
    }
    end_len(&m, list, 3);
    end_len(&m, msg, 3);
    c->ops = &tls_ops;
    c->message = m.p;
    c->message_len = m.len;
    return (cx_u64)(uintptr_t)c;
}

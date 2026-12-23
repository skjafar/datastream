/*
 * test_stream.c
 *
 * Host unit test of the core of dsStream.c (no task, no socket). The send
 * function is a mock that keeps each data packet; the sources are small test
 * stores. Run: make -C tests/host
 *
 * Covers: DESCRIBE, SUBSCRIBE checks, FULL, a new SUBSCRIBE from the
 * subscriber, NOT_SUBSCRIBED, packing, channel mask, PICK and MEAN decimation
 * (mixed I32 / F32 / U32 source), sequence, gaps (jump and store overrun),
 * failed sends, lease, RENEW, UNSUBSCRIBE, descriptor change, FROZEN state,
 * one read for each loop, STATUS.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsStream.h"

/*---------------------------------------------------------------------------*/
static int g_checks, g_fails;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* Captured data packets. */
#define MAX_PKTS 4000
typedef struct { uint8_t b[DS_STREAM_MAX_PAYLOAD]; size_t len; } pkt_t;
static pkt_t g_pkt[MAX_PKTS];
static int   g_npkt;
static int   g_fail_next;     /* the next N sends fail */

static int32_t mock_send(const dsSockaddr_t *addr, const void *buf, size_t len)
{
    (void)addr;
    if (g_fail_next > 0) { g_fail_next--; return -1; }
    if (g_npkt < MAX_PKTS) { memcpy(g_pkt[g_npkt].b, buf, len); g_pkt[g_npkt].len = len; g_npkt++; }
    return (int32_t)len;
}

static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)g16(p) | ((uint32_t)g16(p + 2) << 16); }
static uint64_t g64(const uint8_t *p) { return (uint64_t)g32(p) | ((uint64_t)g32(p + 4) << 32); }
static float    gf(const uint8_t *p)  { uint32_t v = g32(p); float f; memcpy(&f, &v, 4); return f; }
static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, (uint16_t)v); p16(p + 2, (uint16_t)(v >> 16)); }

/* Offsets of the data header fields (docs/stream-protocol.md). */
#define D_FLAGS 6
#define D_SRC   8
#define D_DVER  9
#define D_MASK  12
#define D_DEC   16
#define D_NF    18
#define D_SEQ   20
#define D_FIRST 24
#define D_GAP   32

/*---------------------------------------------------------------------------*/
/* A test store: the newest "cap" frames of a source, by absolute index. */
typedef struct
{
    uint32_t *mem;
    uint32_t  cap;
    uint32_t  nch;
    uint64_t  head;         /* index after the newest frame */
    uint64_t  valid_from;   /* oldest index after a jump */
} store_t;

static uint32_t store_read(void *ctx, uint64_t index, void *dst, uint32_t max, uint64_t *first)
{
    store_t *s = ctx;
    uint64_t oldest = (s->head > s->cap) ? s->head - s->cap : 0;
    if (s->valid_from > oldest) oldest = s->valid_from;
    uint64_t start = (index > oldest) ? index : oldest;
    if (start >= s->head) return 0;
    uint32_t n = (s->head - start > max) ? max : (uint32_t)(s->head - start);
    for (uint32_t k = 0; k < n; k++)
        memcpy((uint32_t *)dst + k * s->nch, s->mem + ((start + k) % s->cap) * s->nch, s->nch * 4u);
    *first = start;
    return n;
}

static int g_newest_calls;
static uint64_t store_newest(void *ctx) { g_newest_calls++; return ((store_t *)ctx)->head; }

static void store_write(store_t *s, const uint32_t *frames, uint32_t n, uint64_t first)
{
    if (first != s->head) s->valid_from = first;
    for (uint32_t k = 0; k < n; k++)
        memcpy(s->mem + ((first + k) % s->cap) * s->nch, frames + k * s->nch, s->nch * 4u);
    s->head = first + n;
}

/* Sources: an 8-channel I32 "ADC" and a 4-channel mixed "REG". */
static ds_stream_channel_t adc_ch[8] = {
    {"AIN0", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN1", "V", DS_ST_I32, 1e-5f, 0.0f},
    {"AIN2", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN3", "V", DS_ST_I32, 1e-5f, 0.0f},
    {"AIN4", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN5", "V", DS_ST_I32, 1e-5f, 0.0f},
    {"AIN6", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN7_LONG_NAME", "Volt-long", DS_ST_I32, 2e-5f, -0.5f},
};
static ds_stream_channel_t mix_ch[4] = {
    {"vout", "V", DS_ST_F32, 1.0f, 0.0f}, {"count", "", DS_ST_I32, 1.0f, 0.0f},
    {"sample", "", DS_ST_U32, 1.0f, 0.0f}, {"flags", "", DS_ST_U32, 1.0f, 0.0f},
};
#define ADC_CAP 1024u
static uint32_t adc_mem[ADC_CAP * 8], mix_mem[256 * 4];
static store_t adc_store = { adc_mem, ADC_CAP, 8, 0, 0 };
static store_t mix_store = { mix_mem, 256, 4, 0, 0 };
static ds_stream_source_t adc_src = { 1, "ADC", 8, 48000.0f, adc_ch, store_read, store_newest, &adc_store };
static ds_stream_source_t mix_src = { 2, "REG", 4, 12000.0f, mix_ch, store_read, store_newest, &mix_store };
static int h_adc, h_mix;
static uint64_t adc_next;   /* index of the next frame that the producer writes */

/* The value of ADC channel c at frame i. */
static int32_t adc_val(uint64_t i, int c) { return (int32_t)(i * 8u + (uint64_t)c) - 100000; }

static void adc_write(uint32_t n)
{
    static uint32_t f[ADC_CAP * 4 * 8];
    for (uint32_t k = 0; k < n; k++)
        for (int c = 0; c < 8; c++) f[k * 8 + c] = (uint32_t)adc_val(adc_next + k, c);
    store_write(&adc_store, f, n, adc_next);
    adc_next += n;
}

/*---------------------------------------------------------------------------*/
/* Control helpers. */
static dsSockaddr_t host_a, host_b;
static uint8_t rx[64], tx[DS_STREAM_MAX_PAYLOAD];
static uint32_t now;

static size_t ctl(const dsSockaddr_t *from, uint8_t kind, const uint8_t *body, size_t blen)
{
    p32(rx, DS_STREAM_MAGIC); rx[4] = 1; rx[5] = kind; p16(rx + 6, 0);
    if (blen) memcpy(rx + 8, body, blen);
    return dsStreamCoreControl(rx, 8 + blen, from, tx, sizeof(tx), now);
}

static int subscribe(const dsSockaddr_t *from, uint8_t src, uint8_t mode, uint16_t dec, uint32_t mask, uint16_t lease)
{
    uint8_t b[12] = {0};
    b[0] = src; b[1] = mode; p16(b + 2, dec); p32(b + 4, mask); p16(b + 8, lease);
    CHECK(ctl(from, DS_STREAM_KIND_SUBSCRIBE, b, 12) == 20);
    CHECK(tx[5] == (DS_STREAM_KIND_SUBSCRIBE | DS_STREAM_REPLY));
    return tx[8];
}

/* RENEW or UNSUBSCRIBE (no body). Return the status. */
static int renew_or_stop(const dsSockaddr_t *from, uint8_t kind)
{
    CHECK(ctl(from, kind, NULL, 0) == 12);
    return tx[8];
}

static void poll_all(void) { int k = 0; while (dsStreamCorePoll(now) && k++ < 1000) {} }

static void stop(void)
{
    ctl(&host_a, DS_STREAM_KIND_UNSUBSCRIBE, NULL, 0);
    ctl(&host_b, DS_STREAM_KIND_UNSUBSCRIBE, NULL, 0);
    g_npkt = 0;
}

/*---------------------------------------------------------------------------*/
static void test_describe(void)
{
    uint8_t b = 0;
    CHECK(ctl(&host_a, DS_STREAM_KIND_DESCRIBE, &b, 1) == 8 + 4 + 2 * 24);
    CHECK(g32(tx) == DS_STREAM_MAGIC && tx[4] == 1 && tx[5] == (1 | 0x80) && (g16(tx + 6) & DS_STREAM_FLAG_LAST));
    CHECK(tx[8] == DS_STREAM_OK && tx[9] == 2);
    CHECK(tx[12] == 1 && tx[13] == 8 && gf(tx + 16) == 48000.0f && strcmp((char *)tx + 20, "ADC") == 0);
    CHECK(tx[36] == 2 && tx[37] == 4 && strcmp((char *)tx + 44, "REG") == 0);
    CHECK(ctl(&host_a, DS_STREAM_KIND_DESCRIBE, NULL, 0) == 8 + 4 + 2 * 24);     /* no body = list */

    b = 1;
    CHECK(ctl(&host_a, DS_STREAM_KIND_DESCRIBE, &b, 1) == 8 + 4 + 24 + 8 * 32);
    const uint8_t *c7 = tx + 8 + 4 + 24 + 7 * 32;
    CHECK(strcmp((char *)c7, "AIN7_LONG_N") == 0);           /* 11 characters and a NUL */
    CHECK(strcmp((char *)c7 + 12, "Volt-lo") == 0);          /* 7 characters and a NUL */
    CHECK(c7[20] == DS_ST_I32 && gf(c7 + 24) == 2e-5f && gf(c7 + 28) == -0.5f);

    b = 2;
    CHECK(ctl(&host_a, DS_STREAM_KIND_DESCRIBE, &b, 1) == 8 + 4 + 24 + 4 * 32);
    CHECK(tx[8 + 4 + 24 + 0 * 32 + 20] == DS_ST_F32 && tx[8 + 4 + 24 + 2 * 32 + 20] == DS_ST_U32);

    b = 9;
    ctl(&host_a, DS_STREAM_KIND_DESCRIBE, &b, 1);
    CHECK(tx[8] == DS_STREAM_BAD_SOURCE);

    /* The source can update its descriptor before a DESCRIBE reply (finding F-S1). */
    int calls = g_newest_calls;
    b = 1;
    ctl(&host_a, DS_STREAM_KIND_DESCRIBE, &b, 1);
    CHECK(g_newest_calls == calls + 1);
    ctl(&host_a, DS_STREAM_KIND_DESCRIBE, NULL, 0);
    CHECK(g_newest_calls == calls + 3);                  /* list: once for each source */
}

static void test_requests(void)
{
    CHECK(subscribe(&host_a, 9, 0, 1, 0xFF, 0) == DS_STREAM_BAD_SOURCE);
    CHECK(subscribe(&host_a, 1, 0, 1, 0, 0) == DS_STREAM_BAD_MASK);
    CHECK(subscribe(&host_a, 1, 0, 1, 0x100, 0) == DS_STREAM_BAD_MASK);
    CHECK(subscribe(&host_a, 1, 0, 0, 0xFF, 0) == DS_STREAM_BAD_DECIMATION);
    CHECK(subscribe(&host_a, 1, 0, 32768, 0xFF, 0) == DS_STREAM_BAD_DECIMATION);
    CHECK(subscribe(&host_a, 1, 2, 1, 0xFF, 0) == DS_STREAM_BAD_DECIMATION);

    /* A short body, a bad version, an unknown kind, no magic, a data packet, a short datagram. */
    uint8_t shortb[3] = {1, 0, 1};
    CHECK(ctl(&host_a, DS_STREAM_KIND_SUBSCRIBE, shortb, 3) == 20 && tx[8] == DS_STREAM_BAD_REQUEST);
    p32(rx, DS_STREAM_MAGIC); rx[4] = 2; rx[5] = DS_STREAM_KIND_STATUS;
    CHECK(dsStreamCoreControl(rx, 8, &host_a, tx, sizeof(tx), now) == 12 && tx[8] == DS_STREAM_BAD_VERSION);
    CHECK(ctl(&host_a, 77, NULL, 0) == 12 && tx[8] == DS_STREAM_BAD_REQUEST && tx[5] == (77 | 0x80));
    p32(rx, 0x12345678);
    CHECK(dsStreamCoreControl(rx, 8, &host_a, tx, sizeof(tx), now) == 0);
    CHECK(ctl(&host_a, DS_STREAM_KIND_DATA, NULL, 0) == 0);
    CHECK(dsStreamCoreControl(rx, 5, &host_a, tx, sizeof(tx), now) == 0);

    /* RENEW and UNSUBSCRIBE with no subscription. */
    CHECK(renew_or_stop(&host_a, DS_STREAM_KIND_RENEW) == DS_STREAM_NOT_SUBSCRIBED);
    CHECK(renew_or_stop(&host_a, DS_STREAM_KIND_UNSUBSCRIBE) == DS_STREAM_NOT_SUBSCRIBED);

    /* One subscriber: a second host gets FULL and cannot renew or stop the stream. */
    CHECK(subscribe(&host_a, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);
    CHECK(g16(tx + 10) == DS_STREAM_LEASE_MS && g32(tx + 12) == 0xFF && g16(tx + 16) == 1 && g16(tx + 18) == 44);
    CHECK(dsStreamIsActive(h_adc) && !dsStreamIsActive(h_mix));
    CHECK(subscribe(&host_b, 1, 0, 1, 0xFF, 0) == DS_STREAM_FULL);
    CHECK(renew_or_stop(&host_b, DS_STREAM_KIND_RENEW) == DS_STREAM_NOT_SUBSCRIBED);
    CHECK(renew_or_stop(&host_b, DS_STREAM_KIND_UNSUBSCRIBE) == DS_STREAM_NOT_SUBSCRIBED);
    CHECK(dsStreamIsActive(h_adc));

    /* The lease is limited to 100..60000 ms. */
    CHECK(subscribe(&host_a, 1, 0, 1, 0x0F, 50) == DS_STREAM_OK && g16(tx + 10) == 100 && g16(tx + 18) == 89);
    CHECK(subscribe(&host_a, 1, 1, 4, 0x0F, 65000) == DS_STREAM_OK && g16(tx + 10) == 60000 && g16(tx + 16) == (4 | 0x8000));
    CHECK(renew_or_stop(&host_a, DS_STREAM_KIND_UNSUBSCRIBE) == DS_STREAM_OK && g16(tx + 10) == 60000);
    CHECK(!dsStreamIsActive(h_adc));
    CHECK(subscribe(&host_b, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);
    stop();
}

/* Check that the packets are continuous and carry the ADC values. */
static void check_adc_packets(uint32_t mask, uint16_t dec, uint64_t first, uint64_t frames_expected)
{
    int sel[8], nsel = 0;
    for (int c = 0; c < 8; c++) if (mask & (1u << c)) sel[nsel++] = c;
    uint64_t idx = first, got = 0;
    for (int p = 0; p < g_npkt; p++)
    {
        const uint8_t *b = g_pkt[p].b;
        uint16_t nf = g16(b + D_NF);
        CHECK(g32(b) == DS_STREAM_MAGIC && b[5] == DS_STREAM_KIND_DATA && b[D_SRC] == 1);
        CHECK(g32(b + D_MASK) == mask && g16(b + D_DEC) == dec);
        CHECK(g32(b + D_SEQ) == (uint32_t)p);
        CHECK(g64(b + D_FIRST) == idx);
        CHECK(g32(b + D_GAP) == 0);
        CHECK(g_pkt[p].len == 36u + (size_t)nf * (size_t)nsel * 4u);
        for (uint16_t f = 0; f < nf; f++)
            for (int k = 0; k < nsel; k++)
            {
                int32_t v; memcpy(&v, b + 36 + ((size_t)f * nsel + k) * 4, 4);
                if (v != adc_val(idx + (uint64_t)f * dec, sel[k])) { CHECK(v == adc_val(idx + (uint64_t)f * dec, sel[k])); return; }
            }
        idx += (uint64_t)nf * dec;
        got += nf;
    }
    CHECK(got == frames_expected);
}

static void test_pick(void)
{
    uint64_t start = adc_next;
    CHECK(subscribe(&host_a, 1, DS_STREAM_DECIMATE_PICK, 1, 0xFF, 0) == DS_STREAM_OK);
    adc_write(1000);
    poll_all();
    CHECK(g_npkt == 1000 / 44);                          /* full packets only */
    now += DS_STREAM_FLUSH_MS;
    dsStreamCorePoll(now);                               /* the partial packet goes out */
    CHECK(g_npkt == 1000 / 44 + 1);
    CHECK(g16(g_pkt[g_npkt - 1].b + D_NF) == 1000 % 44);
    check_adc_packets(0xFF, 1, start, 1000);
    stop();

    /* Channel subset 1, 3, 6 and decimation 10. */
    start = adc_next;
    CHECK(subscribe(&host_a, 1, DS_STREAM_DECIMATE_PICK, 10, 0x4A, 0) == DS_STREAM_OK);
    CHECK(g16(tx + 18) == (1472 - 36) / 12);
    for (int k = 0; k < 5; k++) { adc_write(200); poll_all(); }
    now += DS_STREAM_FLUSH_MS; dsStreamCorePoll(now);
    check_adc_packets(0x4A, 10, start, 100);
    stop();
}

/* A new SUBSCRIBE from the subscriber starts a new stream: sequence 0, from the newest frame. */
static void test_resubscribe(void)
{
    CHECK(subscribe(&host_a, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);
    adc_write(44 * 3 + 10); poll_all();
    CHECK(g_npkt == 3 && g32(g_pkt[2].b + D_SEQ) == 2);
    g_npkt = 0;
    uint64_t start = adc_next;
    CHECK(subscribe(&host_a, 1, 0, 1, 0x03, 0) == DS_STREAM_OK);
    now += DS_STREAM_FLUSH_MS; dsStreamCorePoll(now);
    CHECK(g_npkt == 0);                                  /* the 10 old frames are not sent */
    adc_write(50); now += DS_STREAM_FLUSH_MS; poll_all(); now += DS_STREAM_FLUSH_MS; dsStreamCorePoll(now);
    CHECK(g_npkt == 1 && g32(g_pkt[0].b + D_SEQ) == 0 && g64(g_pkt[0].b + D_FIRST) == start && g32(g_pkt[0].b + D_MASK) == 0x03);
    stop();
}

/* One read for each loop: DS_STREAM_WORK_BYTES / 32 = 256 frames of 8 channels. */
static void test_one_read(void)
{
    const uint32_t max = DS_STREAM_WORK_BYTES / 32u;
    CHECK(subscribe(&host_a, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);
    adc_write(max + 10);
    CHECK(dsStreamCorePoll(now) == true);                /* the buffer was full: more frames wait */
    CHECK(dsStreamCorePoll(now) == false);               /* the rest */
    CHECK(dsStreamGetCounters(h_adc) != NULL);
    stop();
}

static void test_mean_mixed(void)
{
    uint32_t f[64 * 4];
    CHECK(subscribe(&host_a, 2, DS_STREAM_DECIMATE_MEAN, 4, 0x0F, 0) == DS_STREAM_OK);
    for (uint32_t i = 0; i < 64; i++)
    {
        float v = 0.25f * (float)i;
        memcpy(&f[i * 4 + 0], &v, 4);
        int32_t c = (int32_t)i * 3 - 50; memcpy(&f[i * 4 + 1], &c, 4);
        f[i * 4 + 2] = 1000u + i;
        f[i * 4 + 3] = 0xA0000000u | i;
    }
    store_write(&mix_store, f, 64, 0);
    poll_all();
    now += DS_STREAM_FLUSH_MS; dsStreamCorePoll(now);
    CHECK(g_npkt == 1);
    const uint8_t *b = g_pkt[0].b;
    CHECK(g16(b + D_NF) == 16 && g64(b + D_FIRST) == 0 && g16(b + D_DEC) == (4 | 0x8000) && b[D_SRC] == 2);
    for (int k = 0; k < 16; k++)
    {
        const uint8_t *s = b + 36 + k * 16;
        CHECK(gf(s) == 0.25f * (4 * k + 1.5f));
        CHECK(gf(s + 4) == (float)(3 * (4 * k + 1.5) - 50));
        CHECK(g32(s + 8) == 1000u + 4u * k + 3u);       /* U32: the last sample of the group */
        CHECK(g32(s + 12) == (0xA0000000u | (4u * k + 3u)));
    }
    stop();
}

static void test_gaps(void)
{
    const ds_stream_counters_t *c = dsStreamGetCounters(h_adc);
    uint32_t gap0 = c->frames_gap;

    /* A jump of the producer: 100 frames, then 500 frames missing, then 100 frames. */
    CHECK(subscribe(&host_a, 1, 0, 1, 0x01, 0) == DS_STREAM_OK);
    uint64_t s0 = adc_next;
    adc_write(100); poll_all();
    adc_next += 500;
    adc_write(100); poll_all();
    now += DS_STREAM_FLUSH_MS; dsStreamCorePoll(now);
    CHECK(g_npkt == 2);
    CHECK(g64(g_pkt[0].b + D_FIRST) == s0 && g16(g_pkt[0].b + D_NF) == 100 && g32(g_pkt[0].b + D_GAP) == 0);
    CHECK(g64(g_pkt[1].b + D_FIRST) == s0 + 600 && g16(g_pkt[1].b + D_NF) == 100 && g32(g_pkt[1].b + D_GAP) == 500);
    CHECK(g32(g_pkt[1].b + D_SEQ) == g32(g_pkt[0].b + D_SEQ) + 1);
    CHECK(c->frames_gap == gap0 + 500);
    g_npkt = 0;

    /* A slow reader: 3000 frames into a store of 1024 before the poll. */
    uint64_t s1 = adc_next;
    adc_write(1000); adc_write(1000); adc_write(1000);
    poll_all();
    now += DS_STREAM_FLUSH_MS; dsStreamCorePoll(now);
    CHECK(g_npkt >= 1);
    CHECK(g64(g_pkt[0].b + D_FIRST) == s1 + 3000 - ADC_CAP && g32(g_pkt[0].b + D_GAP) == 3000 - ADC_CAP);
    stop();
}

/* The fast path (PICK 1, all channels) across a gap: the packets stay continuous. */
static void test_fast_path_gap(void)
{
    CHECK(subscribe(&host_a, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);
    uint64_t s0 = adc_next;
    adc_write(30); poll_all();
    adc_next += 77;
    adc_write(50); poll_all();
    now += DS_STREAM_FLUSH_MS; dsStreamCorePoll(now);
    CHECK(g_npkt == 3);                                  /* 30, then 44 (full), then 6 */
    CHECK(g64(g_pkt[0].b + D_FIRST) == s0 && g16(g_pkt[0].b + D_NF) == 30 && g32(g_pkt[0].b + D_GAP) == 0);
    CHECK(g64(g_pkt[1].b + D_FIRST) == s0 + 107 && g16(g_pkt[1].b + D_NF) == 44 && g32(g_pkt[1].b + D_GAP) == 77);
    CHECK(g64(g_pkt[2].b + D_FIRST) == s0 + 151 && g16(g_pkt[2].b + D_NF) == 6 && g32(g_pkt[2].b + D_GAP) == 0);
    int32_t v; memcpy(&v, g_pkt[1].b + 36 + 5 * 4, 4);
    CHECK(v == adc_val(s0 + 107, 5));
    memcpy(&v, g_pkt[2].b + 36 + (5 * 8 + 7) * 4, 4);
    CHECK(v == adc_val(s0 + 151 + 5, 7));
    stop();
}

static void test_send_fail(void)
{
    const ds_stream_counters_t *c = dsStreamGetCounters(h_adc);
    uint32_t d0 = c->packets_dropped_tx, s0 = c->packets_sent;
    CHECK(subscribe(&host_a, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);
    adc_write(44 * 3);
    g_fail_next = 1;
    poll_all();
    CHECK(g_npkt == 2 && c->packets_dropped_tx == d0 + 1 && c->packets_sent == s0 + 2);
    CHECK(g32(g_pkt[0].b + D_SEQ) == 1 && g32(g_pkt[1].b + D_SEQ) == 2);   /* packet 0 was dropped */
    stop();
}

static void test_lease(void)
{
    CHECK(subscribe(&host_a, 1, 0, 1, 0xFF, 500) == DS_STREAM_OK);
    now += 400;
    CHECK(renew_or_stop(&host_a, DS_STREAM_KIND_RENEW) == DS_STREAM_OK && g16(tx + 10) == 500);
    now += 400;
    adc_write(44); poll_all();
    CHECK(g_npkt == 1);                                  /* renewed: still active at 800 ms */
    now += 101;
    adc_write(44); poll_all();
    CHECK(g_npkt == 1 && !dsStreamIsActive(h_adc));      /* expired: no packet, stream stopped */
    CHECK(renew_or_stop(&host_a, DS_STREAM_KIND_RENEW) == DS_STREAM_NOT_SUBSCRIBED);
    CHECK(subscribe(&host_b, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);   /* free for another host */
    stop();
}

static void test_descriptor_frozen(void)
{
    CHECK(subscribe(&host_a, 1, 0, 1, 0xFF, 0) == DS_STREAM_OK);
    adc_write(44); poll_all();
    uint8_t v0 = g_pkt[0].b[D_DVER];
    CHECK((g16(g_pkt[0].b + D_FLAGS) & DS_STREAM_FLAG_DESCRIPTOR) == 0);
    dsStreamDescriptorChanged(h_adc);
    adc_write(88); poll_all();
    CHECK(g_npkt == 3);
    CHECK(g_pkt[1].b[D_DVER] == (uint8_t)(v0 + 1) && (g16(g_pkt[1].b + D_FLAGS) & DS_STREAM_FLAG_DESCRIPTOR));
    CHECK((g16(g_pkt[2].b + D_FLAGS) & DS_STREAM_FLAG_DESCRIPTOR) == 0);
    uint8_t b = 1;
    ctl(&host_a, DS_STREAM_KIND_DESCRIBE, &b, 1);
    CHECK(tx[8 + 4 + 2] == (uint8_t)(v0 + 1));

    dsStreamSetState(h_adc, DS_SRC_FROZEN);
    adc_write(44); poll_all();
    CHECK(g_npkt == 4 && (g16(g_pkt[3].b + D_FLAGS) & DS_STREAM_FLAG_FROZEN));
    ctl(&host_a, DS_STREAM_KIND_DESCRIBE, NULL, 0);
    CHECK(tx[8 + 4 + 3] == DS_SRC_FROZEN);
    CHECK(ctl(&host_a, DS_STREAM_KIND_STATUS, NULL, 0) == 8 + 4 + 2 * 20);
    CHECK(tx[8] == 0 && tx[9] == 1 && tx[10] == 2);
    CHECK(tx[12] == 1 && tx[13] == DS_SRC_FROZEN && tx[32] == 2 && tx[33] == DS_SRC_RUNNING);
    const ds_stream_counters_t *c = dsStreamGetCounters(h_adc);
    CHECK(g32(tx + 16) == c->frames_read && g32(tx + 20) == c->frames_gap);
    CHECK(g32(tx + 24) == c->packets_sent && g32(tx + 28) == c->packets_dropped_tx);
    dsStreamSetState(h_adc, DS_SRC_RUNNING);
    stop();
    ctl(&host_a, DS_STREAM_KIND_STATUS, NULL, 0);
    CHECK(tx[9] == 0);
}

static void test_register(void)
{
    static ds_stream_source_t bad = { 0, "X", 1, 1.0f, adc_ch, store_read, store_newest, &adc_store };
    CHECK(dsStreamRegisterSource(&adc_src) == -1);       /* id used */
    CHECK(dsStreamRegisterSource(&bad) == -1);           /* id 0 */
    bad.id = 9; bad.read = NULL;
    CHECK(dsStreamRegisterSource(&bad) == -1);           /* no read callback */
    bad.read = store_read; bad.channels = 33;
    CHECK(dsStreamRegisterSource(&bad) == -1);           /* too many channels */
    CHECK(dsStreamGetCounters(7) == NULL && dsStreamGetCounters(-1) == NULL);
}

int main(void)
{
    host_a.sin_address.ulIP_IPv4 = 0x650116AAu; host_a.sin_port = 0x1234;
    host_b.sin_address.ulIP_IPv4 = 0x660116AAu; host_b.sin_port = 0x1234;

    dsStreamCoreInit(mock_send);
    h_adc = dsStreamRegisterSource(&adc_src);
    h_mix = dsStreamRegisterSource(&mix_src);
    CHECK(h_adc == 0 && h_mix == 1);
    adc_write(10);

    test_register();
    test_describe();
    test_requests();
    test_pick();
    test_resubscribe();
    test_one_read();
    test_mean_mixed();
    test_gaps();
    test_fast_path_gap();
    test_send_fail();
    test_lease();
    test_descriptor_frozen();

    printf("%s: %d checks, %d failed\n", g_fails ? "FAIL" : "PASS", g_checks, g_fails);
    return g_fails ? 1 : 0;
}

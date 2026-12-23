/*
 * dsStream.c
 *
 * Continuous data streaming over UDP: block sources, one subscriber, one
 * control and data port, sequenced data packets. Protocol: docs/stream-protocol.md.
 *
 * Parts of this file:
 *   1. Core: sources, the subscription, control messages, packing,
 *      decimation, lease. No socket and no task, so the host unit test
 *      (tests/host) runs it with a mock send function.
 *   2. Task and sockets (FreeRTOS+TCP or ESP32 lwIP). Not in the host test.
 *
 * Created: 20/12/2026
 *  Author: Sofian
 */

// SPDX-License-Identifier: LicenseRef-PolyForm-Noncommercial-1.0.0
// Copyright (c) 2026 Sofian Jafar

#include "dsStream.h"

#if (DS_STREAM_ENABLE == 1)

/* Optional: build this file with -O2 when the project builds with less (GCC only). */
#if (DS_STREAM_OPTIMIZE_O2 == 1) && defined(__GNUC__) && !defined(__clang__)
    #pragma GCC optimize ("O2")
#endif

#include <string.h>

#if !defined(DS_STREAM_HOST_TEST)
    #if (DS_PLATFORM == ESP32)
        #include <sys/socket.h>
        #include <netinet/in.h>
        #include <errno.h>
        #include <unistd.h>
    #else
        #include "FreeRTOS_IP.h"
        #include "FreeRTOS_Sockets.h"
        #include "NetworkBufferManagement.h"
    #endif
#endif

/* The wire structs are packed and little-endian; all supported platforms are little-endian. */
DS_STATIC_ASSERT(sizeof(ds_stream_hdr_t) == 8, "common header is 8 bytes");
DS_STATIC_ASSERT(sizeof(ds_stream_data_hdr_t) == 36, "data header is 36 bytes");
DS_STATIC_ASSERT(sizeof(ds_stream_subscribe_t) == 12, "SUBSCRIBE body is 12 bytes");
DS_STATIC_ASSERT(sizeof(ds_stream_subscribe_reply_t) == 12, "SUBSCRIBE reply is 12 bytes");
DS_STATIC_ASSERT(sizeof(ds_stream_source_entry_t) == 24, "source entry is 24 bytes");
DS_STATIC_ASSERT(sizeof(ds_stream_channel_entry_t) == 32, "channel entry is 32 bytes");
DS_STATIC_ASSERT(sizeof(ds_stream_status_entry_t) == 20, "status entry is 20 bytes");
DS_STATIC_ASSERT(DS_STREAM_MAX_SOURCES >= 1, "DS_STREAM_MAX_SOURCES must be at least 1");
DS_STATIC_ASSERT(DS_STREAM_WORK_BYTES >= DS_STREAM_MAX_CHANNELS * 4, "DS_STREAM_WORK_BYTES must hold one frame of 32 channels");

/* Address fields of the two socket APIs (the host test uses the FreeRTOS+TCP layout). */
#if (DS_PLATFORM == ESP32) && !defined(DS_STREAM_HOST_TEST)
    #define PRV_ADDR_IP(a)      ((a)->sin_addr.s_addr)
#else
    #define PRV_ADDR_IP(a)      ((a)->sin_address.ulIP_IPv4)
#endif

#define PRV_HDR             sizeof(ds_stream_hdr_t)
#define PRV_DATA_HDR        sizeof(ds_stream_data_hdr_t)
#define PRV_LEASE_MIN_MS    100u
#define PRV_LEASE_MAX_MS    60000u
#define PRV_DECIMATION_MAX  32767u      /* bit 15 of the wire field is the mode */

/*=============================================================================
 * 1. Core
 *===========================================================================*/

/* One registered source, its state and its counters. */
typedef struct
{
    ds_stream_source_t        *src;
    volatile uint8_t           desc_version;    /* +1 at each dsStreamDescriptorChanged */
    volatile ds_source_state_t state;
    ds_stream_counters_t       cnt;
} prv_source_t;

/* The subscription (one host at a time). */
typedef struct
{
    bool         active;
    uint8_t      src;                           /* index in s_src */
    uint8_t      mode;                          /* ds_stream_decimation_mode_t */
    uint8_t      nsel;                          /* selected channels */
    uint8_t      sel[DS_STREAM_MAX_CHANNELS];   /* channel numbers, ascending */
    uint8_t      desc_sent;                     /* descriptor version of the packets */
    bool         desc_flag;                     /* set DS_STREAM_FLAG_DESCRIPTOR on the next packet */
    dsSockaddr_t addr;                          /* the host: data goes here */
    uint32_t     mask;
    uint16_t     decimation;
    uint16_t     lease_ms;
    uint32_t     expires_ms;
    uint64_t     next_index;                    /* next source frame to read */
    uint32_t     sequence;                      /* of the next packet */
    uint32_t     gap_pending;                   /* frames lost before the next packet */

    /* Decimation state: the frames of the current group. */
    uint32_t     phase;
    uint64_t     group_index;                   /* index of the first frame of the group */
    int64_t      isum[DS_STREAM_MAX_CHANNELS];  /* MEAN of I32 channels */
    float        fsum[DS_STREAM_MAX_CHANNELS];  /* MEAN of F32 channels */

    /* The data packet in construction: header, then frames. */
    uint16_t     frames;
    uint16_t     max_frames;
    uint32_t     pkt_start_ms;
    union
    {
        ds_stream_data_hdr_t hdr;
        uint8_t              bytes[DS_STREAM_MAX_PAYLOAD];
    } pkt;
} prv_sub_t;

static prv_source_t       s_src[DS_STREAM_MAX_SOURCES];
static volatile uint32_t  s_nsrc;
static prv_sub_t          s_sub;
static ds_stream_send_fn  s_send;
static uint32_t           s_now_ms;         /* time of the current core call */
static uint32_t           s_work[DS_STREAM_WORK_BYTES / 4];   /* frames of one read */

/* Copy a name into a fixed field with a NUL at the end (field cleared first). */
static void prvPutName(char *p, const char *name, size_t field)
{
    memset(p, 0, field);
    if (name != NULL)
    {
        size_t n = strlen(name);
        memcpy(p, name, (n < field - 1u) ? n : field - 1u);
    }
}

/* True when time a is at or after time b (wrap-safe). */
static bool prvTimeReached(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

static bool prvIsSubscriber(const dsSockaddr_t *a)
{
    return s_sub.active && (PRV_ADDR_IP(a) == PRV_ADDR_IP(&s_sub.addr)) && (a->sin_port == s_sub.addr.sin_port);
}

static void prvPutHeader(ds_stream_hdr_t *h, uint8_t kind, uint16_t flags)
{
    h->magic = DS_STREAM_MAGIC;
    h->version = DS_STREAM_PROTOCOL_VERSION;
    h->kind = kind;
    h->flags = flags;
}

/* Send the data packet, then start a new one. A failed send is counted; the
 * sequence increments in both cases, so the host sees the loss. */
static void prvFlush(void)
{
    prv_sub_t *s = &s_sub;
    prv_source_t *ps = &s_src[s->src];
    ds_stream_data_hdr_t *d = &s->pkt.hdr;
    uint16_t flags = 0;
    size_t len;

    if (s->frames == 0u)
    {
        return;
    }
    flags |= s->desc_flag ? DS_STREAM_FLAG_DESCRIPTOR : 0u;
    flags |= (ps->state == DS_SRC_FROZEN) ? DS_STREAM_FLAG_FROZEN : 0u;

    prvPutHeader(&d->h, DS_STREAM_KIND_DATA, flags);
    d->source_id = ps->src->id;
    d->descriptor_version = s->desc_sent;
    d->reserved = 0u;
    d->channel_mask = s->mask;
    d->decimation = (uint16_t)(s->decimation | ((uint16_t)s->mode << 15));
    d->frame_count = s->frames;
    d->sequence = s->sequence;
    d->gap_frames = s->gap_pending;
    /* first_index was set with the first frame (prvEmit). */

    len = PRV_DATA_HDR + (size_t)s->frames * s->nsel * 4u;
    if ((s_send != NULL) && (s_send(&s->addr, s->pkt.bytes, len) > 0))
    {
        ps->cnt.packets_sent++;
    }
    else
    {
        ps->cnt.packets_dropped_tx++;
    }
    s->sequence++;
    s->frames = 0u;
    s->gap_pending = 0u;
    s->desc_flag = false;
}

/* Clear the decimation group (after a gap or at the start). */
static void prvResetGroup(void)
{
    s_sub.phase = 0u;
    memset(s_sub.isum, 0, sizeof(s_sub.isum));
    memset(s_sub.fsum, 0, sizeof(s_sub.fsum));
}

/* Add one output frame (nsel words of 4 bytes) to the packet. */
static void prvEmit(const uint32_t *words, uint64_t index)
{
    prv_sub_t *s = &s_sub;
    if (s->frames == 0u)
    {
        s->pkt.hdr.first_index = index;
        s->pkt_start_ms = s_now_ms;
    }
    memcpy(s->pkt.bytes + PRV_DATA_HDR + (size_t)s->frames * s->nsel * 4u, words, (size_t)s->nsel * 4u);
    s->frames++;
    if (s->frames >= s->max_frames)
    {
        prvFlush();
    }
}

/* Fast path: PICK with decimation 1 and all channels selected. The frames go
 * into the packet as they are, many at a time. */
static void prvCopyFrames(const uint32_t *frames, uint32_t n, uint64_t first)
{
    prv_sub_t *s = &s_sub;
    const uint32_t frame_bytes = (uint32_t)s->nsel * 4u;
    uint32_t done = 0;

    while (done < n)
    {
        uint32_t k = s->max_frames - s->frames;
        if (k > n - done)
        {
            k = n - done;
        }
        if (s->frames == 0u)
        {
            s->pkt.hdr.first_index = first + done;
            s->pkt_start_ms = s_now_ms;
        }
        memcpy(s->pkt.bytes + PRV_DATA_HDR + (size_t)s->frames * frame_bytes,
               (const uint8_t *)frames + (size_t)done * frame_bytes, (size_t)k * frame_bytes);
        s->frames = (uint16_t)(s->frames + k);
        done += k;
        if (s->frames >= s->max_frames)
        {
            prvFlush();
        }
    }
}

/* Put one source frame through the decimation. */
static void prvFrame(const ds_stream_source_t *src, const uint32_t *frame, uint64_t index)
{
    prv_sub_t *s = &s_sub;
    uint32_t out[DS_STREAM_MAX_CHANNELS];
    uint32_t i;

    if (s->phase == 0u)
    {
        s->group_index = index;
    }

    // PICK: the first frame of each group goes out.
    if (s->mode == DS_STREAM_DECIMATE_PICK)
    {
        if (s->phase == 0u)
        {
            for (i = 0; i < s->nsel; i++)
            {
                out[i] = frame[s->sel[i]];
            }
            prvEmit(out, index);
        }
        s->phase = (s->phase + 1u >= s->decimation) ? 0u : s->phase + 1u;
        return;
    }

    // MEAN: add the frame to the sums; at the end of the group, the means go out.
    for (i = 0; i < s->nsel; i++)
    {
        uint32_t w = frame[s->sel[i]];
        switch (src->channel[s->sel[i]].type)
        {
            case DS_ST_I32: s->isum[i] += (int32_t)w; break;
            case DS_ST_F32: { float f; memcpy(&f, &w, 4u); s->fsum[i] += f; break; }
            default:        out[i] = w; break;      /* U32 keeps the last sample */
        }
    }
    if (++s->phase < s->decimation)
    {
        return;
    }
    for (i = 0; i < s->nsel; i++)
    {
        float m;
        switch (src->channel[s->sel[i]].type)
        {
            case DS_ST_I32: m = (float)s->isum[i] / (float)s->decimation; memcpy(&out[i], &m, 4u); break;
            case DS_ST_F32: m = s->fsum[i] / (float)s->decimation;        memcpy(&out[i], &m, 4u); break;
            default: break;
        }
    }
    prvEmit(out, s->group_index);
    prvResetGroup();
}

void dsStreamCoreInit(ds_stream_send_fn send)
{
    s_send = send;
    s_sub.active = false;
}

bool dsStreamCorePoll(uint32_t now_ms)
{
    prv_sub_t *s = &s_sub;
    prv_source_t *ps;
    const ds_stream_source_t *src;
    uint32_t max, n, i;
    uint64_t first;

    s_now_ms = now_ms;
    if (!s->active)
    {
        return false;
    }
    // A lease that is not renewed stops the stream; a partial packet is not sent.
    if (prvTimeReached(now_ms, s->expires_ms))
    {
        s->active = false;
        return false;
    }

    ps = &s_src[s->src];
    src = ps->src;

    // A descriptor change: the packets after it carry the new version and the flag.
    if (ps->desc_version != s->desc_sent)
    {
        prvFlush();
        s->desc_sent = ps->desc_version;
        s->desc_flag = true;
    }

    // One read for each loop: as many frames as the work buffer holds.
    max = DS_STREAM_WORK_BYTES / ((uint32_t)src->channels * 4u);
    first = s->next_index;
    n = src->read(src->ctx, s->next_index, s_work, max, &first);
    if (n > 0u)
    {
        // Later frames than asked: the frames between are lost. The frames of a
        // packet must be continuous, so the packet goes out first.
        if (first > s->next_index)
        {
            uint64_t gap = first - s->next_index;
            uint32_t g32 = (gap > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)gap;
            prvFlush();
            prvResetGroup();
            s->gap_pending = g32;
            ps->cnt.frames_gap += g32;
        }
        // Whole frames need no decimation work: copy them in blocks.
        if ((s->mode == DS_STREAM_DECIMATE_PICK) && (s->decimation == 1u) && (s->nsel == src->channels))
        {
            prvCopyFrames(s_work, n, first);
        }
        else
        {
            for (i = 0; i < n; i++)
            {
                prvFrame(src, &s_work[i * src->channels], first + i);
            }
        }
        s->next_index = first + n;
        ps->cnt.frames_read += n;
    }

    // A partial packet goes out when its oldest frame is DS_STREAM_FLUSH_MS old.
    if ((s->frames > 0u) && prvTimeReached(now_ms, s->pkt_start_ms + DS_STREAM_FLUSH_MS))
    {
        prvFlush();
    }
    return n == max;
}

/* Find a source by its id. Return its index or -1. */
static int prvFindSource(uint8_t id)
{
    uint32_t i;
    for (i = 0; i < s_nsrc; i++)
    {
        if (s_src[i].src->id == id)
        {
            return (int)i;
        }
    }
    return -1;
}

/* The source can update its descriptor in newest(): call it before a DESCRIBE reply. */
static void prvPutSourceEntry(ds_stream_source_entry_t *e, const prv_source_t *ps)
{
    (void)ps->src->newest(ps->src->ctx);
    e->id = ps->src->id;
    e->channels = ps->src->channels;
    e->descriptor_version = ps->desc_version;
    e->state = (uint8_t)ps->state;
    e->rate_hz = ps->src->rate_hz;
    prvPutName(e->name, ps->src->name, sizeof(e->name));
}

/* DESCRIBE: body u8 source_id (0 = list). Reply: status, count, 2 reserved, entries. */
static size_t prvDescribe(const uint8_t *body, size_t blen, uint8_t *tx, size_t tx_max)
{
    uint8_t *b = tx + PRV_HDR;
    size_t len = PRV_HDR + 4u;
    uint32_t i;
    int idx;

    memset(b, 0, 4u);
    if ((blen < 1u) || (body[0] == 0u))
    {
        b[1] = (uint8_t)s_nsrc;
        for (i = 0; (i < s_nsrc) && (len + sizeof(ds_stream_source_entry_t) <= tx_max); i++)
        {
            prvPutSourceEntry((ds_stream_source_entry_t *)(tx + len), &s_src[i]);
            len += sizeof(ds_stream_source_entry_t);
        }
        return len;
    }

    idx = prvFindSource(body[0]);
    if (idx < 0)
    {
        b[0] = DS_STREAM_BAD_SOURCE;
        return len;
    }
    prvPutSourceEntry((ds_stream_source_entry_t *)(tx + len), &s_src[idx]);
    len += sizeof(ds_stream_source_entry_t);
    for (i = 0; (i < s_src[idx].src->channels) && (len + sizeof(ds_stream_channel_entry_t) <= tx_max); i++)
    {
        const ds_stream_channel_t *c = &s_src[idx].src->channel[i];
        ds_stream_channel_entry_t *e = (ds_stream_channel_entry_t *)(tx + len);
        prvPutName(e->name, c->name, sizeof(e->name));
        prvPutName(e->unit, c->unit, sizeof(e->unit));
        e->type = (uint8_t)c->type;
        memset(e->reserved, 0, sizeof(e->reserved));
        e->scale = c->scale;
        e->offset = c->offset;
        len += sizeof(ds_stream_channel_entry_t);
    }
    return len;
}

/* SUBSCRIBE: a new stream from the newest frame, also for the subscriber itself. */
static uint8_t prvSubscribe(const ds_stream_subscribe_t *q, const dsSockaddr_t *from, ds_stream_subscribe_reply_t *r)
{
    prv_sub_t *s = &s_sub;
    const ds_stream_source_t *src;
    uint16_t lease;
    uint32_t i;
    int idx = prvFindSource(q->source_id);

    if (idx < 0)
    {
        return DS_STREAM_BAD_SOURCE;
    }
    src = s_src[idx].src;
    if ((q->channel_mask == 0u) || ((src->channels < 32u) && ((q->channel_mask >> src->channels) != 0u)))
    {
        return DS_STREAM_BAD_MASK;
    }
    if ((q->decimation == 0u) || (q->decimation > PRV_DECIMATION_MAX) || (q->mode > DS_STREAM_DECIMATE_MEAN))
    {
        return DS_STREAM_BAD_DECIMATION;
    }
    if (s->active && !prvIsSubscriber(from))
    {
        return DS_STREAM_FULL;
    }

    lease = (q->lease_ms == 0u) ? (uint16_t)DS_STREAM_LEASE_MS : q->lease_ms;
    lease = (lease < PRV_LEASE_MIN_MS) ? PRV_LEASE_MIN_MS : (lease > PRV_LEASE_MAX_MS) ? PRV_LEASE_MAX_MS : lease;

    s->src = (uint8_t)idx;
    s->addr = *from;
    s->mask = q->channel_mask;
    s->mode = q->mode;
    s->decimation = q->decimation;
    s->nsel = 0u;
    for (i = 0; i < src->channels; i++)
    {
        if ((q->channel_mask & (1u << i)) != 0u)
        {
            s->sel[s->nsel++] = (uint8_t)i;
        }
    }
    s->max_frames = (uint16_t)((DS_STREAM_MAX_PAYLOAD - PRV_DATA_HDR) / ((uint32_t)s->nsel * 4u));
    s->frames = 0u;
    s->sequence = 0u;
    s->gap_pending = 0u;
    s->next_index = src->newest(src->ctx);
    s->desc_sent = s_src[idx].desc_version;
    s->desc_flag = false;
    s->lease_ms = lease;
    s->expires_ms = s_now_ms + lease;
    prvResetGroup();
    s->active = true;

    r->lease_ms = s->lease_ms;
    r->channel_mask = s->mask;
    r->decimation = (uint16_t)(s->decimation | ((uint16_t)s->mode << 15));
    r->max_frames = s->max_frames;
    return DS_STREAM_OK;
}

/* STATUS reply: status, subscribed (0/1), source count, reserved, entries. */
static size_t prvStatus(uint8_t *tx, size_t tx_max)
{
    uint8_t *b = tx + PRV_HDR;
    size_t len = PRV_HDR + 4u;
    uint32_t i;

    b[0] = DS_STREAM_OK;
    b[1] = s_sub.active ? 1u : 0u;
    b[2] = (uint8_t)s_nsrc;
    b[3] = 0u;
    for (i = 0; (i < s_nsrc) && (len + sizeof(ds_stream_status_entry_t) <= tx_max); i++)
    {
        ds_stream_status_entry_t *e = (ds_stream_status_entry_t *)(tx + len);
        e->id = s_src[i].src->id;
        e->state = (uint8_t)s_src[i].state;
        e->reserved = 0u;
        e->frames_read = s_src[i].cnt.frames_read;
        e->frames_gap = s_src[i].cnt.frames_gap;
        e->packets_sent = s_src[i].cnt.packets_sent;
        e->packets_dropped_tx = s_src[i].cnt.packets_dropped_tx;
        len += sizeof(ds_stream_status_entry_t);
    }
    return len;
}

size_t dsStreamCoreControl(const uint8_t *rx, size_t rx_len, const dsSockaddr_t *from,
                           uint8_t *tx, size_t tx_max, uint32_t now_ms)
{
    const ds_stream_hdr_t *h = (const ds_stream_hdr_t *)rx;
    const uint8_t *body = rx + PRV_HDR;
    size_t blen = rx_len - PRV_HDR;
    uint8_t *b = tx + PRV_HDR;
    size_t len = PRV_HDR + 4u;                  /* most replies: header + 4 bytes */

    s_now_ms = now_ms;
    // Not a stream request (a reply, a data packet, no magic): no reply.
    if ((rx_len < PRV_HDR) || (tx_max < PRV_HDR + sizeof(ds_stream_subscribe_reply_t)) ||
        (h->magic != DS_STREAM_MAGIC) || ((h->kind & DS_STREAM_REPLY) != 0u) || (h->kind == DS_STREAM_KIND_DATA))
    {
        return 0u;
    }
    memset(b, 0, 4u);

    if (h->version != DS_STREAM_PROTOCOL_VERSION)
    {
        b[0] = DS_STREAM_BAD_VERSION;
    }
    else
    {
        switch (h->kind)
        {
            case DS_STREAM_KIND_DESCRIBE:
                len = prvDescribe(body, blen, tx, tx_max);
                break;

            case DS_STREAM_KIND_SUBSCRIBE:
            {
                ds_stream_subscribe_reply_t *r = (ds_stream_subscribe_reply_t *)b;
                memset(r, 0, sizeof(*r));
                r->status = (blen < sizeof(ds_stream_subscribe_t)) ? (uint8_t)DS_STREAM_BAD_REQUEST
                          : prvSubscribe((const ds_stream_subscribe_t *)body, from, r);
                len = PRV_HDR + sizeof(*r);
                break;
            }

            // RENEW and UNSUBSCRIBE: only from the subscriber. Reply: status, 0, lease_ms.
            case DS_STREAM_KIND_RENEW:
            case DS_STREAM_KIND_UNSUBSCRIBE:
                if (!prvIsSubscriber(from))
                {
                    b[0] = DS_STREAM_NOT_SUBSCRIBED;
                    break;
                }
                if (h->kind == DS_STREAM_KIND_RENEW)
                {
                    s_sub.expires_ms = now_ms + s_sub.lease_ms;
                }
                else
                {
                    s_sub.active = false;
                }
                b[2] = (uint8_t)s_sub.lease_ms;
                b[3] = (uint8_t)(s_sub.lease_ms >> 8);
                break;

            case DS_STREAM_KIND_STATUS:
                len = prvStatus(tx, tx_max);
                break;

            default:
                b[0] = DS_STREAM_BAD_REQUEST;
                break;
        }
    }
    prvPutHeader((ds_stream_hdr_t *)tx, (uint8_t)(h->kind | DS_STREAM_REPLY), DS_STREAM_FLAG_LAST);
    return len;
}

int dsStreamRegisterSource(ds_stream_source_t *src)
{
    uint32_t n = s_nsrc;

    if ((src == NULL) || (src->read == NULL) || (src->newest == NULL) || (src->id == 0u) || (src->id == 255u) ||
        (src->channels == 0u) || (src->channels > DS_STREAM_MAX_CHANNELS) || (src->channel == NULL) ||
        (n >= DS_STREAM_MAX_SOURCES) || (prvFindSource(src->id) >= 0))
    {
        return -1;
    }
    s_src[n].src = src;
    s_src[n].desc_version = 0u;
    s_src[n].state = DS_SRC_RUNNING;
    memset(&s_src[n].cnt, 0, sizeof(s_src[n].cnt));
    s_nsrc = n + 1u;                    /* published last: the task sees a complete entry */
    return (int)n;
}

bool dsStreamIsActive(int handle)
{
    return s_sub.active && ((int)s_sub.src == handle);
}

void dsStreamDescriptorChanged(int handle)
{
    if ((handle >= 0) && ((uint32_t)handle < s_nsrc))
    {
        s_src[handle].desc_version++;
    }
}

void dsStreamSetState(int handle, ds_source_state_t state)
{
    if ((handle >= 0) && ((uint32_t)handle < s_nsrc))
    {
        s_src[handle].state = state;
    }
}

const ds_stream_counters_t *dsStreamGetCounters(int handle)
{
    return ((handle >= 0) && ((uint32_t)handle < s_nsrc)) ? &s_src[handle].cnt : NULL;
}

/*=============================================================================
 * 2. Task and sockets
 *===========================================================================*/
#if !defined(DS_STREAM_HOST_TEST)

static TaskHandle_t s_task = NULL;
static dsSocket_t   s_sock;
static uint8_t      s_rx[64];                       /* control requests are at most 20 bytes */
static uint8_t      s_tx[DS_STREAM_MAX_PAYLOAD];    /* control replies */

#if (DS_PLATFORM == ESP32)

static bool prvOpenSocket(void)
{
    struct sockaddr_in a;
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_sock < 0)
    {
        return false;
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(DS_STREAM_PORT);
    if (bind(s_sock, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        close(s_sock);
        return false;
    }
    return true;
}

static int32_t prvRecv(dsSockaddr_t *from)
{
    socklen_t l = sizeof(*from);
    return (int32_t)recvfrom(s_sock, s_rx, sizeof(s_rx), MSG_DONTWAIT, (struct sockaddr *)from, &l);
}

/* Send without a wait. lwIP has no buffer count to check (no reserve). */
static int32_t prvSendTo(const dsSockaddr_t *addr, const void *buf, size_t len)
{
    return (int32_t)sendto(s_sock, buf, len, MSG_DONTWAIT, (const struct sockaddr *)addr, sizeof(*addr));
}

static int32_t prvSendData(const dsSockaddr_t *addr, const void *buf, size_t len)
{
    return prvSendTo(addr, buf, len);
}

#else /* FreeRTOS+TCP */

static bool prvOpenSocket(void)
{
    struct freertos_sockaddr a;
    TickType_t zero = 0;

    s_sock = FreeRTOS_socket(FREERTOS_AF_INET, FREERTOS_SOCK_DGRAM, FREERTOS_IPPROTO_UDP);
    if (s_sock == FREERTOS_INVALID_SOCKET)
    {
        return false;
    }
    // No wait for a receive or for a network buffer: the task never blocks in a socket call.
    FreeRTOS_setsockopt(s_sock, 0, FREERTOS_SO_RCVTIMEO, &zero, sizeof(zero));
    FreeRTOS_setsockopt(s_sock, 0, FREERTOS_SO_SNDTIMEO, &zero, sizeof(zero));
    memset(&a, 0, sizeof(a));
    a.sin_port = FreeRTOS_htons(DS_STREAM_PORT);
    if (FreeRTOS_bind(s_sock, &a, sizeof(a)) < 0)
    {
        FreeRTOS_closesocket(s_sock);
        return false;
    }
    return true;
}

static int32_t prvRecv(dsSockaddr_t *from)
{
    socklen_t l = sizeof(*from);
    return (int32_t)FreeRTOS_recvfrom(s_sock, s_rx, sizeof(s_rx), 0, from, &l);
}

static int32_t prvSendTo(const dsSockaddr_t *addr, const void *buf, size_t len)
{
    return (int32_t)FreeRTOS_sendto(s_sock, buf, len, 0, addr, sizeof(*addr));
}

/* Send a data packet only when the reserve of network buffers stays free. */
static int32_t prvSendData(const dsSockaddr_t *addr, const void *buf, size_t len)
{
#if (DS_STREAM_TX_RESERVE > 0)
    if (uxGetNumberOfFreeNetworkBuffers() < (UBaseType_t)DS_STREAM_TX_RESERVE)
    {
        return -1;
    }
#endif
    return prvSendTo(addr, buf, len);
}

#endif /* DS_PLATFORM */

/* Milliseconds since the start, from the tick count. */
static uint32_t prvNowMs(void)
{
    return (uint32_t)(((uint64_t)xTaskGetTickCount() * 1000u) / configTICK_RATE_HZ);
}

static void prvStreamTask(void *pvParameters)
{
    const TickType_t idle_wait = (pdMS_TO_TICKS(DS_STREAM_FLUSH_MS) > 0) ? pdMS_TO_TICKS(DS_STREAM_FLUSH_MS) : 1;
    bool more = false;
    (void)pvParameters;

    if (!prvOpenSocket())
    {
        DS_LOGE("Stream: no socket on port %d", DS_STREAM_PORT);
        vTaskDelete(NULL);
    }
    dsStreamCoreInit(prvSendData);

    for (;;)
    {
        dsSockaddr_t from;
        int32_t n;

        // Wait for new frames (notification) or for the flush time. When frames
        // wait, wait one tick only, so that lower tasks also run.
        (void)ulTaskNotifyTake(pdTRUE, more ? 1 : idle_wait);

        // All control requests that are in the socket. The replies are small
        // and rare, so they do not use the reserve check.
        while ((n = prvRecv(&from)) > 0)
        {
            size_t len = dsStreamCoreControl(s_rx, (size_t)n, &from, s_tx, sizeof(s_tx), prvNowMs());
            if (len > 0u)
            {
                (void)prvSendTo(&from, s_tx, len);
            }
        }
        more = dsStreamCorePoll(prvNowMs());
    }
}

void dsStreamTaskCreate(void)
{
    if (xTaskCreate(prvStreamTask, DS_STREAM_TASK_NAME, DS_STREAM_TASK_STACK_SIZE, NULL,
                    DS_STREAM_TASK_PRIORITY, &s_task) != pdPASS)
    {
        while (1)
        {
            ;
        }
    }
}

void dsStreamDataReady(void)
{
    if (s_task != NULL)
    {
        xTaskNotifyGive(s_task);
    }
}

void dsStreamDataReadyFromISR(BaseType_t *woken)
{
    if (s_task != NULL)
    {
        vTaskNotifyGiveFromISR(s_task, woken);
    }
}

#endif /* !DS_STREAM_HOST_TEST */

#else /* DS_STREAM_ENABLE */

/* ISO C needs one declaration in each translation unit. */
typedef int dsStream_disabled_t;

#endif /* DS_STREAM_ENABLE */

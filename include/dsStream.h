/**
 * @file dsStream.h
 * @brief Continuous data streaming over UDP (optional library feature)
 * @author Sofian Jafar
 * @date 20/12/2026
 *
 * @defgroup stream Stream
 * @ingroup datastream
 * @brief Sequenced blocks of samples from "block sources" to one host
 *
 * The feature is compiled only when DS_STREAM_ENABLE is 1. It runs in its
 * own task on its own UDP port (DS_STREAM_PORT, default 2012), separate
 * from the request/response link.
 *
 * - The application registers block sources before the task starts. Each
 *   source describes itself (name, rate, and for each channel a name, a
 *   unit, a sample type, a scale and an offset) and gives its frames
 *   through a read callback (the library keeps no copy of the data).
 * - One host at a time subscribes with a channel mask and a decimation,
 *   renews its lease, and unsubscribes. Another host gets FULL.
 * - The protocol is in docs/stream-protocol.md.
 *
 * @{
 */

// SPDX-License-Identifier: LicenseRef-PolyForm-Noncommercial-1.0.0
// Copyright (c) 2026 Sofian Jafar

#ifndef DSSTREAM_H_
#define DSSTREAM_H_

#include "datastream.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if (DS_STREAM_ENABLE == 1)

/****** Wire format (docs/stream-protocol.md), little-endian ******/
#define DS_STREAM_MAGIC             0x54535344u /* "DSST" in wire order */
#define DS_STREAM_PROTOCOL_VERSION  1u
#define DS_STREAM_MAX_PAYLOAD       1472u       /* UDP payload on a 1500-byte MTU, no fragmentation */
#define DS_STREAM_MAX_CHANNELS      32u         /* one bit of the channel mask for each channel */
#define DS_STREAM_REPLY             0x80u       /* kind of a reply = kind of the request | 0x80 */

/** Message kinds. */
typedef enum
{
    DS_STREAM_KIND_DESCRIBE    = 1,
    DS_STREAM_KIND_SUBSCRIBE   = 2,
    DS_STREAM_KIND_RENEW       = 3,
    DS_STREAM_KIND_UNSUBSCRIBE = 4,
    DS_STREAM_KIND_STATUS      = 5,
    DS_STREAM_KIND_DATA        = 16,
} ds_stream_kind_t;

/** Status codes in the replies. */
typedef enum
{
    DS_STREAM_OK             = 0,
    DS_STREAM_BAD_SOURCE     = 1,   /* no source with this id */
    DS_STREAM_BAD_MASK       = 2,   /* no channel selected, or a channel the source does not have */
    DS_STREAM_FULL           = 3,   /* another host subscribes */
    DS_STREAM_BAD_VERSION    = 4,   /* protocol version not known */
    DS_STREAM_NOT_SUBSCRIBED = 5,   /* RENEW or UNSUBSCRIBE from an address with no subscription */
    DS_STREAM_BAD_DECIMATION = 6,   /* decimation 0, above 32767, or an unknown mode */
    DS_STREAM_BAD_REQUEST    = 7,   /* unknown kind, or a body that is too short */
} ds_stream_status_t;

#define DS_STREAM_FLAG_DESCRIPTOR   (1u << 0)   /* data: the descriptor changed since the last packet */
#define DS_STREAM_FLAG_FROZEN       (1u << 1)   /* data: the source was frozen when the packet was sent */
#define DS_STREAM_FLAG_LAST         (1u << 0)   /* reply: last (and only) part */

/** Decimation modes. Bit 15 of the decimation field of a data packet is the mode. */
typedef enum
{
    DS_STREAM_DECIMATE_PICK = 0,    /* every Nth frame */
    DS_STREAM_DECIMATE_MEAN = 1,    /* mean of N frames: I32 and F32 channels become F32; U32 keeps the last */
} ds_stream_decimation_mode_t;

/** Common header of each message (8 bytes). */
typedef struct PACKED
{
    uint32_t magic;
    uint8_t  version;
    uint8_t  kind;
    uint16_t flags;
} ds_stream_hdr_t;

/** Header of a data packet (36 bytes); the samples follow. */
typedef struct PACKED
{
    ds_stream_hdr_t h;
    uint8_t  source_id;
    uint8_t  descriptor_version;
    uint16_t reserved;
    uint32_t channel_mask;      /* the channels in the packet, in ascending order */
    uint16_t decimation;        /* bits 0..14: N; bit 15: mode (1 = MEAN) */
    uint16_t frame_count;
    uint32_t sequence;          /* +1 for each packet sent or dropped */
    uint64_t first_index;       /* source index of the first frame */
    uint32_t gap_frames;        /* source frames lost just before this packet */
} ds_stream_data_hdr_t;

/** SUBSCRIBE request body (12 bytes). */
typedef struct PACKED
{
    uint8_t  source_id;
    uint8_t  mode;              /* ds_stream_decimation_mode_t */
    uint16_t decimation;        /* 1..32767 */
    uint32_t channel_mask;
    uint16_t lease_ms;          /* 0 = DS_STREAM_LEASE_MS; limited to 100..60000 */
    uint16_t reserved;
} ds_stream_subscribe_t;

/** SUBSCRIBE reply body (12 bytes). */
typedef struct PACKED
{
    uint8_t  status;
    uint8_t  reserved;
    uint16_t lease_ms;
    uint32_t channel_mask;
    uint16_t decimation;        /* as in the data packet */
    uint16_t max_frames;        /* frames in a full data packet */
} ds_stream_subscribe_reply_t;

/** DESCRIBE: one source (24 bytes). */
typedef struct PACKED
{
    uint8_t  id;
    uint8_t  channels;
    uint8_t  descriptor_version;
    uint8_t  state;             /* ds_source_state_t */
    float    rate_hz;
    char     name[16];
} ds_stream_source_entry_t;

/** DESCRIBE: one channel (32 bytes). */
typedef struct PACKED
{
    char     name[12];
    char     unit[8];
    uint8_t  type;              /* ds_sample_type_t */
    uint8_t  reserved[3];
    float    scale;
    float    offset;
} ds_stream_channel_entry_t;

/** STATUS: one source (20 bytes). */
typedef struct PACKED
{
    uint8_t  id;
    uint8_t  state;
    uint16_t reserved;
    uint32_t frames_read;
    uint32_t frames_gap;
    uint32_t packets_sent;
    uint32_t packets_dropped_tx;
} ds_stream_status_entry_t;

/****** Source description ******/

/** Sample type of one channel. Every sample is 4 bytes. */
typedef enum
{
    DS_ST_I32 = 2,      /* signed integer, for example ADC counts */
    DS_ST_F32 = 3,      /* IEEE 754 float */
    DS_ST_U32 = 4,      /* unsigned integer, for example flags or a sample number */
} ds_sample_type_t;

/** State of a source (dsStreamSetState), given in DESCRIBE, STATUS and the data flags. */
typedef enum
{
    DS_SRC_RUNNING = 0, /* new frames come in */
    DS_SRC_FROZEN  = 1, /* the source keeps its history and adds no frames */
    DS_SRC_STOPPED = 2, /* the source is not started */
} ds_source_state_t;

/** One channel of a source. Engineering value = raw * scale + offset. */
typedef struct
{
    const char       *name;     /* at most 11 characters are sent */
    const char       *unit;     /* at most 7 characters are sent */
    ds_sample_type_t  type;
    float             scale;
    float             offset;
} ds_stream_channel_t;

/** A block source. The application keeps it in memory for all the run time. */
typedef struct
{
    uint8_t              id;        /* 1..254, unique */
    const char          *name;      /* at most 15 characters are sent */
    uint8_t              channels;  /* 1..DS_STREAM_MAX_CHANNELS */
    float                rate_hz;   /* nominal frames each second */
    ds_stream_channel_t *channel;   /* [channels] */

    /** Copy at most max_frames frames to dst, starting at frame "index", or at
     *  the oldest frame that is kept after it. Write the index of the first
     *  copied frame to *first (never lower than index). Return the number of
     *  frames copied (0 = no new data). It runs in the stream task; never block. */
    uint32_t (*read)(void *ctx, uint64_t index, void *dst, uint32_t max_frames, uint64_t *first);
    /** Index after the newest complete frame (a new stream starts there). The
     *  library also calls it before each DESCRIBE reply, so a source can update
     *  its descriptor (scale, offset, rate) here. */
    uint64_t (*newest)(void *ctx);
    void                *ctx;       /* given to each callback */
} ds_stream_source_t;

/****** Application API ******/

/** Create the stream task. Call it after the network is up, next to dsUDPTaskCreate(). */
void dsStreamTaskCreate(void);

/** Register a source. Call it before dsStreamTaskCreate().
 *  @return a handle (>= 0), or -1 (table full, id 0 or 255, id used, bad channel count, no callback). */
int  dsStreamRegisterSource(ds_stream_source_t *src);

/** Wake the stream task: new frames are available. Task context. */
void dsStreamDataReady(void);

/** Wake the stream task from an interrupt.
 *  @param woken set to pdTRUE if a context switch is necessary (portYIELD_FROM_ISR). */
void dsStreamDataReadyFromISR(BaseType_t *woken);

/** @return true if the host subscribes to this source (the source can idle when false). */
bool dsStreamIsActive(int handle);

/** The scale, offset, type or rate changed. Change the values first, then call
 *  this: the next data packet has DS_STREAM_FLAG_DESCRIPTOR. */
void dsStreamDescriptorChanged(int handle);

/** Set the state of a source (default DS_SRC_RUNNING). */
void dsStreamSetState(int handle, ds_source_state_t state);

/** Library counters of a source (also in the STATUS reply). */
typedef struct
{
    uint32_t frames_read;           /* frames read from the source */
    uint32_t frames_gap;            /* frames lost before the library (store overrun, freeze, slow read) */
    uint32_t packets_sent;
    uint32_t packets_dropped_tx;    /* reserve not free, or the send failed */
} ds_stream_counters_t;

/** @return the counters of a source, or NULL for a bad handle. */
const ds_stream_counters_t *dsStreamGetCounters(int handle);

/****** Core functions (internal; used by the task and by the host unit test) ******/

/** Send one datagram to addr. Return the number of bytes sent, or a value <= 0. */
typedef int32_t (*ds_stream_send_fn)(const dsSockaddr_t *addr, const void *buf, size_t len);

void   dsStreamCoreInit(ds_stream_send_fn send);
size_t dsStreamCoreControl(const uint8_t *rx, size_t rx_len, const dsSockaddr_t *from,
                           uint8_t *tx, size_t tx_max, uint32_t now_ms);
bool   dsStreamCorePoll(uint32_t now_ms);  /* true: more frames wait, poll again soon */

#endif /* DS_STREAM_ENABLE */

/** @} */ // end of stream group

#endif /* DSSTREAM_H_ */

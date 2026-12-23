# Datastream stream protocol, version 1

The stream feature sends continuous, sequenced blocks of samples from a device to one host over UDP. It is separate from the request/response protocol of the registers and parameters. The device compiles it only with `DS_STREAM_ENABLE` 1 (from library v0.4.0.0).

## 1. Summary

- **Port:** one UDP port (`DS_STREAM_PORT`, default 2012) for the control messages and the data.
- **Sources:** the device registers *block sources*, for example an 8-channel ADC at 48 kHz. Each source describes itself: name, rate, and for each channel a name, a unit, a sample type, a scale and an offset.
- **Subscription:** one host at a time subscribes to one source with a channel mask and a decimation. The device sends the data to the address (IP and port) of the request; this address identifies the subscriber. The host renews a lease; when the lease ends, the stream stops. Another host gets status FULL.
- **Loss:** each data packet has a sequence number and the absolute sample index of its first frame, so the host finds each loss and calculates the time of each sample.
- **Size:** a datagram has at most 1472 bytes of UDP payload (no IP fragmentation on a 1500-byte MTU).
- **Byte order:** little-endian for all fields and samples.

## 2. Common header (8 bytes)

| Offset | Field | Type | Value |
|---|---|---|---|
| 0 | magic | u32 | `0x54535344` (bytes `'D' 'S' 'S' 'T'`) |
| 4 | version | u8 | 1 |
| 5 | kind | u8 | message kind. A reply has the kind of its request + `0x80` |
| 6 | flags | u16 | for each kind (below) |

The device ignores a datagram with a different magic, a reply kind, or kind 16 (data). It answers each other request. An unknown protocol version gets the reply status BAD_VERSION; an unknown kind gets BAD_REQUEST.

## 3. Control messages (host → device)

Each reply starts with the common header (kind + `0x80`, flags bit 0 = last part, always 1) and a status byte.

**Status codes:** 0 OK, 1 BAD_SOURCE, 2 BAD_MASK, 3 FULL (another host subscribes), 4 BAD_VERSION, 5 NOT_SUBSCRIBED (RENEW or UNSUBSCRIBE from another address), 6 BAD_DECIMATION, 7 BAD_REQUEST.

### 3.1 DESCRIBE (kind 1)

Request body: `u8 source_id`. 0 (or no body) = the list of all sources.

Reply body:

| Offset | Field | Type |
|---|---|---|
| 0 | status | u8 |
| 1 | source count (list only; else 0) | u8 |
| 2 | reserved | u16 |
| 4 | source entries (list: one for each source; one source: one entry, then its channel entries) | |

**Source entry (24 bytes):**

| Offset | Field | Type |
|---|---|---|
| 0 | id | u8 (1..254) |
| 1 | channels | u8 (1..32) |
| 2 | descriptor_version | u8 |
| 3 | state | u8: 0 RUNNING, 1 FROZEN, 2 STOPPED |
| 4 | rate_hz | f32, nominal frames per second |
| 8 | name | 16 bytes, NUL-terminated |

**Channel entry (32 bytes):**

| Offset | Field | Type |
|---|---|---|
| 0 | name | 12 bytes, NUL-terminated |
| 12 | unit | 8 bytes, NUL-terminated |
| 20 | type | u8: 2 I32, 3 F32, 4 U32 |
| 21 | reserved | 3 bytes |
| 24 | scale | f32 |
| 28 | offset | f32 |

Engineering value = raw × scale + offset. The device updates the descriptor before each DESCRIBE reply, so the reply has the values that apply now. A source with 32 channels gives a reply of 1060 bytes, so a reply is always one datagram.

### 3.2 SUBSCRIBE (kind 2)

Request body (12 bytes):

| Offset | Field | Type | Meaning |
|---|---|---|---|
| 0 | source_id | u8 | |
| 1 | mode | u8 | 0 PICK (every Nth frame), 1 MEAN (mean of N frames) |
| 2 | decimation | u16 | N, 1..32767 |
| 4 | channel_mask | u32 | bit c = channel c; at least one, only channels of the source |
| 8 | lease_ms | u16 | 0 = device default; limited to 100..60000 |
| 10 | reserved | u16 | 0 |

Reply body (12 bytes): `u8 status, u8 reserved, u16 lease_ms, u32 channel_mask, u16 decimation (bit 15 = mode), u16 max_frames` (frames in a full data packet).

- **Each SUBSCRIBE starts a new stream** at the newest frame of the source, with sequence 0. This applies also to a SUBSCRIBE from the subscriber itself (to change the source, the channels, the decimation or the lease). The frames that the device packed for the old stream are not sent.

### 3.3 RENEW (kind 3) and UNSUBSCRIBE (kind 4)

Request: no body. Reply body: `u8 status, u8 reserved, u16 lease_ms`. Only the address of the subscriber can renew or stop the stream; another address gets NOT_SUBSCRIBED.

Renew the lease at least every lease / 3. When the lease ends, the device stops the stream and does not send its partial packet.

### 3.4 STATUS (kind 5)

Request: no body. Reply body: `u8 status, u8 subscribed (0 or 1), u8 source count, u8 reserved`, then for each source 20 bytes:

| Offset | Field | Type |
|---|---|---|
| 0 | id | u8 |
| 1 | state | u8 |
| 2 | reserved | u16 |
| 4 | frames_read | u32: frames read from the source |
| 8 | frames_gap | u32: frames lost before the library (store overrun, freeze, slow read) |
| 12 | packets_sent | u32 |
| 16 | packets_dropped_tx | u32: not sent (network buffers below the reserve, or the send failed) |

## 4. Data packet (device → host, kind 16)

| Offset | Field | Type | Meaning |
|---|---|---|---|
| 0 | common header | 8 B | flags bit 0: the descriptor changed since the last packet; bit 1: the source was FROZEN |
| 8 | source_id | u8 | |
| 9 | descriptor_version | u8 | the version of the descriptor that applies to this packet |
| 10 | reserved | u16 | 0 |
| 12 | channel_mask | u32 | the channels in the packet, in ascending order |
| 16 | decimation | u16 | bits 0–14: N; bit 15: mode (1 = MEAN) |
| 18 | frame_count | u16 | frames in this packet |
| 20 | sequence | u32 | +1 for each packet sent *or dropped* |
| 24 | first_index | u64 | source index of the first frame (before decimation) |
| 32 | gap_frames | u32 | source frames lost just before this packet |
| 36 | payload | | frame_count × selected channels × 4 bytes, frame by frame |

- **Sample types:** the type of each channel comes from DESCRIBE. With MEAN, an I32 or an F32 channel gives F32; a U32 channel (for example flags or a sample number) gives the last sample of the N frames.
- **Time:** frame k of a packet has the source index first_index + k × N, at time index / rate_hz.
- **Loss on the network or at the device reserve:** a jump in `sequence`.
- **Loss on the device:** `gap_frames` > 0. The frames of a packet are always continuous: a gap starts a new packet, and the decimation starts a new group.
- **Descriptor change:** after a range change or a calibration, the device increments the descriptor version and sets flag bit 0. Read DESCRIBE again.
- **Structs:** `dsStream.h` has a packed struct for each message (`ds_stream_data_hdr_t`, `ds_stream_subscribe_t`, and so on).
- **Packet size:** the device sends a packet when it is full (`max_frames`), or when its oldest frame is `DS_STREAM_FLUSH_MS` old (default 10 ms).

## 5. Data rate examples

| Selection | Frames in a packet | Packets/s | Wire rate |
|---|---|---|---|
| 8 × I32 at 48 kHz | 44 | ≈ 1091 | ≈ 13 Mbit/s |
| 4 × I32 at 48 kHz | 89 | ≈ 540 | ≈ 6.5 Mbit/s |
| 8 × I32, decimation 10 | 44 | ≈ 109 | ≈ 1.3 Mbit/s |

On the host, use a socket receive buffer of at least 4 MB (`SO_RCVBUF`).

## 6. Test tools

- `tools/test_stream.py`: DESCRIBE, STATUS, a probe, and a stream with loss, gap and index checks, a rate report, and CSV or raw recording.
- `tests/host`: `make -C tests/host` runs the unit test of the core. `make -C tests/host sim_board` builds a device simulator for the PC (the same core, a real UDP socket, a synthetic 48 kHz source).

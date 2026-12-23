# Changelog

All notable changes to the Datastream library.

## [0.4.0.0] - 2026-12-20

- New optional feature: data stream over UDP (`dsStream.h`, `src/dsStream.c`, `DS_STREAM_ENABLE`, default 0). A device registers block sources that describe themselves (channels with a name, a unit, a type I32 / F32 / U32, a scale and an offset). A host subscribes on its own port (`DS_STREAM_PORT`, default 2012) with a channel mask and a decimation (every Nth frame or the mean of N), and renews a lease (default 2 s). Each data packet has a sequence number, the absolute index of its first frame and the frames lost before it. One host at a time subscribes; another host gets FULL. Each SUBSCRIBE starts a new stream. Protocol version 1: `docs/stream-protocol.md`, with a packed struct for each message in `dsStream.h`.
- The library keeps no copy of the data: it gets the frames through the `read` callback of the source, from the store of the application. `dsStreamSetState()` gives the state (RUNNING, FROZEN, STOPPED) to the host. The task reads at most `DS_STREAM_WORK_BYTES` (8 KB) in each loop.
- The stream task never blocks in a socket call. On FreeRTOS+TCP it sends a data packet only when `DS_STREAM_TX_RESERVE` (16) network buffers stay free; else the packet is dropped and counted, and the host sees a jump in the sequence. Default priority `tskIDLE_PRIORITY + 5`, below the request/response tasks.
- The library calls the `newest()` callback of a source also before each DESCRIBE reply, so the source can update its scale, offset and rate there; DESCRIBE then gives the values that apply now.
- Fast path: with PICK, decimation 1 and all channels selected, the frames go into the packet in blocks, with no work for each frame.
- `DS_STREAM_OPTIMIZE_O2` (default 0): builds `dsStream.c` with `-O2` (`#pragma GCC optimize`) in a project that builds with less optimisation.
- Tests: `tests/host` (unit test of the core on the PC, 366 checks; a device simulator `sim_board`), `tools/test_stream.py` (DESCRIBE, STATUS, a probe, a lease test, a stream with loss, gap and index checks, CSV or raw recording). Over a real socket on the PC: 8 × I32 at 48 kHz gives about 1091 packets/s with no loss. On an STM32H747 (SCE-CC), 16 channels at 48 kHz: 1 309 101 packets in 600 s with no loss, about 27 % of the CM4 at 240 MHz.
- Cost with `DS_STREAM_ENABLE 1` on a Cortex-M4 (-O0): about 5.0 KB code and 11.6 KB static RAM. With 0, nothing is compiled. No change to the request/response protocol.

## [0.3.6.0] - 2026-12-05

- TCP: reply batching. One receive reads all the requests that are in the socket (up to `DS_TCP_TX_BUFFER_SIZE / 8`, 128 by default), and one send sends all their replies. A pipelined write of 96 requests gives one TCP segment, not 96. On FreeRTOS+TCP a client that is lost during such a write now holds one or two of the shared segment descriptors, so the other TCP sockets keep working (before: no TCP data for about 12 s in the test, and up to about 60 s after a cable pull). Measured on an STM32H7: 96 requests in one write went from about 10 000 to about 80 000–115 000 reads per second; single requests are not slower (about 1 700 per second). No client change is necessary: TCP keeps no message boundaries.
- TCP: before a system command, the task sends the replies of the earlier requests of the same read, so a `RESET_FIRMWARE` does not lose them. If that send fails (the client is gone), the task still processes the received command, as before, and then closes the connection.
- TCP: a partial send is completed with more sends. A failed send closes the connection. Before, a short send was ignored, and the client then read misaligned replies.
- TCP: the task keeps a request block and a reply block of `DS_TCP_TX_BUFFER_SIZE` bytes each in static RAM (2 KB by default).
- TCP on ESP32: the same code through lwIP. It builds with ESP-IDF v5.5.2 (no warnings); not yet tested on an ESP32.
- Documents: new section "TCP Clients: Pipelined Requests" in `USER_INTEGRATION_GUIDE.md`.
- Documents: new section "UDP Clients: Request Rate" in `USER_INTEGRATION_GUIDE.md`, and a note in `README.md`. A UDP client sends one request in each packet, with at least 100 µs between requests, or bursts of at most 16. Faster requests overflow the UDP socket queue, and the stack discards them with no error. Measured on an STM32H7 with FreeRTOS+TCP: 96 requests with no gap got about 17–20 replies; with a 100 µs gap, all 96. No code change.

## [0.3.5.0] - 2026-12-04

- TCP: the listening socket stays open, with a backlog of 2. A client that connects again directly after its close is accepted on the first attempt. Before, the first attempt got a reset while the task opened a new listening socket.
- TCP: a second client that connects while one is served is refused. The task closes its connection (FIN) within `DS_TCP_ACCEPT_POLL_MS` (default 50 ms), so the client does not wait for a timeout.
- TCP: new macros `DS_TCP_RX_BUFFER_SIZE` (2048), `DS_TCP_TX_BUFFER_SIZE` (1024), `DS_TCP_RX_WINDOW_MSS` (2) and `DS_TCP_TX_WINDOW_MSS` (1) for the FreeRTOS+TCP socket. The old fixed 128-byte buffers caused a stall of about 200 ms after each 16 packets when a client sent requests without waiting for each reply. Measured on an STM32H7: 96 such requests went from 115 to about 10 500 reads per second. Each connection takes about 3 KB more heap.
- TCP on ESP32: the same behaviour through lwIP (`select()` finds a waiting client; `SO_RCVTIMEO` sets the poll interval). Not yet built or tested on an ESP32.

## [0.3.4.1] - 2026-12-03

- TCP: the task assembles whole 8-byte packets from short reads. Before, a short read was a size error, and every later packet of the connection was misaligned and decoded as a random command. A zero-byte read is a receive timeout on FreeRTOS (wait again) and a closed connection on ESP32 (close).

## [0.3.4.0] - 2026-12-02

- New reply `VALUE_ERROR` (-10, "Value error").
- New weak hooks `dsParameterValidateCallback()` and `dsRegisterValidateCallback()`, called before a write is stored. Returning false refuses the value: nothing is written, no set callback runs, and the reply is `VALUE_ERROR`. The defaults accept every value, so existing applications behave as before.
- DSHub should name reply -10; until it does, it shows an unnamed error code.

## [0.3.3.1] - 2026-11-13

- `PACKET_SIZE_ERROR` replies carry address 0 instead of repeating the previous reply's address.

## [0.3.3.0] - 2026-11-13

- Version aligned with DSHub 0.3.3, which speaks this protocol; the fourth part restarts at 0.
- Fixed system command replies carrying the previous reply's status: `dsProcessPacket()` now sets the status from the command's reply.
- Take Control replies now carry a value of 0 instead of the previous reply's value.

## [0.2.4.1] - 2026-06-24

- Added `CHANGELOG.md` to document the library release history.
- Updated system command documentation in `README.md` and `USER_INTEGRATION_GUIDE.md`.
- Changed the current API for system command handling for easier integration:
  - `dsProcessSysCommand(ds_sys_command_t command, uint32_t inValue, uint32_t *outValue, reply_t *reply)`
  - `dsProcessUserSysCommand(ds_sys_command_t command, uint32_t inValue, uint32_t *outValue, reply_t *reply)`
- Explicitly documented that built-in system commands `READ_FLASH`, `WRITE_FLASH`, and `RESET_FIRMWARE` are processed by `dsProcessSysCommand()` and user commands are forwarded to `dsProcessUserSysCommand()`.
- From now on the version number has a new sub version [1].[2].[3].[4]
    * [1].[2].[3] should be consistant with DSHub, when library is changed and a change is reflected on DSHub.
    * [4] changes in the datastream library that do not need to update DSHub.

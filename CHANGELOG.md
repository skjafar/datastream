# Changelog

All notable changes to the Datastream library.

## [Unreleased]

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

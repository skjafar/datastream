# Changelog

All notable changes to the Datastream library.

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

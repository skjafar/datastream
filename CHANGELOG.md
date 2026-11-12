# Changelog

All notable changes to the Datastream library.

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

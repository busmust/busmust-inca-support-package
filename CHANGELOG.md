# BMJ2534 1.1.0.1 release notes

- Added J2534 05.00 support. Applications can open several CAN or CAN FD ports and set the rate for each port independently. INCA uses API 0404.
- Applications with listen-only support can monitor the bus on compatible ports. The connection fails if the driver cannot confirm listen-only mode.
- Improved burst transmission and recovery after a bit rate mismatch.
- On devices with separate queue controls, clearing the J2534 05.00 transmit queue keeps reception active under normal bus conditions.

## Upgrade and rollback

Close INCA and other J2534 applications, then run `Install.cmd` from the fully extracted Windows package.
If you use vendor extensions, update the application and its companion libraries before the driver. To roll back, restore the driver first, then the application and its libraries.

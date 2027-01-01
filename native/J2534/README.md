# BUSMUST Windows J2534 implementation

Build the four native projects for Win32 and x64 in Release mode with `Build-Native.ps1`.
Supply external maintained BMAPI SDK headers.
The repository does not contain a BMAPI implementation or modify ETAS binaries.
`BMJ2534.Version.props` sets the PE and J2534 DLL product versions.
Firmware, API and BMAPI Runtime versions are reported separately.

| Runtime component | Win32 | x64 |
| --- | --- | --- |
| 04.04 core | `BMJ25332.dll` | `BMJ2534.dll` |
| 04.04 endpoint | `BMJ2534Endpoint.dll` | `BMJ2534Endpoint.dll` |
| 05.00 provider | `BMJ2534V0500_32.dll` | `BMJ2534V0500_64.dll` |
| Configuration utility | `BMJ2534Config.exe` | `BMJ2534Config.exe` |

Each architecture needs its matching `BMAPI.dll` beside the driver. The
default package installs the 04.04 core, compatibility endpoint and 05.00 provider.
The x64 endpoint adapts INCA's outer pointer lists and converts legacy CAN, CAN FD
and ISO 15765 calls to the selected backend. Applications that load the 04.04
core by filename can keep using its original path under `runtime/x86` or
`runtime/x64`. It has no separate registration.

Use the customer installer to register each provider with its persisted installation
ownership ID. In each Windows registry view, `SOFTWARE\PassThruSupport.04.04\BUSMUST - BMJ2534`
points to the endpoint and `SOFTWARE\PassThruSupport.05.00\BUSMUST - BMJ2534` points
to the native DLL for that architecture. The endpoint's `BUSMUSTBackend` value
marks the upgraded compatibility entry. Native providers declare
`BUSMUSTAdapterContract=queue-v1` and share the installation ID. The endpoint
uses the saved compatible revision or the highest supported installed revision.
The queue adapter checks the provider's cancellation and runtime-probe exports;
the runtime probe checks adjacent BMAPI bindings without opening hardware.
`ConfigApplication` points to the configuration utility. Device selection is one versioned Auto/Manual record per Windows user, including
termination and the exact Manual UID/port. Explicit selectors take priority.
Auto resolves a unique eligible physical channel on every Open and never stores
its UID; an active connection cannot hot-switch. Zero/many candidates fail.
Manual absence never substitutes; corrupt records return an error.
See `../../tests/README.md` for public mock regression.

`BMJ2534Config.exe --enumerate-json` is read-only discovery over the same growing
BMAPI enumeration buffer and local CAN/CAN FD capability filter. It opens no
channel, changes no bus configuration and writes no selection. The normal dialog
provides one complete channel list in BMAPI order, device-notification refresh
with a manual fallback, firmware version readback, Off/120-ohm termination,
sampling-point settings, driver API selection, Save and Cancel. Use
`BMJ2534Config.exe --providers-json` to report registered backend availability.
Names follow BMAPI; full UID/port
identities bind saved selections. Custom sampling binds to the selected Manual
channel: CAN uses the nominal value; CAN FD uses both nominal and data values.
Defaults are 75% nominal and 80% data. Chinese
and English resources follow the saved ETAS language preference without changing
it. Nominal/data rates are configured in the INCA
workspace; this dialog does not implement workspace parameter synchronization.

The implementation supports raw Classic/FD and Classic/FD ISO-TP, filters,
periodic messages, bounded RX/TX queues and the declared SAE/GM FD namespaces.
Unsupported services return errors. Standard HS_CAN_TERMINATION uses 0/3; GM's
separate parameter uses 0/1. A failed native control query is distinct from valid
Bus-Off status. On 04.04 the driver attempts recovery on the affected port and
backs off between attempts while the fault persists. After a reset timeout it
checks the controller mode, rates and outstanding transmission before allowing
new writes. Internal-loopback confirmations cannot complete a physical send.
04.04 uses `BM_RecoverBusOff` on the affected port. Before resuming it verifies
that TXBO is clear and the mode and bit rates match. On runtimes without
`BM_CancelWrite`, recovery that requires cancelling a legacy synchronous
listener keeps transmission paused. Channel reinitialization remains available.
The 05.00 provider requires this export. On 05.00 the application
receives a LINK_DOWN indication and requests recovery with BUS_ON on that channel.
Cancelling a submitted 05.00 frame, including after a transmit error-passive
timeout, can briefly stop the affected port to abort a controller retry. While
stopped, that port cannot receive or acknowledge incoming CAN frames. Reception
resumes on the same channel when the controller restarts. A bus-off port waits
for BUS_ON. Other ports continue operating.
Successful recovery preserves the channel configuration, filters and periodic messages.
If directional TX clear is unavailable, the 05.00 driver stops the affected
port and uses BMAPI to retire the outstanding transmission. After LINK_DOWN,
the application can call BUS_ON on the same channel. A failed BUS_ON reports
ERR_INIT_FAILED. The application can request BUS_ON again once the fault clears.
For 04.04, an unsupported directional clear permits local cancellation.
Disconnect runs full clear and CAN-off even when directional TX clear is unsupported.

See the root README files for the customer workflow and boundaries, and
../../THIRD_PARTY.md plus third_party/ for retained upstream sources and terms.

The private diagnostic sink is independent of TraceEnabled/OutputDebugString.
Live devices retain a session; its last owner requests a bounded asynchronous
drain, with a module reference held only by that writer. Producer calls do not
write files or wait for its queue lock. Default polling and payloads are omitted;
channel health appears every 30 seconds and on normal stop. See the root README
for path, retention, rate limits, privacy and diagnostic visibility limitations.
The writer uses a 128-record queue and a 128-record/second budget; overflow is
summarized. At most two writers may be active or retiring. Logs rotate at 4 MiB
with two backups and normally retain the latest eight sessions without deleting
active files. Unwritable storage does not change communication results.

## Channel sample points

Both revision DLLs and the installed 04.04 endpoint expose the optional
`J2534ExtConfigureCanTimingV1` vendor extension declared in `bmj2534_timing.h`.
The caller supplies the active bitrates in bit/s and selects the nominal
phase (bit 0), the FD data phase (bit 1), or both. Sample points are whole
percentages from 1 through 99. A zero mask reads the current hardware values.
Writes verify hardware readback for both active phases and preserve the
unselected phase. The setting belongs to the open channel. Closing it leaves
the saved configuration for the next open intact.

The two interfaces share BMAPI initialization when loaded in the same process
against the same runtime image. Each active interface retains its adapter-wide
lease. The other interface can scan and use a different adapter. A scan marks
visible ports of an adapter held by the other interface as busy. Multiple ports
on one adapter can be opened together through the same 05.00 interface.

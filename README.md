# BUSMUST INCA J2534 Support Package

[简体中文](README.zh-CN.md) · [1.1.0.1 release notes](CHANGELOG.md)

For illustrated Chinese instructions, open the [BUSMUST INCA connection guide](先看这里_BUSMUST设备接入INCA指南.pdf).

Connect local BUSMUST CAN and CAN FD ports to Windows J2534 clients. The package
includes the J2534 05.00 provider, an INCA compatibility entry, the BUSMUST
configuration dialog and the matching BMAPI runtime. Install the BUSMUST USB driver
separately. An INCA installation
and the licences for the INCA features you use remain your responsibility.

The 05.00 provider exposes Classic CAN and CAN FD on separately named physical
ports and supports ISO 15765 logical channels. Select the matching DLL for a
client that uses native 05.00 discovery. The
32-bit filename is `BMJ2534V0500_32.dll` and the 64-bit filename is `BMJ2534V0500_64.dll`.
Each scanned name identifies one hardware port. Clients can open several ports
at once and choose the nominal and data rates independently for each connection.
INCA uses its existing BUSMUST supplier entry and the 04.04 application interface.
The entry sends CAN, CAN FD and ISO 15765 traffic through the installed 05.00 provider.

## Download

Open [GitHub Releases](https://github.com/busmust/busmust-inca-support-package/releases)
and download the Windows installation ZIP from the latest release.
This is the ready-to-install package for Windows x86/x64; the automatically
created **Source code** archives are for developers and do not contain the runtime.
The package includes the illustrated Chinese guide, both READMEs and runtime licences.
Source mirror: [Gitee](https://gitee.com/busmust/busmust-inca-support-package).

## Install once

1. Extract the complete customer ZIP to a local directory. Exit INCA and its hardware service.
2. Double-click `Install.cmd` and accept the Windows administrator prompt.
   No connected hardware is required for installation.
3. Start INCA using its original shortcut. Add a J2534 system and select
   **BUSMUST - BMJ2534**. Keep the API version at **0404** and click **Apply**.
4. Use INCA's external device configuration button to open
   **BUSMUST J2534 Device Configuration**. Use **Auto** for exactly one available
   physical CAN/CAN FD channel, or **Manual** to select one complete channel name,
   for example `BM-USB-XL4(serial number) CH2`.
5. Choose **Off** or **120 Ω** termination to match your physical bus. **Save**
   closes the dialog. The channel selection takes effect the next time the hardware is opened.
   **Driver API** uses the highest compatible installed backend by default. To switch
   to a different installed backend, choose it, save, then restart INCA.
6. Check the bit rates in INCA and press `F3` to initialise the hardware. Run the experiment,
   press `F11` to start measurement and `F9` to stop it.

You can also open the configuration dialog from the Windows Start menu under
**BUSMUST**. Do not enable an additional terminator if the bus is already correctly
terminated. Mode and termination are saved per Windows user; Manual also saves
the selected device and physical port.

Fresh installations use `%ProgramW6432%\BUSMUST\INCA-J2534`. New packages automatically
update an existing registered BUSMUST installation in its current directory. Keep the PDF
guide and READMEs from the extracted package if you need them for later reference;
they are not copied to the installation directory. Document encryption or locks
do not affect installation. The downloaded ZIP and other extracted files can be
deleted after a successful installation. No INCA executable, ETAS DLL, ETAS global
setting or system PATH is changed.

## New devices, multiple devices and channel changes

After connecting a new device,
open the configuration dialog, select its port, save and reinitialise
INCA. Reinstallation is unnecessary for models supported by the installed BMAPI
and USB driver. A later new hardware model can require a driver/BMAPI update.
Select a channel by its complete model, serial number and physical port name.
The list refreshes on Windows device notifications and preserves the selected
channel; use **Refresh** if needed. A missing saved channel is marked unavailable and cannot be saved; it
is never silently replaced. Selecting a valid channel clears that state.
LIN, remote and virtual
channels are excluded. The interface follows INCA's saved Chinese or English
language preference; other languages use English.

Without configuration, the default is **Auto with termination Off**. Every Open
resolves Auto once: exactly one available local physical CAN/CAN FD channel is
used; zero fails as disconnected and more than one requires Manual selection.
One four-channel device counts as four; two single-channel devices count as two.
Auto does not bind to a device, so after Close you can replace single-channel
device A with B and open again without configuration. Auto can save its own
Off/120-ohm choice. An active connection never hot-switches to a replacement.

**Manual** saves the selected device and port and fails if it is absent, even if another
unique device is available. Only Save of a different Manual choice or a return to
Auto changes that binding. Corrupt or unreadable settings return an error.
Release the hardware before changing settings, then reinitialise it as described below.
Different Windows users configure their own selection.

Configure the port before initialising hardware. When already connected, release
INCA's hardware connection before opening Config; occupied channels may otherwise
be absent. The following sequence was verified on INCA 7.4.3 without exiting INCA:

1. Stop measurement, save the experiment and return to the database window (`Ctrl+F7` from hardware configuration).
2. Once, create an empty workspace with `Edit → Add → Workspace`; add no hardware and reuse it later.
3. Select that empty workspace, activate it with `Ctrl+K`, confirm closing the old editors, then **open its hardware configuration with `Ctrl+F3`**.
4. Open Config from the BUSMUST Start-menu folder, select the channel, change settings and save.
5. Return to the original workspace, use `Ctrl+K`, `Ctrl+F3`, then `F3` to initialise and run its experiment.

Stopping measurement or merely activating the empty workspace does not complete
the release. The included Chinese PDF illustrates the sequence on page 4.
Installation, updates and removal still require normal exit of INCA and other clients.

This is a per-user default for subsequent connections, not a separate binding
stored in each INCA workspace. Set nominal/data bit rates and other communication
parameters in INCA's hardware configuration; the external dialog does not write
those workspace parameters.

The supported range is **INCA 7.X.X**. The verified environment records are listed
separately below; an unlisted combination is not claimed as tested.

| INCA version | Verified operating system |
|---|---|
| 7.3.7 | Windows 10 |
| 7.4.3 | Windows 10 |
| 7.4.3 | Windows 11 |

This package connects to INCA through J2534 and does not provide a native ES582
interface. Use one physical port per INCA experiment. A standard J2534 client can
select a device and port explicitly; its concurrency limits depend on that client.

## Features and boundaries

* If you use vendor extensions, update the application and its libraries before updating the driver.
* The optional listen-only extension for the 05.00 provider is available
  on all local physical CAN ports listed by the provider. Request it at
  connect time. The driver sets and reads back the controller mode. If it
  cannot confirm passive mode, the connection fails. The controller receives
  Classic CAN or, on FD-capable ports, ISO CAN FD without sending ACKs.
  Writes, periodic transmission and logical ISO-TP channels are disabled.
  On ports with termination control, without an explicit setting, passive connections start with termination
  off. Setting 120 ohms on the channel does not leave listen-only mode.
  Reopening normally uses the saved normal setting.
* Software termination control and physical transmit confirmation depend on the port.
  Queue acceptance alone does not confirm transmission.
* Classic CAN and CAN FD monitoring; ISO-TP for Classic CAN and CAN FD.
* INCA XCP and UDS use the application's corresponding features and licences.
  UDS in ODX-LINK requires the appropriate ETAS licence and a consistent project.
* CAN FD supports SAE and GM (General Motors) extensions.
  This package does not include SAE
  or GM standards publications or claim their certification.
* Raw CAN FD uses legal payload sizes up to 64 bytes. ISO-TP handles segmented
  requests and responses within the declared J2534 message-buffer limit.
* A Classic-only physical port rejects FD protocols. Unsupported protocols,
  voltages and optional services return errors rather than simulated success.
* Default sampling is **75% CAN / nominal** and **80% CAN FD data**. Under
  Sampling point, choose Custom for selected channel to enter integer percentages
  (1..100). Default disables the inputs. Classic CAN uses only CAN / nominal;
  data applies only to CAN FD and is disabled for Classic-only hardware.
* Saved custom values bind to that exact Manual channel and are read at the next
  hardware Open, without changing an active connection. CAN starts with this
  value and still accepts later sample point changes in INCA.
  CAN FD uses both Config values.
* Hardware rejection or readback outside tolerance returns an error and restores
  the previous settings; failed recovery requires Close/Open. INCA 7.4.3's original
  FD sample-point display is not synchronised with Config and does not confirm
  applied hardware values. For troubleshooting, the logs show requested and actual
  values and record failures. Routine configuration does not require reading logs.
  Set CAN FD sampling points through Config.
* Raw CAN/CAN FD periodic and ordinary writes share arrival order. Under
  overload, missed cycles are skipped and the actual interval can increase.
* If communication does not resume after a bus fault is cleared, press `F3`
  in INCA to reinitialise the affected channel. Native 05.00 applications must recover the channel themselves.

## Remove, update and troubleshooting

Close INCA and any J2534 clients. Use **Uninstall BUSMUST J2534** in the Start menu
or the installed `Uninstall.cmd`. Only this installation's provider registrations,
known shortcuts and unchanged owned runtime and setup files are removed. Existing
documents and modified/extra files are preserved and reported. Keep that report
if removal is incomplete. An update refuses to overwrite modified or unowned
files; preserve them before resolving
that conflict. An interrupted installation can be retried with the same package.
Double-click the uninstall wrapper as a standalone console; after confirmation it
closes that command process. For automation or an existing command session, use
the PowerShell management command below instead of calling the batch wrapper.

If INCA cannot open the port, close other applications holding it, reconnect the
intended device, refresh the dialog and confirm its model/SN, channel and bus parameters.
Saving a selection does not initialise an already open INCA connection. A licence
warning is an INCA feature issue; it does not grant or remove a BM device licence.
Retain INCA's monitor log when a warning or error occurs to help with diagnosis.

Advanced administrators may use Windows PowerShell 5.1 or PowerShell 7:

```powershell
.\Manage-SupportPackage.ps1 -Action Plan -InstallRoot 'D:\Tools\BUSMUST-J2534'
.\Manage-SupportPackage.ps1 -Action Install -InstallRoot 'D:\Tools\BUSMUST-J2534'
.\Manage-SupportPackage.ps1 -Action Uninstall -InstallRoot 'D:\Tools\BUSMUST-J2534'
```

Use a dedicated directory. Reparse targets, parent traversal and foreign
installation ownership are rejected. Without `-InstallRoot`, setup discovers the
active installation and validates its ownership before updating it. An explicit
different root does not take ownership of an existing provider from the first root.

## Field diagnostics

By default, diagnostics are written under the current user's
`%LOCALAPPDATA%\BUSMUST\J2534\Logs`. Retain matching `BMJ2534-*.jsonl`, `.1`
and `.2` files with the INCA version, monitor log and reproduction steps.
Records identify the software version, device and port, model/SN/firmware, applied
configuration, connection/close results, errors and low-frequency counters.
They do not dump message payloads, but can include user paths and device IDs.

Files rotate at 4 MiB with two backups; the latest eight sessions are normally
retained. Logs have capacity and rate limits and are not a complete message
capture. Process failure, I/O failure or throttling can lose records.
An unwritable log directory does not affect communication results.

Stopping measurement or closing Config
does not release an active channel; follow the reconfiguration steps above.

## Source and licences

[LICENSE](LICENSE) is Apache-2.0 for BUSMUST-authored source, scripts and documents.
[NOTICE](NOTICE) and [THIRD_PARTY.md](THIRD_PARTY.md) identify retained upstream terms.
The supplied `BMAPI.dll` retains its own SDK licence under `licenses/BMAPI/`.
ETAS software, licences and third-party standards are
not redistributed. No ETAS binary modification is required.

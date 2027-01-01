# Public native regression

The default runner is a software test double and adapter regression, not BMAPI's implementation
and not a substitute for hardware, INCA or firmware acceptance. It contains no
USB calls. The probe refuses a DLL without the explicit mock control exports
before loading the provider. Its registry writes use a process-local HKCU
override into a temporary test key; the real user's selection is not changed.
Diagnostic files remain under the chosen output directory.

The runner also builds a mock without the BM_CancelWrite export in a separate
directory. It verifies 04.04 recovery on the original channel and the diagnostic
returned by 05.00 discovery when that export is missing.

Prerequisites: Windows, PowerShell 5.1 or later, Visual Studio MSBuild with the
v140_xp C++ tools and Windows SDK, and matching external BMAPI SDK headers
(`bmapi.h`, `bm_usb_def.h`). A BMAPI binary, USB driver, hardware, INCA, Python,
private credentials and internal evidence are not required.

From the exported source root:

```powershell
.\tests\Run-Regression.ps1 -BMAPIIncludeDirectory C:\SDK\BMAPI\include -OutputDirectory C:\Build\BMJ2534-regression
```

Choose an empty directory outside the checkout. `-MSBuildPath` is optional.
For Win32 and x64 the script builds the 04.04 core and endpoint, the 05.00 provider and the configuration utility in Release mode, then a test-only
`BMAPI.dll` and native probe per architecture. It runs both probes with no visible
console, retains build/behavior logs and fails on the first violated assertion.
It also unpacks a temporary test ZIP and checks that the install manifest and
both direct-load DLLs match the 04.04 binaries that passed the I/O tests.
Do not copy the test double into an installed product directory or customer ZIP.

Coverage: persistent Auto/Manual and legacy/corrupt selections, zero/unique/many
physical channels, virtual/remote/LIN exclusion, replacement on Close/Open only,
explicit override, concurrent Open, standard termination 0/3, bounded Bus-Off
recovery in 04.04, application-controlled BUS_ON and wired discovery media in
05.00, old directional-clear fallback versus real errors, disconnect cleanup,
large/reordered device inventories, all 14 core/endpoint names, 04.04 core ordinals, PE versions,
actual mock firmware / independent product / 04.04 API version fields.
The 05.00 receive regression sends numbered payloads through one installed filter
before and after explicit TX cancellation and transmit error-passive timeout. It
checks each payload through PassThruReadMsgs on the original channel.

For a physical run, use a dedicated bus with a controllable acknowledging peer.
Send numbered payloads from the peer, then briefly take it offline and submit a
uniquely tagged frame from the test channel. Exercise CLEAR_TX_BUFFER and the
passive timeout in separate runs. After TX_FAILED, resume peer transmission with
fresh numbers and verify them on the original channel and filter. Monitor the
peer for the failed frame and verify a fresh outbound frame reaches it. Keep
traffic running on a second port of the same adapter throughout the fault.
Config UI, log retention/performance and real transport have separate acceptance.

BMJ2534's human-maintained authority is
`native/J2534/BMJ2534.Version.props`. Tests read it; they never increment it.

## 04.04 direct-load upgrade (physical, opt-in)

Use two isolated CAN ports with no other termination. The probes enable
120 ohms at each end and use Classic CAN at 500 kbit/s with IDs 0x601/0x602.
Build `tests/direct_load_0404.cpp` once in each MSVC developer prompt with
the 1.0.3.1 headers. For example, in the x86 prompt run
`cl /EHsc /W4 /WX /MT /I<old-source>\native\J2534 tests\direct_load_0404.cpp /Fe:probe32.exe`.
Use the x64 prompt for `probe64.exe`. Keep both executables outside the installation.

1. Install 1.0.3.1. Use its absolute installation directory and explicit
   04.04 port selectors (24 hexadecimal UID digits, colon, zero-based port).
2. Run `probe64.exe "<root>" <port-B> reply 100`. After READY, run
   `probe32.exe "<root>" <port-A> request 100`. Repeat with 512 on both sides,
   starting the 32-bit responder first and using the 64-bit requester.
3. After both programs exit, install the candidate over the same directory
   without uninstalling. Repeat step 2 with the unchanged executables.
4. Require PASS on both sides for each run. Compare DLL paths, versions, 04.04
   API, sequence numbers and counts. The DLL versions must change to the
   candidate, with both paths unchanged. Verify both registry views still point
   04.04 to the endpoint and 05.00 to its architecture-specific provider.

## 05.00 physical port close and reopen

Use two ports on one adapter, each on a separate bus with an independent peer.
Log the firmware version and the native directional TX clear result for the
affected port. To qualify older firmware, use a unit that consistently returns
`BM_ERROR_ILLOPERATION` for `BM_ClearBufferEx(BM_TXQ_BUFFER)`. A unit that
returns success exercises the same sequence as a control.

1. Exchange tagged frames in both directions on the healthy port. Keep its
   original device and channel handles open. Record peer reception and the
   driver's transmit indications separately throughout the run.
2. Confirm a baseline transmission on the affected bus. Disable its only
   acknowledging peer and queue a uniquely tagged frame. Verify from the driver
   trace that the frame reached native TX and had no completion before disconnect.
3. Call `PassThruDisconnect` and `PassThruClose` for the affected port. With
   the peer still offline, open the same named port and connect a new channel.
4. Resume peer capture and acknowledgment together. Send a fresh tag. Check
   the peer saw the old tag zero times and the new tag exactly once, and that
   each receiver on the healthy bus observed every tag sent to it.
   Save the traces, the observation window and the results of closing each handle.

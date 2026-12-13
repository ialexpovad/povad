# Povad 0.2.4

Povad 0.2.4 makes the Windows bridge stop reliably after a fault, and
includes the Windows Bluetooth LE advertising, diagnostics, and update fixes
from 0.2.3.

## Highlights

- The Windows native core is built with C++ exception unwinding. Earlier
  Windows builds could leave a lock held after a BLE fault, so the bridge
  stayed in Stopping and could not be restarted until Povad was closed.
- The Windows BLE bridge starts and stays active when Windows advertises with
  limited data. Overview and Diagnostics warn when scanning by service UUID
  may miss the bridge.
- Windows BLE startup and advertising failures include the available WinRT
  advertisement status, Bluetooth error, or HRESULT in Diagnostics.
- The Windows updater extracts release ZIPs using an API supported by Windows
  PowerShell.

## BLE compatibility

- macOS and Android BLE have been exercised with real serial hardware in both
  directions. Android 8 (API 26) or later is required.
- The built-in expansion port requires a compatible handheld with its device
  control service installed. Confirm it appears in the serial-port picker
  before starting a bridge.
- Windows BLE requires an adapter and driver that report support for the BLE
  peripheral role. Building and native tests pass, but operation with a
  compatible Windows adapter has not been verified. Windows advertises under
  the computer's Bluetooth name. If a service UUID scan misses a bridge with
  limited advertising, scan without the filter and look for that name.
- Linux BLE builds and passes native tests, but has not been verified with a
  Bluetooth adapter and serial device.

Windows and Linux BLE remain experimental pending hardware verification.
**Require pairing** is enabled by default. Disable it only for a client that
cannot pair, such as BT24-compatible software; a nearby device may then write
to the connected serial device.

## Downloads

- **Windows x64:** extract the complete ZIP and run `povad.exe`.
- **Linux x64:** extract the tar.xz bundle and run `povad` on a system with
  BlueZ.
- **Android arm64:** install the signed APK and connect a compatible USB–Serial
  adapter through USB-OTG.
- **macOS:** the unsigned QA ZIP is for manual testing. Public distribution
  requires Developer ID signing and notarization.

Release assets include `SHA256SUMS.txt`. Stop active bridges before installing
an update. Report issues at https://github.com/ialexpovad/povad/issues.

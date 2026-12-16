# Wii Bridge

ESP32 Wi-Fi to Bluetooth Classic bridge for Nintendo Wii power control and Home Assistant integration. This first milestone is the serial-only Bluetooth proof of concept.

## Build and flash

Use the original ESP32-WROOM-32 with 4 MB flash and Bluetooth Classic. The reproducible build uses ESP-IDF `v5.5.6-787-g3da43e9ec1b` (commit `3da43e9ec1b92ca238b32e5741279981d9091369`) and Python 3.13.0 on macOS arm64. This checkout's `idf.py flash` invokes its bundled esptool 4.14.0. There are no external components or submodules.

From the repository directory:

```bash
source ~/esp/esp-idf/export.sh
export IDF_COMPONENT_MANAGER=0
idf.py build
idf.py -p /dev/cu.usbserial-0001 flash monitor
```

The monitor is 115200 baud. Type a command and press Enter. Exit the monitor with Ctrl+].

| Command | Behavior |
|---|---|
| `help` | Lists available commands. |
| `status` | Shows the bridge operation and whether it has a saved bond. Wii power is always unknown. |
| `pair` | Opens a 20-second sync window. With the Wii already on, briefly press red SYNC on the console after opening the window. |
| `power` | Pages the bonded Wii and requests disconnect reason `0x15`. Treat this as a power-button press with an unknown outcome. |
| `power auth` | Diagnostic variant that explicitly authenticates the ACL before requesting `0x15`. |
| `probe` | Pages the Wii and disconnects with ordinary reason `0x13`. Use this to check whether paging itself causes the console to wake. |
| `unpair` | Forgets the local bond in NVS. The Wii may retain its copy. |

## Bluetooth sequence

1. Open a short Classic inquiry/page scan window under the Wii Remote name and device class. During console SYNC, accept an inbound ACL from the Wii. The legacy PIN is the six binary bytes of the Wii's address in HCI wire order. A small HID/L2CAP responder handles the console's initial control and interrupt channels. The bridge stores its one console address and authenticated link key together in NVS. It keeps the stable hardware Bluetooth address and never prints the PIN or link key.
2. For a power-button test, page the saved address directly and supply the saved key if the controller requests it. On ACL connection, send the HCI Disconnect command with reason `0x15` immediately. The published standby trace has no HID exchange. The local controller may report `0x16` in the completion event even though the requested peer-side reason was `0x15`. That completion confirms the Bluetooth link closed. Use the Wii's LED to determine the outcome.
3. Test shutdown from an already-on console using the same transaction. Red standby and the interval after AC restoration may behave differently. An ACL connection alone does not identify the console's state. This build provides a single experimental power command.

The HID responses cover synchronization diagnostics and a neutral controller report. Full controller emulation, SDP, motion data and extension support are outside this prototype. If the Wii refuses to complete sync, capture the logs before retrying. No Wi-Fi, REST, OTA or Home Assistant changes are included. Networking starts after a confirmed wireless wake.

## Hardware validation

| Test | Status |
|---|---|
| Build with the specified ESP-IDF for 4 MB ESP32 | Passed |
| Flash and serial boot | Passed on the ESP32-D0WD-V3. Esptool verified all three flash writes, and the firmware reported `Controller ready` at 115200 baud. |
| Initial sync | Passed on the bridge side. The Wii initiated the ACL link, legacy authentication succeeded, and the bridge stored the bond in NVS. Wii-side retention still needs a wake or reauthentication check. |
| HCI power transaction | Passed twice at the controller. The bridge requested `0x15` and received successful local disconnect completion with reason `0x16`. A later page attempt returned HCI status `0x13` before any power request. |
| Wake from red LED standby | LED result pending. Put the console into red standby using its front power button, then run `power` and watch for green. |
| Shutdown | Pending. Run `power` from green and observe the transition to standby. If it remains green, record the HCI results. |
| Wake after complete AC loss and restoration | Pending. Unplug only once the console is in standby. Reconnect AC, let the red LED settle, then run `power` without resyncing. |
| Bond survives ESP32 reboot | Pending. Reboot, check `status`, then repeat wake without resyncing. |
| Physical Wii Remotes and repeated cycles | Pending. Check existing remotes and repeat at least five wake and shutdown cycles. |

If the Wii wakes, run `probe` from a fresh red standby as a control and record the LED result. A successful ordinary disconnect and a successful power disconnect may have the same initiator-side HCI status.

## References and license

- [WiiBrew Wiimote](https://wiibrew.org/wiki/Wiimote) and [the power-button discussion and HCI trace](https://www.wiibrew.org/wiki/Talk:Wiimote#How_power_button_works) document the remote's protocols and the power sequence.
- [MaxLiebe's Wii Gamepad Adapter](https://github.com/MaxLiebe/wii-gamepad-adapter) and [WiimoteAnything](https://github.com/MaxLiebe/wiimote-anything) (MIT) provide references for the console-side sync, identity, PIN and HID behavior. WiimoteAnything lists power-button behavior as unimplemented.
- [Bluepad32](https://github.com/ricardoquesada/bluepad32) (Apache 2.0) builds on [BTstack](https://github.com/bluekitchen/btstack/blob/master/LICENSE), whose main license has noncommercial terms. Both were reviewed for stack architecture. The prototype uses [ESP-IDF Classic controller VHCI](https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32/api-reference/bluetooth/controller_vhci.html) and [standard HCI Disconnect](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core_v7.0/out/en/host-controller-interface/host-controller-interface--hci--functional-specification.html).
- The application source is original and licensed under MIT. It incorporates no third-party application source. ESP-IDF and its linked SDK components retain their upstream licensing terms.

# Wii Bridge

ESP32 Wi-Fi to Bluetooth Classic bridge for Nintendo Wii power control and Home Assistant integration. The bridge sends the Wii Remote power sequence over Bluetooth and accepts separate wake and shutdown requests over local Wi-Fi.

## Build and flash

Use the original ESP32-WROOM-32 with 4 MB flash and Bluetooth Classic. The reproducible build uses ESP-IDF `v5.5.6-787-g3da43e9ec1b` (commit `3da43e9ec1b92ca238b32e5741279981d9091369`) and Python 3.13.0 on macOS arm64. This checkout's `idf.py flash` invokes its bundled esptool 4.14.0. There are no external components or submodules.

From the repository directory, use a dedicated build configuration for the first network-capable USB flash. The new partition table preserves the existing NVS partition, including the Wii bond.

```bash
source ~/esp/esp-idf/export.sh
export IDF_COMPONENT_MANAGER=0
idf.py -B build/lan -D SDKCONFIG=build/lan/sdkconfig -p /dev/cu.usbserial-0001 flash monitor
```

The monitor is 115200 baud. Type a command and press Enter. Exit the monitor with Ctrl+].

| Command | Behavior |
|---|---|
| `help` | Lists available commands. |
| `status` | Shows the bridge operation and whether it has a saved bond. Wii power is always unknown. |
| `pair` | Opens a 20-second sync window. With the Wii already on, briefly press red SYNC on the console after opening the window. |
| `power` | Pages the bonded Wii and requests disconnect reason `0x15`. Treat this as a power-button press with an unknown outcome. |
| `power auth` | Diagnostic variant that explicitly authenticates the ACL before requesting `0x15`. |
| `shutdown` | Experimental. With the Wii on, authenticate, establish an active HID session, answer controller initialization, hold the initialized session for two seconds, then request `0x15`. |
| `probe` | Pages the Wii and disconnects with ordinary reason `0x13`. Use this to check whether paging itself causes the console to wake. |
| `unpair` | Forgets the local bond in NVS. The Wii may retain its copy. |
| `wifi` | Shows the setup AP credentials or station IP on the local serial console. |
| `wifi setup` | Restarts into protected setup mode. The Wii pairing is preserved. |

## Wi-Fi setup and Home Assistant

1. After flashing, join the `Wii-Bridge-XXXX` access point. A new bridge with no saved Wi-Fi configuration uses `12345678` for initial setup. An existing bridge keeps its saved Wi-Fi and Wii pairing.
2. Open [http://192.168.4.1/](http://192.168.4.1/) and select **Start setup and scan**. The bridge scans for about 20 seconds and adds networks as it finds them. Continue in the same tab.
3. Pick a scanned 2.4 GHz network or enter the SSID manually for a hidden network. Enter the password and select **Test connection**. If the setup network briefly drops during the test, rejoin it and return to the setup tab.
4. Select **Finish setup and restart**, rejoin your home Wi-Fi, then select **Open Wii Bridge controls** in the same setup tab or open the bridge IP directly. **Wake Wii** and **Shut down Wii** work immediately. The Wii itself stays on Bluetooth.
5. To recover from a saved network you can no longer reach, enter `wifi setup` in the serial monitor. Recovery uses the generated setup AP password, which the local `wifi` command displays. The Wi-Fi settings and Wii bond are independent.

The initial AP uses a shared password and local HTTP. Anyone connected to that setup AP can start onboarding before it is finished. Provision from a trusted location and finish setup to close the AP. A failed connection test leaves the bridge in setup without saving the credentials. The firmware sets its DHCP hostname to `wii-bridge`. Use the displayed DHCP IP until you have a reservation or a local DNS record.

The ESP32 rejoins its saved network automatically. The control page is open to devices that can reach the ESP32 on a trusted LAN. It can manage power, pairing, Wi-Fi, key generation, and OTA. Keep the bridge on your trusted network. Browser requests use a same-origin header and the bridge's current IPv4 address or its supported local names (`wii-bridge`, `wii-bridge.home.arpa`, or `wii-bridge.local` if local DNS resolves that name). The device uses local HTTP and does not provide TLS or signed-image enforcement.

Use **Wi-Fi configuration → Scan Wi-Fi** to find nearby 2.4 GHz networks when changing Wi-Fi later. A selection fills the network name, and manual entry remains available.

### REST API

In the browser, no sign-in or copied key is required. For Home Assistant, open **Home Assistant → Generate key** and copy the authorization value while it is shown. The key gives REST access to status, wake, and shutdown. To revoke it, select **Delete key**. The former 0.2.x browser token is retired. Existing integrations that used it need a new key. A `202` means the request was accepted. It does not establish the Wii's resulting power state. Commands are asynchronous, and a busy bridge rejects further Bluetooth actions with `409`.

| Method | Path | Result |
|---|---|---|
| GET | `/api/status` | Firmware version, bridge operation, last diagnostic, pairing, Wi-Fi mode, and unknown Wii power state. |
| POST | `/api/power/on` | Try the verified Bluetooth wake sequence. |
| POST | `/api/power/off` | Try the verified HID shutdown sequence. |
| POST | `/api/pair` | Open the Wii SYNC window. |
| POST | `/api/unpair` | Clear the bridge's local bond. |
| POST | `/api/reboot` | Restart the bridge. |
| POST | `/api/wifi` | Save an SSID and password as JSON, then restart. |
| GET / POST | `/api/wifi/scan` | Read or start a Wi-Fi scan from the web page. |
| POST | `/api/update` | Upload a raw Wii Bridge application `.bin` in station mode while the bridge is idle. |

OTA writes the inactive app partition, validates the image and its project name, and then selects it for the next boot. Each slot is 0x1f0000 bytes. Upload the application binary, such as `build/lan/wii-bridge.bin`. Recover via USB if an uploaded image cannot boot or join Wi-Fi. Hardware OTA validation is pending.

### Home Assistant example

Add the following under `rest_command` in Home Assistant's `configuration.yaml` and restart Home Assistant.

```yaml
rest_command:
  wii_wake:
    url: !secret wii_bridge_wake_url
    method: post
    headers:
      Authorization: !secret wii_bridge_authorization
  wii_shutdown:
    url: !secret wii_bridge_shutdown_url
    method: post
    headers:
      Authorization: !secret wii_bridge_authorization
```

In your private `secrets.yaml`, replace the example hostname with the ESP32's IP address or DNS name and select **Home Assistant → Generate key** on the bridge controls page and copy the authorization value in place of `Bearer YOUR_TOKEN`.

```yaml
wii_bridge_wake_url: "http://wii-bridge.home.arpa/api/power/on"
wii_bridge_shutdown_url: "http://wii-bridge.home.arpa/api/power/off"
wii_bridge_authorization: "Bearer YOUR_TOKEN"
```

Call `rest_command.wii_wake` and `rest_command.wii_shutdown` from separate Home Assistant buttons, scripts, or automations. The bridge does not expose a stateful switch. See the [Home Assistant RESTful Command documentation](https://www.home-assistant.io/integrations/rest_command/).

## Bluetooth sequence

1. Open a short Classic inquiry/page scan window under the Wii Remote name and device class. During console SYNC, accept an inbound ACL from the Wii. The console can discover the Wii Remote HID service over SDP before opening the control and interrupt channels. The legacy PIN is the six binary bytes of the Wii's address in HCI wire order. The bridge stores the console address and link key in NVS after authentication and the first HID output report on an initialized session. It keeps the stable hardware Bluetooth address and never prints the PIN or link key.
2. For a power-button test, page the saved address directly and supply the saved key if the controller requests it. On ACL connection, send the HCI Disconnect command with reason `0x15` immediately. The published standby trace has no HID exchange. The local controller may report `0x16` in the completion event even though the requested peer-side reason was `0x15`. That completion confirms the Bluetooth link closed. Use the Wii's LED to determine the outcome.
3. For the shutdown experiment, start with the Wii on at the Wii Menu. `shutdown` opens the two HID channels, answers the Wii's memory reads and waits for controller initialization, then keeps the session open for two seconds before requesting `0x15`. This tests the behavior of an already-connected remote. A long hold on a physical Wii Remote requests a disconnect. There is no confirmed power-off button report in this build.

The HID responses cover synchronization diagnostics and a neutral controller report. Full controller emulation, motion data and extension support are outside this prototype. If the Wii refuses to complete sync, capture the logs before retrying. Both Bluetooth commands were verified on the test console. The REST API exposes them as independent, asynchronous requests.

## Hardware validation

| Test | Status |
|---|---|
| Build with the specified ESP-IDF for 4 MB ESP32 | Passed through 0.3.0. |
| Wi-Fi, REST, Home Assistant and OTA on the ESP32 | 0.2.1 initially found no SSIDs. The bridge joined the test network with 0.2.2 and presented its LAN sign-in page. The 0.3.0 open LAN controls, settings scan, and Home Assistant key still need hardware validation. |
| Flash and serial boot | 0.1.0 passed on the ESP32-D0WD-V3. Esptool verified all three flash writes, and the firmware reported `Controller ready` at 115200 baud. |
| Initial sync | 0.1.0 saved a key after Bluetooth authentication, before HID initialized. 0.1.1 adds a minimal HID SDP responder and requires HID initialization before storing a fresh bond. A fresh 0.1.1 pairing was followed by a confirmed wake. |
| HCI power transaction | Passed twice at the controller. The bridge requested `0x15` and received successful local disconnect completion with reason `0x16`. A later page attempt returned HCI status `0x13` before any power request. |
| Wake from red LED standby | Passed on 0.1.1. The operator observed the Wii turn on after running `power`. 0.1.0 had previously failed to establish the standby ACL with status `0x0f`. |
| Shutdown | `power` and `power auth` left the Wii on with 0.1.1. On 0.1.2, the Wii opened both HID channels, sent memory report `0x17`, and closed the ACL 190 ms later, before the bridge sent `0x15`. Version 0.1.3 implements EEPROM reads and waits for controller initialization. Its memory replies passed a host-side test. Passed on 0.1.3. Shutdown first reached yellow/amber WiiConnect24 standby. After enabling Ignore Standby in Priiloader, the operator confirmed green → red. |
| Wake after complete AC loss and restoration | Pending. Unplug only once the console is in standby. Reconnect AC, let the red LED settle, then run `power` without resyncing. |
| Bond survives ESP32 reboot | Passed. The 0.1.1 bond carried over to 0.1.2 and wake still worked without resyncing. |
| Physical Wii Remotes and repeated cycles | Pending. Check existing remotes and repeat at least five wake and shutdown cycles. |

The Wii selects its standby mode locally. To use red standby, turn off **Wii Options → Wii Settings → WiiConnect24 → Standby Connection**. Then verify that `shutdown` takes the Wii from green to red and that `power` wakes it again without resyncing. See [Nintendo's Standby Connection instructions](https://en-americas-support.nintendo.com/app/answers/detail/a_id/4418/p/172).

After flashing 0.1.1, run `pair` again. A 0.1.0 bond is ineligible for power commands because the old firmware wrote it before HID initialized. The test console uses Priiloader **Settings → Ignore Standby → On** to reach red standby while offline.

If the Wii wakes, run `probe` from a fresh red standby as a control and record the LED result. A successful ordinary disconnect and a successful power disconnect may have the same initiator-side HCI status.

## References and license

- [WiiBrew Wii Remote memory map and reports](https://wiibrew.org/wiki/Wiimote#Memory_and_Registers) document the calibration blocks and read framing. The [Dolphin Wii Remote implementation](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/HW/WiimoteEmu/EmuSubroutines.cpp) was consulted for the observed error framing on the `0x1770` probe. No code from Dolphin is included.
- [xwiimote console pairing notes](https://github.com/xwiimote/xwiimote/blob/master/doc/DEV_REMOTE) describe the Wii's SDP queries before HID setup.
- [WiiBrew Wiimote](https://wiibrew.org/wiki/Wiimote) and [the power-button discussion and HCI trace](https://www.wiibrew.org/wiki/Talk:Wiimote#How_power_button_works) document the remote's protocols and the power sequence.
- [MaxLiebe's Wii Gamepad Adapter](https://github.com/MaxLiebe/wii-gamepad-adapter) and [WiimoteAnything](https://github.com/MaxLiebe/wiimote-anything) (MIT) provide references for the console-side sync, identity, PIN and HID behavior. WiimoteAnything lists power-button behavior as unimplemented.
- [Bluepad32](https://github.com/ricardoquesada/bluepad32) (Apache 2.0) builds on [BTstack](https://github.com/bluekitchen/btstack/blob/master/LICENSE), whose main license has noncommercial terms. Both were reviewed for stack architecture. The prototype uses [ESP-IDF Classic controller VHCI](https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32/api-reference/bluetooth/controller_vhci.html) and [standard HCI Disconnect](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core_v7.0/out/en/host-controller-interface/host-controller-interface--hci--functional-specification.html).
- The application source is original and licensed under MIT. It incorporates no third-party application source. ESP-IDF and its linked SDK components retain their upstream licensing terms.

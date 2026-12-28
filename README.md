# PanPilot

PanPilot is a touchscreen IP camera controller for ESP32 devices. Its first
target is an M5Stack TAB5 for viewing and steering a TP-Link Tapo C211 over
local Wi-Fi.

The firmware provides phone-based Wi-Fi setup with QR codes on the TAB5
display and a web page served by the device. RTSP viewing and ONVIF
pan/tilt are planned.

## Supported board configurations

Select a project configuration in the ESP-IDF extension. Every board has its
own build directory, SDK configuration, ESP-IDF target, and compile-time
compatibility check.

| Preset | Hardware | ESP-IDF target | Wi-Fi |
| --- | --- | --- | --- |
| `tab5` | M5Stack TAB5 | `esp32p4` | ESP32-C6 coprocessor over SDIO |
| `waveshare86` | Waveshare ESP32-P4-86-Panel-ETH-2RO | `esp32p4` | ESP32-C6 coprocessor over SDIO |
| `jc_esp32p4_m3_dev` | GUITION JC-ESP32P4-M3-DEV | `esp32p4` | ESP32-C6 coprocessor over SDIO |
| `esp32_s31_cb_v1_1` | Waiken-Smart ESP32-S31 CB V1.1 | `esp32s31` | Native Wi-Fi |
| `waveshare185c` | Waveshare ESP32-S3-Touch-LCD-1.85C V2 | `esp32s3` | Native Wi-Fi |
| `esp32_4848s040` | GUITION ESP32-4848S040 speaker variant | `esp32s3` | Native Wi-Fi |

These are the boards currently implemented by the p4Radio reference project.
The hardware-specific flash, PSRAM, and hosted-radio settings are in each
`sdkconfig.<board>` file. The P4 boards require the ESP32-C6 coprocessor and
ESP-Hosted firmware to be present and working.

## Wi-Fi setup

On first boot, the TAB5 follows the two-step setup used by
[p4Radio](https://github.com/BillyBag2/p4Radio). Other boards show QR codes
in the ESP-IDF serial monitor.

1. Scan **Join PanPilot** on the TAB5 with your phone. Join the temporary
   WPA2 network and stay connected if your phone reports no internet.
   The display also shows the network name and password for manual entry.
2. When the phone joins, scan **Open setup** or visit
   `http://192.168.4.1/wifi` on the phone.
3. Tap **Scan for networks** and select a nearby hotspot, or type the
   network name. Enter the password (leave it blank for open networks)
   and tap **Save and connect**.
4. Once the TAB5 obtains an IP address, it saves the working credentials
   to NVS and closes the setup network. Join the same hotspot on your phone
   and scan the **Connected** code or open `http://panpilot.local/`.

The same Wi-Fi settings page is available from PanPilot's hotspot at
`http://192.168.4.1/` and from the local network at `http://panpilot.local/`
or the IP address on the TAB5. Anyone who can reach the page can change
the network. Switching networks can disconnect the browser. Check the
TAB5 for the new address and join the same Wi-Fi to reopen the page.

With no saved network, PanPilot starts its hotspot immediately. On boot
or after losing a connection, it tries the saved network for 30 seconds,
including the wait for an IP address. If that fails, the hotspot opens.
Tap **Retry saved Wi-Fi** on either TAB5 setup screen to try again without
restarting. A failed network change leaves the previous credentials in
NVS, so the button still retries the last working network.

## Build and flash

Use the ESP-IDF 6.1 environment, then in VS Code run
**ESP-IDF: Select Project Configuration** and choose a preset from the table.
Build and flash using the normal ESP-IDF extension commands. Builds must use
the preset's board-specific directory; do not share a CMake cache between
boards. Build boards sequentially because ESP-IDF's managed components are
shared.

For the first TAB5 upgrade to the display version, use a full project flash
so the updated partition table is written along with the app. The factory
app partition grows to 4 MiB and the NVS location stays the same. If an
older build directory still selects the 1 MiB partition or lacks the LVGL
QR widget, regenerate `build/tab5/sdkconfig` from the TAB5 preset defaults.

For example, from an initialized ESP-IDF terminal:

```powershell
idf.py --preset tab5 build
idf.py --preset tab5 flash monitor
```

Changing the selected board also changes the required ESP-IDF chip target;
incompatible combinations fail during CMake configuration.

## Wish list

- [ ] TAB5 keyboard support.
- [ ] Generic LED status indicator for a single colour or RGB LED.
- [ ] TAB5 support for keyboard RGB LED.

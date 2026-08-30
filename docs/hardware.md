# Hardware notes

## Supported boards

Any ESP32-S3 module with the native USB-OTG pins (GPIO19 = D-, GPIO20 = D+) exposed
and PSRAM. Recommended: **ESP32-S3-DevKitC-1 N8R8** (8 MB flash, 8 MB octal PSRAM).

> The default `sdkconfig.defaults` assumes **octal** PSRAM (N8R**8** / N16R8 boards).
> For quad-PSRAM boards (N8R2 etc.) change `CONFIG_SPIRAM_MODE_OCT=y` to
> `CONFIG_SPIRAM_MODE_QUAD=y` before building.

## Connecting to the UPS

The ESP32-S3 is the USB **host**; the UPS is the device. That means the S3 must
supply 5 V on VBUS to the UPS's USB port.

### ESP32-S3-DevKitC-1

- The board has two USB-C ports: **UART** (flashing/logs) and **USB** (native OTG).
- The UPS connects to the **USB** (native) port with a USB-C → USB-B cable
  (most UPSes have a USB-B "printer style" jack).
- To make the board supply VBUS on that port, bridge the **USB-OTG** solder jumper
  on the back of the devkit (labeled `USB-OTG`), or feed 5 V to the port's VBUS pin
  externally. Without VBUS the UPS will never enumerate.
- Power the board itself through the UART USB-C port or the 5V pin.

### Other boards

Boards with a single USB-C port (e.g. bare S3 modules on carrier boards) need a
breakout so the same port isn't used for both flashing and UPS connection —
or flash once over USB, then rely on OTA and use the port for the UPS.

## Power: brownout reset loops

If the serial log repeats `E BOD: Brownout detector was triggered` right after
`app_main()` returns, the board is resetting the instant the WiFi radio starts
transmitting — the 5 V source can't deliver the ~500 mA current spikes.

Fixes, in order of likelihood:
1. Use a **rear motherboard USB port** or a wall charger / powered hub — not a
   front-panel port or an unpowered hub.
2. Use a **short, quality USB cable** (long/thin cables drop too much voltage).
3. Disconnect the board's second USB port while testing.

The firmware also caps WiFi TX power at 10 dBm to reduce the spikes, but a
solid 5 V supply is the real fix.

## First flash

Use the browser flasher served by the management server (`http://<server>:8080/flash`)
with the board's **UART** port. WiFi and all configuration are provisioned during the
install — no manual setup on the device.

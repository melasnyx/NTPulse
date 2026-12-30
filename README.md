# NTPulse

NTPulse is a Wi-Fi clock for an ESP32-C3 SuperMini, a four-module MAX7219
display and an optional SHT31-D sensor.

The display shows local time, with queued notifications for temperature in
Celsius and relative humidity when the sensor is available. The web page
configures Wi-Fi, mDNS hostname, timezone, two NTP servers, brightness, display flip,
12/24-hour time, colon blinking and notification interval. Timezone changes
use the bundled IANA-to-POSIX mappings.

## Wiring

Default ESP32-C3 GPIO assignments:

| Device | Signal | GPIO |
| --- | --- | --- |
| MAX7219 | CLK | 7 |
| MAX7219 | CS | 5 |
| MAX7219 | DIN | 6 |
| SHT31-D | SDA | 3 |
| SHT31-D | SCL | 4 |

Previously saved pin assignments in the `pins` preferences namespace take
precedence over these defaults. The sensor is detected at I2C address `0x44`
or `0x45`; disconnected or invalid readings are not displayed.

## Build and installation

Install the ESP32 Arduino board package and the ArduinoJson 7, AsyncTCP,
ESPAsyncWebServer, MD_Parola and MD_MAX72XX libraries. Select an ESP32-C3 board
and a partition scheme with a LittleFS partition. The sketch directory must have
the same name as its `.ino` file for Arduino builds; copy or rename the
`NTPulse-esp32-c3` directory to `NTPulse-esp32-c3-supermini` if necessary.
Compile the current sketch rather than flashing any existing build binaries,
which may contain the older firmware.

Upload the firmware and upload `data/index.html` to LittleFS. **Uploading a
filesystem image typically erases the entire filesystem**, including existing
`config.json`: back up settings first or use a tool that replaces only
`index.html`. Do not erase NVS if saved pin assignments should be retained.
The firmware reads compatible settings from the previous `config.json` and
preserves them when the new page is installed without erasing that file.

## Setup

With no saved Wi-Fi network, or after a connection attempt fails, the device
starts the `NTPulse` setup access point with password `12345678`. Connect to
it and open `http://192.168.4.1/`. The default setup password is public; use
this access point only in a trusted environment. After saving settings, the
device restarts and joins the configured network. The serial monitor at 115200
baud prints its IP address. The page is also available through mDNS at
`http://<hostname>.local/` (default `http://ntpulse.local/`). The hostname can
be changed on the settings page (1-63 letters, digits or hyphens, not starting
or ending with a hyphen) and takes effect after **Save and restart**.
If the connection drops, the clock keeps running from its last synchronized
time while the device retries Wi-Fi. While the setup access point is active, the
clock flashes; notifications are displayed normally. If the system time is not
set, the clock displays `--:--`. A recovery access point remains available until
the device restarts, even if Wi-Fi reconnects.

Enabled sensor readings are queued at the selected notification interval
(20 seconds to 10 minutes, in 10-second steps, default 30 seconds). Previously
saved values remain unchanged until the slider is moved. Changing the interval
starts a new interval without cancelling queued notifications. Each reading
scrolls to the center, pauses for half a second, then scrolls away. Every second round,
active Wi-Fi and internet warnings are also queued. Notifications do not
interrupt an animation; the clock continues running and reappears when the
queue is empty. If notifications arrive faster than they can be displayed,
the queue and the delay before they appear can grow. If memory runs out, the
device logs an error to the serial monitor and cannot queue that notification.

After each Wi-Fi connection, the IP address scrolls across the display once,
immediately after any current notification finishes.
While the signal is weaker than -70 dBm, a queued Wi-Fi icon builds up from low
to high, returns to low and flashes five times.

While connected, the device pings 1.1.1.1 every 10 seconds. If there is no
response, a queued "no internet" icon flashes for 5 seconds.

Leave the password field empty to retain an existing password. To switch to an
open network, select **Use an open network**. The NTP server dropdowns are
populated from `ntpservers.h`, based on `Top_Public_Time_Servers.md`; currently
configured server values are kept selected, including values not in that list.
An old secondary server setting containing a service URL is replaced by the
default NTP server.

## Troubleshooting

### Flashing icon

![Flashing signal icon](assets/signal-strenght.png)

The clock is too far from the Wi-Fi access point. Move it closer to improve
the signal.




![Flashing no-internet icon](assets/no-internet.png)

The clock has no internet connectivity, and its time may not be synchronized.

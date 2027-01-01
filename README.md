# NTPulse

NTPulse is a robust and accurate ESP Wi-Fi clock build to work with MAX7219 dot matrix display and SHT31-D sensor.

The display shows local time, with queued notifications for temperature and relative humidity and device related alerts. 


## Wiring

Default ESP32-C3 Supermini GPIO assignments:

| Device | Signal | GPIO |
| --- | --- | --- |
| MAX7219 | CLK | 7 |
| MAX7219 | CS | 5 |
| MAX7219 | DIN | 6 |
| SHT31-D | SDA | 3 |
| SHT31-D | SCL | 4 |
| Low-power exit button | GPIO 0 to GND when pressed | 0 |


Default ESP32-S3 Supermini GPIO assignments:

| Device | Signal | GPIO |
| --- | --- | --- |
| MAX7219 | CLK | 1 |
| MAX7219 | CS | 2 |
| MAX7219 | DIN | 3 |
| SHT31-D | SDA | 4 |
| SHT31-D | SCL | 5 |
| Low-power exit button | GPIO 0 to GND when pressed | 0 |

Previously saved pin assignments in the `pins` preferences namespace take
precedence over these defaults. The sensor is detected at I2C address `0x44`
or `0x45`; disconnected or invalid readings are not displayed.

## Build and installation

Platformio:

Install the ESP32 Arduino board package.
Add the following libraries:
	bblanchon/ArduinoJson@^7.2.2
	esp32async/AsyncTCP@^3.6.1
	esp32async/ESPAsyncWebServer@^3.12.1
	majicdesigns/MD_Parola@^3.7.5
	majicdesigns/MD_MAX72xx@^3.4.0

The partition scheme is LittleFS partition, do not use SPIFFS as it will not work. 

Upload the firmware and upload `data/index.html` to LittleFS. **Uploading a
filesystem image typically erases the entire filesystem**, including existing
`config.json`: back up settings first or use a tool that replaces only
`index.html`. Do not erase NVS if saved pin assignments should be retained.
The firmware reads compatible settings from the previous `config.json` and
preserves them when the new page is installed without erasing that file.

## Setup

With no saved Wi-Fi network, or after a connection attempt fails, the device
starts the `NTPulse` setup access point with password `12345678`*. Connect to
it and open `http://192.168.4.1/`. 
* The default setup password is public; use this access point only in a trusted environment. 

After saving settings, the device restarts and joins the configured network. 
The serial monitor at 115200 baud. The page is also available through mDNS at
`http://<hostname>.local/` (default `http://ntpulse.local/`). The hostname can
be changed on the settings page (1-63 letters, digits or hyphens, not starting
or ending with a hyphen) and takes effect after **Save and restart**.
If the connection drops, the clock keeps running from its last synchronized
time while the device retries Wi-Fi. 

While the setup access point is active, the clock flashes due to possible time drift; 
If the system time is not set, the clock displays `--:--`. 
A recovery access point remains available until the device restarts, even if Wi-Fi reconnects.

Enabled sensor readings are queued at the selected notification interval. Previously
saved values remain unchanged until the slider is moved. Changing the interval
starts a new interval without cancelling queued notifications. Every second round,
active Wi-Fi and internet warnings are also queued. Notifications do not
interrupt an animation; the clock continues running and reappears when the
queue is empty. If notifications arrive faster than they can be displayed,
the queue and the delay before they appear can grow so going below 20s interval is not recommended. 
If memory runs out, the device logs an error to the serial monitor and cannot queue that notification.

The countdown timer accepts hours from 0 to 9 and minutes and seconds from 0 to
59. While visible, it takes over the display; use Hide timer to return to the
clock and notifications without stopping the countdown. The timer can be paused
or resumed; Stop timer stops and resets it. At zero, `0:00:00` flashes in inverted display for 10 seconds
before the normal display resumes. Timer state is temporary and is cleared on
restart.

## Low-power mode

Connect a normally open button between GPIO 0 and GND; the firmware enables
the internal pull-up. GPIO 0 must not be assigned to the display or sensor.
From the settings page, select **Enter low-power mode**. Wi-Fi, sensor polling,
notifications, and colon blinking stop, and any countdown is cancelled. The
ESP32 enters light sleep between minute-boundary updates; the MAX7219 stays
powered and displays the time using the ESP32's internal RTC. If the time has
not yet been synchronized, `--:--` is displayed. The RTC can drift while
offline, and display power consumption is unchanged.

Press the GPIO 0 button to resume normal mode and reconnect Wi-Fi. The web
interface is unavailable until reconnection. Avoid holding GPIO 0 during reset
or power-on because it is a boot strapping pin on supported boards.



## Troubleshooting

### Flashing icon

![Flashing signal icon](assets/signal-strenght.png)

The clock is too far from the Wi-Fi access point. Move it closer to improve
the signal. 




![Flashing no-internet icon](assets/no-internet.png)

The clock has no internet connectivity, and its time may not be synchronized.

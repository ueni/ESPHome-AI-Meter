# ESPHome - AI Meter: technical details

This directory contains ESPHome - AI Meter, based on [AI-on-the-edge-device](https://github.com/jomjol/AI-on-the-edge-device), for [ESPHome](https://esphome.io).
The meter is read with the same algorithms and TFLite models as the original firmware:
alignment with two markers, cutting of the regions of interest (ROIs), digit and analog
models, and the post-processing (previous value, rate checks, extended resolution, …).

Only Home Assistant (ESPHome native API) and a web interface for configuration are
supported. MQTT, InfluxDB, webhooks, GPIO handling and the old web UI are not part of the
port. No SD card is needed (it can optionally hold uploaded models). ESPHome provides WiFi, OTA, logging, time
(SNTP) and the Home Assistant entities.

<p align="center"><img src="docs/images/setup.gif" width="760" alt="The setup in the web interface"></p>

## Layout

| Path | Content |
|---|---|
| `components/ai_on_the_edge/` | External ESPHome component |
| `components/ai_on_the_edge/web/index.html` | Web app (single file, no dependencies), embedded gzip compressed |
| `components/sim_camera/` | Simulated camera for the emulation (pictures from flash) |
| `sim/` | Emulation in Espressif QEMU (see below) |
| `ai-on-the-edge-esp32cam.yaml` | Example configuration for the ESP32-CAM (AI-Thinker) |
| `partitions-4mb-models.csv` | Partition table with a `models` partition for uploaded models |
| `docs/images/`, `docs/screenshots.mjs`, `docs/setup-gif.mjs` | Screenshots (dark theme) and the setup GIF of the web interface, and the scripts that take them in the emulation |
| `models/` | Default TFLite models (from `sd-card/config` of the original firmware), written to the `models` partition by the first flash |
| `tests/` | Host unit tests (no hardware needed) |
| `tools/serial-port.sh` | Finds the USB serial port of the board (used by the VS Code tasks) |
| `../.devcontainer/` | Build environment |

## Building

Use the dev container (VS Code: *Reopen in Container*), or install the ESPHome version that
`.devcontainer/devcontainer.json` pins.

```bash
cd esphome
cp secrets.yaml.example secrets.yaml   # OTA password (WiFi and API key optional)
esphome run ai-on-the-edge-esp32cam.yaml
```

**First setup:** without a WiFi network the device opens the access point
`ai-meter-<mac>` (last 6 hex digits of the MAC address, open). Join it with a phone or
laptop: the setup page opens by itself (otherwise `http://192.168.4.1/setup`) on *Device › WiFi*.
Choose the network, enter the password and save; the device restarts and joins it, and is then
at `http://ai-meter-<mac>.local/setup` (host name changeable in *Device › Network*). When the network cannot be reached, the access point comes back
after about a minute.

The models live in the 512 kB `models` partition, not in the firmware: the two default models
take 369 kB, and without them the firmware fits compiled for speed (`-O2`). The factory image of
a release and the VS Code task *USB: flash factory image with the default models* write them
(`tools/models_image.py` builds the partition image). Other models are loaded in the web
interface (*Device › Models*) without building the firmware again; a bar there shows the space
used (stored and uncompressed) of the partition. When a model the meter needs is missing (empty
partition, damaged model, or models a firmware cannot read), the page offers to install the
default models: the browser downloads them from GitHub and uploads them (without internet, e.g.
in access point mode, download them on a computer and load them in *Device › Models*).

**Updating from a firmware with built-in models (1.0.x):** upload the models in *Device ›
Models* first (the recommended ones are in the list), then update: the new firmware has none
built in.

**First flash, and after updating from a version without model upload:** the example uses
`partitions-4mb-models.csv` (two OTA slots of 1.625 MB, NVS, and a 512 kB `models`
partition). OTA cannot change a partition table, so flash once over USB (e.g. the VS Code task
*USB: flash factory image with the default models*). The settings in NVS are lost with the new
table: download a backup in *Setup › Backup* first and restore it afterwards. Later updates work
over the air.

## YAML configuration

```yaml
ai_on_the_edge:
  id: meter_reader
  camera_id: cam             # esp32_camera, 640x480 recommended
  update_interval: 5min      # default reading interval, adjustable in the web interface
  # Where the models are stored: flash ("models" partition, needs the partition table above),
  # sd_card (SD card slot, 1-bit mode) or none.
  model_storage: flash
  # Optional built-in models (369 kB for both: the firmware then no longer fits with -O2; needed
  # with model_storage: none)
  # digit_model:
  #   file: models/dig-cont_0900_s3_q.tflite
  #   type: auto             # auto, digit, digit_hybrid10, digit100
  #   good_threshold: 0.5    # digit_hybrid10 only: reject digits with a lower fit
  # analog_model:
  #   file: models/ana-cont_1500_s2_q.tflite
  #   type: auto             # auto, analog, analog100
  # Access point for the first WiFi setup (max. 32 chars) and default host name (max. 31 chars,
  # changeable in the web interface); {name}: esphome: name, {mac}: last 3 bytes of the MAC address.
  # The access point needs wifi: ap: (password optional) and captive_portal: (network scan, DNS)
  ap_ssid: "{name}-{mac}"
  hostname: "{name}-{mac}"
  # Defaults of the network settings in the web interface (Device), used until changed there.
  # The address always comes from DHCP: without an answer the access point opens after
  # wifi: ap: ap_timeout (default 90 s), and the device keeps trying to connect.
  network:
    dns1: 192.168.1.1        # optional: own DNS servers instead of the ones from DHCP
    dns2: 1.1.1.1            # optional
    ntp_servers: []          # empty: the servers of the sntp time source
  flash_light: flash_light   # light switched on for a picture (esp32_camera only)
  flash_brightness: 50%      # default, adjustable in the web interface (expert mode)
  flash_tx_power: 8.5dBm     # WiFi transmit power while the flash is on (brownouts); 0dBm: unchanged
  tensor_arena_size: 800kB   # in PSRAM, shared by both models
  image_timeout: 20s
  meters:
    - id: main_meter
      name: main             # name used in the web interface and the actions
  on_value:
    - logger.log: "New reading"
  # Optional: used while nothing is stored on the device (e.g. after erasing the flash)
  default_config: !include meter-config.json   # web interface format, see "Configuration JSON"
  default_markers:
    - { file: ref0.jpg, x: 119, y: 273 }         # at most 128x128 pixels
    - { file: ref1.jpg, x: 456, y: 138 }
```

`camera_id` takes an `esp32_camera`, or a `sim_camera` in the emulation.

PSRAM is required: two 640x480 RGB images plus the tensor arena use about 2.7 MB.

Entities:

```yaml
sensor:
  - platform: ai_on_the_edge
    meter_id: main_meter
    value:   { name: Value }     # corrected meter value
    rate:    { name: Rate }      # change per minute
    change:  { name: Change }    # change since the previous reading
  - platform: ai_on_the_edge
    duration: { name: Processing time }

text_sensor:
  - platform: ai_on_the_edge
    meter_id: main_meter
    raw:   { name: Raw value }   # as read, "N" for unknown digits
    error: { name: Error }       # "no error" or the reason the value was rejected
  - platform: ai_on_the_edge
    status: { name: Status }
```

Actions:

```yaml
- ai_on_the_edge.trigger: meter_reader          # read now (also: component.update)
- ai_on_the_edge.set_previous_value:
    meter: main
    value: 123.456
```

Flash light: `flash_light` is switched on with `flash_brightness` through the capture callback
of `esp32_camera`; `capture_delay` of the camera is the time it is on before the picture. Both
can be changed in the web interface (expert mode, *Camera*). The example waits 500 ms: the
exposure has settled after 0.3 s (mean brightness after 0.3/0.6/1/1.5/2 s:
160.6/159.8/159.7/159.6/159.6); 2 s cost 1.5 s per reading.

Time: the example uses SNTP (`0/1/2.pool.ntp.org`) and Home Assistant as time sources. The NTP
servers can be changed in the web interface. The component raises lwIP's limit of NTP servers to 3
(ESP-IDF keeps only one by default, so the further sntp servers were ignored).

## Web interface

Open `http://<device>/setup` (earlier versions: `/aiote`; that address still leads there, and
the API answers under both). The settings are stored in NVS on the device and survive
firmware updates. The page follows the light/dark setting of the browser and works on phones:

<p align="center"><img src="docs/images/mobile.jpg" width="720" alt="Overview, setup and device page on a phone"></p>

**Overview** shows each meter (value, raw reading, rate, rejection reason) and the last
picture with the result of every box. *Correct the value* sets the previous value.
**Read now** takes a picture and reads the meter with the saved settings.
**Live** shows the camera picture continuously (320x240, streamed from port 81) for
adjusting the camera; the **Flash** slider sets the brightness of the LED meanwhile. Readings pause while it runs and
continue when the view is left. **Dark** switches the dark mode (default: the system setting).
The header also shows the temperature of the microcontroller (its built-in sensor is not
calibrated and often reads 20–40 °C high: a trend, not a measurement).

**Setup** is a guided sequence; all changes are a draft until **Save & read** (bottom bar,
<kbd>Ctrl</kbd>+<kbd>S</kbd>), which stores them and starts a reading. **Undo** (<kbd>Ctrl</kbd>+<kbd>Z</kbd>)
and **Discard** work on the draft.

1. **Picture**: straighten the picture: ±90° turns it in quarter steps, the slider fine-tunes
   ±50° around that, ±0.1° and the number field for the last bit; a grid helps. The rotation is previewed
   in the browser on the camera picture, exactly as the firmware applies it.
2. **Markers**: select a slot and drag a box (max. 128×128) around a distinctive feature; a
   marker can be moved and resized. The browser rates each marker (contrast, similar spots
   within the search range). After a rotation change, *Cut again at the same place*.
3. **Digits**: drag a box per digit (sorted left to right automatically). *Same size as first*,
   *Space evenly*; arrow keys move, <kbd>Shift</kbd>+arrows resize, <kbd>Del</kbd> removes.
4. **Dials**: drag a square per pointer, from the largest to the smallest (↑ reorders);
   counter-clockwise dials can be marked.
5. **Reading**: reading interval (all meters, 0.5 to 1440 min; empty: `update_interval` of the
   YAML; also taken from `[AutoTimer] Interval` of an imported `config.ini`), decimal point, rejecting decreases or large jumps, more options folded away.
6. **Backup**: download / restore all settings including the markers (a JSON file), import from
   the original firmware, edit the settings as JSON.

The editor draws on the aligned picture of the last reading (what the models saw), so boxes are
placed in the frame the firmware uses.

<table>
  <tr>
    <td><img src="docs/images/setup-picture.jpg" alt="Setup: picture"><br><b>1. Picture</b>: rotation with grid</td>
    <td><img src="docs/images/setup-markers.jpg" alt="Setup: markers"><br><b>2. Markers</b>: rated in the browser</td>
  </tr>
  <tr>
    <td><img src="docs/images/setup-digits.jpg" alt="Setup: digits"><br><b>3. Digits</b>: boxes with results</td>
    <td><img src="docs/images/setup-dials.jpg" alt="Setup: dials"><br><b>4. Dials</b>: order and direction</td>
  </tr>
  <tr>
    <td><img src="docs/images/setup-reading.jpg" alt="Setup: reading"><br><b>5. Reading</b>: post-processing</td>
    <td><img src="docs/images/setup-backup.jpg" alt="Setup: backup"><br><b>6. Backup</b>: backup, import of config.ini</td>
  </tr>
</table>

![Device](docs/images/device.jpg)

**Device**: sections that open with a click (the state is kept in the browser); closed, they show
a summary (network, address, version, models).

* **WiFi**: connection state and signal, the networks nearby (from the last scan; a click takes
  the name), network name, password (never sent back to the browser; empty keeps the stored one
  for the same network), hidden network and the weakest accepted encryption (WPA2/WPA3
  recommended, WPA for old routers, WPA3 only). *Save & connect* stores the network where
  ESPHome's captive portal stores it and restarts the device. On the access point every page leads
  to this setup, also the captive portal check of phones. A network in the YAML (`wifi: ssid:`)
  is used only while none is set here.
* **Network**: host name (address `<name>.local`, name in Home Assistant; default
  `ai-meter-<mac>`; the device restarts), address (DHCP or static, fixed address without DHCP),
  DNS and NTP servers.
* **Firmware**: version with commit (e.g. `v1.0.0+abc1234`, local builds `dev+abc1234`, `-dirty` with uncommitted changes) and build time; *Restart device*; updates. *Install file…* installs an
  `.ota.bin` (a factory image is refused). *Check for update* reads the manifest at *Update source*
  (default: the branch `firmware` of this repository, written by the release workflow, because
  GitHub serves release files without CORS) and offers *Install <version>*; the browser downloads
  the file and uploads it to the OTA endpoint of the ESPHome web server (`POST /update`).
  *Install updates automatically* lets this browser check at most every 6 hours while a page is
  open and install newer releases (development builds are never replaced). Note: like the
  ESPHome web server itself, `/update` has no password; set `web_server: auth:` to protect it.
* **Home Assistant**: the encryption key of the API. *Generate key*
  creates a random key in the browser (or paste an existing one), *Store on device* saves it; the
  device never shows it again, so copy it into Home Assistant (*Settings › Devices & services ›
  ESPHome*, add or reconfigure the device). *Remove key* goes back to connections without a key.
  Needs `api: encryption: {}` without `key:` in the YAML; with a fixed key the card says so.
* **Models**: choose a digit or dial model from the list of models of this project (downloaded
  by the browser from GitHub) or a `.tflite` file on the computer. The browser checks it before
  anything is sent: TFLite schema, RGB input, number of outputs (→ model type, e.g.
  `digit_hybrid10`), only operators the firmware contains, the free space, and whether it is a
  digit or a dial model. It then uploads it with a header (size, CRC-32, type). The device writes
  it while it arrives, checks size and CRC, and only then uses it. The page compresses the model
  first (raw deflate with the browser's `CompressionStream`, about 15 % smaller); the device
  decompresses it into PSRAM with the decoder in the ROM of the ESP32 (130 ms for the digit model,
  once after the upload and at the start). Models stored by older versions (uncompressed) are still
  used. A failed upload leaves the slot empty
  in flash (the built-in model is used, if there is one); on the SD card the previous model stays. *Use built-in model* (*Remove model* without one) removes the uploaded one. No
  reading runs during an upload. With `model_storage: flash` both models share the 512 kB of the
  partition: the digit model starts at the beginning, the dial model ends at the end, and each may
  use what the other leaves free (with the default dial model, a digit model of up to about 460 kB
  compressed; before, the slots were fixed at 316 and 188 kB). A digit model that needs the room
  moves the dial model to the end (dial models stored by older versions sit at 320 kB). All
  models of the project fit, also the 348 kB `dig-class11_1701_s2`.
* **Network**: the address comes from DHCP. Without a DHCP answer (or a reachable WiFi) the device
  opens its access point `ai-meter-<mac>` after `ap_timeout` (90 s) and keeps trying to connect
  meanwhile; the web interface is then at http://192.168.4.1/setup. Optionally own DNS servers
  instead of the ones from DHCP (the DHCP ones come back when switched off). The fixed and fallback
  addresses of earlier versions are gone: stored ones are ignored, the device uses DHCP.
* **Time**: device time, synchronization state and up to three NTP servers (empty: the servers of
  the firmware).
* **Performance**: CPU clock: maximum (240 MHz, default), 160 MHz (recommended when the device
  is unstable, e.g. brownouts while the flash LED is on) or 80 MHz. It is switched at once and kept
  after a restart. The PSRAM and flash clocks are shown; they are set when the firmware is built:
  the example uses the maximum, 80 MHz for both (`esp32: flash_frequency`, `psram: speed`; PSRAM
  at 80 MHz needs the flash at 80 MHz, otherwise ESP-IDF falls back to 40 MHz). The stable
  choice is 40 MHz for both.

### Brownouts (restarts while a picture is taken)

The flash LED and the WiFi transmit bursts together draw the highest current; on a weak supply the
voltage dips and the ESP32 restarts (*Last restart: brownout* in the diagnostics). The firmware
lowers the WiFi transmit power while the flash is on (`flash_tx_power`) and drives the LED with
20 kHz PWM (`frequency` of the `ledc` output), so the capacitors of the board smooth its current.
If it still happens:

* lower the flash brightness (*Setup › Camera*, expert mode) and the CPU clock (*Device ›
  Performance*, 160 MHz);
* power the board from a 5 V supply with at least 1 A, not from a PC port or USB hub, with a short
  cable; ESP32-CAM-MB: the USB cable is the supply;
* add a capacitor (470–1000 µF, ≥ 6.3 V) between 5V and GND of the ESP32-CAM.

### WiFi and the camera

The running camera sensor disturbs WiFi: its antenna is next to the camera connector. Without
countermeasures the access point gave an address only after 10–60 s and the web interface timed
out. The firmware therefore:

* drives the camera lines as weakly as possible (camera clock pin 5 mA, OV2640 outputs 1x);
* stops the OV2640 pixel clock while no pictures are needed (with it stopped the sensor delivers
  no new frames: it runs for readings, picture requests and the live view);
* uses 802.11b/g on the access point and on the network: the fast 802.11n rates suffered most, and
  a new client lost its first seconds (DHCP) until the rate control had stepped down;
* keeps the radio awake (`power_save_mode: none`) at full power (`output_power: 20dB`): with the
  default power saving it missed packets between the router's beacons.

In a mesh (e.g. FRITZ!Box Mesh) the device moves every 5 minutes to an access point that is
clearly (10 dB) stronger. The ESP32 has 2.4 GHz only. 802.11k/v (`enable_btm`, `enable_rrm`) is
off: with it the connection attempts hung.

Measured on an ESP32-CAM on a 10 W supply, laptop on the access point:

| | before | now |
|---|---|---|
| address (DHCP) | 9–43 s, sometimes none | 0.6–4.4 s |
| ping | up to 100 % loss, average 0.5 s | 0 % loss, average 5–40 ms |
| web interface (37 kB) | timeouts | 0.1–0.4 s, rarely 1 s |
| live view | 0 frames | about 10 frames/s |

On the home network at a weak -88 dBm, power saving off brought the ping from 72 to 17 ms on
average, and the live stream gives about 5 frames/s.

A weak supply (PC port) makes it much worse: use a power supply.

When the device does not connect, the WiFi section names the reason (wrong password or weak
signal, number of attempts, signal strength). The last 16 kB of the log are at `/setup/log`, also
without a serial cable.

### Expert mode

The *Expert* switch (remembered in the browser) shows more:

<table>
  <tr>
    <td><img src="docs/images/expert-diagnostics.jpg" alt="Expert mode: diagnostics"><br>Overview with diagnostics</td>
    <td><img src="docs/images/expert-camera.jpg" alt="Expert mode: camera settings"><br>Camera settings (ESP32-CAM)</td>
  </tr>
  <tr>
    <td><img src="docs/images/expert-digits.jpg" alt="Expert mode: digits"><br>Model input and exact coordinates</td>
    <td><img src="docs/images/expert-reading.jpg" alt="Expert mode: reading"><br>All options and the trace of the last value</td>
  </tr>
</table>

* *Overview*: diagnostics with the duration of each step of the last reading, the alignment
  (found marker positions), the models (type, input size, arena use), free memory (now and lowest
  since boot), the unused stack of the processing, main loop and web server tasks, the running
  time and the reason of the last restart (brownout, crash, watchdog shown in red); results with
  two decimals. The serial log shows the memory and stack values after every reading.
* *Setup › Camera* (only with `esp32_camera`): flash brightness and wait time, brightness,
  contrast, saturation, effects, mirror/flip, exposure (AEC, AEC DSP, level, value), gain (AGC,
  value, ceiling), white balance and the sensor corrections (BPC, WPC, gamma, lens correction,
  downsize, denoise, sharpness), JPEG quality. The page shows the current values of the camera;
  after a change *Save & read* stores all of them and takes the next picture with them. *Reset to
  YAML values* forgets them (the YAML values apply again after a restart).
* *Markers*: where they were found in the last reading; alignment options open.
* *Digits / Dials*: the model input of each box (what the model sees) and exact x/y/w/h fields.
* *Reading*: all post-processing options, and a trace of how the last value came about.
* *Device*: operators and CRC of a model before the upload, interface state.

### Migrating from the original firmware

In *Setup › Backup*, drop `config.ini` together with `ref0.jpg` and `ref1.jpg` from the SD card
(`/config`), or choose them. Rotation, alignment, markers (at their positions from `config.ini`),
boxes and post-processing are taken over; the files are read in the browser. Check the steps,
then save. The boxes keep their coordinates when the camera resolution stays the same (640×480).

### HTTP endpoints

| Method | Path | |
|---|---|---|
| GET | `/setup` | Web interface |
| GET | `/setup/status` | Status, last results, alignment, models, stage times, memory, camera, address (JSON) |
| GET | `/setup/device` | Model storage and slots, WiFi state and networks nearby, network settings and current address, time (JSON) |
| POST | `/setup/hostname` | `{"hostname": "..."}` (`""`: the name from the YAML); restarts the device |
| POST | `/setup/api_key` | `{"key": "<base64, 32 bytes>"}`, `{"key": ""}` removes it |
| POST | `/setup/meter_type` | `{"types": [n, ...]}` per meter: 0 = as in the YAML, else the n-th of `api.meter_types` in `/setup/device` (device class, unit, icon for Home Assistant); restarts the device |
| POST | `/setup/performance` | `{"cpu_mhz": 0}` (default), `80`, `160` or `240` |
| POST | `/setup/wifi` | `{"ssid", "password", "hidden", "min_auth": "wpa"/"wpa2"/"wpa3"}`; without `password` the stored one is kept (same network). Restarts the device |
| POST | `/setup/model/digit`, `/setup/model/analog` | Upload a model: 64 byte header (`ModelHeader` in `model_store.h`) + `.tflite` |
| POST | `/setup/model/digit/delete`, `/setup/model/analog/delete` | Remove the uploaded model |
| POST | `/setup/network` | Network and NTP settings (JSON, keys as in `/setup/device` → `network.settings`) |
| GET/POST | `/setup/config` | Configuration (JSON, see below) |
| GET | `/setup/raw.jpg` | Last image from the camera |
| GET/POST | `/setup/marker0`, `/setup/marker1` | Marker: `uint16 x, y, w, h` (little endian) + RGB data |
| POST | `/setup/trigger` | Take a reading |
| GET | `:81/live.mjpg` | Live stream (multipart JPEG, `Content-Length` per frame) on its own server: each frame goes out as soon as the camera has it; readings pause while it runs |
| GET | `/setup/live.jpg` | Live picture (320x240): each request keeps the live view on for 10 s; readings pause meanwhile. 503 until the first frame. Used when port 81 is not reachable |
| GET | `/setup/log` | The last 16 kB of the log (text) |
| POST | `/setup/live_flash`, `/setup/live_stop` | `{"brightness": 0..100}`: flash in the live view (%, 0: off); end the live view |
| POST | `/setup/restart` | Restart the device |
| POST | `/update` | Firmware update (multipart, ESPHome web server OTA) |
| POST | `/setup/previous_value` | `{"number": "main", "value": 123.4}` |

JSON bodies are limited to 64 kB; models are streamed. While a reading runs, a model upload
answers 409.

If the ESPHome `web_server` uses authentication, it applies to these endpoints as well.

Configuration JSON:

```json
{
  "rotation": 0.0, "flip": false, "antialiasing": false,
  "previous_value_max_age": 720,
  "alignment": {"algorithm": "default", "search_x": 20, "search_y": 20},
  "numbers": [{
    "name": "main",
    "digits":  [{"x": 294, "y": 126, "w": 30, "h": 54}],
    "analogs": [{"x": 432, "y": 230, "w": 92, "h": 92, "ccw": false}],
    "decimal_shift": 0, "analog_to_digit_transition_start": 9.2,
    "continuous_last_digit": false, "change_rate_threshold": 2,
    "use_previous_value": true, "allow_negative_rates": false,
    "use_max_rate": true, "max_rate": 0.05, "max_rate_type": "absolute",
    "extended_resolution": false, "ignore_leading_nan": false,
    "check_digit_increase_consistency": false
  }],
  "camera": {"flash": 50, "capture_delay": 500, "brightness": 0, "aec": true}
}
```

`camera` is optional (expert mode); keys that are missing keep the YAML/sensor value.

`algorithm`: `default` (standard: the red channel) or `off`. The modes `high_accuracy` and `fast`
of the original firmware were removed; settings that still name them use `default`. `max_rate_type`: `absolute` or `rate` (per minute).
`previous_value_max_age` is in minutes.

## Emulation (QEMU)

`sim/` runs the firmware without hardware in Espressif QEMU (in the dev container): the real
pipeline, models included, with a simulated camera and the emulated Ethernet of QEMU instead of
WiFi. It is meant for working on the web interface and for debugging. Renode does not emulate the
ESP32 with network and PSRAM, so QEMU is used.

```bash
cd esphome/sim
./run-qemu.sh                # build and run; web interface: http://localhost:8080/setup
./run-qemu.sh --reset        # erase the flash: back to default_config / default_markers
./run-qemu.sh --debug        # wait for GDB on :1234 (VS Code: "Emulation: debug firmware")
```

Quit QEMU with Ctrl-A X. `sim/ai-on-the-edge-qemu.yaml` takes turns with two pictures:
`images/meter-1.jpg` (the reference picture of the original firmware, reading 16.3139) and
`images/meter-2.jpg` (shifted and rotated by 1°, so the alignment has something to do). Add
your own pictures under `sim_camera: images:`. Settings made in the web interface are stored in
the emulated flash (`sim/.qemu/flash.bin`) and survive a rebuild (when the partition table changes,
`run-qemu.sh` starts with an erased flash). Model upload, network (DHCP/static on the emulated
Ethernet, address 10.0.2.15) and NTP work in the emulation too.

The emulated CPU is slower than the real one, and there is no Home Assistant API in this
configuration. Camera settings, the flash light and WiFi cannot be tried out in the emulation.

## VS Code

`.vscode/tasks.json` (Terminal > Run Task) and `.vscode/launch.json` (Run and Debug), for use
in the dev container:

| Task / launch configuration | |
|---|---|
| ESPHome: validate config / build firmware | `ai-on-the-edge-esp32cam.yaml` |
| USB: build, flash and show logs / flash last build / show logs | port detected automatically |
| USB: flash factory image with the default models (safe speed) / erase flash | esptool at 115200 baud |
| USB: list serial ports | what the detection sees |
| ESPHome: flash over the air (OTA) / logs (network) | asks for the host |
| ESPHome: dashboard | |
| Emulation: run / run with erased flash / stop / open web interface | QEMU |
| JTAG: start OpenOCD / flash firmware / stop OpenOCD | ESP-Prog or ESP USB Bridge |
| Tests: readout / image processing | host unit tests |
| **Emulation: debug firmware (QEMU)** | builds, starts QEMU halted, attaches GDB |
| **Hardware: debug via JTAG (reset / no reset)** | starts OpenOCD, attaches GDB to the last build |

USB: the tasks find the port with `tools/serial-port.sh` (CH340 of the ESP32-CAM-MB, CH9102,
CP210x, FTDI, Espressif USB; `ESP_PORT=/dev/ttyUSB1` selects another). The dev container passes USB
devices through on Linux hosts, also ones plugged in later (see `.devcontainer/README.md`).
ESP32-CAM-MB: the board resets the module into the bootloader by itself. If esptool cannot connect,
hold IO0 on the MB, press RST, release IO0 and run the task again.

JTAG on the ESP32-CAM: GPIO12 (TDI), GPIO13 (TCK), GPIO14 (TMS), GPIO15 (TDO), plus GND and
3.3 V reference; these are SD card pins (JTAG and `model_storage: sd_card` exclude each other). GPIO12 is a strapping pin
(flash voltage): if the module does not boot with the adapter connected, set the flash voltage by
eFuse (`espefuse.py set_flash_voltage 3.3V`, cannot be undone) or connect the adapter after reset
and use "attach (no reset)". The debugger uses the ELF of the last build (`esphome compile`):
flash that build before debugging. USB devices must be passed into the container (Linux hosts,
`runArgs` in `.devcontainer/devcontainer.json`).

## Differences to the original firmware

* No SD card needed: the settings come from the web interface (NVS) instead of `config.ini`, the
  web interface is part of the firmware, and the models are stored compressed in a flash partition
  (uploaded in the web interface; the SD card is optional for them).
* Home Assistant gets the values over the native ESPHome API (encrypted, found automatically)
  instead of MQTT.
* WiFi is set up in the web interface over the access point `ai-meter-<mac>` instead of
  `wlan.ini` on the SD card.
* Uncovered image areas after rotation are black (as in upstream fix #4169).
* The alignment markers are searched with normalized cross-correlation instead of the pixel
  difference: a marker is found also when the picture is brighter or darker than the one it was
  cut from (otherwise the search ends at the edge of its range and turns the picture wrongly).
  Setup › Picture and Markers show the camera picture with the rotation only, the frame the markers
  refer to; Expert › Diagnostics shows the match quality of each marker.
* `CheckDigitIncreaseConsistency` is only applied with a valid previous value. The original
  compared against 0 otherwise.
* The error text for negative rates contains the value read (the original left it empty).
* The rate needs a valid clock (SNTP or `time: platform: homeassistant`). Readings taken before
  the clock is set are stored with an uptime based time, which is converted once the clock is
  valid. Without a valid rate, a "rate" max-rate check falls back to the absolute change.

## Processing speed

Measured on an ESP32-CAM (ESP32-D0WD-V3, 240 MHz, PSRAM 80 MHz) with 8 digits
(`dig-cont_0900_s3_q`), 4 dials (`ana-cont_1500_s2_q`), alignment and a rotation:

| Step | v1.0.1 | now |
|---|---|---|
| Decode JPEG | 849 ms | 430 ms |
| Rotation | (not measured) | 173 ms |
| Alignment | 2188 ms | 782 ms |
| Encode the picture for the web interface | 1087 ms | after the result |
| 8 digits | 30701 ms | 3810 ms |
| 4 dials | 3019 ms | 468 ms |
| **Result after** | **37.8 s** | **5.6 s** |

* Convolutions (`conv.cpp`): ESP-NN's generic kernel for the ESP32 reads all weights of a layer from
  flash for every pixel, and they do not fit into the cache together with the activations in PSRAM.
  The own kernel keeps the weights of one output channel in RAM and goes over all pixels with them;
  the channels are shared between both cores. Its results are bit-identical to ESP-NN's reference
  kernel (`tests/conv/`, and checked on the device).
* Both cores (`parallel.cpp`): a worker task on core 0 takes part of the convolutions and of the
  rotation; core 0 also runs WiFi, which takes precedence (higher priority).
* The processing task runs at the priority of the main loop (it ran at the idle priority before,
  which halved its share of core 1).
* The picture is not rotated or aligned as a whole (`Geometry` in `image.cpp`): the rotation, flip
  and alignment map every pixel of the processed picture to the camera picture, and only the marker
  search ranges and the ROIs are computed, with the same formulas (bit-identical ROIs, tested in
  `tests/image/` for rotations, flip, antialiasing, all alignment algorithms and ROIs at the
  border). Rotation 370 ms → 1 ms, the alignment no longer rotates the picture a second time, and
  the 640x480 work image (900 kB PSRAM) is gone. The web interface draws the aligned picture from
  the camera picture and the alignment in the status, as it already drew the rotation preview; the
  JPEG encoding after every reading (0.57 s) is gone with it (`jpeg_quality` has no effect any more).
* The whole firmware is compiled for speed (`-O2`, `compiler_optimization: PERF`); it fits because
  the models are not built in (88 % of the app partition).
* The camera picture is decoded with Espressif's `esp_new_jpeg`: 640x480 in 175–190 ms instead of
  410 ms (same pixels within rounding, checked on the device).
* The flash is on for 500 ms before the picture instead of 2 s (see *Flash light*).
* The batch normalization after every convolution (MUL and ADD by one value per channel) and
  LeakyReLU (`elementwise.cpp`): TFLite ran them through its generic broadcasting code on one core.
  Now MUL/ADD go pixel by pixel through ESP-NN's element-wise routine and LeakyReLU is a table of
  the 256 results, computed by TFLite's own function, all on both cores. Bit-identical (checked
  layer by layer against TFLite's kernels on the device, `AIOTE_ELEMENTWISE_VERIFY`); the five
  digits take 0.4 s less (MUL 204 → 113 ms, ADD 405 → 211 ms, LeakyReLU 177 → 60 ms).
* The ESP32 has no LP core for this: its ULP coprocessor cannot reach PSRAM or the camera.

A reading on the test device now takes about 3.3 s instead of 6 s (wait 0.58 s, decode 0.18 s,
rotation 0 s, 5 digits 2.0 s, 1 dial 0.12 s; the marker search adds 0.36 s with alignment).

**Speed-up against v1.0.1** (same device, same models; the absolute times depend on the setup):

| Step | v1.0.1 | now | faster |
|---|---|---|---|
| Digit (each) | 3.84 s | 0.40 s | about 9.5x |
| Dial (each) | 755 ms | 130 ms | about 6x |
| Alignment | 2188 ms | 360–450 ms | about 5x |
| Decode JPEG | 849 ms | 180–210 ms | about 4x |
| Rotation | 370 ms | 1–2 ms | practically free (only the needed pixels are computed) |
| Encode the picture for the web interface | 1087 ms | not needed | saved completely |
| Flash before the picture | 2 s | 0.5 s | 4x shorter |
| **8 digits, 4 dials, alignment** | **37.8 s** | **about 4.4 s** | **about 8.5x** |

The last row is computed from the per-step times. The documentation therefore says "about 8
times faster" rather than giving absolute times.

Of the digits, three quarters are now convolution (1.5 s for five). The element-wise layers are
limited by the memory access: the tensors are in PSRAM (the digit model needs 87 kB, the largest
free internal block is about 77 kB). A lookup table per channel for MUL/ADD saved only 45 ms
for 12 kB of internal RAM, which WiFi needs, and was dropped. `AIOTE_PROFILE` logs the time per
operator type after each reading.

## Tests

```bash
tests/readout/run_tests.sh   # post-processing tests of the original firmware + ESPHome tests
tests/image/run_tests.sh     # alignment with the reference picture (needs Pillow)
tests/conv/run_tests.sh      # convolution kernel against the TFLite reference
```

The readout tests compile the post-processing tests of the original firmware
(`tests/readout/upstream/`, from `code/test/components/jomjol-flowcontroll` upstream) unchanged against
a small shim; newer upstream test cases can be copied there. The image tests use the reference picture
and markers of the original (`tests/image/data/`).
`test_flow_pp_negative.cpp` is not run: it predates `ChangeRateThreshold`, and the same behavior
is tested in `tests/readout/test_esphome_readout.cpp`.

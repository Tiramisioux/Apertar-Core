# ApertarCore

ApertarCore is the camera engine behind [Apertar-UI](https://github.com/Apertar-Studio/Apertar-UI). It talks to the camera through libcamera, manages recording and still capture, and keeps the camera's settings in sync with the touchscreen interface, hardware buttons and WebUI.

You can use it with Apertar-UI for a complete camera setup, or control it from a browser without a touchscreen connected.

## What Can It Do?

- Record CinemaDNG, MLV, H.264 and ProRes, depending on the Raspberry Pi model.
- Take DNG, JPEG, PNG and TIFF stills, including paired RAW + processed images.
- Capture bursts, timelapses and three-shot exposure brackets.
- Use long exposures up to 30 seconds, where supported by the sensor and driver.
- Control ISO, shutter, frame rate, white balance, resolution and crop.
- Use Auto ISO, Auto Shutter and Auto White Balance, with exposure compensation and exposure metering.
- Control the camera over your local network with the built-in WebUI and live preview.
- Use physical buttons, rotary encoders and recording indicator LEDs.
- Record audio and supported motion-sensor data alongside your clips.
- Remember camera settings between restarts and work with Apertar's presets.

Available settings depend on your board, sensor, camera driver and tuning file. A selectable frame rate is not a promise that every recording format or storage device can sustain it.

## Recording Formats

| Format | What You Get |
| --- | --- |
| **CinemaDNG / cDNG** | A folder of RAW DNG frames, ready for a RAW editing workflow. |
| **MLV** | RAW video in an MLV file, with camera and white-balance metadata. |
| **H.264** | Compressed video in an MP4 file for smaller files and convenient playback. |
| **ProRes** | 10-bit 4:2:2 video in a MOV file, with Proxy, LT, 422 and HQ profiles. |

### CinemaDNG Compression

On Pi 5-class boards, the cDNG compression menu includes:

- **Uncompressed:** stores the selected RAW samples without compression.
- **Lossless JPEG:** reduces file size without changing the stored RAW samples.
- **Lossy 3:1:** trades some image information for smaller files.
- **Lossy 5:1:** applies stronger compression for smaller files again.

The lossy options use RAW companding/quantization followed by standard lossless JPEG encoding, with an embedded inverse curve. The ratio names are quality targets, not guaranteed file sizes; scene detail and noise affect compression.

RAW storage precision can be 8, 10 or 12 bits where the sensor and mode support it. Lossless compression preserves those selected stored samples; it does not recover information already lost earlier in the camera pipeline.

### ProRes Colour Profiles

ProRes supports the following colour-space/gamma choices:

- Rec709 / Gamma 2.4
- ARRI Wide Gamut 4 / LogC4
- Sony S-Gamut3.Cine / S-Log3
- DaVinci Wide Gamut / Intermediate
- P3-D60 / Linear

The Rec709 option keeps the selected tuning's rendering; its exact curve depends on that tuning. The other profiles use ISP approximations of the published transforms.

Assign the matching input colour space and gamma in your editor when needed.

CinemaDNG has a separate preview colour-profile setting. It changes monitoring, not the recorded RAW samples or their colour-space interpretation.

## Dynamic Resolution

On by default. Between takes, the frame rate picks the sensor mode: the camera records the best enabled mode that holds that fps for a 30-minute take. Core keeps one table of known limits for this, `src/camera/SustainedFps.hpp`: per storage type (NVMe card, USB SSD), board (Pi 5 and CM5), resolution, bit depth and Clear HDR it gives the fps a mode holds on a hot drive, with a label (measured, derived, probable, unconfirmed) and a source for every number. Steps are 25, 30, 33, 50, 60, 70, 80 and so on (10 apart above 60); a limit is rounded down to a step, below 25 to a whole number, so 24 stays usable.

- **Order:** Clear HDR before SDR, then the deeper bit depth, then a full-frame mode before a crop-in, then more pixels. The first enabled mode whose cap reaches the fps is used. If none does, the mode with the highest cap runs and the fps is clamped to it. A step keeps the running mode's aspect ratio.
- **Enabled modes:** `dynres_modes` in `camera_settings.conf` (empty: every full-frame mode the sensor offers; crop-ins are opt-in). `set_mode_ladder enable_mode=3840x2160:12:sdr`, `disable_mode=...` or `modes=<list>` edit it at any time outside a take; `enabled=true|false` is the switch.
- **Levers** shift the numbers: preview temporal denoise (an unbinned mode holds nothing while it is on), frame-rate phase lock, CineMate Log, the aids, and the clip split. `set_mode_ladder tdn=off_in_4k` lets Dynamic resolution turn TDN off for 4K and back on for 2K; the default `keep` never touches it.
- **Compression** in cDNG comes from the table's cell (Clear HDR uncompressed, SDR lossless JPEG on the NVMe card). Lossy DNG and MLV keep your setting; H.264, ProRes and stills are not covered.
- **Storage Core has no column for** (SD card, USB stick) uses the USB SSD column, labelled unconfirmed. A write speed test (`run_media_speed_test`) of that card lowers drive-limited cells to what it measured. Other boards than Pi 5 and CM5 have the sensor's own limits only.
- **Never in a take.** A change of the fps, a lever, the storage or the enabled list applies at the next idle moment; a change made in a take applies at its stop, and the limit line says so. A manual `set_resolution`, `set_raw_bit_depth` or `set_clear_hdr` pins that mode until the next fps change.

`get_mode_ladder` lists the enabled modes as `steps`, best first: label, `cap`, `from` (the step starts above this fps), the table's `fps30` and `fps_short`, `basis`, `wall`, `never_used` and a sentence in `why`. The state carries `limit_fps`, `limit_short_fps`, `limit_basis`, `limit_by` and `limit_why` for the running mode (also with the switch off), `ladder_enabled`, `ladder_active`, `ladder_override`, `fps_max` (the highest cap while active) and `fps_take_max` (the running mode's). The fps ceiling under all of it is the lower of the sensor probe and Core's table; `APERTAR_FPS_LIMIT=probe` gives the probe alone.

An older Core's `mode_ladder.conf` and `mode_ladder_*` keys are read and taken over as the enabled list and the switch; Core writes only the `dynres_*` keys and never touches the old file.

### Updating the known limits

The numbers come from the owner's take campaigns (Apertar knowledge base `working/drop-frames/estimator-campaign/`). To change one:

1. Edit its row in `kCells` (or `kPixelRates`): `fps30`, `fpsShort`, `label` and `source`, and nothing else in the header.
2. Run `g++ -std=c++20 -O2 -Wall -Wextra -I src -I include tools/sustained_fps_test.cpp -o /tmp/sft && /tmp/sft`. It pins every cell, cap and sentence on purpose, so it fails until the expected numbers in `tools/sustained_fps_test.cpp` change with the row, in the same commit.
3. Run `tools/mode_ladder_test.cpp` the same way: it pins which mode each fps picks on the NVMe card and the USB SSD.
4. Cells that still wait for data (labelled unconfirmed, or a placeholder in `source`): 4K Clear HDR 16-bit and 12-bit on the NVMe card (20 fps is a placeholder until 30-minute hot takes at 24, 22 and 20 fps), the lossless and lossy takes at 4K, 2K at 30 minutes, the T7 at 4K, MLV, lossy and ProRes rows, a second NVMe model and other boards.

## Which Raspberry Pi Can I Use?

| Board Family | Available Clip Recording |
| --- | --- |
| **Pi 5 / CM5-class** | cDNG with uncompressed, lossless and lossy options; MLV; H.264; ProRes. |
| **Pi 4 / Pi 400 / CM4-class** | Uncompressed cDNG, MLV and H.264. |
| **Pi 3 / Pi 3A+ / Zero 2 W and other supported USB 2.0-only boards** | H.264. RAW clip formats and ProRes are disabled. |

**Still photography is separate from clip-format restrictions.** Selecting H.264 does not limit still photos to 1080p. Still resolutions and crops come from the available sensor modes.

On supported Pi 3/4-class boards, H.264 uses the hardware encoder, with output up to 1920x1080 at 30 fps. The sensor may impose a lower limit. Pi 5 uses software H.264 encoding instead.

While older Raspberry Pi boards have more limited processing power and memory, making some features unavailable, they're still excellent candidates for builds focused primarily on still photography.

## Cameras and Sensors

Core includes sensor-specific handling for:

- Sony IMX477
- Sony IMX577
- Sony IMX585
- Sony IMX294

Monochrome sensors are also handled when the driver and libcamera expose a supported monochrome RAW format. Mono capture does not use Bayer colour processing or white balance.

There is no single resolution/FPS list that applies to every setup. Available modes depend on the sensor driver, bit depth, board and recording format. Core reports compatible options to the UI and WebUI.

**Building Core does not install camera drivers, device-tree overlays, libcamera or tuning files.** These must already match your hardware and operating system.

## Still Photography

Still mode includes:

- Single capture and 3-, 5- or 10-shot bursts.
- A self-timer.
- DNG, JPEG, PNG, TIFF and supported RAW + processed pairs.
- Three-shot bracketing with an adjustable EV offset. Each frame keeps its actual exposure metadata; the images are not automatically merged into HDR.
- Long-exposure shutter choices up to 30 seconds, subject to sensor limits.
- Timelapse with selectable or custom intervals, including fractional seconds.

For long exposures, the preview remains responsive using a shorter exposure. During the actual shot, Apertar-UI shows a blackout and exposure countdown. Timelapse exposure choices are limited to fit the selected interval.

The UI reports **WRITING** while capture data is still pending and prevents another capture from starting before the previous work is complete.

## Audio and Motion Data

Clip audio is recorded as a separate Broadcast WAV file with timing metadata. Keep it alongside the picture files when copying a clip.

Audio settings support the sample rates, input channels and sample formats exposed by the connected device, including 16-, 24- and 32-bit PCM and 32-bit float where available. Selecting float does not make a microphone's ADC 32-bit or undo clipping.

Core aligns audio to sensor timestamps and handles capture discontinuities and small clock drift. H.264 and ProRes include a container timecode track; cDNG includes per-frame timecode. MLV stores capture-clock metadata, although an editor may not expose it as a native timecode track.

Supported IMUs can write a timestamped gyro sidecar for stabilization workflows. Supported drivers include MPU6050, BMI160, BMI270 and ICM42688-P. The sensor must be connected and configured correctly.

## WebUI

Open the camera's address from a phone, tablet or computer on the same network:

```text
http://<camera-ip>:8000
```

For example, an Apertar image configured with the hostname `apertar` and working mDNS can be reached at:

```text
http://apertar.local:8000
```

The WebUI provides live preview, camera controls, recording and still capture, settings, presets and media downloads. Core can run without the native touchscreen UI.

**Use a trusted LAN or camera hotspot.** The WebUI is not an authenticated internet-facing service. Same-origin checks are not a replacement for authentication; do not expose port 8000 directly to the internet.

Wi-Fi, hotspot, SSH and `.local` discovery require the corresponding system configuration. They are not installed by building Core alone.

## Tuning and Colour Calibration

Default tuning files are selected for both the sensor and the Raspberry Pi's image-processing pipeline:

| Platform | Default Folder | JSON Target |
| --- | --- | --- |
| Pi 5-class / PiSP | `/home/pi/Tuning-Files/defaults-pisp/` | `pisp` |
| Pi 3/4-class / VC4 | `/home/pi/Tuning-Files/defaults-vc4/` | `bcm2835` |

For example, an IMX585 on Pi 5 uses the compatible `imx585.json` from `defaults-pisp`. Pi 3/4 needs the VC4 version, not a renamed PiSP file.

Custom tuning files can be selected from `/home/pi/Tuning-Files/` or a `Tuning-Files` folder on recording media. Changing files restarts the camera pipeline, without rebooting the Pi. The last custom selection is remembered; clearing it returns to automatic sensor-default selection.

Manual white balance uses the selected tuning's calibration rather than hardcoded sensor gain tables. White balance is unavailable for mono sensors and is disabled for tuning files without the required calibrated AWB data.

User colour-profile overrides live in:

```text
/home/pi/apertar-color-profiles.conf
```

RAW metadata describes the sensor calibration and measured white balance. Preview LUTs, monitoring overlays and display calibration are not baked into RAW recordings.

## Hardware Controls

Hardware mappings are configured in:

```text
/home/pi/apertar-hardware.conf
```

When no hardware file exists (and Core has no record of an earlier one), Core writes its template to `~/apertar-hardware.conf` (`$APERTAR_HARDWARE_CONFIG` if set) at start, also with `--simulate`. It never replaces a file that exists, here or under `/boot`.

Depending on the connected hardware, you can configure GPIO/PCF8574 buttons, rotary controls, recording LEDs, motion sensors and other supported accessories.

Buttons can step settings, jump to specific values, toggle monitoring tools, trigger standby or launch configured scripts. A button can run up to six actions, for example:

```ini
P0=iso200,fps24,wb5600
P1=focus_peaking,zebra
P2=capture
```

These are mapping examples, not a complete hardware configuration. Use the correct section, pin numbering and wiring for your device. Grouped toggles flip independently; they do not force every option into the same state.

A GPIO or PCF8574 button that is already pressed when Core starts does nothing until you release it. If your buttons are normally closed (they read pressed at rest), set `invert_on_start=true` in `[gpio_buttons]` or `[pcf8574]`: a button that reads pressed at start is then taken as wired the other way round, and the journal names it. Restart Core after a change.

The `run_script` action can run up to five configured scripts. Scripts run as the Core service user, without automatic administrator privileges. Only use scripts you trust. Anyone who can reach the WebUI can change the script paths in `[run_script]`, as in Apertar 1.6.0. With `APERTAR_SCRIPT_PATHS=ssh` in Core's environment (a systemd drop-in with `Environment=`) the WebUI refuses a save that sets a new path, so a path can only be set over ssh; Undo, History and restore may still put back a version the camera saved earlier, with the paths that version had.

## Boot Config (config.txt)

The WebUI's **System** pane has a **Boot Config** card for `/boot/firmware/config.txt`: the sensor on each camera connector, the IMX477/IMX585 link frequency, the RP1 overclock, the I²C, I²S, SPI and onboard-audio switches, and the display (HDMI only, Waveshare 4" or Hyperpixel 4" DPI).

The card edits the file the way its own comments say: it comments and uncomments the lines already there, in their `[pi5]`, `[pi4]` or `[all]` section, and adds a line next to its kind only when none exists. Every other line, the fan block included, stays byte for byte. The card knows the board from the SoC string in the device tree (Pi 5 and CM5, Pi 4 and CM4, Pi 3 and Zero 2 W); on a board it does not know it only reads the file. The link frequency list of an IMX477 or IMX585 is capped on every board that is not a Pi 5. When `config.txt` has an active `include` line (the stock image's `include camera-selection.txt` loads the sensor), the card leaves the sensor and link rows alone and says where the sensor comes from; the buses, the RP1 clock and the display stay editable.

**Save & Reboot** first shows the lines that change. Core then reads the result back and refuses a save that would not do what you asked, for example when a line it does not edit still decides it, naming that line. The previous file is kept as `config.txt.apertar.bak`.

| Card | config.txt line |
| --- | --- |
| Camera 0 / Camera 1 sensor | `dtoverlay=<sensor>[,cam0][,mono][,link-frequency=<Hz>]` in the board's section; cam1 is the overlay default, without a port word |
| RP1 overclock | `dtoverlay=rp1-clk-333mhz` in `[all]` |
| I²C, I²S, SPI | `dtparam=i2c_arm=on`, `dtparam=i2s=on`, `dtparam=spi=on` in the board's section |
| Onboard audio | `dtparam=audio=on` in `[all]` |
| Display | the DPI overlays at the end of the file |

Core writes only the lines the card's controls generate. Editing the whole file as text is off, as in Apertar 1.6.0, which has no such card: a `text` request is refused with "config.txt is edited as text over ssh, not here." With `APERTAR_BOOT_CONFIG_TEXT=on` in Core's environment (a systemd drop-in with `Environment=`, so it is set over ssh only) the card adds **Edit file**, for the lines it has no control for. **Use This Text** reads it back onto the card. Save then applies the card's choices on top of your text and shows every line that changes, removed lines included, against the file on disk, with the same read-back, display confirmation and backup. With the switch on, anyone who can reach the WebUI can write any `config.txt` as root (`kernel=`, `cmdline=`, `initramfs` included); leave it off on a camera others can reach.

A display change asks you to confirm first: without its overlays a DPI panel stays dark after the reboot, and with them the panel holds GPIO 0-27, I²C bus 1 included. The page asks with a confirmation box; Core refuses a display change that does not send `confirm_display=true`, so a script cannot darken a DPI camera by forgetting it.

`/boot/firmware` belongs to root. Install the small root helper the card and the fan mode write through:

```bash
sudo install -m 0755 -o root -g root ~/ApertarCore/scripts/apertar-boot-config /usr/local/libexec/apertar-boot-config
sudo install -m 0440 ~/ApertarCore/config/apertar-boot-config.sudoers /etc/sudoers.d/apertar-boot-config
sudo visudo -cf /etc/sudoers.d/apertar-boot-config
```

Without it, Core falls back to `sudo -n install`, as the fan mode always has.

If the camera does not come back after a change, put the card in a reader and copy `config.txt.apertar.bak` over `config.txt` on the boot partition.

The card saves with the `set_boot_config` command through `POST /api/command`, the same door as every other setting; `GET /api/boot-config` reads the file.

Socket command: `set_boot_config` with `cam0_sensor`, `cam1_sensor`, `cam0_link_frequency`, `cam1_link_frequency`, `i2c`, `i2s`, `spi`, `audio`, `rp1`, `display`, plus `dry_run`, `revision` and `confirm_display`, and, only with `APERTAR_BOOT_CONFIG_TEXT=on`, `text` (the whole file as edited; the other fields go on top of it).

## Building From Source

### Requirements

- A Linux environment with a matching camera driver and libcamera stack.
- CMake 3.20 or newer and a C++20 compiler.
- `pkg-config`, libyaml and ALSA development headers.
- libcamera and libcamera-base development files for real camera capture.
- FFmpeg/libav development files for the H.264 and ProRes plugins.
- JPEG development files for JPEG-dependent features; TurboJPEG is preferred when available.

On a compatible Raspberry Pi OS installation, the development packages typically include:

```bash
sudo apt install build-essential cmake pkg-config \
  libcamera-dev libyaml-dev libasound2-dev \
  libavcodec-dev libavformat-dev libavutil-dev \
  libjpeg-dev libturbojpeg0-dev
```

If your image uses a custom libcamera build, use its matching headers and libraries. Do not replace a working custom camera stack blindly with distribution packages.

### System tools

The SD card backup in the WebUI makes the image with `dd`, `sfdisk`, `mkfs.ext4` and `rsync` and compresses it with `xz` (see [Back up the SD card](#back-up-the-sd-card)); on a card with another layout it copies with `dd` and shrinks the image with [PiShrink](https://github.com/Drewsif/PiShrink), the way CineMate makes its card images. PiShrink is one shell script; install it once:

```bash
sudo apt install xz-utils parted e2fsprogs rsync
wget -O /tmp/pishrink.sh https://raw.githubusercontent.com/Drewsif/PiShrink/master/pishrink.sh
sudo install -m 0755 -o root -g root /tmp/pishrink.sh /usr/local/bin/pishrink.sh
# proof: prints the PiShrink usage text
/usr/local/bin/pishrink.sh -h
```

### Compile

From the root of the Core repository:

```bash
cmake -S . -B ../ApertarCore-build -DCMAKE_BUILD_TYPE=Release
cmake --build ../ApertarCore-build -j2
```

Use `-j1` on memory-limited boards if the compiler runs out of RAM.

The main outputs are:

```text
ApertarCore-build/
  apertar-core
  apertar-h264-libav.so
  apertar-prores-libav.so
```

The encoder plugins are built when the required libav development libraries are found. Keep them beside the executable when deploying a build, with their FFmpeg runtime dependencies available. Core loads them when needed.

Check CMake's output: it can configure without libcamera or libav, but that does not provide a working real-camera build or those recording backends.

The optional optimized Pi 5 ProRes codec has a separate build recipe under `src/prores/ffmpeg/`.

## Running Core

On an Apertar image that already has its service installed:

```bash
sudo systemctl start apertar-core.service
```

To run a source build manually, stop any existing Core service first so two processes do not compete for the camera:

```bash
sudo systemctl stop apertar-core.service
../ApertarCore-build/apertar-core \
  --socket /tmp/apertar-core.sock \
  --media /media/RAW
```

Run this from the Core repository folder. For a source-only setup without the service, skip the service command. Press `Ctrl+C` to stop the manual process; restart the service afterward if you normally use it.

### Two sensors (a second Core for cam1)

A camera with a second sensor on cam1 runs a second Core for it, `apertar-core-cam1.service`, beside `apertar-core.service`. Nothing changes for a camera that does not install it. Install it once, from the Core repository folder:

```bash
install -m 0755 scripts/start-apertar-core.sh /home/pi/start-apertar-core.sh
[[ -f /home/pi/apertar-hardware-cam1.conf ]] || install -m 0644 config/apertar-hardware-cam1.conf /home/pi/apertar-hardware-cam1.conf
mkdir -p /home/pi/.config-cam1
sudo install -m 0644 config/apertar-core-cam1.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable apertar-core-cam1
```

The start script is the one `apertar-core.service` runs; without `APERTAR_CAMERA` it starts the main Core exactly as before. From the next boot on, the second Core starts with the main one, using the same binary. Before it starts, `apertar-core --camera cam1 --check-dual` looks for a sensor on cam0 and another on cam1; with one sensor or none, systemd skips the unit (`systemctl status apertar-core-cam1` says the condition failed) and no second Core runs. The second Core uses its own socket (`/tmp/apertar-core-cam1.sock`), WebUI port 8001, settings in `/home/pi/.config-cam1` and the hardware file `/home/pi/apertar-hardware-cam1.conf`, which turns every input off; without that file it does not start. The **Dual sensor** switch in the WebUI's Dual Sensor card decides whether the main Core uses it. To remove it: `sudo systemctl disable apertar-core-cam1`.

### Pinefeat CEF168 EF lens adapter (IMX477)

The [Pinefeat CEF168](https://github.com/pinefeat/cef168) drives a Canon EF/EF-S lens (focus and iris) from the camera's I²C bus, at address `0x0d` beside the sensor. Core talks to it through the `cef168` driver's V4L2 subdevice: the WebUI's **Lens** settings panel, `get_lens` / `set_lens` (see [For Developers](#for-developers)), the `lens_*` button and encoder actions and the `lens_focus` / `lens_iris` pot targets. Without the driver Core answers `"present":false` and nothing else changes.

The driver ships in the IMX477 driver package from `Tiramisioux/imx477-v4l2-driver`, branch `apertar` (DKMS 0.0.3). It builds `imx477.ko` and `cef168.ko` together, so a kernel update rebuilds both, and its overlay gains a `cef168` parameter. Do not use Pinefeat's own `configure.sh`: it replaces the IMX477 overlay with the stock one and loses `link-frequency`.

```bash
git clone -b apertar https://github.com/Tiramisioux/imx477-v4l2-driver.git ~/drivers/imx477-v4l2-driver
cd ~/drivers/imx477-v4l2-driver && ./setup.sh    # asks for sudo; removes 0.0.1/0.0.2, installs 0.0.3 and the overlay
```

Then the sensor line in `/boot/firmware/config.txt` needs the parameter:

```text
dtoverlay=imx477,cam0,link-frequency=891000000,cef168
```

Core adds it at start: when `cef168.ko` is installed for the running kernel and the IMX477 overlay has the `cef168` parameter, each active `imx477` line in a section this board reads gets `,cef168` (and each `imx585` or `imx283` line, once their `cinemate-port` drivers with the lens node are installed: see below), through the Boot Config helper (`config.txt.apertar.bak` keeps the previous file). The Lens adapter card then says which line changed; reboot once. The `cef168` driver registers its subdevice without talking to the board, so the camera starts with or without an adapter mounted. To keep `config.txt` as it is, set `auto_overlay=false` under `[lens]` in `apertar-hardware.conf`. By hand: add `,cef168` to the line and reboot.

**Add `cef168` only with 0.0.3 installed.** A lens node without `cef168.ko` keeps the sensor waiting for its lens driver, and the camera stays absent. To undo, set `auto_overlay=false`, remove `,cef168` and reboot. The Boot Config card keeps the parameter when it edits the line.

Check after the reboot: `ls /sys/bus/i2c/devices/` lists `0-000d` (cam1; `10-000d` on cam0), and `get_lens` reports `"present":true` with the mounted lens's `lens_id`.

First use of a lens: set the lens switch to **AF**, press **Calibrate** in the Lens panel and wait for "done". The board stores the focus calibration per lens, so this is once per lens. Then enter the lens's aperture range (the lens cannot report it) and **Save as new**. Core picks the saved lens again when it is mounted and sends it its last iris. An uncalibrated lens reads a focus range of 0-65535 and focus stepping is refused.

The IMX585 and IMX283 drivers on `cinemate-port` (`Tiramisioux/imx585-v4l2-driver`, `Tiramisioux/imx283-v4l2-driver`) carry the same dormant `cef168@d` node and `cef168` parameter (`dtoverlay=imx585,cam0,cef168`); the lens driver is `cef168.ko` from the IMX477 package above, so install that too. Each driver's `./setup.sh` installs its overlay.

The 15-pin CEF168 does not fit the IMX283's 22-pin ribbon, so it goes on the other camera connector for its I²C. The IMX283 overlay's `cef168-other-port` parameter puts the lens node on that port's bus and links it to the sensor: `dtoverlay=imx283,cam0,cef168-other-port` for the sensor on CAM0 and the adapter on CAM1. Use it instead of `cef168`; with it on a line, Core leaves `config.txt` as it is. The WebUI sets it too: **System → config.txt → Pinefeat CEF168**, *Same port as the camera* (the default, `cef168`) or *Other port* (`cef168-other-port`, with the free port's sensor set to None).

Autofocus runs in libcamera, which needs an `rpi.af` section in the tuning file; the stock IMX477 files have none. With a calibrated lens mounted, Core adds one at every camera start: it loads a copy of the tuning file (`~/.cache/apertar-core/tuning/<stem>_af.json`) with `rpi.af` before `rpi.hdr`, built from the lens's calibration (its `map` and `step_frames`, the numbers Pinefeat's `calibrate` tool prints; a lens with a focus range and no map gets a line from infinity to its nearest reported distance). A tuning file with its own `rpi.af` is used as it is. The copy changes nothing else: `imx585_clearHDR.json`, which leaves out `rpi.hdr` on purpose (the stock `rpi.hdr` pins exposure and gain in Clear HDR), gets `rpi.af` after `rpi.sharpen` and stays without `rpi.hdr`. AF mode Continuous follows the scene: with contrast AF each refocus is a sweep through the range. **Focus once** (the `lens_autofocus` button action, the Lens panel's button, `set_lens` `autofocus`=`once`) runs one scan and then holds, in Manual or Auto; choosing Auto runs one scan too, and a change of ISO, shutter or other settings leaves the focus where it is. In manual AF mode libcamera leaves the lens where it is; the Lens panel, the lens buttons and the encoders move it. A newly calibrated or swapped lens reaches the tuning file at the next camera start. The log line `ApertarCore lens AF:` names the file in use. The touch UI shows the focus distance in italics while autofocus drives the lens: AF mode Auto or Continuous, and the lens's last focus move ran its motor. The board reports no AF/MF switch state; with the switch on MF a move leaves the motor still and the board's move time reads 0-2 ms, so the italics go. After the switch goes back to AF they return with the first autofocus move.

Before recording, make sure the intended media is actually mounted at the selected path. An existing folder by itself does not prove that an external drive is mounted there.

### Launch Options

| Option | Purpose |
| --- | --- |
| `--socket PATH` | Local control/preview socket. Default: `/tmp/apertar-core.sock`. |
| `--media PATH` | Recording destination. Default: `/media/RAW`. |
| `--web-bind ADDR` | WebUI listening address. Default: `0.0.0.0`. |
| `--web-port PORT` | WebUI port. Default: `8000`; `0` disables it. |
| `--camera PORT` | Camera by port: `cam0` (default), `cam1`, or an I2C node such as `i2c@88000`. Any value but `cam0` runs a second Core for a second sensor. |
| `--check-dual` | Exit 0 when a sensor is on `cam0` and another on the `--camera` port, else 1, and start nothing. Reads sysfs and config.txt only, waiting up to 20 s for a sensor config.txt names. The cam1 unit runs it before it starts. |
| `--simulate` | Run without opening a physical camera, for interface development. |
| `--help` | Show command-line help. |

The service user needs access to the camera, recording media and configured hardware. Hardware H.264 also requires access to the encoder and DMA heap devices.

## Where Are Recordings Saved?

The default media root is `/media/RAW`. Clip folders contain the picture files and any associated audio, gyro or recovery sidecars. Still photos are saved in the `Photos` folder.

Names use the capture date and an incrementing counter. Keep a clip's associated files together when moving or backing it up.

Settings are saved separately from recordings. Core's camera settings normally live in `~/.config/apertar-core/camera_settings.conf`; shared UI settings and presets are managed by the Apertar application.

### Trim the recording drive

After about one card of writing without a trim, the NVMe stalls for seconds. Core trims the recording drive after clips are deleted (when a delete frees at least 1 GiB, also when the delete was made outside Core, for example from the touch UI), after the storage pre-roll's own clip is deleted, and when the drive is mounted, through a small root helper; `APERTAR_MEDIA_TRIM=0` turns it off.

```bash
sudo install -m 0755 -o root -g root ~/ApertarCore/scripts/apertar-media-trim /usr/local/libexec/apertar-media-trim
sudo install -m 0440 ~/ApertarCore/config/apertar-media-trim.sudoers /etc/sudoers.d/apertar-media-trim
sudo visudo -cf /etc/sudoers.d/apertar-media-trim
# proof: prints "... trimmed" and asks for no password
sudo -n /usr/local/libexec/apertar-media-trim /media/RAW
```

### Back up the SD card

The button "Back up SD card" (Settings, Hardware, SD Card Backup) saves an image of the system card on the recording drive, compressed with `xz`. With the Raspberry Pi OS layout (MBR, ext4 root as the last partition) the image is made at the size the root needs: `dd` copies the partition table and the boot partition, `sfdisk` sets the root partition's size in the image (same disk ID, so the same PARTUUIDs), `mkfs.ext4` makes the root file system with the card's UUID and label, `rsync` copies the files of `/` into it, and `e2fsck -fn` checks it. A card made from the image boots with the root at the image's size; `sudo raspi-config`, Advanced Options, Expand Filesystem grows it to the card. Other layouts are copied with `dd` up to the end of the last partition and shrunk with PiShrink. The result is `Apertar_SD_<YYYYmmdd_HHMMSS>.img.xz` in `/media/RAW`; the raw image is removed when the compression is done. With the tick box "Compress the image (xz)" off (`start_sd_backup` with `"compress":"false"`, helper option `--no-compress`) the result is the `.img`. While a backup runs its files end in `.part`. While the backup runs the card is read and the recording drive is written, so recording, still captures, format and eject wait until it finishes or is cancelled, and the recording drive needs free space for the image (the used space of `/` plus a quarter plus 1.5 GiB; with the `dd` copy, the partitions' size plus 1 GiB). The WebUI shows one bar for the step that runs: copying (percent), shrinking (`dd` copy only), compressing (time left, measured from the compress rate); Cancel removes the partial files. The state reports `sd_backup` (`state`, `bytes_done`, `bytes_total`, `started_ms`, `elapsed_ms`, `path`, `size`, `copy_done`, `copy_total`, `compress_done`, `compress_total`, `compress`, `latest_image`, `error`); the socket and HTTP commands are `start_sd_backup` and `cancel_sd_backup`.

```bash
sudo install -m 0755 -o root -g root ~/ApertarCore/scripts/apertar-sd-backup /usr/local/libexec/apertar-sd-backup
sudo install -m 0440 ~/ApertarCore/config/apertar-sd-backup.sudoers /etc/sudoers.d/apertar-sd-backup
sudo visudo -cf /etc/sudoers.d/apertar-sd-backup
```

PiShrink and xz are installed under [System tools](#system-tools).

### Preview temporal denoise

The preview (HDMI, touch UI, WebUI, peaking, zebra) comes from the ISP, which blends every frame with the previous one (temporal denoise, `tdn` in the tuning file's `rpi.denoise`). It is on by default, as in Apertar 1.6.0: the tuning file is loaded as it is. Switching it off removes the most expensive step of the ISP back end while the camera records raw. The recorded DNGs are the raw sensor frames and do not change either way; spatial denoise stays on. H.264 and ProRes record the ISP output, so with those formats Core always loads the tuning file as it is and the switch has no effect; changing the record format restarts the pipeline on the right file. Photos are developed from the raw frame, so photo mode follows the switch.

With the switch off at 4K Clear HDR 16-bit the ISP back end's job drops from about 37 ms to about 6 ms per frame, and 25 fps takes went from 39-116 lost frames per 3 minutes to 0-2 (measured 2026-11-04, probable).

Switch it in the WebUI (Settings, System, Performance, "Preview temporal denoise") or with the command `set_preview_tdn enabled=true|false`; the choice is saved in `camera_settings.conf` (`preview_tdn=`) and the state reports `preview_tdn`. Changing it restarts the camera pipeline (no reboot) and is refused while recording.

Core does not edit your tuning files. With the switch off it resolves the tuning file as before (the automatic default and its Clear HDR variant, or the file you picked) and hands libcamera a copy without the `tdn` members, kept in `~/.cache/apertar-core/tuning/<name>_notdn.json` and renewed when the source file changes. If the file has no `tdn` member, or the copy fails its checks, the original is used and the journal says so (`ApertarCore preview tdn: ...`). `tuning_file` in the state stays your selection; `tuning_file_active` is the file libcamera loaded, and the journal line `ApertarCore tuning file:` ends in `preview_tdn=off active=<path>`.

`c++ -std=c++20 -I src tools/tuning_tdn_strip_test.cpp $(pkg-config --cflags --libs yaml-0.1)` builds the host test of the strip.

### Stop on Dropped Frame

Off by default. With the switch on, a take ends at its first dropped frame, as if you had pressed stop; the journal has `ApertarCore recording: Recording stopped: a frame was dropped.` Switch it in the WebUI (Settings, "Stop on Dropped Frame") or with `set_stop_on_dropped_frame enabled=true|false` (refused while recording); it is saved in `camera_settings.conf` (`stop_on_dropped_frame=`) and the state reports `stop_on_dropped_frame`. A storage pre-roll is never stopped by it.

### Split clips (frames per folder)

On exFAT every new file walks all entries of its folder under the filesystem's lock, so a frame file costs more to create the fuller its clip folder is: about 14 ms at 45,000 frames (a 30-minute take at 25 fps), 35 % of the frame period (measured 2026-11-08, Apertar knowledge base `working/drop-frames/nvme-campaign/probe-exfat-dir.md`). `[storage] split=` in `apertar-hardware.conf` decides whether a take is split: `on` (the default) splits every cDNG and lossy DNG take, `auto` only where a flat folder would not last a 30-minute take (exFAT or FAT above 32 fps), `off` keeps every frame in the clip folder. A split take starts a new `part_NNN` folder inside the clip every `frames_per_folder=N` frames (100 to 100000, 5000 by default): frame f goes to `<clip>/part_<f / N>/` under its usual name, the numbering runs on across parts, and the WAV, `fps-ramp.txt` and the other sidecars stay in the clip folder, next to a `.parts` marker. An older file with only `frames_per_folder=0` means `off`, one with a number means `on`. Set it in the WebUI (Settings, System, Performance, "Frames per folder"), in the Config pane, or with `set_frames_per_folder mode=on|auto|off` or `value=N` (0 = off); `APERTAR_CDNG_FRAMES_PER_FOLDER` wins over the file. It applies at the next take; the journal's `recording clip:` line ends in `split=<mode> frames_per_folder=N`, and the state shows `split_mode` and `split_effective` (the next take at this fps and format is split). The storage pre-roll and MLV takes are never split. The split is on by default in this version; Apertar 1.6.0 has no split, so on a card where the default matters set `split=off` (or `auto`) to keep one folder per clip. Core's clip list, playback, delete and download read both layouts.

**Resolve and Premiere import one folder as one clip**, so a split clip is flattened before import. Core does it by itself while the camera is idle (below); on a computer, `python3 -I tools/flatten_clip.py <clip>` shows what it would move and `--apply` moves `part_*/*.dng` into the clip folder in frame order (it refuses if a name already exists, removes the emptied part folders and `.parts` last, and can be run again after an interruption). `--unflatten N --apply` splits a flat clip again, for tests.

The merge worker (`[storage] clip_merge=on`, the default; `off`, `set_clip_merge enabled=false` or `APERTAR_CLIP_MERGE=0` leave clips split) flattens split clips while nothing records: oldest clip first, part by part in frame order, pausing before the next rename when a take, a still, a time-lapse, a pre-roll, a trim, a delete or a media action starts, and continuing after a restart from where it stopped. A rename into the clip folder costs what a create would (about 5 minutes for 45,000 frames). The journal says `ApertarCore clip merge: start / paused / resumed / done ... per_file_ms=`; the state reports `clip_merge_enabled`, `clip_merge_pending`, `clip_merge_active` and `clip_merge_last`. The touch UI reads split clips too from Apertar-UI `7ea9afc` (local branch `clip-split`).

`c++ -std=c++17 -I src tools/frame_path_test.cpp` and `tools/clip_merge_test.cpp` build the host tests.

### Write-path knobs for A/B tests

Most of these knobs can also be set in a media tuning file, so a test night needs no systemd drop-in: `~/apertar-media-tune.conf` (template: `config/apertar-media-tune.conf`; `cp` it, no sudo) and, above it, the override file `/run/apertar-media/media-tune.override.conf`, which lives in RAM and is gone at reboot (edit it with `scripts/apertar-tune`). Sections `[default]`, `[exfat]`, `[pi-nvme]`, `[pi-nvme.exfat]` and so on pick the medium; the most specific hit wins. Precedence per knob: environment variable, then override file, then `~/apertar-media-tune.conf`, then the built-in default. Core reads the files at start and when a take starts; the page-cache drop and the per-frame writeback are fixed for the life of the process, so restart Core to apply a change. Core logs the values in effect (`ApertarCore media tune: ...`) and a warning for every key it ignores.

Environment variables of the Core service (a systemd drop-in with `Environment=`) win over both files. Each one restores an older behaviour or switches a measured option on, so a change can be compared on the same rig. Details and the measurements behind them: the Apertar knowledge base, `working/dng-chain`. The last column is the knob's key in the file, where there is one.

| Variable | Default | What it changes | File key |
| --- | --- | --- | --- |
| `APERTAR_DNG_PAYLOAD_COPY=1` | off | Copies every frame's rows into the writer's scratch buffer before writing, even when the copy changes nothing (the behaviour before the direct write of 16-bit and 8-bit payloads). | - |
| `APERTAR_DNG_WRITE_ROWS=N` | 64 | Rows per `write()` when the payload goes through the scratch buffer (packed 10/12-bit, PiSP-compressed and CineMate Log frames). | - |
| `APERTAR_RAW_POOL_WARM=0` | on | Restores the old raw-copy pool: no copies allocated before a take starts, and at most workers + 2 kept while it runs. | - |
| `APERTAR_DNG_DONTNEED=writer` or `off` | sync | When a written DNG's pages leave the page cache: `sync` on the once-a-second sync thread after the file's `fsync`, when the pages are clean (cDNG; lossy DNG files have no sync thread and drop right after the write, as in `writer`); `writer` right after the write (the old default: the pages are still dirty then, so the call frees nothing and costs a cross-CPU LRU drain per frame, and the page cache fills until the kernel reclaims during the take); `off` never. | `dontneed` |
| `APERTAR_DNG_WRITEBACK=0` | on | No `sync_file_range` per written DNG (the kernel's own writeback only). | `writeback` |
| `APERTAR_MEDIA_SYNC_MS=0` | 1000 | No once-a-second `fsync` of the finished DNGs and the clip folder during a take; the stop-time `syncfs` stays. Also stops the default page-cache drop (`APERTAR_DNG_DONTNEED=sync` runs on this thread). | `sync_ms` |
| `APERTAR_RAW_CAMERA_BUFFERS=N` | 4 (8 in Clear HDR) plus the filesystem's extra | Number of raw camera buffers (3 to 16), each with its own libcamera request. | `raw_buffers` (absolute count); `extra_raw_buffers` (0 to 8) adds to the built-in count instead |
| `APERTAR_WEB_PREVIEW_RECORDING_FPS=N` | 30 | The WebUI live preview's frame rate while a raw take runs (`0` pauses it). Its downsample runs on libcamera's completion thread, inside the per-frame cycle, whenever a browser shows the preview (about 0.2 to 0.5 ms per frame). | - |
| `APERTAR_RT_CAPTURE_PRIORITY=N` | off | `SCHED_FIFO` priority N (1 to 99) for libcamera's completion thread alone, set from Core when the first frame arrives; the writers and the WebUI keep their normal priorities. Needs `LimitRTPRIO` on the unit (the capture-priority drop-in). The preferred shape of the scheduling A/B. | - |
| `APERTAR_PIPELINE_CONFIG=/path/file.yaml` | off | The start script exports the file as `LIBCAMERA_RPI_CONFIG_FILE`, libcamera's pipeline-handler config (for example the front-end queue depth). Give the full path; libcamera does not find a bare file name. Unset: libcamera's own defaults. An exported `LIBCAMERA_RPI_CONFIG_FILE` wins. | - |
| `APERTAR_RT=1` | off | The start script runs the whole Core process under `SCHED_FIFO` priority 70 on cores 1 to 3 with the best-effort I/O class (`APERTAR_RT_PRIORITY`, `APERTAR_RT_CPUS` adjust it), as cinemate runs cinepi-raw. An A/B instrument, not a recommendation: equal-priority FIFO threads never preempt each other, so the capture thread can wait behind FIFO writers. Needs `LimitRTPRIO` on the unit: install `config/apertar-core-capture-priority.conf` as a drop-in (`sudo install -m 0644 config/apertar-core-capture-priority.conf /etc/systemd/system/apertar-core.service.d/` and `daemon-reload`). | - |
| `APERTAR_CDNG_FRAMES_PER_FOLDER=N` | unset | Frames per `part_NNN` folder inside the clip (100 to 100000; 0 = one folder, the split off); see "Split clips". Wins over the hardware file's `[storage] split` and `frames_per_folder`. | - |
| `APERTAR_CLIP_MERGE=0` | on | The merge worker leaves split clips split (the NVMe campaign's A/B and collect step need them as recorded). Wins over `[storage] clip_merge`. | - |
| `APERTAR_MEDIA_TUNE=1` | off | Kernel-side knobs for the recording drive through the `apertar-media-tune` root helper (dirty-page cushion, scheduler, queue depth). | `kernel_tune` (`on` / `off`) |

## For Developers

ApertarCore is the source of truth for camera and capture state. Native UI commands, WebUI requests and hardware actions reach the same controller and busy-state checks.

```text
Apertar-UI / WebUI / Hardware Controls
                  |
                  v
             ApertarCore
                  |
               libcamera
                  |
       RAW / processed camera streams
                  |
        Recording, stills and preview
```

The native UI uses a Unix socket with line-delimited JSON commands and asynchronous events. Preview buffers are shared using DMA-BUF file descriptors rather than copying every frame through JSON. Browser preview uses MJPEG instead.

A few socket examples, with `socat` installed:

```bash
printf '{"cmd":"get_state"}\n' | socat - UNIX-CONNECT:/tmp/apertar-core.sock
printf '{"cmd":"set_fps","value":24.0}\n' | socat - UNIX-CONNECT:/tmp/apertar-core.sock
printf '{"cmd":"record_start"}\n' | socat - UNIX-CONNECT:/tmp/apertar-core.sock
printf '{"cmd":"record_stop"}\n' | socat - UNIX-CONNECT:/tmp/apertar-core.sock
```

The WebUI also exposes current state at `GET /api/state`.

### Pinefeat CEF168 lens (`get_lens`, `set_lens`)

With the `cef168` driver loaded, the lens adapter is a V4L2 subdevice (`cef168 <bus>-000d`). Without it `get_lens` answers
`"present":false` and everything else keeps working. The same two commands work on the socket, in `POST /api/command` and
(through the `lens_*` actions and the `lens_focus` / `lens_iris` pot targets) from buttons, encoders and pots:

```bash
# the lens: state, focus, iris, calibration, saved lenses and every V4L2 control of the adapter
printf '{"cmd":"get_lens"}\n' | socat - UNIX-CONNECT:/tmp/apertar-core.sock
# one step closer to infinity (1 % of the focus range), then iris f/5.6
printf '{"cmd":"set_lens","focus_step":1}\n' | socat - UNIX-CONNECT:/tmp/apertar-core.sock
curl -s -X POST http://apertar.local:8000/api/command -d '{"cmd":"set_lens","iris":5.6}'
# one third stop closed; the lens's range is entered by hand (the lens cannot tell it)
curl -s -X POST http://apertar.local:8000/api/command -d '{"cmd":"set_lens","aperture_min":1.8,"aperture_max":22,"iris_step":1}'
# calibrate (lens switch on AF, not recording): returns at once, poll get_lens until calibration.state is done or failed
curl -s -X POST http://apertar.local:8000/api/command -d '{"cmd":"set_lens","calibrate":true}'
# focus once: one autofocus scan, then the lens holds (AF mode Manual or Auto; the lens_autofocus action does the same)
curl -s -X POST http://apertar.local:8000/api/command -d '{"cmd":"set_lens","autofocus":"once"}'
# save the working lens under a name, later pick it again
curl -s -X POST http://apertar.local:8000/api/command -d '{"cmd":"set_lens","save_as":"Sigma 18-35"}'
curl -s -X POST http://apertar.local:8000/api/command -d '{"cmd":"set_lens","select":"sigma-18-35"}'
```

`set_lens` takes any of `focus`, `focus_step`, `iris`, `iris_step`, `calibrate`, `autofocus` (`once`), `control` with `value` (any writable control by
id or name), `select`, `name`, `save_as`, `save_over`, `delete`, `aperture_min`, `aperture_max`, `focus_step_percent` and
`iris_step_thirds`, and answers like `get_lens`. The saved lenses are in `~/.config/apertar-core/lenses.conf`; the two step
sizes are `[lens]` in `apertar-hardware.conf`. `get_state` carries a small `lens` summary.

Background recording workers and bounded queues help keep camera requests moving. Recording errors and detected dropped frames are reported rather than hidden. Capture and media-operation guards prevent conflicting actions while data is still being written, but cannot prevent every kernel, driver, storage or power failure.

## Recording Safely

- Use storage fast enough for your selected format, resolution and frame rate.
- Wait for recording to stop and **WRITING** to finish before ejecting media.
- Use the camera's normal shutdown before disconnecting power.
- Update Core and Apertar-UI together so their controls and capabilities match.

## Credits

ApertarCore builds on libcamera, Raspberry Pi's camera pipeline and other open-source projects. Inspiration comes from [Schoolpost's cinepi-raw](https://github.com/cinepi/cinepi-raw).
Thanks to the developers, contributors and camera builders who help test and improve Apertar.

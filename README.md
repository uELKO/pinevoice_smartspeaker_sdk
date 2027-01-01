# PineVoice SmartSpeaker SDK

This repository contains source code for Pine64's PineVoice. It is based on Bouffalo Lab's downstream fork of AliOS/YoC/YoCop.

# Architecture

PineVoice's CPU - BL606P, contains three RISC-V cores. We use only two of them, E907 (M0) and C906 (D0). Because of this, this project have two main projects:

- `solutions/pinevoice_fw_e907` - Contains firmware for main processor. It handles WiFi, BT, audio and Wyoming satellite.
- `solutions/pinevoice_fw_c906` - Contains firmware for algorithm/DSP processor. It's sole purpose is to run algorithms/processing. So it handles local Wake Word detection.

# Features compared to an Amazon Echo

As of firmware 0.9.13, used with Home Assistant.

| Feature | PineVoice | Notes |
|---|---|---|
| Wake word "Alexa" | Yes | Detected on the device |
| Questions and smart home control | Yes | Depends on the assistant set up in Home Assistant |
| Interrupting answers and music by voice | Yes | Echo cancellation on the device |
| Follow-up questions without the wake word | Yes | Only when the assistant asks something back |
| Timers | Yes | |
| Alarms | Partly | Stored on the device and ring without Home Assistant; setting them by voice needs the [Home Assistant integration](https://github.com/uELKO/pinevoice_homeassistant) (German, English) |
| Reminders | Partly | As announcements, needs the same integration |
| Announcements, do not disturb | Yes | |
| Music, e.g. Spotify | Yes | Through Music Assistant; pauses while you speak |
| Several devices, only the closest answers | Yes | Compares how loud the wake word arrived |
| Updates over WiFi | Yes | Started by hand, images are not signed |
| Music gets quieter instead of pausing | No | |
| Synchronized music in several rooms | Yes | With PineVoices and other Snapcast clients |
| Telling voices apart | No | |
| Calls and intercom | No | |

# Setting up a PineVoice

You need Home Assistant with a working voice assistant (Settings → Voice assistants), a 2.4 GHz WiFi network, and a phone or computer with Bluetooth. This describes firmware 0.9.13, the wake word is "Alexa".

## 1. WiFi (Improv over Bluetooth)

1. Plug the PineVoice in. Without stored WiFi credentials it starts in setup mode and advertises itself over Bluetooth as `PineVoice`.
2. Open <https://www.improv-wifi.com> in Chrome or Edge (Android, Windows, macOS or Linux; browsers on iOS don't support Web Bluetooth) and connect over Bluetooth (BLE).
3. Choose `PineVoice`, then your WiFi network, and enter the password.

If Home Assistant has a Bluetooth adapter in range, it may offer the same setup under Settings → Devices & services.

To change the network later, hold the dot button for 6 seconds. The PineVoice restarts in WiFi setup, then repeat steps 2 and 3. To cancel, unplug it and plug it in again; the stored network is kept.

## 2. Home Assistant (ESPHome)

1. Home Assistant finds the device as `pinevoice-xxxxxx` under Settings → Devices & services → Discovered. Add the **ESPHome** entry. If it doesn't appear, add the ESPHome integration by hand with the device's IP address and port 6053. There is no encryption key.
2. Ignore the **Wyoming** entry that is discovered as well. It belongs to the older protocol.
3. On the device page choose the assistant. "Finished speaking detection" set to *Aggressive* makes answers about half a second faster.

Say "Alexa" and ask for the time. The center button also starts listening, and stops an answer or a ringing timer. The dot button pauses and resumes music that Home Assistant plays on the device directly. Otherwise it sends the event `press`, and `double_press` when pressed twice, for automations such as pausing synchronized music or skipping to the next track.

## 3. MQTT (optional)

MQTT adds a restart button, the idle LED switch, the volume, the automatic volume range and firmware updates over WiFi. It needs an MQTT broker on the same host as Home Assistant, port 1883, such as the Mosquitto app, and the MQTT integration in Home Assistant.

1. Finish step 2 first. The PineVoice uses the address Home Assistant connects from as the broker address.
2. Open `http://<IP address of the PineVoice>` in a browser. The router or the ESPHome entry shows the address.
3. Enter the MQTT user name and password and save. A second device with the entities above appears in Home Assistant.

The page is neither encrypted nor password protected, and firmware images are not signed: anyone who can publish to the broker can install firmware. Use a trusted network.

## 4. Synchronized music (optional)

Several PineVoices play in step through [Snapcast](https://github.com/snapcast/snapcast):

1. In Music Assistant add the player provider **Snapcast** and set the transport codec of its built-in server to `pcm`, the only one the PineVoice understands.
2. Each PineVoice connects by itself, as long as the server runs on the same host as Home Assistant, and appears as a player `PineVoice-xxxxxx`.
3. Group the players in Music Assistant.

A device that listens or speaks mutes only itself and joins in again in step. To turn the client off, run `kv setint snapcast 0` on the serial console and restart.

## Firmware updates

With MQTT set up, a computer in the same network can update the device without cable or button. After a [build](#compilation), run:

```sh
python3 tools/ota_push.py <IP address of the PineVoice>
```

It serves the new image (or a given `FW_OTA.bin` as second argument) and prints a line with URL and checksum. Publish that line to `pinevoice/<MAC address, lower case, no colons>/ota/set`, not retained. The device installs it, restarts, and returns to the previous version if Home Assistant can't connect to the new one.

Devices with firmware before 0.9.2 must be flashed once over USB, see [Flashing during development](#flashing-during-development). Use `./flash.sh - full` for this, it also installs the wake word model and sounds.

# Development

## Downloading and cloning

Clone the repository with all submodules:

```sh
git clone --recursive https://github.com/pine64/pinevoice_smartspeaker_sdk.git
cd pinevoice_smartspeaker_sdk
```

For an existing checkout:

```sh
git submodule update --init --recursive
```

Download the Bouffalo Dev Cube flash tool into the repository:

```sh
mkdir -p tools/flashtool
curl -fL http://files.pine64.org/tools/bouffalo/bflb_flashtool_bl606p_v190.tar.gz \
  -o /tmp/bflb_flashtool_bl606p_v190.tar.gz
tar xzf /tmp/bflb_flashtool_bl606p_v190.tar.gz -C tools/flashtool
chmod +x tools/flashtool/bflb_iot_tool-ubuntu
```

The flash-tool files are ignored by Git, so this step is needed for every new checkout or build environment.

## Preparing the environment

Docker is recommended. The YoC tools use an old SCons release, which has compatibility problems with current Python versions. The supplied Dockerfile uses Ubuntu 22.04 and avoids this issue.

### VS Code Dev Container

Open `pinevoice-sdk.code-workspace` in VS Code and select **Reopen in Container**.

The Dev Container mounts the repository at `/workspace` and installs the BL606P toolchain. The flash tool must still be downloaded into `tools/flashtool/` as described above.

To flash from the Dev Container, expose the PineVoice serial device in `.devcontainer/devcontainer.json`:

```json
"runArgs": [
  "--device=/dev/ttyACM0"
]
```

Replace `/dev/ttyACM0` with the device shown on the host:

```sh
ls -l /dev/ttyACM* /dev/ttyUSB* 2>/dev/null
```

Rebuild or reopen the Dev Container after changing `devcontainer.json`. Add another `--device` entry for each additional serial device.

### Docker from the host

Build the image from the repository root:

```sh
docker build -t pinevoice-sdk -f .devcontainer/Dockerfile .
```

Run it with the repository mounted:

```sh
docker run --rm -it --name pinevoice-sdk-build \
  -v "$PWD:/workspace" \
  -w /workspace \
  pinevoice-sdk bash
```

If the container will be used for flashing, add the serial device:

```sh
docker run --rm -it --name pinevoice-sdk-build \
  --device=/dev/ttyACM0 \
  -v "$PWD:/workspace" \
  -w /workspace \
  pinevoice-sdk bash
```

The `--device` option is required for flashing or using `tio` from Docker. It is not needed for compilation.

## Native build setup

Docker is preferred, but the project can also be built directly on the host.

Install the native dependencies on Debian or Ubuntu:

```sh
sudo apt-get update
sudo apt-get install -y build-essential git clang curl ca-certificates \
  tio zip bash make tar xxd bear python3 python3-pip python3-venv
```

Use Python 3.11 for YoC and SCons. 
It is recommended to use native python3.11 and pip. Using `uv` instead caused issues with scons.

```sh
python3.11 -m venv .venv
.venv/bin/pip install yoctools==2.0.40 intelhex prettytable \
  DecryptLogin selenium disutils scons
```


Download the BL606P toolchain into the repository:

```sh
mkdir -p toolchain
curl -fL http://files.pine64.org/tools/bouffalo/bl606p_toolchain.tar.gz \
  | tar xz -C toolchain
```

Add the tools to the current shell:

```sh
export PATH="$PWD/.venv/bin:$PWD/toolchain/bin:$PATH"
mkdir -p "$HOME/.local/bin"
export PATH="$HOME/.local/bin:$PATH"
```

## Compilation

To compile the complete project and create the release archive, run `package.sh` from the repository root:

```sh
./package.sh
```

The script builds C906, builds E907, generates the filesystem and flash images, and creates `firmware_<commit>.zip`.

Build outputs include:

- `solutions/pinevoice_fw_c906/yoc.bin`
- `solutions/pinevoice_fw_e907/yoc.bin`
- `solutions/pinevoice_fw_e907/yoc_rfpa.bin`
- `solutions/pinevoice_fw_e907/generated/`
- `firmware_<commit>.zip`

## Development

For iterative development, build C906 once and then use the shorter E907 build:

```sh
cd solutions/pinevoice_fw_c906
./go
cd ../pinevoice_fw_e907
./build.sh
```

Run `solutions/pinevoice_fw_e907/go` instead of `build.sh` when a full E907 rebuild and image-generation step is needed.

### Flashing during development

The flash script is in `solutions/pinevoice_fw_e907/`. It uses the first character device under `/dev` whose name starts with `tty`. If multiple serial devices are connected, adjust/hard-code `PV_TTY` in `flash.sh`.

Check the serial device:

```sh
ls -l /dev/ttyACM* /dev/ttyUSB* 2>/dev/null
```

Before running the flash command, turn the PineVoice off, hold the center ring button, and turn it on. The bootloader timeout is short, so act quickly.

`flash.sh` arguments:

```sh
./flash.sh <cli> <full>
```

- `cli` (optional) - when set to `cli`, it will automatically open `tio` terminal. When set to `-`, this option is skipped
- `full` (optional) - when set to `full`, it will flash media partition as well.

# License

AliOS/Xuantie-RTOS/Yocop is using Apache 2.0 license. Provided code credits goes to their respective owners: Alibaba/AliOS, Bouffalo Lab.

Code made by community for PineVoice is licensed with Apache 2.0 or MIT.

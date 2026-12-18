# Onkyo / Pioneer / Integra AV receiver (eISCP)

Controls Onkyo, Pioneer (2016 and later) and Integra network AV receivers over **eISCP** (TCP port
60128), the local network control protocol of these receivers. One persistent TCP connection per
receiver: discrete power on/off, volume, mute, inputs (the same command names the stock Harmony
configuration uses), and **live device state** back to Harmony-NG (power, volume, mute and input,
including changes made from the receiver's own remote or front panel).

## Requirements

- Harmony-NG 4.0.0 or later (Linux 6.18 Hub system).
- The receiver and the Hub on the same LAN.
- On the receiver, turn **Network Control / Network Standby** on (Onkyo: Setup > Hardware Setup >
  Network > Network Control: `On`). Without it the receiver is not reachable while in standby and
  cannot be powered on over the network.

## Setup

1. Install the plugin from the Harmony-NG marketplace and add a device from the
   **Onkyo / Pioneer / Integra AV receiver** template, or create a device with type
   `plugin:onkyo-eiscp` and the plugin `onkyo-eiscp`.
2. Enter the receiver's IP address (or host name) and, if changed, the port (default `60128`).
3. To see live state in the Hub (devices list, remote, smart startup): open the device's settings
   and set **State source** to **Plugin** (API: `"stateSource": "plugin"` in `device-save`).
   The plugin reports state only for devices whose state source is `plugin`.

## Commands

| Command | eISCP | Notes |
| --- | --- | --- |
| `PowerOn` / `PowerOff` | `PWR01` / `PWR00` | Discrete; works in network standby when Network Control is on |
| `PowerToggle` | `PWR00` / `PWR01` | Uses the known power state; if not known yet, asks with `PWRQSTN` and sends the opposite when the answer arrives |
| `VolumeUp` / `VolumeDown` | `MVLUP` / `MVLDOWN` | Repeat while a key is held |
| `Volume` | `MVLxx` | Range 0–100; on the receiver's eISCP scale (hex `00`–`64`) |
| `Mute`, `MuteToggle`, `VolumeMute` | `AMTTG` | Toggle |
| `MuteOn` / `MuteOff` | `AMT01` / `AMT00` | Discrete |
| `InputBd/Dvd` | `SLI10` | |
| `InputVcr/Dvr` | `SLI00` | |
| `InputCbl/Sat`, `InputCable` | `SLI01` | |
| `InputGame` | `SLI02` | |
| `InputAux` / `InputAux2` | `SLI03` / `SLI04` | |
| `InputPc` | `SLI05` | |
| `InputStrmBox` | `SLI11` | |
| `InputTV` | `SLI12` | Newer models |
| `InputTape` / `InputPhono` | `SLI20` / `SLI22` | |
| `InputTv/Cd` | `SLI23` | |
| `InputFm` / `InputAm` / `InputTuner` | `SLI24` / `SLI25` / `SLI24` | |
| `InputMusicServer` | `SLI27` | |
| `InputInternetRadio` | `SLI28` | |
| `InputUsb` | `SLI29` | |
| `InputNet`, `InputNetwork` | `SLI2B` | |
| `InputPort` | `SLI2C` | |
| `InputBluetooth` | `SLI2E` | |
| `eiscp:<MSG>` | `<MSG>` | Raw eISCP message, e.g. `eiscp:LMD0B` (listening mode TV Logic). Printable ASCII, 3–48 chars. Add such a command in the device editor with keyCode `PLUGIN:onkyo-eiscp:eiscp:LMD0B`. |

The input commands keep the stock Harmony names (`InputBd/Dvd`, `InputTv/Cd`, ...), so activities
migrated from the stock Hub find the same commands.

## State reporting

When the device's state source is `plugin`, the plugin reports, for every receiver of this plugin:

- `available`: whether the TCP connection to the receiver is up;
- `power`: `on` / `off` from `PWR`, `unknown` until known or while unreachable (never invented);
- `volume`: 0–1 from `MVL` (the receiver's 0–100 scale divided by 100);
- `muted`: from `AMT`;
- `input`: the receiver's `SLI` selector mapped to a name of the device's configured input list
  (matched without case and punctuation, e.g. `TV/CD`, `Game`); omitted when the list has no
  matching name.

It queries `PWR`, `AMT`, `MVL` and `SLI` on connect and every 15 s, follows the receiver's own
notifications, sends a report at least every 25 s, and coalesces changes (at most one report a
second). All state is kept in RAM only; nothing is written to flash. Up to 8 receivers are
supported by one plugin process.

## Tests

The host tests run without a Hub: a fake eISCP receiver, a fake Hub plugin socket and a state
socket.

```bash
gcc -Wall -Werror -Wno-unused-function -Icommon onkyo-eiscp/test_onkyo_eiscp.c -o /tmp/test_onkyo && /tmp/test_onkyo
gcc -Wall -Werror -Icommon onkyo-eiscp/onkyo_eiscp.c -o /tmp/onkyo_eiscp
python3 onkyo-eiscp/test_fake_onkyo.py /tmp/onkyo_eiscp /tmp/onkyo_eiscp_e2e
```

or through `scripts/run_host_tests.sh`.

## Limits

- Zone 2 is not controlled (Zone 1 only).
- The receiver's own volume scale is reported as a 0–1 fraction (hex `00`–`64` ÷ 100).
- Power on over the network needs Network Control / Network Standby enabled on the receiver; if
  the receiver drops off the network in standby, the plugin reports it unavailable (`unknown`).

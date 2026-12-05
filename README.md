# SkyLight LightNode ETH

Art-Net to LED pixel node. A **Teensy 4.1** receives Art-Net over Ethernet and drives **8 WS281x outputs in
parallel** (OctoWS2811, DMA). Each output carries up to 680 LEDs. The node is set up by 8 DIP switches and a
built-in web page, and it can be re-addressed and renamed from the network by an Art-Net controller.

One firmware serves both hardware revisions, **v2.3** and **v2.32**. They have the same I/O. v2.32 adds a
recovery button on pin 32.

## Contents

- [Features](#features)
- [Hardware](#hardware)
- [Quick start](#quick-start)
- [DIP switches](#dip-switches)
- [Art-Net](#art-net)
- [Network and addressing](#network-and-addressing)
- [Web interface and API](#web-interface-and-api)
- [Recovery](#recovery)
- [Configuration storage](#configuration-storage)
- [Serial and diagnostics](#serial-and-diagnostics)
- [Development](#development)
- [Project layout](#project-layout)

## Features

- 8 outputs, 170 / 340 / 510 / 680 LEDs per output (1 to 4 Art-Net universes per output), WS281x at 800 kHz,
  colour order GRB / RGB / BRG.
- Art-Net 4: `ArtDmx`, `ArtSync`, `ArtPoll` / `ArtPollReply`, `ArtAddress` (names, first universe, locate / mute),
  `ArtIpProg` (set the IP over the network).
- Four run modes picked by DIP switch: Art-Net timed, Art-Net with ArtSync, white test, rainbow test.
- Web page on port 80: live dashboard, settings, identify, restart. A JSON API sits behind it.
- Network changes made from the web page or from a controller are **applied live but only saved once confirmed**
  on the new address. Otherwise the node rolls back after 60 seconds, so a typo can't strand a node. For a node
  you are setting up for another network, a **Keep without confirming** option saves the change at once.
- Settings are stored in internal flash. The SD card is optional.
- Recovery to a known state without a reflash: Safe mode and Factory reset.
- mDNS name `skyled-xxxx.local` (xxxx = last two bytes of the MAC).

## Hardware

| Part | Pin(s) |
| --- | --- |
| LED data outputs OUT 1 to 8 | 36, 37, 38, 39, 40, 41, 14, 15 |
| DIP switches 1 to 8 | 8, 7, 6, 5, 4, 3, 2, 1 (active low, internal pull-ups) |
| Status LED / DMX LED / Poll LED | 33 / 34 / 35 |
| Recovery button (v2.32 only) | 32 (to GND, internal pull-up) |
| SD card | Teensy 4.1 built-in slot |

Pin definitions live in [src/hardware2_3.h](src/hardware2_3.h). A missing button (v2.3) just reads "not pressed".

**Status LEDs**

| LED | Meaning |
| --- | --- |
| Status | On while Art-Net data is flowing (data in the last 3 s and link up). Blinks 1 Hz for the whole session in Safe mode. |
| DMX | On when a received frame is waiting to be shown, off after it is latched. |
| Poll | Lights for 200 ms on every ArtPoll. |

When a controller sends *Locate* (or you press **Identify** on the web page) the status LEDs flash rapidly.

## Quick start

You need [PlatformIO](https://platformio.org/). The dependencies (OctoWS2811, QNEthernet) install automatically.

```
pio run -e teensy41              # build
pio run -e teensy41 -t upload    # build and flash (Teensy loader)
```

Close any serial monitor before uploading, because the upload needs the USB serial port.

1. Set the DIP switches (see below). Give every node on the same network a different address (DIP 1 to 4).
2. Connect Ethernet and power the node.
3. A fresh node comes up at **`2.0.0.100` + its DIP address**, mask `255.0.0.0`, no gateway. For example, DIP 1 on
   gives `2.0.0.101`. Put your PC on the same network (for example `2.0.0.10 / 255.0.0.0`).
4. Open `http://2.0.0.101/` or `http://skyled-xxxx.local/` (the exact name is on the page and in the serial log).
5. Point your Art-Net controller at the node's IP and send universes (see [Art-Net](#art-net)).

## DIP switches

The leftmost switch of a group is its lowest bit. DIP changes are applied live, so no reboot is needed.

| Switches | Function | Values |
| --- | --- | --- |
| 1 to 4 | **Node address** (added to the last octet of the base IP) | DIP1 = +1, DIP2 = +2, DIP3 = +4, DIP4 = +8. Range 0 to 15. |
| 5 to 6 | **Run mode** | 0 = Art-Net timed, 1 = Art-Net with ArtSync, 2 = white test, 3 = rainbow test |
| 7 to 8 | **Universes per output (UPO)** | value + 1: 1, 2, 3 or 4 universes, i.e. 170 / 340 / 510 / 680 LEDs per output |

*Example:* `0xC1` = DIP 1, 7 and 8 on = address +1, mode 0, 4 universes per output.

## Art-Net

- UDP port 6454. Replies to ArtPoll are unicast and delayed by a random 0 to 1 s, as the Art-Net spec asks.
- **Universe mapping.** The node owns one contiguous block of `8 x UPO` universes starting at the **first universe**
  setting (default 0). Output *n* (0 to 7) gets universes `first + n x UPO` to `first + n x UPO + UPO - 1`.
  Each universe carries up to 170 RGB pixels (510 channels).

  | UPO | LEDs / output | Universes (first = 0) | Max refresh |
  | --- | --- | --- | --- |
  | 1 | 170 | 0 to 7 | 185 Hz |
  | 2 | 340 | 0 to 15 | 95 Hz |
  | 3 | 510 | 0 to 23 | 64 Hz |
  | 4 | 680 | 0 to 31 | 48 Hz |

  The maximum refresh is physical: `LEDs x 30 us + 300 us reset` per frame.
- Nodes are told apart by **IP address**. A controller that unicasts to each node (such as MadMapper) can use
  the same universe numbers on every node.
- **Update speed** (default 60 Hz, 1 to 120) is how often the LEDs are refreshed. Setting it above the physical
  maximum for your UPO is allowed, but the dashboard warns, and the node simply runs at its maximum.
- **Timed mode** refreshes at the update speed. **Sync mode** shows a frame when `ArtSync` arrives, and falls
  back to the update speed if no ArtSync comes.
- **ArtPollReply** lists **every universe** of every output as a port (controllers such as MadMapper only send
  to universes they see listed). Four ports fit in one reply, so at 4 universes per output the node answers a
  poll with 8 replies (BindIndex 1 to 8). A reply never spans a 16-universe sub-net boundary. It also carries the
  short and long names, firmware version, indicator state and a node report.
- **ArtAddress** can set the names, the first universe (through the port-address) and the Locate / Mute indicators.
- **ArtIpProg** can set the IP over the network (see [Network and addressing](#network-and-addressing)).
  Both are refused in Safe mode, and both can be switched off with **Allow remote programming** (default on).

## Network and addressing

**Node IP = base IP + DIP address**, where the DIP address is added to the last octet.

| | Factory default |
| --- | --- |
| Base IP | `2.0.0.100` |
| Subnet mask | `255.0.0.0` |
| Gateway | none |

Rules: the base's last octet must be 1 to 239 (the DIP adds 0 to 15), the mask must be contiguous between /8
and /30, and a gateway must be inside the subnet (or `0.0.0.0` for none).

**Commit-confirm.** A network change from the web page, or `ArtIpProg` from a controller, is applied at once. It
is only saved when you reach the node **on its new address** and confirm (the web page opens the new address and
confirms by itself; a controller that polls the node on the new subnet also counts). If nothing confirms
within 60 s, the node returns to its previous settings.

**Keep without confirming.** When you set a node up for a network your computer cannot reach, nothing can confirm
the change. Tick **Keep without confirming** on the web page (or send `"keep": true` to `POST /api/config`).
The new network is then saved at once and the node does **not** roll back. The node stops answering on the old
address immediately, so connect it to the target network afterwards. Check the values carefully: a node left
unreachable by a wrong address is recovered with [Safe mode or Factory reset](#recovery), which bring it back
to `2.0.0.100` plus its DIP address.

### Moving nodes onto another network

Example: put five nodes on a `192.168.4.0/24` network with the controller at `192.168.4.10`.

1. Give every node its own DIP address (1 to 5), and set the same mode and UPO on all of them.
2. Give your PC **both** addresses on the adapter: `2.0.0.10 / 255.0.0.0` (to reach the fresh nodes) and
   `192.168.4.10 / 255.255.255.0` (so the confirmation can reach them on the new network).
3. Open each node (`2.0.0.101` to `2.0.0.105`), set **Base IP** `192.168.4.100` and **Subnet mask**
   `255.255.255.0`, and save. The page follows the node to its new address (`192.168.4.101` and so on) and confirms.
4. The nodes now sit at `192.168.4.101` to `192.168.4.105`. Use the same plan at home and on site, and nothing
   needs reprogramming when you move.

If your PC cannot reach the target network at all, skip step 2 and tick **Keep without confirming** in step 3.
Set each node up on the bench, then connect it to the target network.

On a managed switch, the node ports must be **untagged (access) ports** in the right VLAN, because the node does
not speak VLAN tags. mDNS (`.local`) only works inside one subnet, so use IP addresses across routers.

## Web interface and API

Browse to the node's address on port 80. The page is stored in the firmware (no SD card needed). It shows live
rates, per-output activity, node info and the settings form, and it has **Identify** and **Restart** buttons.
**Settings:** base IP, mask, gateway, colour order, update speed, first universe, short and long name, allow remote
programming. A colour order change restarts the node. Everything else applies live.

| Method and path | Purpose |
| --- | --- |
| `GET /api/status` | Live state: node, network, outputs, counters (the dashboard polls it every second) |
| `GET /api/config` | The editable settings and the default names |
| `POST /api/config` | Change settings. Send only the fields you want to change. Invalid input returns `400` with a message. |
| `POST /api/confirm` | Confirm a pending network change |
| `POST /api/identify` | `{"on": true, "seconds": 60}` flashes the status LEDs (1 to 600 s, default 60) |
| `POST /api/restart` | Restart the node (refused while a network change waits for confirmation) |

```
curl http://192.168.4.101/api/status
curl -X POST -H "Content-Type: application/json" -d '{"updateSpeed":48}' http://192.168.4.101/api/config
```

Config fields: `ipbase`, `subnet`, `gateway`, `colororder`, `updateSpeed`, `startuni`, `shortname`, `longname`,
`remoteprog`, and `keep` (true = save a network change without waiting for a confirmation). Unknown or duplicate
fields are rejected.

**Safety.** Every `POST` must be `application/json`, and `Host` and `Origin` are checked, so a web page you happen
to have open cannot reprogram the node. The server is non-blocking (6 connection slots), so a slow or stalled
client never delays Art-Net or the LED output. lwIP allows only 8 TCP connections in total, so many stalled
clients can still starve the web page, though never Art-Net. There is no login: use a network you trust.

## Recovery

A node can always be brought back to a known state without a reflash.

| Mode | Effect |
| --- | --- |
| **Safe** | Saved settings are **ignored** (not erased). The node runs on defaults plus its DIP address, and remote programming is refused. Saving on the web page overwrites the saved config. |
| **Factory** | Saved settings are **erased**. The MAC identity is kept. |

**Button (v2.32):** hold it at power-up and release.

- Less than 1 s: normal boot.
- 1 to 10 s: Safe. The status LED blinks slowly while armed.
- 10 to 20 s: Factory. The status LED blinks fast while armed.
- More than 20 s: ignored, so a jammed button can't wipe the node.
- All three LEDs light for 1 s to acknowledge.

**SD card (v2.3 and v2.32):** put an empty file named `SAFE.TXT` or `FACTORY.TXT` on the card and power up. The
file is removed after it is used, so it only works once.

**USB serial (any board, no button or SD card needed):** connect USB, open the serial port at 115200 baud, type
`FACTORY` and press Enter. The node asks you to confirm: type `FACTORY` again within 15 seconds. It then erases
the saved settings (the MAC is kept) and restarts on `2.0.0.100` plus its DIP address, the same as a button
Factory reset. A stray first `FACTORY` does nothing, because it only arms the reset for 15 seconds.

## Configuration storage

Settings live in **internal flash** (EEPROM emulation, CRC-checked). The SD card is only an optional channel:

- A `config.txt` mirror is written on every save, so settings can be copied to another node:
  `BASE=`, `SUBNET=`, `GATEWAY=`, `ORDER=`, `HZ=`, `STARTUNI=`. It never contains the MAC.
- If flash is empty, a `config.txt` on the card is imported once at boot.

The MAC comes from the Teensy. If the board has none, a generated one is stored in its own flash block, and a
Factory reset keeps it. The node name is `SkyLED-XXXX` (last two MAC bytes), used for the Art-Net names, the
mDNS host name and the page title.

## Serial and diagnostics

USB serial, 115200 baud. The log shows boot, network, config and recovery events, and `Art-Net Poll received`
for each poll.

Commands (type the word and press Enter; anything else is ignored). The first line sent right after the port is
opened is sometimes lost by the USB link, so if a command gets no reply, send it once more:

- **`HELP`** lists the commands.
- **`STATUS`** prints the network the node is on right now: name, MAC, IP, mask, gateway, the base address and
  DIP offset it was derived from, link state and speed, where the config came from, a pending (unconfirmed)
  network change, and the Art-Net mode and traffic counters. It only reads, so it is safe at any time. It is
  the quickest way to see a node's real address when you cannot reach its web page.
- **`BENCH`** (or run `tools/refresh_test.ps1 -Port COM6`) measures, for each UPO, the fastest possible refresh
  and what the node's scheduler delivers at the configured update speed. The LEDs stay black, it refuses to run
  while Art-Net data is flowing, and the node restarts when it is done.
- **`FACTORY`** erases the saved settings and restarts on the factory network. It asks you to type it twice
  (see [Recovery](#recovery)).

## Development

```
pio run -e teensy41                # build
bash tools/host_tests/run.sh       # PC unit tests of the JSON/HTTP parsers (needs g++)
python tools/build_webpage.py      # re-embed web/ into src/webpage.h (use --check to verify)
python tools/web_mock_server.py    # fake node on http://127.0.0.1:8080/ for working on the UI
```

- **The web page is edited in `web/`** (`index.html`, `app.css`, `app.js`). After every change run
  `python tools/build_webpage.py` and commit the regenerated `src/webpage.h`. The PlatformIO build does not run
  it, so a plain `pio run` works without Python. Keep the files ASCII (use `\u` escapes).
- `tools/web_mock_server.py` imitates the API for working on the UI without flashing. Keep it in step with
  `src/interface.cpp`.
- Upload needs the serial port free. If the upload fails with "Unable to open COMx for reboot request", close
  whatever holds the port.

## Project layout

| Path | Contents |
| --- | --- |
| `src/main.cpp` | Setup and main loop, DIP watcher, recovery, LED output, run modes, serial commands |
| `src/artnet.cpp`, `artnet.h` | Art-Net: ArtDmx, ArtSync, ArtPollReply, ArtAddress, ArtIpProg |
| `src/config.cpp`, `config.h` | Settings, flash and SD storage, validation, commit-confirm |
| `src/netvalidate.h` | Pure network validation rules |
| `src/interface.cpp`, `interface.h` | Web routes and JSON API |
| `src/http_server.cpp`, `http_server.h` | Non-blocking HTTP server |
| `src/httplite.h`, `jsonlite.h` | Small HTTP and JSON parsers (unit-tested on the PC) |
| `src/status.h` | Live status handed to the web API |
| `src/webpage.h` | Generated. The web page embedded in the firmware |
| `src/hardware2_3.h` | Pin map and hardware helpers |
| `web/` | Source of the web page |
| `tools/` | Page builder, mock server, host tests, refresh-rate test |

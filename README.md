# AmpOwl Bridge

A small Bluetooth board that lets the AmpOwl app read and control Victron devices from further away.

Victron's Bluetooth doesn't reach far, least of all when the gear is behind metal in a car or caravan. The bridge sits where it can
hear the devices, and passes what it hears on to AmpOwl on an iPhone or iPad. The app also uses the bridge's own signal to tell
which vehicle or site you're at.

> **Status, December 2026:** new. It has been tested in a Bluetooth simulator, **not yet on a real board** or with real Victron
> devices. AmpOwl isn't on the App Store yet, and other apps don't understand the bridge.

- [What it does](#what-it-does)
- [What to buy](#what-to-buy)
- [Where to put it](#where-to-put-it)
- [Installing](#installing)
- [Security](#security)
- [Building it yourself](#building-it-yourself)
- [How it talks to the app](#how-it-talks-to-the-app)

## What it does

- Passes on live values. They stay encrypted: the bridge has no keys.
- With a device's Bluetooth PIN, entered in the app, also switching, charge limits, history and trends.
- Works with up to 3 iPhones or iPads at once, and follows up to 24 devices.
- Listens only while an app is connected, to save power.

## What to buy

You need **one board per vehicle**, a USB cable that carries data, and 5 V power. There's nothing to solder. Use the same kind of board
and antenna in each vehicle, so that the app can compare their signals fairly.

### 1. A board

| Board | Good for | Antenna | Firmware file |
| --- | --- | --- | --- |
| [Seeed XIAO nRF52840](https://wiki.seeedstudio.com/XIAO_BLE/) or [XIAO nRF52840 Plus](https://core-electronics.com.au/seeed-studio-xiao-nrf52840-plus.html) | **Start here.** The cheapest and smallest | on the board | `ampowl-bridge-xiao-nrf52840.uf2` |
| [RAK4631](https://docs.rakwireless.com/product-categories/wisblock/rak4631/overview/) on a WisBlock base, such as the RAK19007 or RAK19003 | An antenna away from the board | connector, antenna bought separately | `ampowl-bridge-rak4631.uf2` |
| [Makerdiary nRF52840 Connect Kit](https://makerdiary.com/products/nrf52840-connectkit), U.FL version | An antenna away from the board | connector, with a cabled antenna in the box | `ampowl-bridge-connect-kit.uf2` |

As a guide, the XIAO nRF52840 Plus was A$18.25 at Core Electronics in Australia in December 2026.

Watch out for these:

- The chip must be an **nRF52840**. Boards with an ESP32, nRF52832 or nRF54L15 won't work, including other XIAO boards.
- **XIAO:** you don't need the Sense version, or one with its pins soldered on. The Plus has the same chip and more pins.
- **RAK4631:** get the plain one, not the **RAK4631-R**, whose bootloader is another one. It's often sold as a Meshtastic starter kit. The antenna in
  such a kit is for LoRa and doesn't suit Bluetooth.
- **Connect Kit:** leave its pin headers off, and plug its antenna in before you power it.

### 2. An antenna, for the RAK4631 only

A **2.4 GHz** antenna for the module's **BLE** connector (IPEX, also called U.FL). A flexible stick-on one is enough. To put an antenna further away, use an IPEX to
RP-SMA lead and a 2.4 GHz RP-SMA antenna. RP-SMA and SMA look alike but don't fit each other. Keep the cable short, or use a low-loss one such as
LMR-200: moving the board loses less signal than a long antenna cable.

### 3. Power

- A USB socket in the vehicle that stays on, **or**
- a 12 V to 5 V USB converter that suits your battery's voltage, with a 1 A fuse close to the battery.

Some USB sockets go off with the ignition, and some use power even with nothing plugged in.

### 4. A USB cable

USB-A or USB-C to **USB-C**. It has to be a data cable for installing; many cheap ones only charge.

## Where to put it

1. Close everything up as it is when you travel, and open AmpOwl on your phone.
2. Move the phone around near the gear until all the devices update steadily. Behind metal, try near a vent, door gap or cable hole.
3. Mount the board there, on plastic or wood and at least a few centimetres from metal.

## Installing

1. Download your board's file from [`firmware`](firmware).
2. Connect the board to a computer and press its reset button twice, quickly. A drive appears.
   On the Connect Kit it's called **UF2BOOT**. If it doesn't appear, hold **USER** while plugging it in.
3. **XIAO and RAK4631:** open `INFO_UF2.TXT` on the drive and look at the SoftDevice line.

   | Board | It must say |
   | --- | --- |
   | XIAO | `S140 7.` and something |
   | RAK4631 | `S140 6.1.1` |

   If it says something else, **stop**: the program would go to the wrong place.
4. Copy the file to the drive. The board restarts and its light blinks three times. The first time, it may restart once more, as it clears
   what other software left in its storage.
5. Put the board in its place and power it.
6. In AmpOwl, open **Settings › All Sites › Bridges**, tap the bridge and choose its site.
7. The bridge's page shows how strongly it hears each device. If one is below about -90 dBm, move the board.
8. To switch devices through the bridge too, tap a device there, enter its PIN and tap **Save and try it**. iOS asks to pair with the bridge the first time.

Try your first switch on something harmless, while you're next to it.

If the light blinks ten times and the board restarts, Bluetooth didn't start. Copy the file again.

## Security

- **Change any Victron PIN that's still 000000**, in VictronConnect, before you use a bridge. A device on 000000 can be switched by anyone
  near the bridge, which now is from further away.
- Anyone nearby can connect and get what the Victron devices broadcast to everyone anyway, still encrypted.
- Switching and the rest need the device's own PIN every time, and the device checks it, just as for a phone next to it. The bridge
  doesn't keep PINs, and takes them only over an encrypted connection. After three wrong ones it refuses for a minute.
- Pairing an iPhone with the bridge has no code, as the bridge has no screen. Do it somewhere quiet: someone listening right then could
  get in between.

## Building it yourself

With [Zephyr](https://docs.zephyrproject.org/4.1.0/develop/getting_started/index.html) 4.1:

```sh
west build -p -b xiao_ble/nrf52840 path/to/ampowl-bridge
```

| Board | Name when building | Start address |
| --- | --- | --- |
| XIAO nRF52840, also the Plus | `xiao_ble/nrf52840` | `0x27000` |
| RAK4631 | `rak4631/nrf52840` | `0x26000` |
| Connect Kit | `nrf52840_connectkit/nrf52840` | `0x1000` |

The file is `build/zephyr/zephyr.uf2`. The end of the build must give the start address above. At `0x0` it would overwrite software that the
bootloader needs.

The files in `firmware` were built from this code with Zephyr 4.1.0 and Zephyr SDK 0.17.0.

## How it talks to the app

One Bluetooth service, `9E1A0001-6F77-4C0A-9D51-416D704F776C`, with three characteristics. Their UUIDs differ only in the first part.

| Characteristic | Use |
| --- | --- |
| `9E1A0002` | Notifies one packet per device heard |
| `9E1A0003` | The app writes the least number of seconds between two packets about the same device, 1 to 60, as one byte |
| `9E1A0004` | The link: carries a connection to one device at a time. Needs pairing |

A packet on `9E1A0002`:

| Bytes | Content |
| --- | --- |
| 0 | version, 1 |
| 1–6 | the Victron device's Bluetooth address |
| 7 | signal at the bridge in dBm, signed |
| 8 | seconds since the bridge heard it |
| 9… | the broadcast's manufacturer data, starting with the company ID, still encrypted |

The board sends a device's packet when its broadcast changes, at most once per period, and again every 15 seconds while it's still heard.

On the link, the app says which device it wants and its PIN. The bridge connects, pairs without bonding, and then only carries messages; what they
mean is between the app and the device. It ends after a minute without a message from the app. The messages are in [`src/packet.h`](src/packet.h).

## Licence and credits

[Apache License 2.0](LICENSE). The board description in `boards/makerdiary` is Makerdiary's own, also Apache 2.0, from
[nrf52840-connectkit](https://github.com/makerdiary/nrf52840-connectkit). The firmware files also contain Zephyr and other free software, listed in
[`firmware/THIRD-PARTY-LICENCES.txt`](firmware/THIRD-PARTY-LICENCES.txt).

How to connect to a Victron device over Bluetooth was learned from [victron-lorable-remote](https://github.com/roelbroersma/victron-lorable-remote) by Roel Broersma.

This project isn't made or approved by Victron Energy. Use it at your own risk, and don't rely on it for anything where a missed reading or
a switch that doesn't happen could be dangerous.

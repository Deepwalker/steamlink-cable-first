# Steam Link: cable first

A small patch for SteamVR on Linux that makes Steam Link usable over a USB cable with a Meta Quest.

**Status:** experimental, for SteamVR 2.19.7 only, tried with one PC (Radeon RX 9070 XT) and one Quest 3. An earlier version without even frame sizes kept breaking up in a game at 350 Mbit/s. The current version passes the tests below but has not been confirmed in a game yet.

## Why

- **Bursts.** Steam Link hands a whole video frame to the network in about 0.1 ms. Over USB, a Quest 3 loses part of such a burst, and the picture freezes or resets.
- **Two copies.** Steam Link sends every packet over every connection it has. With a cable plugged in, the whole stream still goes over Wi-Fi as well, and SteamVR has no setting that prefers the cable.
- **Uneven frames.** Steam Link asks the video encoder for a variable bitrate with a buffer of one frame. In the recorded game session, more than half of the frames were at least three times bigger or smaller than both neighbours. The big ones arrive late.
- **Huge full frames.** After a loss the headset asks for a full frame, and Steam Link resets the encoder for it. It comes out about three times bigger than usual, is late again and is asked for again. In that session 2 of 183 such frames arrived.

## What it does

- Sends packets to the cable at an even pace of 600 Mbit/s instead of all at once.
- Keeps at most 10 ms of packets waiting. The rest stays in Steam Link's own queue, which drops old packets when the stream restarts.
- While the headset confirms that packets arrive over the cable, video goes over the cable only. One packet in 256 still goes over Wi-Fi, so that connection stays alive.
- If the cable goes quiet for half a second, everything is sent over all connections again.
- Asks the encoder for a constant bitrate, the same number Steam Link set.
- Keeps full frames near 480 KB by setting how strongly they are compressed at least. The value follows the size of the previous full frames. The picture is blurry for a few frames after a loss.

Without a cable, packets are sent as Valve's driver sends them. The two encoder changes apply over Wi-Fi too.

Echo requests sent to a Quest 3 over the cable, 90 bursts a second (`test/cable.c`):

| Traffic | Lost with Valve's driver | Lost with the patch |
|---|---|---|
| 200 Mbit/s | 8.3% | 0% |
| 350 Mbit/s | 16.8% | 0% |
| 450 Mbit/s | 19.1% | 0.02% |

Frame sizes from the encoder (H.265, 350 Mbit/s, 90 fps, a moving SnowRunner picture, a full frame every 30; `test/encoder.c`):

| | Steam Link's settings | With the patch |
|---|---|---|
| Biggest full frame | 1522 KB | 534 KB |
| Biggest other frame | 966 KB | 560 KB |
| Frames over 620 KB | 29 of 90 | 0 of 90 |

The price is that the end of a large frame leaves a few milliseconds later. The headset still needs Wi-Fi to find the PC and connect.

## Before you install

1. Stop NetworkManager from dropping the cable connection while it waits for an address the headset never gives:

   ```sh
   nmcli connection add type ethernet con-name "Quest USB" ifname "*" match.driver cdc_ncm \
     ipv4.method auto ipv4.dhcp-timeout infinity ipv6.method link-local
   ```

   This profile applies to every `cdc_ncm` network device, not only to a Quest.

   Valve's guide suggests [giving the cable the address 10.86.13.38](https://help.steampowered.com/en/faqs/view/0E2C-406B-9135-38A4). On our Quest 3 that made things worse: the headset stopped finding the PC until the address was removed.

2. Close SteamVR and check `steamvr.vrsettings` (in Steam's `config` folder). In `driver_vrlink`, `allowMultipleLinks` must be `true` or absent. With `false`, Steam Link keeps only the first connection, which is usually Wi-Fi.

## Install

You need `gcc`. Close SteamVR, then:

```sh
sh patch.sh          # install
sh patch.sh remove   # put Valve's driver back
```

The log is `~/.local/share/Steam/logs/vrlink_cable.txt`. `ready: cable first, 600 Mbit/s pace, even frames` means the patch is active, `video over the cable only` that the cable is used, and `made constant` that the encoder change is in effect.

## After a SteamVR update

An update may put Valve's driver back. Run `sh patch.sh` again. If Valve changed the driver, the log says `unknown SteamVR version`, and Steam Link works as Valve made it until the addresses in `cable.c` are updated.

## How it works

`cable.c` builds a library that SteamVR loads as `driver_vrlink.so`. It loads Valve's original, kept next to it as `driver_vrlink_valve.so`, and replaces three pointers in memory: "queue a packet on this link", `sendto()` and `dlsym()`. Through the last one, `encoder.c` changes the rate settings in Steam Link's Vulkan video calls. Valve's file is not modified and is not included here.

Not affiliated with Valve or Meta.

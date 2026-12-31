# Steam Link: cable first

A small patch for SteamVR on Linux that makes Steam Link usable over a USB cable with a Meta Quest.

**Status:** experimental, for SteamVR 2.19.7 only, tried with one PC (Radeon RX 9070 XT) and one Quest 3. With version 3 the cable was usable in a game at 350 Mbit/s, but the picture still stopped for 1 or 2 seconds at times. Version 4 left three such stops in a drive of 10 minutes, two of them right after leaving the map and the garage. Version 5 is meant to fix those. It passes the tests below and has not been tried in a game yet.

## Why

- **Bursts.** Steam Link hands a whole video frame to the network in about 0.1 ms. Over USB, a Quest 3 loses part of such a burst, and the picture freezes or resets.
- **Two copies.** Steam Link sends every packet over every connection it has. With a cable plugged in, the whole stream still goes over Wi-Fi as well, and SteamVR has no setting that prefers the cable.
- **Uneven frames.** Steam Link asks the video encoder for a variable bitrate with a buffer of one frame. In the recorded game session, more than half of the frames were at least three times bigger or smaller than both neighbours. The big ones arrive late.
- **Huge full frames.** After a loss the headset asks for a full frame, and Steam Link resets the encoder for it. It comes out about three times bigger than usual, is late again and is asked for again. In that session 2 of 183 such frames arrived.

- **Repeats of what has not left yet.** This one came with the even pace of this patch, up to version 3. The headset asks for missing pieces about 4 ms after a frame began, and a frame takes up to 8 ms to leave. Steam Link sent those pieces a second time while the first copy was still waiting. In a game session the headset asked for repeats in 9537 of 20300 frames; before the patch it was 143 of 244454. With one heavy second on top, the cable was full of copies and stayed full.
- **A sudden change of picture.** A menu or a map is simple and is coded almost without loss at this bitrate. When the game returns, its first frame is coded as finely: about 2800 KB instead of 480 in a test, 47 ms on the cable.
- **Overtaking.** The receiver in Steam Link remembers 2048 packet numbers. If a Wi-Fi copy gets further ahead than that, everything still on its way over the cable is thrown away as too old.

## What it does

- Sends packets to the cable at an even pace of 600 Mbit/s instead of all at once.
- Repeats a piece only if it left more than 3 ms ago and its frame is less than 50 ms old.
- Lets sound, control messages and repeated pieces go ahead of waiting video.
- Keeps at most 10 ms of video waiting; the rest stays in Steam Link's own queue. Video that has waited for 35 ms is dropped, so that a new frame gets through. When the stream restarts, older video is dropped at once.
- While the headset confirms that packets arrive over the cable, video goes over the cable only. Wi-Fi carries a second copy of sound, control messages and repeated pieces, up to 15 Mbit/s, and one packet in 256 of the rest. It carries nothing while the cable is more than 1000 packets behind.
- If the cable goes quiet for 2 seconds or its connection is gone, everything is sent over all connections again.
- Asks the encoder for a constant bitrate, the same number Steam Link set.
- Never compresses a frame less than H.265 QP 22, so that the first frame after a change of picture is about 500 KB. In the test the sharpness of the complex picture stayed the same.
- Keeps full frames near 480 KB by setting how strongly they are compressed at least. The value follows the size of the previous full frames. The picture is blurry for a few frames after a loss.

Without a cable, packets are sent as Valve's driver sends them. The encoder changes apply over Wi-Fi too.

Echo requests sent to a Quest 3 over the cable, 90 bursts a second (`test/cable.c`):

| Traffic | Lost with Valve's driver | Lost with the patch |
|---|---|---|
| 200 Mbit/s | 8.3% | 0 to 0.6% |
| 350 Mbit/s | 16.8% | 0% |
| 450 Mbit/s | 19.1% | 0.02% |

Frame sizes from the encoder (H.265, 350 Mbit/s, 90 fps, a moving SnowRunner picture, a full frame every 30; `test/encoder.c`):

| | Steam Link's settings | With the patch |
|---|---|---|
| Biggest full frame | 1522 KB | 534 KB |
| Biggest other frame | 966 KB | 560 KB |
| Frames over 620 KB | 29 of 90 | 0 of 90 |

A stream of 350 Mbit/s through Valve's own sending and receiving code, with a stand-in for the headset that asks for missing pieces the way the real one was seen to do (`test/stream.c`):

| | Version 3 | Version 5 |
|---|---|---|
| Nothing lost: pieces sent twice in 6 s | 88758 | 0 |
| Nothing lost: sound arrives after (half / 99%) | 4.2 / 7.7 ms | 0.0 / 0.1 ms |
| 16 packets in a row lost, about once in 1000: frames later than 30 ms | 422 of 540 | 0 of 540 |
| One second of frames of 750 KB: frames later than 30 ms | 449 of 540 | 66 of 540 |
| The cable stands still for 200 ms: frames later than 30 ms | 449 of 540 | 19 of 540 |
| Frames on time again after that | not within 5 s | at once |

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

3. Optional: install `rtkit`. SteamVR asks this system service to put its network threads ahead of others and complains in its log when it is missing. The patch asks for the same for its own sending thread. We have not measured the difference in a game yet.

## Install

You need `gcc`. Close SteamVR, then:

```sh
sh patch.sh          # install
sh patch.sh remove   # put Valve's driver back
```

The log is `~/.local/share/Steam/logs/vrlink_cable.txt`. `ready: version 5, cable first, …` means the patch is active, `video over the cable only` that the cable is used, and `made constant` that the encoder change is in effect. Once a minute it says what the cable lost, how many pieces were asked for again and what Wi-Fi carried.

## After a SteamVR update

An update may put Valve's driver back. Run `sh patch.sh` again. If Valve changed the driver, the log says `unknown SteamVR version`, and Steam Link works as Valve made it until the addresses in `cable.c` are updated.

## How it works

`cable.c` builds a library that SteamVR loads as `driver_vrlink.so`. It loads Valve's original, kept next to it as `driver_vrlink_valve.so`, and replaces five pointers in memory: "queue a packet on this link", "forget packets older than", "send these pieces again", `sendto()` and `dlsym()`. Through the last one, `encoder.c` changes the rate settings in Steam Link's Vulkan video calls. Valve's file is not modified and is not included here.

Not affiliated with Valve or Meta.

# Steam Link: cable first

A small patch for SteamVR on Linux that makes Steam Link usable over a USB cable with a Meta Quest.

**Status:** experimental, for SteamVR 2.19.7 only. Even pacing removes the packet loss measured on a real Quest 3 (below), but the first game session at a 350 Mbit/s bitrate still kept breaking up: once one frame was late, the full frames sent to recover (about 2.2 MB each) did not fit through the cable in time. Lower bitrates are not tested yet.

## Why

- **Bursts.** Steam Link hands a whole video frame to the network in about 0.1 ms. Over USB, a Quest 3 loses part of such a burst, and the picture freezes or resets.
- **Two copies.** Steam Link sends every packet over every connection it has. With a cable plugged in, the whole stream still goes over Wi-Fi as well, and SteamVR has no setting that prefers the cable.

## What it does

- Sends packets to the cable at an even pace of 600 Mbit/s instead of all at once.
- Keeps at most 10 ms of packets waiting. The rest stays in Steam Link's own queue, which drops old packets when the stream restarts.
- While the headset confirms that packets arrive over the cable, video goes over the cable only. One packet in 256 still goes over Wi-Fi, so that connection stays alive.
- If the cable goes quiet for half a second, everything is sent over all connections again.
- Without a cable, nothing changes.

Echo requests sent to a Quest 3 over the cable, 90 bursts a second (`test/cable.c`):

| Traffic | Lost with Valve's driver | Lost with the patch |
|---|---|---|
| 200 Mbit/s | 8.3% | 0% |
| 350 Mbit/s | 16.8% | 0% |
| 450 Mbit/s | 19.1% | 0.02% |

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

The log is `~/.local/share/Steam/logs/vrlink_cable.txt`. `ready: cable first, 600 Mbit/s pace` means the patch is active, `video over the cable only` means it is working.

## After a SteamVR update

An update may put Valve's driver back. Run `sh patch.sh` again. If Valve changed the driver, the log says `unknown SteamVR version`, and Steam Link works as Valve made it until the addresses in `cable.c` are updated.

## How it works

`cable.c` builds a library that SteamVR loads as `driver_vrlink.so`. It loads Valve's original, kept next to it as `driver_vrlink_valve.so`, and replaces two pointers in memory: "queue a packet on this link" and `sendto()`. Valve's file is not modified and is not included here.

Not affiliated with Valve or Meta.

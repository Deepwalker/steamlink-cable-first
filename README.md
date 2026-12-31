# Steam Link: cable first

A small patch for SteamVR on Linux. When a Meta Quest is connected with a USB cable, Steam Link stops sending a second copy of the video over Wi-Fi.

**Status:** works with a Quest 3 and SteamVR 2.19.7 (first live run: 319 Mbit/s over the cable, 1 Mbit/s over Wi-Fi). Other SteamVR versions are left untouched.

## Why

Steam Link sends every packet over every connection it has. With a cable plugged in, the whole stream still goes over Wi-Fi as well, and SteamVR has no setting that prefers the cable.

## What it does

- While the headset confirms that packets arrive over the cable, video goes over the cable only. One packet in 256 still goes over Wi-Fi, so that connection stays alive.
- If the cable goes quiet for half a second, everything is sent over all connections again.
- Without a cable, nothing changes.

The headset still needs Wi-Fi to find the PC and connect.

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

The log is `~/.local/share/Steam/logs/vrlink_cable.txt`. `ready: cable first` means the patch is active, `video over the cable only` means it is working.

## After a SteamVR update

An update may put Valve's driver back. Run `sh patch.sh` again. If Valve changed the driver, the log says `unknown SteamVR version`, and Steam Link works as Valve made it until the addresses in `cable.c` are updated.

## How it works

`cable.c` builds a library that SteamVR loads as `driver_vrlink.so`. It loads Valve's original, kept next to it as `driver_vrlink_valve.so`, and replaces one entry in its function table in memory: "queue a packet on this link". Valve's file is not modified and is not included here.

Not affiliated with Valve or Meta.

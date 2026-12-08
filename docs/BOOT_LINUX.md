# iOS 26.6.2 on the Poco F1 from a Linux host

This is the Linux path to the phone the README's "Getting started" describes for macOS: build the iOS **26.6.2 (23G90)** root
for the Poco F1 (`beryllium`), write it to `userdata`, and RAM-boot Enxerto with `fastboot boot`. Nothing needs a Mac: the kernel
comes from GitHub's macOS runners, `ipsw` runs on Linux, and the on-device tools are prebuilt (`renegade fetch-tools`).

The port itself (what works: display, touch, USB networking, SSH; what does not: Wi-Fi in the default boot-args, GPU
acceleration, cellular, Bluetooth, audio, camera, sensors) is `docs/IOS26_PORT.md`. The image tools and their host matrix are
`tools/renegade/README.md`, "Platforms".

**Exactly one partition is written:** `userdata`. The boot image is only loaded into RAM (`fastboot boot`), so `boot`, `logo`,
`recovery`, `modem`, `persist`, `fsg`, the bootloaders and the GPT are never touched. **Android's user data on `userdata` is
replaced**; back it up first if you want it (section 7). The port lives on 192.168.7.2 over the USB link, so keep the cable in.

The root-image half of this runbook was run end to end on Fedora 45 (kernel 7.3.8, `hfsplus-tools` 540.1.linux3, `ipsw`
3.1.758, apfs-fuse from git master) on 2026-12-07; the result is the iOS 26.6.2 build that runs on the phone now.

## 0. What you need

| | |
| --- | --- |
| Host | x86_64 Linux with sudo; ~8 cores, 16 GB RAM is enough (nothing large is held in RAM) |
| Disk | **~50 GB free** on the filesystem holding the checkout: the three IPSW dmgs (9.3 GB), the 20 GiB raw root (18 GB on disk), the ~18 GB sparse image, minus whatever `--delete-sources`/`--consume` reclaim before the peak. The build stops instead of leaving less than `RENEGADE_MIN_FREE_GB` (default 5 GiB) |
| Phone | Poco F1 (`beryllium`) with an unlocked bootloader, USB cable, battery above ~20 % |
| Time | kernel CI 10-25 min; root build 30-90 min; flash ~7 min; first boot a few minutes |

The filesystem must support hole punching (`fallocate(PUNCH_HOLE)`: ext4, xfs, btrfs) for the sparse image to stay small.

## 1. Host packages

Fedora 45 (what this was tested on):

```sh
sudo dnf install python3 curl git cmake make gcc gcc-c++ \
    hfsplus-tools util-linux fuse3 fuse3-devel zlib-devel bzip2-devel libattr-devel \
    zstd dtc gcc-aarch64-linux-gnu cpio gzip android-tools
sudo modprobe hfsplus                 # the Renegade Linux backend loads it if needed
```

* `hfsplus-tools` provides `mkfs.hfsplus` and `fsck.hfsplus` (`hfsprogs` on Debian); `android-tools` provides `adb`/`fastboot`.
* `apfs-fuse` **is** packaged on Fedora 45 (`sudo dnf install apfs-fuse`). It is a 2020 git snapshot; if it cannot mount the
  dmgs ("apfs-fuse could not mount ..."), build current master instead:
  ```sh
  git clone --recursive https://github.com/sgan81/apfs-fuse
  cmake -S apfs-fuse -B apfs-fuse/build && make -C apfs-fuse/build -j"$(nproc)"
  sudo install apfs-fuse/build/apfs-fuse /usr/local/bin/
  ```
* `ipsw` (blacktop) is not in the Fedora repos: take the Linux rpm or tarball from
  <https://github.com/blacktop/ipsw/releases> and check that `ipsw version` runs (3.1.x is what this was tested with).
* `ldid` needs no package: the build downloads the pinned Procursus release into `research/jb/` and SHA-256 checks it.

On Debian/Ubuntu the equivalent package set is in `tools/renegade/README.md`, "Platforms"; the missing-tools error of
`renegade` is worded for Debian, so translate the names with the list above.

The root build reads **your** public key from `~/.ssh` (through `SUDO_USER`) and installs it as the only authorized key for
`root` on the phone:

```sh
test -f ~/.ssh/id_ed25519 || ssh-keygen -t ed25519 -N '' -f ~/.ssh/id_ed25519
```

## 2. Checkout

```sh
git clone git@github.com:TAOcroatia/Bergamota.git
cd Bergamota
```

`RENEGADE_TARGET` defaults to `ios26`; confirm the profile and that the Linux backend is what will run:

```sh
python3 -I tools/renegade/targets.py name          # ios26
python3 -I tools/renegade/targets.py               # device iPhone12,1, version 26.6.2, build 23G90, ...
RENEGADE_DRY_RUN=1 tools/renegade/renegade root     # prints the mkfs/losetup/mount/apfs-fuse/ldid commands, runs nothing
```

Build artifacts and the IPSW go under `research/ios26/`; `research/`, `dtb/` and `backup/` are git-ignored.

## 3. Kernel (GitHub Actions)

The xnu-12377 Heartwood build needs a macOS runner. In your fork (the workflow is `.github/workflows/xnu.yml`):

```sh
gh auth login
gh workflow run xnu.yml -r develop -f macos_version=26.5 -f use_kdk=true
gh run list --workflow xnu.yml -L 3                 # wait, 10-25 min
gh run download <RUN_ID> -n xnu-kernel -D research/ios26/kernel
ls -l research/ios26/kernel/kernel.development.sweet
```

* `macos_version=26.5` is the xnu-12377 series the iOS 26 root needs; the workflow's default is `15.3` (the iOS 18 kernel),
  so passing it is not optional. `use_kdk=true` keeps the KDK-only TrustCache headers; `keep_going` defaults to true.
* If the run fails, download the newest successful `xnu-kernel` artifact from the upstream Actions history
  (`gh run list -R ry-diffusion/Bergamota --workflow xnu.yml --status success`), or build on a Mac with
  `USE_KDK=1 tools/xnu-local-build.sh 26.5` (`tools/xnu-local-build.sh`).
* Do not pair the iOS 26 root with an iOS 18 kernel.

## 4. Apple Device Tree (iPhone 11 identity)

iOS 26 dropped A12, so the root runs as `iPhone12,1` (`N104AP`) and our ADT has to claim that identity. The real N104 device
tree is Apple's and stays out of git; pull it from the same 26.6.2 IPSW the root is built from:

```sh
URL=$(ipsw download ipsw --device iPhone12,1 --version 26.6.2 --urls | tail -1)
python3 tools/remotezip.py "$URL" DeviceTree.n104ap.im4p research/ios26
ipsw img4 im4p extract research/ios26/Firmware/all_flash/DeviceTree.n104ap.im4p -o research/ios26/n104ap.adt

python3 tools/mkadt.py enxerto/out/beryllium-n104-2x.adt \
    --board beryllium --highmem --display-scale 2 --points 414x896 --identity n104ap
```

`tools/mkadt.py` mixes the iPhone's `/product` and identity (`--identity n104ap`, tree above) with the Poco F1 hardware it
knows: 8 CPUs, GIC, UFS, framebuffer 828x1792 @2x, USB. `--highmem` is required on the phone (the upper DDR bank).

## 5. Root image

Download the prebuilt on-device tools first (Linux never compiles them), then the Apple dmgs, then build. The build mounts the
image with a loop device and `mount -t hfsplus`, so it runs as **root**:

```sh
tools/renegade/renegade fetch-tools
tools/renegade/renegade fetch

sudo env PATH="$PATH" tools/renegade/renegade root --delete-sources
# apfs-fuse not installed to /usr/local/bin? add its directory:
# sudo env PATH="$PWD/apfs-fuse/build:$PATH" tools/renegade/renegade root --delete-sources
```

`sudo -E` alone may not keep your `PATH` (`secure_path`); use `sudo env PATH=...` as above. `SUDO_USER` is what makes the
build pick your `~/.ssh/id_ed25519.pub`, so keep sudo.

What the stages do (`--stages` default `copy,macho,cache,tweaks,seal,verify,simg`):

* **copy** - format HFSX (case-sensitive, unjournaled), copy the OS volume and the SystemOS/AppOS cryptexes off the dmgs.
  `--delete-sources` deletes each dmg after it is copied and reclaims 9.3 GB.
* **macho** - `pacstrip`: every arm64e Mach-O and the whole dyld shared cache is rewritten for a CPU without pointer
  authentication, then re-signed ad hoc (`ldid`).
* **cache** - `cache_patches.py` (the QuartzCore `push_surface` assert bypass, `docs/IOS26_PORT.md` section 5) and the
  corecrypto FIPS HMAC recompute.
* **tweaks** - dropbear/dash/toybox and the key-only SSH job, USB networking 192.168.7.2, `sweetreboot`, first-boot job,
  jailbreak userland (Procursus, Sileo, TrollStore). Features whose prebuilt binary is missing disable themselves with a
  message and a summary at the end; they never fail the build.
* **seal/verify/simg** - owners and modes, `fsck.hfsplus`, the offline checks, then `img2simg --consume` into
  `research/ios26/ios26-root-full.simg` (~18 GB). The raw `.img` is eaten while the sparse image is written, so the peak stays
  near the size of one image.

Results: `research/ios26/ios26-root-full.simg` (this is what gets flashed). `--keep-raw` keeps the raw `ios26-root-full.img`;
`--size` (default `20g`) changes the volume size. The `research/ios26/` tree is root-owned afterwards:

```sh
sudo chown -R "$USER" research/ios26
```

`sudo env PATH="$PATH" RENEGADE_MIN_FREE_GB=10 tools/renegade/renegade root --delete-sources` raises the free-space floor on a
tight disk.

## 6. Boot image (RAM-boot; nothing is flashed to `boot`)

Build it **after** the root: Enxerto's last screen uses the Apple logo read out of that root image (`APPLE_LOGO=0` skips it and
keeps the Bergamota screen).

```sh
tools/renegade/renegade boot \
    research/ios26/kernel/kernel.development.sweet \
    enxerto/out/beryllium-n104-2x.adt
# -> research/ios26/enxerto-boot-ios26full.img
```

Needs `aarch64-linux-gnu-gcc`/`objcopy`, `dtc`, `cpio` and the stock Poco F1 device tree at `dtb/beryllium/dtb` (section 7).
The boot-args come from `tools/renegade/mkboot-full.sh`; the ones that matter here are `rd=ufsroot0 ufsrw=1 rootrw=1`,
`ignition_level=1` (dyld looks for the cache only in `/System/Library/Caches/com.apple.dyld`), `sweetarm64e=1` (the kernel's
side of the PAC rewrite) and `sweetusb=2` (CDC-ECM Ethernet). Wi-Fi is **not** enabled by default.

## 7. Phone preparation and backups (once, before the first flash)

The image build needs your phone's own Qualcomm device tree, and you want the stock `boot.img` saved before anything happens.
From Android or OrangeFox/TWRP recovery with `adb root`:

```sh
mkdir -p backup dtb/beryllium
adb pull /dev/block/by-name/boot backup/boot.img
adb pull /sys/firmware/fdt dtb/beryllium/live.dtb
python3 tools/extract-dtb.py backup/boot.img dtb/beryllium --live dtb/beryllium/live.dtb
# -> dtb/beryllium/rom-0..20.dtb and dtb/beryllium/dtb (the one ABL would use)
```

`dtb/` and `backup/` are git-ignored because they hold your phone's serial and calibration data.

If the Android side matters, save `userdata` now: from the recovery shell, `dd if=/dev/block/by-name/userdata | zstd` to an
external disk (that is the whole partition, so check its size first). Keep `modem`, `persist`, `fsg`, the `backup` partitions and
the bootloaders intact; this runbook never reads or writes them.

## 8. Flash and boot

```sh
adb reboot bootloader                # or: power off, then Power + Volume Down
timeout 30 fastboot devices

timeout 1800 fastboot -S 512M flash userdata research/ios26/ios26-root-full.simg
timeout 30   fastboot reboot bootloader
timeout 120  fastboot boot research/ios26/enxerto-boot-ios26full.img
```

* Only `userdata` is written. Never flash `boot`, `logo`, `modem`, `persist`, `fsg`, `recovery`, the bootloaders or the GPT
  for this flow.
* Every `fastboot` call above is wrapped in `timeout`: a wedged UFS write or a sleeping ABL otherwise waits forever.
* `-S 512M` splits the sparse image into chunks the Poco F1's ABL accepts (its `max-download-size` is 768 MiB).
* After a big flash the Xiaomi ABL's fastboot can hang: the next `fastboot boot` then stalls at "Sending". Do not retry
  commands against the hung ABL; the phone has to re-enter fastboot by hand (Power + Volume Down), then run the boot again.
* If the phone was started by plugging in the cable (ABL's charger path), Enxerto shows the off-mode charging screen with the
  hint `Vol - fastboot  hold Power start iOS`: **hold Power ~2 s** to continue into iOS, Volume Down to go to fastboot
  (`docs/BERGAMOTA_CHARGE.md`).
* Expected: the Bergamota screen, the Apple logo, then SpringBoard. The first boot also runs the first-boot job (app
  registration, jailbreak post-install), so give it several minutes; swipe up on the lock screen to unlock.

## 9. First boot, USB link and SSH

```sh
# terminal 1: 192.168.7.1/24 on the phone's CDC-ECM link, then the live kernel log (add a filename to keep it)
sudo tools/sweet-usbnet.sh

# terminal 2
ssh -i ~/.ssh/id_ed25519 -o IdentitiesOnly=yes root@192.168.7.2
```

The interface is the one with host MAC `02:00:5e:77:ee:01`. If you set the link up by hand:

```sh
ip -br link | grep -i 02:00:5e:77:ee:01
sudo nmcli dev set <iface> managed no
sudo ip addr replace 192.168.7.1/24 dev <iface>
sudo ip link set <iface> up
```

dropbear is key-only (`root`, your public key from section 1) and retries every ~10 s until `ue0` has 192.168.7.2, so it may
take a minute after boot to accept a connection. Details: `docs/SSH_OVER_USB.md`.

Back to fastboot from iOS:

```sh
ssh root@192.168.7.2 sweetreboot fastboot     # also: normal, recovery, bergamota
```

or hold Power + Volume Down. The kernel console is streamed on UDP 5140 and printed by `tools/sweet-usbnet.sh`.

## 10. Recovery and troubleshooting

| Symptom | Fix |
| --- | --- |
| `STOP: only N GiB free` | free space, lower `RENEGADE_MIN_FREE_GB`, or add `--delete-sources` |
| `missing on this Linux host: ...` | install the package from section 1 (the message names the Debian package) |
| `this kernel has no hfsplus driver` | `sudo modprobe hfsplus`; a container shares the host kernel |
| `apfs-fuse could not mount ...` | use current apfs-fuse master (section 1); check `/dev/fuse` and `fusermount3` |
| `renegade root` ends with skipped features | `renegade fetch-tools` was not run (or the artifact is older than the feature) |
| CI artifact missing | check the run log; use the newest successful run, or `tools/xnu-local-build.sh` on a Mac |
| `fastboot` stalls at "Sending" | the ABL hung after a flash: Power + Volume Down, then run `fastboot boot` again |
| No USB interface / no SSH | wait for `02:00:5e:77:ee:01`; `nmcli dev set <if> managed no`; dropbear retries every ~10 s |
| `REMOTE HOST IDENTIFICATION HAS CHANGED` | every new root gets new dropbear host keys: `ssh-keygen -R 192.168.7.2` |
| Screen stays on the Bergamota/Apple logo | read the UDP console: a panic or a missing root (`rd=ufsroot0`) shows there |
| Back to Android | `fastboot flash userdata <your-backup.img>` (or restore the TWRP backup); the rest of the phone was not touched |
| iOS boot loop | the root on `userdata` is untouched by a boot; boot a known-good image with `fastboot boot` |

## 11. What still needs macOS

The Bergamota app and its flash queue (`apps/Bergamota/`), and building the on-device tools (`tools/sweetnet`, `gpu/eagl`) with
Xcode. On Linux plain `fastboot` replaces the app, `renegade fetch-tools` supplies the prebuilt tools, `ldid` replaces
`codesign` (both downloaded and checksum-verified by the build), and loop + `hfsplus-tools` + apfs-fuse replace `hdiutil` and
the APFS attach. The kernel is the one step that needs a macOS machine - GitHub's runners count.

Small tools can be built on Linux too: clang (`--target=arm64-apple-ios26.0`) + `ld64.lld` + a hand-written `libSystem`
TBD + the host `ldid` produced the direct Apple80211 client and the network tools used for the 2026-12-08 Wi-Fi work
(docs/WIFI_IOS26.md section 7); the full SDK tools above still use Xcode.

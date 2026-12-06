# The on-phone installer

Issue [#33](https://github.com/M0LTE/yealink-t48s/issues/33). The owner's side is [guide.md](guide.md). The install it performs is the one in [install.md](install.md); this page is what is new around it.

**Status, 2026-11-24: proven end to end on Tom's phone**, from the phone's own screen with a release stick (20261124-56eedca): Restore Yealink firmware, then from a clean stick Back up, Install and a restart into the installed firmware. The page was reworked the same day (issue [#61](https://github.com/M0LTE/yealink-t48s/issues/61)): one step at a time, progress in MB, and a restart when the stick comes out in place of a Restart button. The rework is what a release carries; it is rehearsed off the phone, and its restart has not been recorded on one. What is left to run is [at the end](#test-plan-for-a-real-phone).

A phone on Yealink's firmware is started from a USB stick ([live-image.md](live-image.md)). Settings then has an Install page. It backs the whole flash up to the stick, installs only when that backup has been checked, and puts the backup back on request. No computer, no network, no keys.

## The page

`t48-install status` is read when the page opens, when a job ends and every 3 seconds while the page waits. One action is offered:

| Phone | Stick | Offered |
|---|---|---|
| Yealink firmware | no checked backup | `Back up`, `Step 1 of 2` |
| Yealink firmware | checked backup | `Install`, `Step 2 of 2` (greyed, `No install files`, without `install/`) |
| Open firmware | checked backup | `Restore Yealink firmware` |
| Open firmware | no checked backup | nothing: `Restore needs the stick that holds this phone's backup` |
| either | not found | nothing |

An install or restore that stops part way is offered again, whatever the flash then looks like.

When Install or Restore ends, the page runs `t48-install eject`: the stick is unmounted, the screen says `Installed` (or `Restored`) and `Take the stick out to restart`, and the phone restarts when no USB disk is left in `/sys/block`. There is nothing to press. That way the stick is never in the socket at the next start, where Yealink's firmware would try to reflash itself from it.

## The parts

| Part | Where | What |
|---|---|---|
| USB sticks in the kernel | [`kernel6/drivers/t48s_usb.c`](../kernel6/drivers/t48s_usb.c), `kernel6/usb.config` | the socket as a USB host, when U-Boot has started it |
| The engine | [`t48-install`](../buildroot/board/t48s/rootfs-overlay/usr/bin/t48-install) | status, backup, install, restore, eject, restart |
| Progress | [`native/t48-meter.c`](../native/t48-meter.c) | a pipe that counts bytes; the long reads go through it |
| The page | `shell/settings.c`, Install | rows from `t48-install status`; its jobs run as a child with a progress bar |
| The app step | [`tools/phone/t48-flash.sh`](../tools/phone/t48-flash.sh), in the image as `/usr/lib/t48/t48-flash.sh` | the same script `tools/t48install.sh` copies over |
| The BOOTMODE flag | `t48s_nand_userenv_rewrite()` in [`kernel6/drivers/t48s_nand.c`](../kernel6/drivers/t48s_nand.c) | the one block of `userenv` |
| The stick | `t48s-stick.zip`, `t46s-stick.zip` from CI | the live set, and `install/` |
| The model | [`t48-model`](../buildroot/board/t48s/rootfs-overlay/usr/bin/t48-model) | `t48s` or `t46s`: the device tree, and the Holtek chip must agree |

## The stick

```
T48S.rom  T48S.bin  T48S.rfs  README.txt      what U-Boot starts (live-image.md)
install/T48S-kernel.uimg                      goes into the kernel partition
install/system.img                            goes into system slot A
install/SHA256SUMS
install/SHA256SUMS.sig                        signed with the release key (releasing.md)
t48s-backup/                                  made on the phone
```

On a T46S the stick holds `T46S.rom`, `T46S.bin`, `T46S.rfs` and `install/T46S-kernel.uimg`, and the backup goes in `t46s-backup/`. Each phone's U-Boot asks for its own model's files, and the installer looks only for its own: a T48S stick is no stick to a T46S.

The installer does not check `install/SHA256SUMS.sig`: it runs from the stick it would be checking, so a stick that was tampered with would bring its own installer. Check the zip before making the stick instead: the release's `SHA256SUMS` lists it and `SHA256SUMS.sig` signs that ([releasing.md](releasing.md#checking-a-release-by-hand)).

`t48-install` takes the first FAT partition of a USB disk that holds this model's `.rom` (`T48S.rom`) and mounts it on `/run/t48-stick`.

The phone mounts every stick read-only for apps (`t48-usbmount`, on `/run/media`). The installer takes over only a stick holding `T48S.rom`: `t48-usbmount hold` unmounts it and leaves it alone until it is taken out, so the read-write mount can be made. If an app still has a file open on it after 5 seconds, it is left mounted and the stick counts as not there until the next look. Other sticks are not touched. The look at the sticks takes `t48-usbmount`'s lock, so the two never try a stick at once; if the lock is not free within 5 seconds, `status` says `stick=no` rather than keep the Settings screen waiting.

## USB

The socket is the SoC's USB controller 1: a standard EHCI whose registers start at 0x80410800, interrupt 17. The address is read from U-Boot's code (`ehci_hcd_init` at 0x03B24EC4). The interrupt is `IRQ_USBHD2` in Linux 3.6's `mach-bcmring` headers; Yealink's own kernel holds the pair as a table, 18 for controller 0 and 17 for controller 1. We first had 18, and the kernel then never heard from the controller (issue [#60](https://github.com/M0LTE/yealink-t48s/issues/60)). The kernel's own `ehci-platform` driver runs it, with USB storage, an MBR partition table, FAT and exFAT. The flash kernel still fitted its partition before exFAT was added: 2,312,835 of 2,621,440 bytes.

**On any start.** Clocks, the PHY and two pins are set up by U-Boot only when it reads a stick. `t48s_usb` reads three chip-control registers first: if the USB host's bus clock, the USB clock and host mode are all on, it leaves everything as U-Boot left it (`USB host is running`). If not, it does what U-Boot's routine at 0x03B24CD0 does, in the same order (`USB was off: started as a host`), and only then lets the EHCI driver in: a read of a block with no clock stops this SoC, as audio showed. Checked on the phone started from flash, 2026-11-24, by making the same writes by hand: the controller came up and counted frames, and its interrupt showed on line 17 and went away when acknowledged. With the fix the phone started from a stick finds it: that is how the install of 2026-11-24 ran. A stick pushed into a phone started from flash is found too (2026-11-25, two and a half hours after the start). Not yet seen from TFTP.

## The backup

`t48-install backup`, about 3 minutes on Tom's phone, 138 MB. The page shows `Copying, 52 of 138 MB` for step 1 and `Checking, 52 of 138 MB` for steps 2 to 4:

1. Each of the twelve partitions is read with its spare bytes (`nandread -o`) straight onto the stick, and its SHA-256 taken on the way. A bad block, a read error or a bit the error correction cannot fix stops it, and the page says which; the partition's `nandread` summary is on the stick either way. Bits the error correction did fix are counted, in that summary and in the `MANIFEST`, and do not stop it: what was read is what was written, which step 4 proves for every page.
2. The page cache is dropped and each file read back from the stick: same SHA-256.
3. Each partition is read from the flash a second time: same SHA-256.
4. `nandrestore -n` recomputes every error-correction byte of each file: a restore would write exactly these bytes.
5. `SHA256SUMS`, then `VERIFIED` (the SHA-256 of `SHA256SUMS`, and the date). No `VERIFIED`, no install.

The folder has the same files as `tools/nandbackup.sh take` makes, so `tools/nandbackup.sh check` and `tools/t48install.sh restore --other-phone` take it on a PC.

A backup that was cut short is renamed `t48s-backup.partN` and a new one made. A finished backup is never overwritten. A finished backup of another phone stops everything until it is moved.

## Install and restore

Both begin the same way and stop at the first thing that is not right:

- the phone was started through recovery mode (`t48boot=live`), so nothing of the flash is in use;
- `VERIFIED` matches, and every backup file matches `SHA256SUMS`;
- ubl, uboot, env, logo, smkern, smrfs and rfs on the phone are identical to the backup, all 2112 bytes of every page: it is this phone's backup. `cfg` and `data` may differ (Yealink ran since) and are then compared with how they were when the step began;
- the flash driver's self-test ran, it has counted no write errors, and `kernel` and `app` have no bad block;
- the phone is the model the running kernel is for, and the Holtek chip says so (`t48-model strict`);
- the flash driver found the layout it knows in U-Boot's environment (its `layout` parameter says `matches`, [models.md](models.md#the-flash)). Otherwise the page shows `Flash: Not recognised` and offers Back up only, which reads.

**Install**: the install files match their `SHA256SUMS`, and the kernel file is this model's, by its name and by the name in its header (`Linux-6.18.65-t46s`). The kernel lock is opened, `T48S-kernel.uimg` written and compared page by page with its error-correction bytes (`nandrestore -b`), and the lock closed. Then the app step: all 599 blocks of `app` are erased (539 on a phone whose last 60 already hold our `/data`), UBI is made, slot A written and read back, an empty `/data` made. Then every partition that is never written is compared again.

**Restore**: `app` from the backup, then `kernel`, each page with its spare bytes, compared afterwards. `kernel` goes last: a restore cut short leaves a phone that still starts our kernel and shows rescue.

Both end by looking at U-Boot's BOOTMODE flag and clearing it if it is still set. The stick comes out before the restart whether or not it cleared.

## The restart that needed two presses

On the phone the page's Restart said `Installer stopped` and worked at the second press. `t48-install restart` stopped the watchdog's feeder with `sv -w 5 down` and then ran `t48-watchdog reset`. busybox `sv` waits only with `-v`; without it the command returns as soon as the request is written, so the reset opened `/dev/watchdog` while the feeder still held it, got `EBUSY` and exited. The page saw a job end with no result. By the second press the feeder had gone. Read from the code and the serial log, not reproduced on the phone.

Now: `sv -v -w 5 down` (here and in `back-to-yealink`), `t48-watchdog reset` waits up to 5 seconds for a busy watchdog, and a restart that still does not happen says `Not restarted. Unplug the power`.

Found by the rehearsal: a new, empty UBI volume has no filesystem and cannot be mounted read-only, which is what the app step did next on a phone with no earlier `/data`. It now mounts it for writing once.

## The BOOTMODE flag: the one write outside kernel and app

Why it matters is in [live-image.md](live-image.md#leaving-the-phone-as-it-was-the-bootmode-flag). `kernel/drivers/t48s_bootmode.c` builds the new 4 KB block in the kernel and takes one word from userspace. The 6.18 flash driver now provides the write it asks for:

- **Not a fourth range.** A window, closed at every start and outside `t48s_nand_userenv_rewrite()`. Open for erase it passes one erase of the one block named; open for program it passes pages 0 and 1 of that block. Nothing but a whole block of `userenv` can be named ([`t48s_nand_userenv.h`](../kernel6/drivers/t48s_nand_userenv.h)).
- **The same three layers** ask the window for themselves, and each page gets the erased check, software error correction and raw read-back of every other write. A bad block marker can never go through it: those paths ask the allow-list alone.
- **Refused**: a phone not started through recovery mode; any length but 4096; a block whose own CRC is wrong; a third call in one boot.
- **Self-test.** The start-up test gains a pass: 549 attempts and questions in all (396 before). For the block the window names it only puts the questions, never a write; every other block is tried at all three layers with the window open in each phase.
- **On a PC.** `tools/test-userenv.sh` runs the window's rule against every page of the chip in every state, 16.6 million checks, against a separate statement of the rule.

If the rewrite fails after the erase, `userenv` is empty. U-Boot then uses its built-in values. The variables it held are in the kernel log and in `mtd3-userenv.dataoob` of the backup.

## Rehearsed

```
tools/test-owner.sh bytes SET BACKUP      # any PC, 30 seconds
sudo tools/test-owner.sh ubi SET          # Linux with nandsim
tools/test-userenv.sh
make -C shell check                       # 11-install, 13-restore, 14-install-states
```

| | How |
|---|---|
| Backup: twelve files byte for byte the flash; checksums; a second backup keeps the first | `bytes`: the phone's own `t48-install` against a flash in a file made from Tom's backup |
| Refused, with nothing written: no backup, an unfinished one, a damaged one, another phone's, damaged install files, a phone not started from a stick, a flash whose layout is not known, a model in doubt, the other model's kernel | `bytes` |
| The same flash as a T46S: its own stick, a T48S stick not taken for it, `t46s-backup`, the T48S's kernel refused under either name, the T46S's kernel written exactly, and Restore back to the byte | `bytes`, with `T46S-kernel.uimg` in the set |
| The layout check itself, on made-up environments and on Tom's phone's own | `tools/test-layout.sh` |
| Install: the kernel partition is exactly what `tools/t48flash.py` works out, U-Boot's read of it gives the file back, 599 blocks of app erased, nothing else changed | `bytes` |
| Restore: the whole flash is the backup again, byte for byte | `bytes` |
| The app step on a phone that never had our `/data`: 599 blocks of somebody else's data, UBI from nothing, slot A, an empty `/data` that mounts, a second run changes nothing, the first start loads slot A | `ubi`, on studybox |
| Progress: MB copied and checked, never backwards; the same twelve files without `t48-meter` | `bytes` |
| The end: the restart waits for the stick to come out, the feeder is stopped first, a restart that fails says so | `bytes` |
| The page: one action in each state, the backup's progress, the question, a failure's words and the step offered again, `Take the stick out to restart`, a stick that arrives while the page is open | simulator, against a stand-in for `t48-install` (`11-install`, `13-restore`, `14-install-states`) |
| Kernels with USB and the userenv window build; the flash kernel fits | `kernel6/build.sh` with `LIVE=1` and `FLASH=1` |

## Test plan for a real phone

Run on 2026-11-24: steps 7 to 10, with the Restart button the page then had. Left: step 6, the restart that follows the stick coming out (steps 7 and 10 as now written), step 11, and part C.

Serial log running throughout (`ssh root@proxmox0 tail -f /root/t48s/session4.log`). A proper power supply. Tom's backup at hand.

**A. On the installed phone, nothing written** (needs the stick put in and one recovery start):

1. Build the stick from this branch (`mkliveimage.py usb`, `install/`, `mkusbstick.sh`). Speakerphone, 2.
2. Serial: `t48s_usb: chip control as found: ...` (keep the line), `USB host is running`, `ehci-platform ... EHCI`, `usb 1-1: new high-speed`, `sd 0:0:0:0: [sda]`. If the kernel stops after `chip control as found`, the guard let it in too early: keep the line.
3. `t48s_nand: self-test: 549 attempts`. Any other number: stop.
4. `t48-live status`: `bootmode_was=usbmode`, `bootmode_now=none`, `clear=BOOTMODE cleared`. Serial shows the variables kept and `userenv: rewritten and read back`. **This is the first write to `userenv` by our kernel.** Then, from a PC, `tools/nandbackup.sh verify` against Tom's backup: only `userenv`, `kernel` and `app` may differ.
5. `t48-install status`: `stick=yes`, `flash=ours`.
6. A TFTP start (menu 1) or a start from flash of the same kernel: `USB was off: started as a host`, and a stick pushed in afterwards appears as `/dev/sda`.

**B. Restore, then the stranger's path, on the same phone** (it ends installed again):

7. Copy Tom's backup onto the stick as `t48s-backup`, with a `VERIFIED` made by hand. Settings, Install, Restore Yealink firmware. Time it. `tools/nandbackup.sh verify` from the stick start: every partition but `userenv` identical to the backup.
8. Stick out, power on: Yealink's firmware, settings intact.
9. From Yealink: stick start, Settings, Install, Back up. Time it. Compare the stick's backup with Tom's on a PC.
10. Install. Time it. `Take the stick out to restart`: take it out, and the phone restarts within a few seconds with nothing pressed. Our firmware from flash, `/data` empty and writable. The same at the end of step 7.
11. A power cut during the app step (pull the plug at "Writing the system"), then Install again.

**C. Another phone** (the T46S tester's, or a T48S on newer Yealink firmware):

12. Does its U-Boot show the same menu and take the same `T48S.rom`? For a T46S: [models.md](models.md#test-plan-for-a-t46s-owner).
13. Bad blocks: `nandread -b` on every partition. A phone with one anywhere stops the backup today.
14. The last 60 blocks of `app`: erased, as on Tom's, or in use? (Install erases them either way.)
15. A stick other than the SanDisk Ultra Fit.

Not covered anywhere yet: a stick pulled out during the backup, and a FAT filesystem that fills up.

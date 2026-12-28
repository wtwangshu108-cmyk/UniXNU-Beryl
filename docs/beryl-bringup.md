# Beryl bring-up notes

Status: **scaffold only — not built, not booted on a beryl device.**

The repository was imported from `UniXNU-Dali` (REDMI K80 Ultra, MT6991) and
all Dali identities were renamed to beryl. Hardware facts below come from the
beryl stock firmware (TWRP/YARP device tree, `prebuilt/dtb`) unless marked
otherwise. Anything described as "device-verified" in inherited Dali notes is
Dali evidence only.

## Sources

- CI milestone 2026-12-27: `Beryl source XNU` run
  [52046367748](https://github.com/neilxie222/UniXNU-Beryl/actions/runs/52046367748)
  passed — device tests (40), source-only XNU build (XNU 10063.141.1 / Darwin
  23.6.0, commit `d8b80295…`), UniXNU package, DarwinBoot, one-core
  DarwinBoot -> source XNU QEMU handoff, and the `beryl-xnu-source` artifact.
  `kernel.macho` 19,371,736 bytes, SHA-256
  `b745c2e432913db99de8f4245e2751222de4c68320bdf56c2821aeeeed22ece3`;
  manifest device commit `f38acd7406a1dbf979822378eac0b819628788f4`.
  This proves the host/QEMU path only; no beryl hardware has run it.
- UEFI firmware milestone 2026-12-27: `Beryl UEFI firmware` run
  [52050632799](https://github.com/neilxie222/UEFI-Beryl/actions/runs/52050632799)
  passed on ubuntu-24.04. It built the pinned UniXNU package, DarwinBoot, the
  UEFI-only menu payload (`package/unixnu-uefi-test.toml`) and the DEBUG
  `SILICIUM_UEFI.fd` (64 MiB, SHA-256
  `f858b4ba4c6c7e2d401890a96efe1abcaebae1b89f8fe291f62c97354b4a53c1`).
  Artifacts are archived at `unixnu/artifacts/uefi-52050632799/`. Host compile
  only: not flashed, and the firmware still carries Dali's framebuffer /
  ramoops constants until a live FDT is available.
  Linux CI needed these fixes on the Dali baseline (all in UEFI-Beryl):
  `git apply --ignore-whitespace` (Mu_Basecore stores CRLF files, the repo
  patches are LF), the Mu `SecurityPkg/DeviceSecurity/SpdmLib/libspdm`
  submodule, `mtools` for the payload image, and building the pinned UniXNU
  package + DarwinBoot + payload as siblings before `build_uefi.py`.
- Baselines: generic UniXNU `neilxie222/UniXNU` @
  `83dadfe498e6b2259b9d03b0e979756b50e45808` (fork of `localhosts-A/UniXNU`
  @ `eeb1a1f`; only the `drivers/NativeMetal` gitlink was repinned from the
  now-missing `c6d29caa…` to `100be55d…` because upstream restarted that
  repository's history on 2026-11-26 — the source-only early-boot build does
  not compile the GPU driver).
- `GQiangZI/twrp_device_xiaomi_beryl` — `BoardConfig.mk`, `recovery.fstab`,
  `recovery/root/first_stage_ramdisk/fstab.mt6991`, `prebuilt/dtb`,
  `MEDIATEK-NOTES.en.md`, `README.en.md`.
- `GQiangZI/YARP-KPAD-dev` — development history of the same recovery port.
- Static DTB: `prebuilt/dtb` is a MediaTek DTB wrapper. Bytes 0..63 are the
  MTK header (`d7 b7 ab 1e ...`); the FDT starts at offset 0x40, size 533051
  (0x8223b). `BoardConfig.mk` quotes the wrapper size 533115 (BOARD_DTB_SIZE).
- FDT: 2180 nodes, root `compatible = "mediatek,MT6991"`.

## Facts read from the static stock vendor_boot DTB

| Item | Value |
| --- | --- |
| CPU nodes | 8: `cpu@0` reg 0, `cpu@1` 0x100, `cpu@2` 0x200, `cpu@3` 0x300 (capacity 714); `cpu@100` 0x400, `cpu@101` 0x500, `cpu@102` 0x600 (capacity 1024); `cpu@200` 0x700 (capacity 937) |
| CPU enable method | `psci`, compatible `arm,psci-1.0`, method `smc` |
| Arch timer | `/timer`, `clock-frequency` = 0xC65D40 (13 MHz) |
| GICv3 | `/interrupt-controller`, `reg` = 0x0C400000 + 0x40000, 0x0C440000 + 0x200000 |
| Watchdog | `/watchdog@1c010000`, reg 0x1C010000 + 0x1000, `mediatek,mt6991-wdt`; `reboot-mode` offset 0x24, mask 0xF, `mode-bootloader` 3 |
| Pin controller | `/soc/pinctrl@1002d000`, reg 0x1002D000 + 0x1000, phandle 0x4D |
| Volume key | `/gpio-keys/volumedown` -> `<0x4D 60 1>` (GPIO 60), `linux,code` 115 |
| SPMI | `/spmi@1c01a000`, regs 0x1C01A000+0x8FF, 0x1C01C000+0x100, 0x1C018000+0x8FF, 0x1C01C800+0x100; `spmi-dev-mask` 0x85C0 (SID4) |
| PMIC keys | `/spmi@1c01a000/pmic@4/mt6363keys`: `power` 116, `home` 114 |
| Memory node | `reg = <0x0 0x80000000 0x0 0x40000000>` — **placeholder 1 GiB**, LK patches the real size at boot |

These match the Dali MT6991 assumptions in `scripts/make-beryl-adt.py` and the
UEFI `tools/beryl/fdt.py` checks (GIC / timer / watchdog / GPIO60 / MT6363
keys are unchanged). Running the renamed ADT generator against this static
DTB with `--dram-size 0x40000000` passes every check up to the AEE block and
then fails with:

```
Beryl FDT validation failed: runtime AEE mini/MRDUMP11 recovery contract differs
```

That is expected: the static DTB has only `bootargs`, `kaslr-seed`, `mkp_panic`,
`phandle` in `/chosen`. LK adds the runtime properties below.

## Missing: the live runtime FDT

The Dali port builds its Apple DT from a live FDT read from the running
device, and the UEFI packaging checks that same object. The stock
vendor_boot DTB is not enough. The live FDT must supply, at minimum:

- `/memory` — real DRAM extent (8/12/16 GiB SKU);
- `/chosen/atag,videolfb-fb_base_l`, `atag,videolfb-fb_base_h`,
  `atag,videolfb-vramSize` and `/reserved-memory/mblock-15-framebuffer` —
  the actual LK framebuffer address/size (Dali's 0xFC990000 + 0x3660000 is
  **not** assumed to apply);
- `/chosen/aee,enable` = `mini`, `/chosen/mrdump,lk` = `MRDUMP11`,
  `/chosen/mrdump,cblock` (8 bytes);
- the ramoops node used for the early console (Dali: 0xAEC00000 + 0x410000,
  console at 0xAEC0F000 + 0x200000 — unchanged values are **unverified**);
- the full reserved-memory/pKVM map the UEFI arena checks validate.

On the locked, unrooted unit (checked 2026-12-27) `adb shell id` is only
`shell` (uid 2000) and `su` does not exist. `/sys/firmware/fdt` is
`Permission denied`; the names under `/proc/device-tree/chosen` can be listed
but reading `atag,videolfb-fb_base_l`, `aee,enable`, `mrdump,lk`,
`mrdump,cblock`, `ram_console`, `bootargs` etc. is `Permission denied`
(SELinux). The 12 GiB `/memory` value is also unverified on the live tree
(`MemTotal = 11,797,928 kB` is the usable RAM, consistent with 12 GiB).

Capture candidates after unlock (do not commit the result):

```sh
# rooted Android, or a recovery with root adb (YARP has ADB; root not confirmed)
adb exec-out su -c 'cat /sys/firmware/fdt' > beryl-live.fdt
# in recovery, if adbd is root:
adb exec-out cat /sys/firmware/fdt > beryl-live.fdt
```

`/sys/firmware/fdt` may be absent on some kernels; `/proc/device-tree` is the
fallback.

## Blockers to resolve with the user

- [x] **RAM size** — user-confirmed 2026-12-27: 12 GB physical + 4 GB HyperOS
      memory extension (the extension is not DRAM). `board.toml`
      `[payload] dram_size` is 0x300000000 (12 GiB) and must still equal the
      live FDT `/memory` reg.
- [x] **Bootloader unlock state** — checked 2026-12-27 over adb on the user's
      unit: `ro.boot.flash.locked=1`, `ro.boot.verifiedbootstate=green`,
      `ro.boot.vbmeta.device_state=locked` -> **locked**. Current slot `_a`,
      OS3.0 / Android 16. The user is applying for the official Xiaomi unlock.
      Unlocking wipes the tablet. No flashing can be tried before that.
- [ ] **Live FDT capture** as above.
- [ ] Whether the stock `vendor_boot` has been kept as a backup image.

## Boot constraints specific to beryl

- No separate recovery partition: recovery (and therefore a UniXNU payload)
  belongs in `vendor_boot`; **`fastboot boot` is not usable** on this device.
  Plan for `fastboot flash vendor_boot` / active boot slot and keep the stock
  image to restore. This differs from the Dali flow that used `boot_b`.
- Stock vendor_boot header: v4, page 4096, header_size 2128, DTB size 533115,
  partition size 64 MiB; addresses kernel 0x80000000, ramdisk 0xA6F00000,
  tags/DTB 0x87C80000.
- Ramdisk compression is legacy LZ4 (same as Dali's custom shim path).
- `ro.hardware` is `mt8799` (platform name mt6991).
- Kernel cmdline carries `erofs.reserved_pages=64` and
  `androidboot.selinux=permissive` in the TWRP image; stock bootargs are in
  the DTB `/chosen/bootargs`.
- Stock firmware has a 31-second MediaTek watchdog (`mtk-wdt`); Dali's 2..31 s
  single-shot watchdog handling was calibrated there.
- Touch is Novatek NT36536E. TWRP notes the touch driver is built into the
  stock kernel (no .ko) and Xiaomi's userspace THP raw-frame processing is
  needed for touch. That is not the same as the Dali touch path; touch is not
  supported yet.
- Display: 1880 x 3008, 165 Hz. The UEFI `DisplayDxe.c` FB_WIDTH/FB_HEIGHT were
  changed to 1880 x 3008 from BoardConfig; the framebuffer base/size, pitch
  and scanout assumptions are still Dali's until the live FDT tells us
  beryl's.

## Next host-side steps

1. Confirm RAM size, set `dram_size`, capture the live FDT.
2. Run `scripts/make-beryl-adt.py --fdt beryl-live.fdt --dram-size ... --output out.adt`
   (must pass its `/memory`, GIC, timer, PSCI, watchdog, GPIO60, AEE checks).
3. Update the UEFI numbers from the live FDT: `tools/beryl/fdt.py`
   (`framebuffer`, ramoops), `Mt6991PlatformLib.h` (`BERYL_PSTORE_BASE`,
   `BERYL_FB_BASE/SIZE`, arena map) and `DisplayDxe.c` (`FB_WIDTH/HEIGHT`,
   scanout checks).
4. Build firmware on Linux (`UEFI-Beryl/build-beryl.sh`, Mu EDK2 toolchain)
   and the source XNU on macOS (GitHub Actions on the pinned UniXNU commit).
5. Back up the tablet's boot/vendor_boot (and boot metadata) before any flash;
   the first real-hardware milestone is a UEFI-only menu, then DarwinBoot.

## After unlock — hardware test order

1. Confirm `fastboot getvar unlocked` says yes and record `current-slot`.
2. Keep a stock `vendor_boot.img` (and boot images) to restore; never flash
   `lk` / `preloader` from a full stock package (it can re-lock the bootloader).
   The TWRP/YARP notes are the reference here.
3. Get the live FDT: boot a root-adb recovery (YARP) or rooted Android and
   pull `/sys/firmware/fdt`; also keep `/proc/device-tree/chosen/*` values.
4. Run `make-beryl-adt.py` against that FDT and fix the UEFI constants listed
   above before building firmware.
5. First flash attempt is a UEFI-only / menu test in `vendor_boot`; only after
   the menu and display work, hand the Apple DT and kernel to DarwinBoot.

## Inherited Dali notes

`docs/unattended-cycle.md` and the Dali history in `README.md` describe the
pinned Dali stack (unattended cycles, pendings, Linux reader). None of it has
been rerun for beryl; treat it as the upstream milestone description.

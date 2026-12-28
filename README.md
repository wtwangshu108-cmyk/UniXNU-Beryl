# UniXNU-Beryl (Lenovo Legion Y900 11 / TB711FU / MT6991)

Seeded from `neilxie222/UniXNU-Turner` (clean QEMU + DarwinBoot CI baseline).

- Target hardware: `TB711FU_PRC` (`beryl_prc_wifi`), MT6991, **8 GiB physical RAM** (`0x200000000`), 128 GiB UFS
- Stock Android lives on **`_b` slot** (`ZUXOS_2.0.10.171`); test slot is **`_a` (`boot_a`) only**.
- **Host CI only right now**: builds source-only XNU 10063.141.1, UniXNU package, DarwinBoot,
  and validates the one-core DarwinBoot -> source XNU QEMU handoff on `macos-26`.
- Do NOT flash any hardware image until verified `live.fdt` constants are applied and full
  backup is completed.

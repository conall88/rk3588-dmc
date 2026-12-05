# rk3588-dmc: memory clock scaling for the RK3588 on mainline kernels

An out-of-tree kernel module and a device-tree overlay that bring back DDR frequency scaling on the
**Turing RK1** (RK3588) under Armbian's mainline-based kernels (`edge`, `current`). Rockchip's
vendor 6.1 kernel scales memory between 528 and 2112 MHz with load. Mainline has no RK3588 memory
clock driver (only the RK3399's), so the memory stays at the bootloader's rate, which costs idle
power and heat.

> **Status: experimental, not yet run on hardware.**
> - **Done:** it compiles cleanly (`W=1`) against Armbian's `linux-headers-edge-rockchip64`
>   26.11.4 (Linux 7.3.6), with the gcc 14.2.0-19 Armbian builds with. The overlay applies to
>   Armbian's edge RK1 DTB, with every reference resolving.
> - **Not done:** it has not yet changed a memory clock on a real board. A bug in a memory clock
>   driver can corrupt memory silently. Run the [test plan](#test-plan) on a node with no data you
>   care about before trusting it.

## How it works

Rockchip's trusted firmware (BL31, in the board's U-Boot) changes the DDR rate. The module does
what the RK3588 path of Rockchip's vendor driver does (`drivers/devfreq/rockchip_dmc.c` in the
rk-6.1 BSP: `rk3588_dmc_init`, `rockchip_ddr_set_rate`, `rockchip_dmcfreq_wait_complete`). The
firmware calls are Rockchip SIP SMCs: `0x82000008` `DRAM_CONFIG`, and `0x82000009` `SHARE_MEM`.

1. **At probe:**
   - check that the firmware has the DRAM service (`GET_VERSION`);
   - map the two shared parameter pages it hands out, uncached, as the vendor's `sip_map()` does;
   - call `DRAM_INIT`, then `GET_FREQ_INFO`, and keep only the OPPs the firmware offers.
2. **On each change:**
   - write the rate into the shared page and call `SET_RATE`;
   - if the firmware answers "timeout", start the memory controller's MCU (`MCU_START`) and wait up
     to 85 ms for the `complete` interrupt (GIC SPI 73), whose handler calls `POST_SET_RATE`;
   - raise `vdd_ddr_s0` and `vdd_log_s0` before a faster rate, and lower them after a slower one;
   - check the result with the SCMI DDR clock (`verify_rate=1`, the default).
3. **Load and policy:** mainline's `rockchip-dfi` devfreq-event measures memory load. Mainline's
   `simple_ondemand` governor picks the rate every 50 ms, with the vendor's tuning: up-threshold
   25 %, down-differential 20 %.
4. **On unbind:** the memory goes back to its highest rate.

### What it leaves out, compared with the vendor driver

- **Power-domain locking:** the vendor kernel stops power-domain transitions during a rate
  change, through a lock in its own power-domain driver. Mainline has no such hook, so a
  transition can overlap a change. That's the main reason for the soak test.
- **Display sync:** it always reports "no display" (`lcdc_type = SCREEN_NULL`). The edge RK1 DTB
  turns the display off.
- **Not included:** system suspend, the system-status rate levels, the CPU-frequency floor during
  changes, and the vendor's per-chip OPP selection.

### Requirements

- **Kernel:** Armbian's `edge` or `current` rockchip64 kernel. Built in: `rockchip-dfi`, SCMI
  clocks, the RK806 regulators. Available: `simple_ondemand`, and optionally `governor_userspace`
  for testing.
- **Bootloader:** a U-Boot whose Rockchip BL31 provides the DRAM frequency service: Rockchip's
  rkbin BL31, as in the RK1's vendor-kernel images. A mainline TF-A may not provide it. The module
  refuses to load if the firmware doesn't answer.

## Files

| File | What |
| --- | --- |
| `rk3588_dmc.c` | The module |
| `Makefile` | Kbuild; `make dtbo` builds the overlay |
| `dkms.conf` | DKMS packaging, limited to `-edge-rockchip64` and `-current-rockchip64` kernels |
| `rk1-dmc.dtso` | The overlay: the `dmc` node (compatible `fleet-infra,rk3588-dmc`) and its OPP table, with voltages from an RK1's live vendor table |
| `build-in-docker.sh` | Builds the `.ko` and `.dtbo` for one Armbian headers package, in a throwaway `debian:trixie` container on an arm64 Docker host |
| `contrib/y-armbian-dtb` | Kernel hook for Ubuntu systems that boot an Armbian kernel through `u-boot-menu` |

## Build

- **On an arm64 Docker host**, for a given Armbian headers package (path on `apt.armbian.com`):

  ```sh
  ./build-in-docker.sh pool/main/l/linux-headers-edge-rockchip64/linux-headers-edge-rockchip64_26.11.4_arm64__7.3.6-S1a03-D7c7d-Pb152-Ce587-H3dcb-HKff8b-Vc222-Bdf9b-CVEfee3-R448a.deb ./out
  ```

- **On the board, with DKMS** (needs the matching `linux-headers-*` package and a compiler;
  `gcc-14` is preferred, to match Armbian):

  ```sh
  sudo cp -r . /usr/src/rk3588-dmc-0.1.0
  sudo dkms install rk3588-dmc/0.1.0 -k "$(uname -r)"
  make dtbo
  ```

## Install the overlay

- **On an Armbian image:** copy `rk1-dmc.dtbo` to `/boot/overlay-user/`, and add `rk1-dmc` to
  `user_overlays=` in `/boot/armbianEnv.txt`.
- **On Ubuntu with an Armbian kernel package, booting through `u-boot-menu`:**

  ```sh
  sudo install -m 0755 contrib/y-armbian-dtb /etc/kernel/postinst.d/y-armbian-dtb
  sudo install -m 0755 contrib/y-armbian-dtb /etc/kernel/postrm.d/y-armbian-dtb
  sudo install -D -m 0644 rk1-dmc.dtbo /etc/rk1-overlays/rk1-dmc.dtbo
  echo 'U_BOOT_FDT_OVERLAYS="rk1-dmc.dtbo"' | sudo tee -a /etc/default/u-boot
  sudo /etc/kernel/postinst.d/y-armbian-dtb "$(uname -r)"
  sudo u-boot-update
  ```

Until the tests pass, keep the module from loading at boot: put `blacklist rk3588_dmc` in
`/etc/modprobe.d/rk3588-dmc.conf`.

## Test plan

Run it on a node that holds no data you care about, with a serial console open.

1. **Boot with the overlay, with the module blacklisted.** The board runs exactly as before, and
   `/proc/device-tree/dmc` exists.
2. **`sudo modprobe rk3588_dmc`, then read `dmesg`.** Expect:
   - the firmware DRAM interface version;
   - the firmware's frequencies;
   - "boot DDR rate … MHz".
   
   Then `/sys/class/devfreq/dmc` exists.
3. **Step through every rate by hand, under memory stress:**

   ```sh
   d=/sys/class/devfreq/dmc
   sudo modprobe governor_userspace
   echo userspace | sudo tee $d/governor
   for f in 528000000 1068000000 1560000000 2112000000 528000000; do
     echo $f | sudo tee $d/userspace/set_freq; cat $d/cur_freq
     stress-ng --vm 4 --vm-bytes 75% --verify -t 120s
   done
   ```

   `stress-ng` must report no verification failures, and `dmesg` must show no SError, timeout or
   firmware error.
4. **Hand control to the governor** with `echo simple_ondemand | sudo tee $d/governor`. Soak for
   48 hours under a mixed load, watching `trans_stat`, `dmesg`, temperatures and stability.
5. **Only then** remove the blacklist.

**Rollback at any point:**
- `sudo modprobe -r rk3588_dmc` returns the memory to its highest rate.
- To remove it entirely, remove the overlay and reboot.

## Keeping it working

- **Kernel updates:** rebuild for every kernel version. DKMS does it automatically, or re-run
  `build-in-docker.sh`. The module uses only stable driver APIs (devfreq, OPP, regulator, SMCCC,
  `vmap`).
- **The overlay:** it depends on the RK1 DTB's labels (`gic`, `dfi`, `scmi_clk`, `vdd_ddr_s0`,
  `vdd_log_s0`). After a kernel update, check that it still applies:
  `fdtoverlay -i <new dtb> -o /dev/null rk1-dmc.dtbo`.

## Licence

GPL-2.0. The SIP interface constants and the shared-parameter layout follow Rockchip's GPL-2.0
vendor kernel.

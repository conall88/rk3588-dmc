# rk3588-dmc: memory clock scaling for the RK3588 on mainline kernels

An out-of-tree kernel module and a device-tree overlay that bring back DDR frequency scaling on the
**Turing RK1** (RK3588) under Armbian's mainline-based kernels (`edge`, `current`). Rockchip's
vendor 6.1 kernel scales memory between 528 and 2112 MHz with load. Mainline has no RK3588 memory
clock driver (only the RK3399's), so the memory stays at the bootloader's rate, which costs idle
power and heat.

> **Status: working on one Turing RK1, still young.** On 2026-12-06 it ran on an RK1 under
> Armbian's edge 7.3.6 (`linux-image-edge-rockchip64` 26.11.4), with Ubuntu-Rockchip's U-Boot
> 2024.01 and its Rockchip BL31. The DDR rates below were measured with
> [`tools/ddr_cycles.py`](tools/ddr_cycles.py), which reads the DDR controller's own hardware
> cycle counter.
> - **Firmware handshake:** DRAM interface version `0x100`. The firmware offered 528, 1068, 1560
>   and 2112 MHz.
> - **Before the module:** a fixed 2112 MHz, idle or loaded.
> - **Each rate held under `stress-ng --verify`** (4 workers, 8 GiB, 2 min per rate), with the
>   rails at the overlay's voltages: 528, 1068, 1560, 2112 and 528 MHz again. 0 verification
>   failures, no kernel errors.
> - **Governor (`simple_ondemand`):** 528 MHz at idle; 2112 MHz within about a second of memory
>   load.
> - **A 15-minute mixed-load sample** (heavy, light and idle periods): 0 failures, 251 rate
>   changes. Time at each rate: 528 MHz 466 s, 1068 MHz 86 s, 1560 MHz 28 s, 2112 MHz 325 s.
> - **Reboot:** the module loads at boot through its device-tree match, and the governor starts by
>   itself.
>
> It's one board, and hours of running rather than months. A memory clock bug can corrupt memory
> silently, so run the [test plan](#test-plan) on each new board, kernel or bootloader before
> trusting it there.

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
   - raise the rails before a faster rate (`vdd_log_s0` then `vdd_ddr_s0`), and lower them after a
     slower one (`vdd_ddr_s0` then `vdd_log_s0`), in the vendor's order;
   - block CPU hotplug during the firmware call, as the vendor does;
   - read the SCMI DDR clock (`verify_rate=1`, the default) to learn where the memory actually is
     before touching any voltage;
   - if a change fails, put the old voltages back only when the memory is confirmed at the old
     rate. If the rate is unknown, leave the rails at the higher of the two OPPs' voltages.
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
- **Not included:** system suspend, the system-status rate levels, and the CPU-frequency floor
  during changes.
- **Per-chip voltages:** the vendor kernel picks one of three leakage-binned voltage sets
  (`opp-microvolt-L1`…`L3`, by the chip's eFuse) and otherwise uses the base `opp-microvolt`. The
  overlay uses the base set, which is the highest at every rate, for both rails, on the RK1's
  vendor DT. So it can't undervolt a chip, but it runs the rails higher than the vendor would. On
  one RK1 at 1068 MHz, the vendor ran `vdd_ddr_s0`/`vdd_log_s0` at 675/687.5 mV (its L3 set); the
  overlay asks for 725/737.5 mV.
- **Low-temperature rule:** the vendor raises the minimum voltage to 750 mV when the SoC is below
  15 °C (`rockchip,low-temp`). The module doesn't. Indoors, a running RK3588 sits well above that,
  but don't use it where the SoC can be that cold.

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
| `tools/ddr_cycles.py` | Measures the actual DDR clock from the DDR controller's hardware cycle counter (mainline's `rockchip_ddr` PMU), independent of what devfreq or the firmware reports. Options: `-n N` samples, `--load` (idle, then while streaming memory), `--watch SECONDS`. Run as root |

## Build

**First, stop it loading by itself.** `dkms.conf` sets `AUTOINSTALL`, so every new kernel gets
the module built. Until the [test plan](#test-plan) passes on that kernel, keep it blacklisted:

```sh
echo 'blacklist rk3588_dmc' | sudo tee /etc/modprobe.d/rk3588-dmc.conf
```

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
  printf '%s\n' 'U_BOOT_FDT_OVERLAYS_DIR="/lib/firmware/"' 'U_BOOT_FDT_OVERLAYS="rk1-dmc.dtbo"' \
    | sudo tee -a /etc/default/u-boot
  sudo /etc/kernel/postinst.d/y-armbian-dtb "$(uname -r)"
  sudo u-boot-update
  grep -n fdtoverlays /boot/extlinux/extlinux.conf   # only the Armbian kernel's entry should list it
  ```

  - **Why the explicit directory:** Ubuntu-Rockchip's `u-boot-menu` (4.2.3ubuntu1+4) looks for
    overlays in `/lib/firmware/<version>/` by default, but stock Ubuntu's defaults to `/boot/dtbo/`,
    where this overlay isn't. Setting the directory works with either.
  - **Your U-Boot must support overlays:** its binary should contain `fdtoverlay_addr_r` and
    "Failed to apply overlay". The RK1's U-Boot 2024.01 (Ubuntu-Rockchip) does.

## Test plan

Run it on a node that holds no data you care about, with a serial console open.
- **In a cluster:** drain the node first.
- **If it's a k3s server:** stop k3s while you test, so its etcd member can't be affected by a
  memory fault.
- **After loading the module,** the governor starts straight away. Expect the rate to drop to
  528 MHz at idle within a second.

1. **Boot with the overlay, with the module blacklisted.** The board runs exactly as before, and
   `/proc/device-tree/dmc` exists. `sudo tools/ddr_cycles.py` shows the fixed boot rate.
2. **`sudo modprobe rk3588_dmc`, then read `dmesg`.** Expect:
   - the firmware DRAM interface version;
   - the firmware's frequencies;
   - "boot DDR rate … MHz".
   
   Then `/sys/class/devfreq/dmc` exists, and `sudo tools/ddr_cycles.py --load` shows 528 MHz idle
   and the top rate under load.
3. **Step through every rate by hand, under memory stress.** At each rate, the hardware counter
   must read the rate asked for, under load.

   ```sh
   d=/sys/class/devfreq/dmc
   sudo modprobe governor_userspace
   echo userspace | sudo tee $d/governor
   for f in 528000000 1068000000 1560000000 2112000000 528000000; do
     echo $f | sudo tee $d/userspace/set_freq; cat $d/cur_freq
     stress-ng --vm 4 --vm-bytes 2G --verify -t 120s & sleep 10
     sudo tools/ddr_cycles.py -n 3; wait
   done
   ```

   `stress-ng` must report `failed: 0`, and `dmesg` must show no SError, timeout or firmware
   error.
4. **Hand control to the governor** with `echo simple_ondemand | sudo tee $d/governor`. Run a mixed
   load (heavy stress, light stress, idle) with `sudo tools/ddr_cycles.py --watch` alongside. The
   clock should follow the load, and `stress-ng` should report no failures. On the first RK1, a
   15-minute sample like this was the acceptance test.
5. **Only then** remove the blacklist. Reboot once, and check that the module loads at boot
   (`dmesg | grep rk3588-dmc`) and the governor runs.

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

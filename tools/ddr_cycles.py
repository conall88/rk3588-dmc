#!/usr/bin/env python3
"""Measure the RK3588's actual DDR clock from the DDR controller's own cycle counter.

Uses the mainline rockchip-dfi perf PMU (/sys/bus/event_source/devices/rockchip_ddr, event
"cycles"), so it's independent of what the clock framework or the firmware reports. Run as root,
on arm64.

  ddr_cycles.py                 5 one-second samples
  ddr_cycles.py -n 10           10 samples
  ddr_cycles.py --load          5 samples idle, then 5 while a child process streams memory
  ddr_cycles.py --watch 60      one sample a second for 60 s
"""
import argparse, ctypes, os, struct, sys, time

PMU = "/sys/bus/event_source/devices/rockchip_ddr"
NR_PERF_EVENT_OPEN = 241  # arm64
IOC_ENABLE, IOC_DISABLE, IOC_RESET = 0x2400, 0x2401, 0x2403


def sysfs(path):
    with open(path) as f:
        return f.read().strip()


def open_counter():
    if not os.path.isdir(PMU):
        sys.exit("no %s: needs a mainline kernel with rockchip-dfi" % PMU)
    pmu_type = int(sysfs(PMU + "/type"))
    cpu = int(sysfs(PMU + "/cpumask").split(",")[0].split("-")[0])
    config = 0
    for part in sysfs(PMU + "/events/cycles").split(","):
        key, value = part.split("=")
        if key == "event":
            config = int(value, 0)
    attr = bytearray(128)                           # struct perf_event_attr
    struct.pack_into("<IIQ", attr, 0, pmu_type, 128, config)
    struct.pack_into("<Q", attr, 40, 1)             # flags: disabled
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.syscall(NR_PERF_EVENT_OPEN, ctypes.create_string_buffer(bytes(attr), 128), -1, cpu, -1, 0)
    if fd < 0:
        sys.exit("perf_event_open failed: errno %d (run as root)" % ctypes.get_errno())
    return libc, fd


def sample_mhz(libc, fd, seconds=1.0):
    libc.ioctl(fd, IOC_RESET, 0)
    libc.ioctl(fd, IOC_ENABLE, 0)
    t0 = time.monotonic()
    time.sleep(seconds)
    t1 = time.monotonic()
    libc.ioctl(fd, IOC_DISABLE, 0)
    return struct.unpack("<Q", os.read(fd, 8))[0] / (t1 - t0) / 1e6


def stream_memory(seconds, mib=512):
    pid = os.fork()
    if pid == 0:
        buf = bytearray(mib * 1024 * 1024)
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            buf[:] = b"\x01" * len(buf)
        os._exit(0)
    return pid


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-n", "--samples", type=int, default=5)
    ap.add_argument("--load", action="store_true", help="also sample while streaming memory")
    ap.add_argument("--watch", type=int, metavar="SECONDS", help="print one sample a second")
    args = ap.parse_args()

    libc, fd = open_counter()
    if args.watch:
        end = time.monotonic() + args.watch
        while time.monotonic() < end:
            print("%s %.0f MHz" % (time.strftime("%H:%M:%S"), sample_mhz(libc, fd)), flush=True)
        return
    print("idle:   " + "  ".join("%.0f MHz" % sample_mhz(libc, fd) for _ in range(args.samples)), flush=True)
    if args.load:
        pid = stream_memory(args.samples + 3)
        time.sleep(1)
        print("loaded: " + "  ".join("%.0f MHz" % sample_mhz(libc, fd) for _ in range(args.samples)), flush=True)
        os.waitpid(pid, 0)


if __name__ == "__main__":
    main()

#!/bin/sh
# Build rk3588_dmc.ko and rk1-dmc.dtbo for one Armbian kernel, in a throwaway Debian container.
# Debian trixie's gcc 14.2.0-19 is the compiler Armbian built edge 7.3.6 with.
#
# Usage, on any arm64 Docker host:
#   ./build-in-docker.sh <armbian headers .deb path on apt.armbian.com> [out-dir]
# Example:
#   ./build-in-docker.sh pool/main/l/linux-headers-edge-rockchip64/linux-headers-edge-rockchip64_26.11.4_arm64__7.3.6-S1a03-D7c7d-Pb152-Ce587-H3dcb-HKff8b-Vc222-Bdf9b-CVEfee3-R448a.deb ./out
set -eu
headers_path="$1"
out="${2:-./out}"
here="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$out"
out="$(cd "$out" && pwd)"

docker run --rm -e DEBIAN_FRONTEND=noninteractive -e HEADERS="$headers_path" \
	-v "$here:/src:ro" -v "$out:/out" debian:trixie sh -euc '
apt-get update -qq
apt-get install -y -qq --no-install-recommends gcc make bc bison flex libssl-dev libelf-dev \
	dwarves python3-minimal device-tree-compiler curl ca-certificates kmod >/dev/null
curl -sfL -o /tmp/h.deb "https://apt.armbian.com/$HEADERS"
dpkg -i /tmp/h.deb >/tmp/dpkg.log 2>&1 || { tail -30 /tmp/dpkg.log; exit 1; }
kdir=$(ls -d /usr/src/linux-headers-*)
cp -r /src /tmp/b && cd /tmp/b
make KDIR="$kdir" W=1 all
make dtbo
modinfo rk3588_dmc.ko | grep vermagic
cp rk3588_dmc.ko rk1-dmc.dtbo /out/
'
echo "built: $out/rk3588_dmc.ko $out/rk1-dmc.dtbo"

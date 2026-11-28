#!/usr/bin/env bash
# Builds the PS2's TCP/IP stack (ps2sdk's EE libps2ip.a, lwIP) with room for more connections:
#   tools/build-ps2ip.sh    in the ps2dev/ps2dev container (make ps2)  -> .deps/ps2/lib/libps2ip.a
# ps2sdk's own build leaves lwIP's MEMP_NUM_TCP_PCB at 5: five TCP connections in all, the listener and
# the ones still closing counted. A sixth gets no answer, and lwIP frees a slot for a new one by killing
# an established connection (a mount's). This one has PS2IP_TCP_PCBS of them (MEMP_NUM_NETCONN follows:
# TCP + UDP sockets, under FD_SETSIZE). The sources are ps2sdk's commit the ps2dev/ps2dev image was built
# from (its headers are the image's) and the lwIP release that commit pins, each by sha256, with
# patches/ps2sdk-*.patch applied (MEM_ALIGNMENT 64: received frames were corrupted now and then).
set -euo pipefail

PS2SDK_COMMIT=e228ff7b61a12ad1192a49338754534362a26e58  # master, 2026-07-26: the ps2dev/ps2dev image of 2026-08-02
PS2SDK_SHA256=33a013a023dfddf269cd9d125a9ee2a90faabe4b0153a00f5b9b4e95765ad033
LWIP_TAG=STABLE-2_2_1_RELEASE                            # ps2sdk's download_dependencies.sh
LWIP_SHA256=ce0b7461c0ad9602c376f0bf07c5eb7253b48c7bf66f011c6bf3e2a96731c539
PS2IP_TCP_PCBS="${PS2IP_TCP_PCBS:-32}"

root="$(cd "$(dirname "$0")/.." && pwd)"
src="$root/.deps/src"
build="$root/.deps/build-ps2ip"
out="$root/.deps/ps2/lib/libps2ip.a"

[[ -n "${PS2SDK:-}" && -d "$PS2SDK/ee" ]] || { echo "no PS2SDK (use the ps2dev/ps2dev image)" >&2; exit 1; }
[[ -f "$out" ]] && exit 0

fetch() { # file url sha256
  if [[ ! -f "$src/$1" ]]; then
    curl -fsSL --retry 5 --retry-all-errors -o "$src/$1.part" "$2"
    mv "$src/$1.part" "$src/$1"
  fi
  echo "$3  $src/$1" | sha256sum -c - >/dev/null
}
mkdir -p "$src"
fetch "ps2sdk-$PS2SDK_COMMIT.tar.gz" "https://github.com/ps2dev/ps2sdk/archive/$PS2SDK_COMMIT.tar.gz" "$PS2SDK_SHA256"
fetch "lwip-$LWIP_TAG.tar.gz" "https://github.com/lwip-tcpip/lwip/archive/refs/tags/$LWIP_TAG.tar.gz" "$LWIP_SHA256"

rm -rf "$build"
mkdir -p "$build"
tar -xzf "$src/ps2sdk-$PS2SDK_COMMIT.tar.gz" -C "$build"
sdk="$build/ps2sdk-$PS2SDK_COMMIT"
mkdir -p "$sdk/common/external_deps"
tar -xzf "$src/lwip-$LWIP_TAG.tar.gz" -C "$sdk/common/external_deps"
mv "$sdk/common/external_deps/lwip-$LWIP_TAG" "$sdk/common/external_deps/lwip"
# fixes to ps2sdk's sources (patches/ps2sdk-*.patch): receive buffers on the EE's cache lines
for patch in "$root"/patches/ps2sdk-*.patch; do
  [[ -f "$patch" ]] && patch -s -p1 -d "$sdk" < "$patch"
done

# EE_CFLAGS from the environment: ps2sdk's Makefile adds its own to it (tcpip.h has MEMP_NUM_* under #ifndef)
EE_CFLAGS="-DMEMP_NUM_TCP_PCB=$PS2IP_TCP_PCBS" make -C "$sdk/ee/network/tcpip" PS2SDKSRC="$sdk" >/dev/null
lib="$(find "$sdk/ee/network/tcpip" -name libps2ip.a | head -1)"
[[ -n "$lib" ]] || { echo "libps2ip.a not built" >&2; exit 1; }
mkdir -p "$(dirname "$out")"
cp "$lib" "$out"
# src/ps2ip_mtu.c reaches into lwIP's structures: built with lwIP's own headers and the flags the library
# was built with (ps2sdk's public tcpip.h lays struct netif out differently), and kept in the library
lwip="$sdk/common/external_deps/lwip"
mips64r5900el-ps2-elf-gcc -D_EE -O2 -G0 -Wall -DLWIP_NOASSERT -DLWIP_COMPAT_MUTEX -DLWIP_COMPAT_MUTEX_ALLOWED \
  -DPS2IP_DHCP -DLWIP_DHCP -DPS2IP_DNS -DMEMP_NUM_TCP_PCB="$PS2IP_TCP_PCBS" \
  -I"$sdk/ee/network/tcpip/src/include" -I"$lwip/src/include" -I"$lwip/src/include/ipv4" \
  -I"$PS2SDK/ee/include" -I"$PS2SDK/common/include" \
  -c "$root/src/ps2ip_mtu.c" -o "$build/ps2ip_mtu.o"
mips64r5900el-ps2-elf-ar rs "$out" "$build/ps2ip_mtu.o" 2>/dev/null
echo "libps2ip ${PS2SDK_COMMIT:0:8} (lwIP $LWIP_TAG) with $PS2IP_TCP_PCBS TCP connections in $out"

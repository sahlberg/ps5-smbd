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
FATFS_COMMIT=18cc3d9e07473a6aa3d783a66224b243a7b4974c   # fjtrujy/FatFs iop-r0.16 (ps2sdk's download_dependencies.sh), 2026-11-30
FATFS_SHA256=ef0ce9710869f1932c328c5c4b07a707fdf08fa72e203f1fb1fa9ef67e288b81
PS2IP_TCP_PCBS="${PS2IP_TCP_PCBS:-32}"
PS2IPS_BUFF_SIZE="${PS2IPS_BUFF_SIZE:-16384}"  # ps2ips.irx: bytes a recv()/send() RPC moves (ps2sdk's: 1024)
PS2IP_NM_SND_SEGS="${PS2IP_NM_SND_SEGS:-32}"   # ps2ip-nm.irx: TCP send buffer, in segments (ps2sdk's: 4; at most 44, lwIP keeps it in 16 bits)
PS2IP_NM_TCP_WND="${PS2IP_NM_TCP_WND:-65535}"  # ps2ip-nm.irx: TCP receive window (ps2sdk's: 32768; at most 65535)
PS2IP_NM_POOL="${PS2IP_NM_POOL:-64}"            # ps2ip-nm.irx: pbufs for received frames (ps2sdk's: 32), to hold the window

root="$(cd "$(dirname "$0")/.." && pwd)"
src="$root/.deps/src"
build="$root/.deps/build-ps2ip"
out="$root/.deps/ps2/lib/libps2ip.a"
out_ips="$root/.deps/ps2/lib/libps2ips.a"
out_irx="$root/.deps/ps2/irx/ps2ips.irx"
out_nm="$root/.deps/ps2/irx/ps2ip-nm.irx"
out_smap="$root/.deps/ps2/irx/smap.irx"
out_netman="$root/.deps/ps2/irx/netman.irx"
out_dev9="$root/.deps/ps2/irx/ps2dev9.irx"
out_ata="$root/.deps/ps2/irx/ata_bd.irx"
out_bdmfs="$root/.deps/ps2/irx/bdmfs_fatfs.irx"

[[ -n "${PS2SDK:-}" && -d "$PS2SDK/ee" ]] || { echo "no PS2SDK (use the ps2dev/ps2dev image)" >&2; exit 1; }
[[ -f "$out" && -f "$out_ips" && -f "$out_irx" && -f "$out_nm" && -f "$out_smap" && -f "$out_netman" && -f "$out_dev9" && -f "$out_ata" && -f "$out_bdmfs" ]] && exit 0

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
fetch "fatfs-$FATFS_COMMIT.tar.gz" "https://github.com/fjtrujy/FatFs/archive/$FATFS_COMMIT.tar.gz" "$FATFS_SHA256"

rm -rf "$build"
mkdir -p "$build"
tar -xzf "$src/ps2sdk-$PS2SDK_COMMIT.tar.gz" -C "$build"
sdk="$build/ps2sdk-$PS2SDK_COMMIT"
mkdir -p "$sdk/common/external_deps"
tar -xzf "$src/lwip-$LWIP_TAG.tar.gz" -C "$sdk/common/external_deps"
mv "$sdk/common/external_deps/lwip-$LWIP_TAG" "$sdk/common/external_deps/lwip"
tar -xzf "$src/fatfs-$FATFS_COMMIT.tar.gz" -C "$sdk/common/external_deps"
mv "$sdk/common/external_deps/FatFs-$FATFS_COMMIT" "$sdk/common/external_deps/fatfs"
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

# and libps2ips.a, the EE's sockets as RPCs to lwIP on the IOP (make ps2 PS2_IOPSTACK=1), from the same
# sources with their fixes (patches/ps2sdk-ps2ips-receive.patch). Built with ps2sdk's own flags: its
# select() packs fd sets for MEMP_NUM_NETCONN as the image's ps2ips.irx has it.
make -C "$sdk/ee/rpc/tcpips" PS2SDKSRC="$sdk" >/dev/null
lib="$(find "$sdk/ee/rpc/tcpips" -name libps2ips.a | head -1)"
[[ -n "$lib" ]] || { echo "libps2ips.a not built" >&2; exit 1; }
cp "$lib" "$out_ips"
echo "libps2ips ${PS2SDK_COMMIT:0:8} in $out_ips"
# and its IOP side, ps2ips.irx (patches/ps2sdk-ps2ips-irx-buffer.patch), against the image's ps2ip-nm.irx;
# with the image's srxfixup, which ps2sdk's rules would otherwise build with a host compiler
mkdir -p "$sdk/tools/srxfixup/bin"
cp "$PS2SDK/bin/srxfixup" "$sdk/tools/srxfixup/bin/srxfixup"
IOP_CFLAGS="-DBUFF_SIZE=$PS2IPS_BUFF_SIZE" IOP_OPTFLAGS="${PS2_IOP_OPT:--Os}" make -C "$sdk/iop/tcpip/tcpips" PS2SDKSRC="$sdk" >/dev/null
irx="$(find "$sdk/iop/tcpip/tcpips" -name ps2ips.irx | head -1)"
[[ -n "$irx" ]] || { echo "ps2ips.irx not built" >&2; exit 1; }
mkdir -p "$(dirname "$out_irx")"
cp "$irx" "$out_irx"
echo "ps2ips.irx ${PS2SDK_COMMIT:0:8} (BUFF_SIZE $PS2IPS_BUFF_SIZE) in $out_irx"
# and lwIP on the IOP itself, ps2ip-nm.irx, with a larger TCP send buffer (patches/ps2sdk-ps2ip-nm-buffers.patch;
# lwIP queues up to 4 segments per TCP_MSS of it, MEMP_NUM_TCP_SEG has to hold them). LWIP_SO_SNDTIMEO: ps2-smbd's
# offload in ps2ips.irx sends its replies blocking, woken by each ACK, with a send timeout for a client that stops.
# PS2IP_NM_FASTPATH: frames SMAP can DMA as they are, copy and checksum in one pass (patches/ps2sdk-zfast-lwip.patch)
# BULK_PROF (make ps2 PS2_PROF=1): the bulk send's time profile (patches/ps2sdk-zgbulk-ps2ip-nm.patch), in the trace log
IOP_CFLAGS="-DTCP_SND_BUF=$((1460 * PS2IP_NM_SND_SEGS)) -DMEMP_NUM_TCP_SEG=$((4 * PS2IP_NM_SND_SEGS)) -DTCP_WND=$PS2IP_NM_TCP_WND -DPBUF_POOL_SIZE=$PS2IP_NM_POOL -DLWIP_SO_SNDTIMEO=1 -DPS2IP_NM_FASTPATH -DBULK_PROF=${PS2_PROF:-0}" \
  IOP_OPTFLAGS="${PS2_IOP_OPT:--Os}" make -C "$sdk/iop/tcpip/tcpip-netman" PS2SDKSRC="$sdk" >/dev/null
nm_irx="$(find "$sdk/iop/tcpip/tcpip-netman" -name ps2ip-nm.irx | head -1)"
[[ -n "$nm_irx" ]] || { echo "ps2ip-nm.irx not built" >&2; exit 1; }
cp "$nm_irx" "$out_nm"
echo "ps2ip-nm.irx ${PS2SDK_COMMIT:0:8} (TCP_SND_BUF $PS2IP_NM_SND_SEGS segments, TCP_WND $PS2IP_NM_TCP_WND, $PS2IP_NM_POOL pbufs) in $out_nm"

# and the SMAP driver with netman, the DEV9 driver and the ATA driver, from the same sources and with their
# changes (patches/ps2sdk-smap-*.patch, ps2sdk-dev9-*.patch, ps2sdk-atad-*.patch): what ps2ip-nm.irx sends
# through, in the builds with lwIP on the IOP (SMAP's direct Tx DMA takes dev9's DMA lock, which the hard drive's
# ATA DMA waits on; ps2ips drives the hard drive without waiting)
IOP_OPTFLAGS="${PS2_IOP_OPT:--Os}" make -C "$sdk/iop/dev9/dev9" PS2SDKSRC="$sdk" >/dev/null
make -C "$sdk/iop/dev9/ata_bd" PS2SDKSRC="$sdk" >/dev/null
make -C "$sdk/iop/network/netman" PS2SDKSRC="$sdk" >/dev/null
IOP_OPTFLAGS="${PS2_IOP_OPT:--Os}" make -C "$sdk/iop/network/smap" PS2SDKSRC="$sdk" >/dev/null
smap_irx="$(find "$sdk/iop/network/smap" -name smap.irx | head -1)"
netman_irx="$(find "$sdk/iop/network/netman" -name netman.irx | head -1)"
dev9_irx="$(find "$sdk/iop/dev9/dev9" -name ps2dev9.irx | head -1)"
ata_irx="$(find "$sdk/iop/dev9/ata_bd" -name ata_bd.irx | head -1)"
[[ -n "$smap_irx" && -n "$netman_irx" && -n "$dev9_irx" && -n "$ata_irx" ]] || { echo "smap.irx, netman.irx, ps2dev9.irx or ata_bd.irx not built" >&2; exit 1; }
cp "$smap_irx" "$out_smap"
cp "$netman_irx" "$out_netman"
cp "$dev9_irx" "$out_dev9"
cp "$ata_irx" "$out_ata"
echo "smap.irx, netman.irx, ps2dev9.irx and ata_bd.irx ${PS2SDK_COMMIT:0:8} in $(dirname "$out_smap")"
# and the FAT/exFAT file system on BDM (the USB drive's, the fat PS2's hard drive's), with ps2-smbd's ioctls that
# set a file's allocation and size (patches/ps2sdk-bdmfs-sizeops.patch: ps2ips writes the hard drive's sectors
# itself), from the same sources and the FatFs ps2sdk pins
make -C "$sdk/iop/fs/bdmfs_fatfs" PS2SDKSRC="$sdk" >/dev/null
bdmfs_irx="$(find "$sdk/iop/fs/bdmfs_fatfs" -name bdmfs_fatfs.irx | head -1)"
[[ -n "$bdmfs_irx" ]] || { echo "bdmfs_fatfs.irx not built" >&2; exit 1; }
cp "$bdmfs_irx" "$out_bdmfs"
echo "bdmfs_fatfs.irx ${PS2SDK_COMMIT:0:8} (FatFs ${FATFS_COMMIT:0:8}) in $(dirname "$out_bdmfs")"

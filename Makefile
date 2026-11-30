PS5_HOST ?= 192.168.68.112
PS5_PORT ?= 9021
TITLE    := ps5-smbd
ELF      := $(TITLE).elf
VERSION  := 0.3.0

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
endif

SRCS := src/main.c src/fs.c src/rpc.c src/names.c src/wsd.c src/shares.c
HDRS := $(wildcard src/*.h)

CFLAGS := -Wall -Wextra -O2 -std=gnu11 -DSMBD_VERSION='"$(VERSION)"' -Isrc

all: $(ELF)

require-sdk:
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo "PS5_PAYLOAD_SDK is undefined; export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk"; exit 1; }

.deps/ps5/lib/libsmb2.a:
	tools/build-libsmb2.sh ps5

.deps/host/lib/libsmb2.a:
	tools/build-libsmb2.sh host

$(ELF): require-sdk .deps/ps5/lib/libsmb2.a $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -I.deps/ps5/include -o $@ $(SRCS) .deps/ps5/lib/libdcerpc.a .deps/ps5/lib/libsmb2.a -lkernel_sys -lSceSystemService -lpthread

# The same server on this computer, on port 4450, sharing two folders under build/ (for tests).
host: .deps/host/lib/libsmb2.a $(SRCS) $(HDRS)
	mkdir -p build/data build/mnt
	cc $(CFLAGS) -DSMBD_HOST -DSMBD_PORT=4450 -DSMBD_DATA='"$(CURDIR)/build/data"' -DSMBD_MNT='"$(CURDIR)/build/mnt"' -DSMBD_TRACE_FILE='"$(CURDIR)/build/smbd.log"' \
	  -I.deps/host/include -o ps5-smbd-host $(SRCS) \
	  -DSMBD_NBNS_PORT=1370 -DSMBD_MDNS_PORT=53530 -DSMBD_LLMNR_PORT=53550 -DSMBD_WSD_PORT=37020 -DSMBD_WSD_HTTP_PORT=53570 \
	  .deps/host/lib/libdcerpc.a .deps/host/lib/libsmb2.a -lpthread

# The PS2 (EE): the memory cards, USB drives and hard drive as shares (src/ps2.c), srvsvc, no discovery. Needs the
# ps2dev toolchain (PS2DEV, PS2SDK); make ps2-docker builds it in the ps2dev/ps2dev image.
PS2_ELF  := ps2-smbd.elf
PS2_SRCS := src/main.c src/fs.c src/rpc.c src/shares.c src/ps2.c
PS2_IRX  := build/ps2/dev9_irx.c build/ps2/netman_irx.c build/ps2/smap_irx.c build/ps2/iomanx_irx.c \
            build/ps2/filexio_irx.c build/ps2/sio2man_irx.c build/ps2/mcman_irx.c build/ps2/mcserv_irx.c \
            build/ps2/bdm_irx.c build/ps2/bdmfs_fatfs_irx.c build/ps2/usbd_irx.c build/ps2/usbmass_bd_irx.c build/ps2/ata_bd_irx.c \
            build/ps2/ps2hdd_irx.c build/ps2/ps2fs_irx.c
# a fixed address instead of DHCP: make ps2 PS2_IP=192.168.1.50 PS2_GW=192.168.1.1 [PS2_NETMASK=255.255.255.0]
# PS2_CFLAGS=-DSMBD_PS2_TRACE traces every request to the console, -DSMBD_PS2_SELFTEST tests the card paths
PS2_NETMASK ?= 255.255.255.0
PS2_NET  := $(if $(PS2_IP),-DSMBD_PS2_IP='"$(PS2_IP)"' -DSMBD_PS2_GW='"$(PS2_GW)"' -DSMBD_PS2_NETMASK='"$(PS2_NETMASK)"')
# the log to a computer (UDP port 5140): make ps2 PS2_LOGHOST=192.168.1.10 [PS2_TRACE=1: every request too]
PS2_NET  += $(if $(PS2_LOGHOST),-DSMBD_PS2_LOGHOST='"$(PS2_LOGHOST)"') $(if $(PS2_TRACE),-DSMBD_PS2_TRACE) $(if $(PS2_NOHDD),-DSMBD_PS2_NO_HDD) $(if $(PS2_EXEC),-DSMBD_PS2_EXEC) $(if $(PS2_OFFLOAD),-DSMBD_PS2_OFFLOAD)
# PS2_OFFLOAD=1 (with PS2_IOPSTACK=1): plain unsigned SMB2 READs answered on the IOP, without the EE (smbd-null files'
# zeros by our own TCP sending, about 10.8 MB/s; a file's data through lwIP for now). PS2_CFLAGS=-DSMBD_BUILD_TAG=name
# (testing) shows the name in the shares' comments, to see which build answers
# PS2_NOHDD=1: without the hard drive's drivers (in PCSX2 without a drive image they wait a minute)
# PS2_EXEC=1 (testing): reading a file named smbd-exec* on a share runs it as the new ps2-smbd, and so does
# logging in as smbd-exec-NAME (usb0:/smbd-exec-NAME.elf); as smbd-reload, usb0:/ps2-smbd.elf
# a test build without SMB signing (clients then need SMB 3.0.2 or lower): make ps2 PS2_NOSIGN=1
PS2_NET  += $(if $(PS2_NOSIGN),-DSMBD_NO_SIGNING)
# the log appended to a file, for when the network is what fails: PS2_LOGFILE=usb0:/smbd-log.txt
PS2_NET  += $(if $(PS2_LOGFILE),-DSMBD_PS2_LOGFILE='"$(PS2_LOGFILE)"')
# lwIP on the IOP instead of the EE (ps2ip-nm.irx and ps2ips.irx; the sockets are RPCs): PS2_IOPSTACK=1
PS2IPS_IRX ?= .deps/ps2/irx/ps2ips.irx
# lwIP on the IOP: ours, with a TCP send buffer of PS2IP_NM_SND_SEGS segments (ps2sdk's: 4; at most 44)
PS2IP_NM_IRX ?= .deps/ps2/irx/ps2ip-nm.irx
PS2IP_NM_SND_SEGS ?= 32
# its TCP receive window: with PS2_OFFLOAD 10 segments, what SMAP's 16 KiB receive buffer holds (some 10.8 full
# frames): a client sends a window's worth back to back, and when the IOP had not drained it, SMAP wrote new frames
# over ones not yet read (12 segments: a file got another part of itself at a buffer's start, now and then)
ifneq ($(PS2_OFFLOAD),)
PS2IP_NM_TCP_WND ?= 14600
else
PS2IP_NM_TCP_WND ?= 65535
endif
PS2IP_NM_POOL ?= 64
# where the IOP's bulk sends spend their time, in the trace log (reading the clock costs the IOP some 10% of a send)
PS2_PROF ?=
# the IOP modules on ps2-smbd's data path (ps2ips, ps2ip-nm, smap, dev9) built with these instead of ps2sdk's -Os:
# -O2 (helpers inlined, fewer calls) uploaded some 2-3% faster though the code is larger
PS2_IOP_OPT ?= -O2
# bytes one recv()/send() RPC moves in our ps2ips.irx; with ps2sdk's own (PS2IPS_IRX=...) at most 992 (its bug)
PS2IPS_BUFF_SIZE ?= 16384
ifeq ($(origin PS2IPS_IRX),command line)
PS2RPC_IO_MAX ?= 992
else
PS2RPC_IO_MAX ?= $(PS2IPS_BUFF_SIZE)
endif
# the SMAP, netman and DEV9 drivers: ps2sdk's, or with lwIP on the IOP ours, built from the same sources as
# ps2ip-nm.irx
SMAP_IRX ?= $(PS2SDK)/iop/irx/smap.irx
NETMAN_IRX ?= $(PS2SDK)/iop/irx/netman.irx
DEV9_IRX ?= $(PS2SDK)/iop/irx/ps2dev9.irx
ATA_BD_IRX ?= $(PS2SDK)/iop/irx/ata_bd.irx
BDMFS_FATFS_IRX ?= $(PS2SDK)/iop/irx/bdmfs_fatfs.irx
ifneq ($(PS2_IOPSTACK),)
SMAP_IRX := .deps/ps2/irx/smap.irx
NETMAN_IRX := .deps/ps2/irx/netman.irx
DEV9_IRX := .deps/ps2/irx/ps2dev9.irx
ATA_BD_IRX := .deps/ps2/irx/ata_bd.irx
BDMFS_FATFS_IRX := .deps/ps2/irx/bdmfs_fatfs.irx
PS2_NET  += -DSMBD_PS2_IOP_STACK
PS2_IRX  += build/ps2/ps2ip_nm_irx.c build/ps2/ps2ips_irx.c
PS2_LIBS := .deps/ps2rpc/lib/libdcerpc.a .deps/ps2rpc/lib/libsmb2_rpc.a .deps/ps2/lib/libps2ips.a
else
PS2_LIBS := .deps/ps2/lib/libdcerpc.a .deps/ps2/lib/libsmb2.a -lnetman .deps/ps2/lib/libps2ip.a
endif

.deps/ps2/lib/libsmb2.a .deps/ps2/lib/libdcerpc.a:
	tools/build-libsmb2.sh ps2
.deps/ps2rpc/lib/libsmb2_rpc.a .deps/ps2rpc/lib/libdcerpc.a:
	PS2RPC_IO_MAX=$(PS2RPC_IO_MAX) tools/build-libsmb2.sh ps2rpc

# the TCP/IP stack with 32 TCP connections, not ps2sdk's 5, receive buffers on cache lines, and
# ps2ip_set_safe_mtu() (tools/build-ps2ip.sh, src/ps2ip_mtu.c); and the EE's side of lwIP on the IOP
PS2IP_TCP_PCBS ?= 32
.deps/ps2/lib/libps2ip.a .deps/ps2/lib/libps2ips.a .deps/ps2/irx/ps2ips.irx .deps/ps2/irx/ps2ip-nm.irx .deps/ps2/irx/smap.irx .deps/ps2/irx/netman.irx .deps/ps2/irx/ps2dev9.irx .deps/ps2/irx/ata_bd.irx .deps/ps2/irx/bdmfs_fatfs.irx &: tools/build-ps2ip.sh src/ps2ip_mtu.c $(wildcard patches/ps2sdk-*.patch)
	rm -f .deps/ps2/lib/libps2ip.a .deps/ps2/lib/libps2ips.a .deps/ps2/irx/ps2ips.irx .deps/ps2/irx/ps2ip-nm.irx .deps/ps2/irx/smap.irx .deps/ps2/irx/netman.irx .deps/ps2/irx/ps2dev9.irx .deps/ps2/irx/ata_bd.irx .deps/ps2/irx/bdmfs_fatfs.irx && PS2IP_TCP_PCBS=$(PS2IP_TCP_PCBS) PS2IPS_BUFF_SIZE=$(PS2IPS_BUFF_SIZE) PS2IP_NM_SND_SEGS=$(PS2IP_NM_SND_SEGS) PS2IP_NM_TCP_WND=$(PS2IP_NM_TCP_WND) PS2IP_NM_POOL=$(PS2IP_NM_POOL) PS2_PROF=$(PS2_PROF) PS2_IOP_OPT="$(PS2_IOP_OPT)" tools/build-ps2ip.sh

build/ps2/dev9_irx.c: $(DEV9_IRX)
	mkdir -p build/ps2 && bin2c $< $@ DEV9_irx
build/ps2/netman_irx.c: $(NETMAN_IRX)
	mkdir -p build/ps2 && bin2c $< $@ NETMAN_irx
build/ps2/smap_irx.c: $(SMAP_IRX)
	mkdir -p build/ps2 && bin2c $< $@ SMAP_irx
build/ps2/iomanx_irx.c: $(PS2SDK)/iop/irx/iomanX.irx
	mkdir -p build/ps2 && bin2c $< $@ IOMANX_irx
build/ps2/filexio_irx.c: $(PS2SDK)/iop/irx/fileXio.irx
	mkdir -p build/ps2 && bin2c $< $@ FILEXIO_irx
build/ps2/sio2man_irx.c: $(PS2SDK)/iop/irx/sio2man.irx
	mkdir -p build/ps2 && bin2c $< $@ SIO2MAN_irx
build/ps2/mcman_irx.c: $(PS2SDK)/iop/irx/mcman.irx
	mkdir -p build/ps2 && bin2c $< $@ MCMAN_irx
build/ps2/mcserv_irx.c: $(PS2SDK)/iop/irx/mcserv.irx
	mkdir -p build/ps2 && bin2c $< $@ MCSERV_irx
build/ps2/bdm_irx.c: $(PS2SDK)/iop/irx/bdm.irx
	mkdir -p build/ps2 && bin2c $< $@ BDM_irx
build/ps2/bdmfs_fatfs_irx.c: $(BDMFS_FATFS_IRX)
	mkdir -p build/ps2 && bin2c $< $@ BDMFS_FATFS_irx
build/ps2/usbd_irx.c: $(PS2SDK)/iop/irx/usbd.irx
	mkdir -p build/ps2 && bin2c $< $@ USBD_irx
build/ps2/usbmass_bd_irx.c: $(PS2SDK)/iop/irx/usbmass_bd.irx
	mkdir -p build/ps2 && bin2c $< $@ USBMASS_BD_irx
build/ps2/ata_bd_irx.c: $(ATA_BD_IRX)
	mkdir -p build/ps2 && bin2c $< $@ ATA_BD_irx
build/ps2/ps2hdd_irx.c: $(PS2SDK)/iop/irx/ps2hdd.irx
	mkdir -p build/ps2 && bin2c $< $@ PS2HDD_irx
build/ps2/ps2fs_irx.c: $(PS2SDK)/iop/irx/ps2fs.irx
	mkdir -p build/ps2 && bin2c $< $@ PS2FS_irx
build/ps2/ps2ip_nm_irx.c: $(PS2IP_NM_IRX)
	mkdir -p build/ps2 && bin2c $< $@ PS2IP_NM_irx
build/ps2/ps2ips_irx.c: $(PS2IPS_IRX)
	mkdir -p build/ps2 && bin2c $< $@ PS2IPS_irx

ps2: $(PS2_ELF)

$(PS2_ELF): $(filter .deps/%,$(PS2_LIBS)) $(PS2_SRCS) $(HDRS) $(PS2_IRX)
	mips64r5900el-ps2-elf-gcc -D_EE -G0 -O2 -Wall -std=gnu11 -DSMBD_VERSION='"$(VERSION)"' -DSMBD_HOST \
	  -DSMBD_TRACE_FILE='"mc0:/smbd.log"' -DMEMP_NUM_TCP_PCB=$(PS2IP_TCP_PCBS) $(PS2_NET) $(PS2_CFLAGS) \
	  -Isrc/ps2 -Isrc -I.deps/ps2/include -I$(PS2SDK)/ee/include -I$(PS2SDK)/common/include \
	  -T$(PS2SDK)/ee/startup/linkfile -L$(PS2SDK)/ee/lib -Wl,-zmax-page-size=128 -Wl,--wrap=stat,--wrap=lstat,--wrap=unlink,--wrap=rmdir,--wrap=rename,--wrap=open,--wrap=mkdir,--wrap=chmod,--wrap=utimes,--wrap=opendir,--wrap=readdir,--wrap=closedir -o $@ $(PS2_SRCS) $(PS2_IRX) \
	  $(PS2_LIBS) $(if $(PS2_EXEC),-lelf-loader) -lmc -lfileXio -lpatches -ldebug

DOCKER ?= docker
ps2-docker:
	$(DOCKER) run --rm -v "$(CURDIR)":/src:z -w /src ps2dev/ps2dev:latest \
	  sh -c 'apk add -q bash cmake curl make patch python3 && make ps2 PS2_IP=$(PS2_IP) PS2_GW=$(PS2_GW) PS2_NETMASK=$(PS2_NETMASK) PS2_LOGHOST=$(PS2_LOGHOST) PS2_TRACE=$(PS2_TRACE) PS2_NOSIGN=$(PS2_NOSIGN) PS2_LOGFILE=$(PS2_LOGFILE) PS2_IOPSTACK=$(PS2_IOPSTACK) PS2_NOHDD=$(PS2_NOHDD) PS2_EXEC=$(PS2_EXEC) PS2_OFFLOAD=$(PS2_OFFLOAD) PS2_PROF=$(PS2_PROF) PS2_IOP_OPT="$(PS2_IOP_OPT)" $(if $(filter command line,$(origin PS2IPS_IRX)),PS2IPS_IRX=$(PS2IPS_IRX)) PS2IPS_BUFF_SIZE=$(PS2IPS_BUFF_SIZE) PS2IP_NM_SND_SEGS=$(PS2IP_NM_SND_SEGS) PS2IP_NM_TCP_WND=$(PS2IP_NM_TCP_WND) PS2IP_NM_POOL=$(PS2IP_NM_POOL) $(if $(filter command line,$(origin PS2IP_NM_IRX)),PS2IP_NM_IRX=$(PS2IP_NM_IRX)) PS2_CFLAGS="$(PS2_CFLAGS)"'

deploy: $(ELF)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

clean:
	rm -f $(ELF) ps5-smbd-host $(PS2_ELF) $(PS2_IRX)

.PHONY: all require-sdk host ps2 ps2-docker deploy clean

> **Fat PS2, hard drive (`ata0`), wired 100 Mbit Ethernet:** ISO images copy to the hard drive at about
> 11.3 MB/s from clients that keep several writes in flight (the line's limit is about 11.8 MB/s). A
> single-threaded copy is close behind: `cp` of Killer 7 (USA), 3.0 GB, from a NAS to `ata0:/DVD/` over a
> Linux SMB mount took 4 min 42 s (10.65 MB/s). Reads from the hard drive are slower, about 6.7 MB/s.

## How?

From about 0.5 MB/s to about 11.3 MB/s for uploads to the fat PS2's hard drive. The longer story, with
the numbers behind each step: [Fileserver from 500 kB/s to 10 MB/s: lessons learned and crimes
committed](https://claude.ai/artifact/45eXYhjvob8URne4RUhuiQ).

- **TCP/IP on the IOP:** lwIP runs on the IOP and SMB2 READ/WRITE are handled there. The EE only sees
  control PDUs, so file data never crosses SIF.
- **Bypass lwIP:** data is read and written straight out of SMAP's buffers. lwIP's connection state is
  adjusted so it can take over when control passes back.
- **Bypass the filesystem:** data is written straight to the ATA device through a non-blocking,
  event-driven API, into clusters reserved in memory. The exFAT structures are fixed up when the file is
  closed.
- **No threads, no interrupts:** a single-threaded, non-blocking event loop drives RX → HDD and
  HDD → TX as fast as possible.
- **Steer the client with the window (SMB2 WRITEs):** the advertised window is managed in step with
  SMAP's buffers, so they are always partly filled, never full and never empty: at most 10 segments
  (SMAP's 16 KB), an ACK every 2 segments copied out, a peek window at each WRITE boundary, WRITEs
  answered once their data is queued.
- **Steer the client's segments with the window too:** the advertised window's edge is placed so that the
  client cuts its segments where the next WRITE's data will start well aligned in the frames that follow
  (the window held 2 bytes short; at a WRITE's end, a peek window up to the next WRITE's headers plus 2
  bytes). Each frame then comes out of SMAP in one DMA with its payload landing aligned where the drive
  wants it, and only the odd misaligned buffer is moved into line by the EE.
- **No TCP checksums on receive:** received data is not summed; the Ethernet CRC is trusted.
- **Precomputed checksums for reads:** for a large file that does not change (an ISO), the TCP sum of
  each chunk is computed once into a table. READ frames are then sent straight from where the data lies,
  with no copy and no checksum pass, while a reader thread reads ahead.
- **Allocate before the data comes:** the file is grown ahead of the receive, never during it
  (allocating mid-transfer stalled the receive long enough for SMAP's buffer to overrun).
- **IOP CPU:** direct SMAP DMA, headers checked as 32-bit words, `-O2` instead of ps2sdk's `-Os`, a
  hand-written receive loop (`rxfast.S`).

> **PS2: put a `ps2-smbd.cfg` next to `ps2-smbd.elf`** (in the same folder, on the USB drive, memory card or
> hard drive it is started from) to set the console's address and the login:
>
> ```
> # ps2-smbd.cfg
> IP = 192.168.1.50          # or: IP = dhcp
> NETMASK = 255.255.255.0
> GW = 192.168.1.1
> USERNAME = ps2
> PASSWORD = ps2
> ```
>
> Lines of `KEY = value`, `#` for comments; a setting left out keeps the built-in value. Without the file
> (or without `IP`), the address is the one compiled in with `make ps2 PS2_IP=192.168.1.50 PS2_GW=192.168.1.1
> [PS2_NETMASK=...]` (`make ps2-docker ...` in the ps2dev container), and without that the PS2 asks for one by
> DHCP, as the GitHub Actions artifact does; the login is `ps2` / `ps2`. The screen shows at start which file
> was read, any line it did not understand, the address and the login (a password from the file is not shown).

The [ps2 fork](https://github.com/sahlberg/ps5-smbd/tree/ps2) contains a port to the PS2 EE.
The [ps3 fork](https://github.com/sahlberg/ps5-smbd/tree/ps3) contains a port to the PS3.

## PS2

The two memory cards are exported as shares named `mc0` and `mc1`: `\\<ip>\mc0` and `\\<ip>\mc1`.
FAT/exFAT USB drives are `usb0` and `usb1` (numbered in the order they are found, not by port). On a fat
PS2 the hard drive is there too: APA as `hdd0` (and `hdd1`), each PFS partition a folder, or FAT/exFAT as
`ata0` (and `ata1`); they are left out when there is no such drive, as on a slim. `\\<ip>` alone lists
the shares (srvsvc).
Username `ps2`, password `ps2`.

Tested on a PS2 slim: the memory cards and a USB drive, from the Linux kernel client and libsmb2's tools.
On a fat PS2 the hard drive has been tried as `ata0` (exFAT); `hdd0` (APA/PFS) has not been tried on a
console yet.

Build options besides the address:

- `PS2_IOPSTACK=1`: TCP/IP (lwIP) on the IOP instead of the EE, about twice as fast: on a PS2 slim, reads
  of about 1.8-1.9 MB/s against 0.87 MB/s, uploads of about 1.2 MB/s (network only: a `smbd-null*` file,
  SMB unsigned, wired PS2). The
  IOP modules (lwIP, its RPC server, the network adapter's driver, netman and DEV9) are built from ps2sdk's source
  with fixes that are not in ps2sdk yet (`patches/ps2sdk-*.patch`, ps2sdk PRs #982, #983, #984) and larger
  buffers.
- `PS2_OFFLOAD=1` (with `PS2_IOPSTACK=1`, in development): plain unsigned SMB2 READs are answered on the IOP,
  without the EE. Reads of a `smbd-null*` file reach about 10.9 MB/s from a PS2 slim (wired, against about
  11.9 MB/s that 100 Mbit/s carries): the IOP sends its own TCP segments straight to the network adapter
  (`patches/ps2sdk-zgbulk-ps2ip-nm.patch`, `patches/ps2sdk-smap-ztxdirect.patch`). Files opened read-only are
  read ahead on the IOP while their data goes out (a PS2 slim's USB 1.1 drive: about 760 kB/s, from 570); on
  the hard drive too, whose DMA shares DEV9's channel with the adapter's (`patches/ps2sdk-dev9-dmalock.patch`;
  tried in PCSX2 so far, not on a fat PS2). WRITEs to files open for writing are taken on the IOP too: their
  data goes into the same buffers and a writer thread writes it, each WRITE answered once its data is written
  (null uploads from a wired client: about 10.5 MB/s, from 1.2): the IOP takes their frames from the network
  adapter itself and acknowledges them, past lwIP, the window set by its free buffers. Otherwise the TCP receive
  window is 12 segments, what the adapter's receive buffer holds. Made for one client on one connection:
  one IOP thread answers the READs of all connections, so while it waits for a slow drive the others wait too.
  On the fat PS2's hard drive (exFAT `ata0`) the sending drives the drive itself between frames, without
  waiting (`patches/ps2sdk-atad-nb.patch`): about 5.3 MB/s, and about 8.3 MB/s for a large file that has a table
  of its segments' checksums. The table (`.NAME.smbdsum` beside the file, hidden from listings) is made in the
  background once no file is open, for files of 32 MiB or more on `ata0` that are read or written (DVD images);
  the IOP then sends their data without summing it. Writing to the file drops its table, and closing it makes
  a new one; renaming or deleting the file renames or deletes its table. Uploads to the hard drive: about 10 MB/s
  (wired client, 1 MiB WRITEs), the file's clusters reserved in memory on exFAT (a free run found in the bitmap,
  attached to the file when it is closed or flushed: nothing changes on the drive till then) and its sectors
  written past FatFs, by a writer driven as events from the network receive's loop between frames (one thread
  working, no sleeps, no SMAP interrupts meanwhile), the data moved into line for the drive's DMA by the EE when it must (a TCP payload lies at 2 mod 4 in its
  frame; a window 2 bytes short at each WRITE's end makes the client's segments carry the data lined up). WRITEs are answered
  once the IOP has their data (write-back): a write that fails afterwards is told with the file's next WRITE, FLUSH
  or CLOSE, which wait for the file's data to be written, as READs of it do; the
  FAT/exFAT driver (bdmfs_fatfs) is built from ps2sdk's source with ioctls for that
  (`patches/ps2sdk-bdmfs-sizeops.patch`), which also give SET_INFO's end of file (truncating or extending a file).
- `PS2_EXEC=1` (testing): a new build can be started from the network. Upload it to a share as
  `smbd-exec-NAME.elf` and read it, or log in as user `smbd-exec-NAME`; user `smbd-reload` starts
  `usb0:/ps2-smbd.elf`. No password is asked, so leave it out of a build for everyday use. (With
  `PS2_OFFLOAD`, the IOP's read-ahead buffers are freed first: the loader needs the IOP's memory.)
- Files named `smbd-null*` read back as zeros and drop what is written to them, without using the drive,
  to time the network alone in either direction. A file named `smbd-memlog*` (64 KiB, say) reads back as the
  newest part of the log, which is also kept in memory. With `PS2_OFFLOAD`, writing a file named `smbd-bench*`
  starts a test of the drive it is on, on the IOP without the network (a 64 MiB file in its folder written and
  read in 32, 128 and 256 KiB requests, and what a thread switch and the like cost; `smbd-bench-nb*` also reads it
  through its sectors with the ATA driver's non-blocking steps, leaving a trail in `usb0:/smbd-bench-log.txt`);
  reading the file (1 KiB or more) gives the results.
- `PS2_PROF=1` (with `PS2_OFFLOAD`): where the IOP's sending of a READ spends its time, in the trace log after
  each file (reading the clock costs the IOP some of that time).
- `PS2_NOHDD=1` leaves out the hard drive's drivers (in PCSX2 without a drive image they wait a minute),
  `PS2_LOGFILE=usb0:/smbd-log.txt` writes the log to a file.

Signing is offered, not required: a client that does not ask for it gets an unsigned session, which is much
faster on the PS2 (signing a 1 MB read takes the EE about a second).

<p align="center"><img src="docs/media/logo.png" width="520" alt="ps5-smbd, SMB server payload"></p>

# ps5-smbd

The PS5's `/data` and `/mnt` as Windows shares, from a payload: `\\<console>\data` and `\\<console>\mnt`,
user `ps5`, password `ps5`, read and write.

<img src="docs/media/explorer.png" width="523" alt="The console as PS5-832 in Explorer's Network view, its data share open on /data/homebrew">

Built on [libsmb2](https://github.com/sahlberg/libsmb2)'s SMB2/3 server, pinned to one commit of master and
patched (`patches/`), with the file system behind it in `src/fs.c`.

**Anyone on your network who knows the login can change or delete anything under `/data` and `/mnt`**:
saves, payload settings, passwords other apps keep there.

## Using it

1. Load `ps5-smbd.elf` like any payload (elfldr on port 9021: `nc -w 5 <ps5-ip> 9021 < ps5-smbd.elf`,
   or your payload manager). It shows up as `ps5-smbd.elf` in the console's process list.
2. In Windows, any of:
   - the console in Explorer's **Network** view (WS-Discovery);
   - `\\<console name>` in Explorer, the name as set in Settings > System (for example `\\PS5-832`);
   - `\\<ps5-ip>`, which lists the shares;
   - `net use Z: \\<console name>\data /user:ps5 ps5`.

   Log in as `ps5` / `ps5`.

Each drive the console mounts under `/mnt` (the extended storage `ext0`/`ext1`, a USB drive in `usb0` to `usb7`)
is also a share of its own, next to `data` and `mnt`: `\\<console>\ext1`. Copy to a drive through its own share:
Windows asks a share's root for the free space, and under `\\<console>\mnt\ext1` that root is `/mnt`, not the
drive, so a copy there can be refused for want of room. A USB drive plugged in later shows up at the next
connection.

The console answers its name over NetBIOS (UDP 137), LLMNR (UDP 5355) and mDNS (`<name>.local`, UDP 5353),
and announces itself over WS-Discovery (UDP 3702, metadata on TCP 5357). A port that is taken is skipped with
a line in the log; SMB on port 445 runs regardless.

SMB 3.0 to 3.1.1, signed (Windows 11 requires signing and refuses guest logons, hence the login).

## If Windows cannot connect

What ps5-smbd speaks, and what it does not:

| | |
| --- | --- |
| SMB versions | 3.0, 3.0.2 and 3.1.1. Not SMB1 or 2.x. |
| Login | NTLM, user `ps5`, password `ps5`. No guest access, no Kerberos. |
| Signing | Yes (AES-CMAC). |
| Encryption | No. |

Go through these in order:

1. **Is the payload running?** In PowerShell: `Test-NetConnection <ps5-ip> -Port 445`. It must report `TcpTestSucceeded : True`.
2. **Get a clearer error than Explorer's.** In a Command Prompt, run `net use * \\<ps5-ip>\data /user:ps5 ps5`. The number after "System error" tells you more than Explorer does.
3. **Check the SMB settings of your PC.** In PowerShell:
   ```
   Get-SmbClientConfiguration | Select RequireEncryption, Smb2DialectMin, BlockNTLM, RequireSecuritySignature
   ```
   - `RequireEncryption` must be False, because ps5-smbd does not encrypt. With it on, the connection more likely hangs than shows an error. Fix: `Set-SmbClientConfiguration -RequireEncryption $false`.
   - `BlockNTLM` must be False, because ps5-smbd logs in with NTLM. Fix: `Set-SmbClientConfiguration -BlockNTLM $false`.
   - `Smb2DialectMin` may be up to SMB311.
   - `RequireSecuritySignature`: leave it True, the Windows 11 default. When the PC does not require signing, ps5-smbd 0.2.0 and older answered one step of the connection (the negotiate check) unsigned. Windows refuses such an answer, seen as "Invalid signature" (2148073478); error 1208 may be the same thing. From 0.3.0 that answer is always signed.
4. **Clear credentials Windows remembers.** Windows keeps one login per server. Run `net use \\<ps5-ip>\data /delete` (and the same for any other share of the console you have connected), and look at `cmdkey /list` for an old entry for the console's IP or name.
5. **Still stuck? Make a trace.**
   - Create an empty file `/data/ps5-smbd/trace` on the console.
   - Restart the payload, try once, and look in `/data/ps5-smbd/smbd.log`.
   - Remove the `trace` file afterwards, because the trace writes a line for every request.

Errors you may see from `net use`:

| Error | Meaning |
| --- | --- |
| 53 (network path not found) | The PC does not reach port 445 on the console. Check that the payload runs, the IP is right, and nothing in between blocks it. |
| 86, 1326 | Wrong user or password. Use `ps5` / `ps5`. |
| 1219 | Windows already has a connection to the console with other credentials. See step 4. |
| 2148073478 | "Invalid signature": Windows refused part of the server's answer. See step 3. |
| 1208 | A general "extended error". Go through step 3; if that does not help, make a trace (step 5). |

## Logs

- The payload's output goes to the kernel log (klogsrv shows it).
- A crash leaves one line in `/data/ps5-smbd/smbd.log`: `CRASH signal N at ...: rip main+OFFSET`. Look the
  offset up with `nm` on the same build. A stop by a signal (`stopped by signal N`) or a server loop that
  returns leaves a line too; a kill -9 cannot.
- For a full trace of every request, create the file `/data/ps5-smbd/trace` and restart the payload; the
  trace goes to `/data/ps5-smbd/smbd.log`. Remove the file again afterwards: the trace writes a line for
  every request to the SSD.

## Building

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make            # ps5-smbd.elf (fetches, patches and builds libsmb2 and libdcerpc on the first run)
make host       # the same server on this computer, port 4450, sharing build/data and build/mnt
```

`tools/build-libsmb2.sh` fetches libsmb2's archive of the pinned commit (checked by sha256), applies
`patches/libsmb2-*.patch` and builds both libraries into `.deps/`. To rebuild them after changing a patch,
remove `.deps/ps5/lib/libsmb2.a` (or `.deps/host/...`) first.

The tests in `tests/` are libsmb2 clients run against `make host`:

- `client.c`: write, read, rename, list, delete;
- `shares.c`: the share list, and a drive under mnt as a share of its own;
- `notify.c`: change notify and cancel;
- `preauth.c`: raw requests out of turn: before a login (a cancel, a tree connect, a create first) they drop that client, not the server; after a login, a session setup for a session the connection does not have is answered USER_SESSION_DELETED and the first session goes on, and one for a new session takes the first one's place, whose requests then get USER_SESSION_DELETED;
- `cmac.c`: the signing's AES-CMAC against RFC 4493 and the portable code, over whole messages and in pieces, and its speed;
- `review.c`: what the code review found (pipe rename, failed compounds, wildcards, names that are not UTF-8, unknown set-info classes, FileAllInformation's name).

Libsmb2 itself has to be built with `-fsanitize=address` too for ASan to see its side of a bug.

## License

ps5-smbd's own code is under the GNU General Public License v3.0, see [LICENSE](LICENSE).

The payload links statically with:

- **libsmb2**: LGPL-2.1-or-later ([notice](third_party/libsmb2-COPYING),
  [text](third_party/libsmb2-LICENCE-LGPL-2.1.txt)). The patches in `patches/` are changes to libsmb2 and fall
  under its licence. To build the payload with your own libsmb2, change the commit in
  `tools/build-libsmb2.sh` or add a patch, and run `make`.
- **libdcerpc** from the same tree: BSD-2-Clause, Copyright (C) 2018 Ronnie Sahlberg
  ([notice](third_party/libdcerpc-COPYING)).

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h> /* libsmb2's headers use time_t without it */

#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
#include <smb2/libsmb2-raw.h>

#ifdef _EE
#define SMBD_USER     "ps2"
#define SMBD_PASSWORD "ps2"
#else
#define SMBD_USER     "ps5"
#define SMBD_PASSWORD "ps5"
#endif
/* the login (main.c): SMBD_USER and SMBD_PASSWORD, or on a PS2 USERNAME and PASSWORD in ps2-smbd.cfg (ps2.c) */
extern char smbd_user[64], smbd_password[64];

/* The shares (shares.c): name, folder. data and mnt come first; after them each drive under mnt that is
   mounted, added when first seen and kept (an index stays valid), so check share_available(). IPC$ is
   answered too (clients always ask for it), but holds nothing. */
#define SMBD_MAX_SHARES 16
struct share {
	char name[16];
	char root[256];
};

extern struct share smbd_shares[SMBD_MAX_SHARES];
extern int smbd_share_count;
void shares_refresh(void);
void shares_add(const char *name, const char *root); /* the PS2's, at start */
unsigned long ps2_heap_largest_kb(void); /* the PS2's largest free block (src/ps2.c) */
#ifdef SMBD_PS2_LOGHOST
void ps2_log_udp(const char *line); /* the PS2's log to SMBD_PS2_LOGHOST, UDP port 5140 (src/ps2.c) */
#endif
#ifdef SMBD_PS2_EXEC
void ps2_exec(const char *path); /* runs the ELF at path instead of this one; returns only if it cannot */
#endif
#ifdef _EE
/* a file made size bytes long (SET_INFO's end of file): on the IOP's FAT/exFAT by our bdmfs_fatfs' ioctl (the EE's
   ftruncate() cannot), else ftruncate(); 0, or -1 with errno (src/ps2.c) */
int ps2_ftruncate(int fd, uint64_t size);
/* the log kept in memory: len bytes from offset, oldest first (src/main.c); a file named smbd-memlog* */
void smbd_memlog_read(unsigned char *buf, size_t len, unsigned long long offset);
#endif
#ifdef SMBD_PS2_OFFLOAD
void ps2_offload_connection(int fd); /* the IOP reads this client's SMB2 stream (src/ps2.c) */
/* READs of an open file answered by the IOP: the connection's socket, the FileId, the session and tree, the
   file's descriptor (-1: zeros, an smbd-null file), and its path when it is open read-only (the IOP may read it
   ahead itself; NULL: not), and whether it is open for writing (the IOP then takes its WRITEs too). 0, or -1
   when the IOP does not take it. */
int ps2_offload_register(int sock, const uint8_t file_id[16], uint64_t session_id, uint32_t tree_id, int fd,
                         const char *path, int writable);
void ps2_offload_unregister(int sock, const uint8_t file_id[16]); /* before the file is closed */
/* a writable file the IOP writes past FatFs (FatFs' size runs ahead meanwhile): its size as written, 0 with
   *size, or -1 when the IOP does not keep one; made size bytes long: 0, -1 not the IOP's (truncate it as usual),
   -2 failed */
int ps2_offload_size(int sock, const uint8_t file_id[16], uint64_t *size);
int ps2_offload_setsize(int sock, const uint8_t file_id[16], uint64_t size);
/* a writable file's WRITEs written by the IOP: the NT status of one that failed after it was answered (the IOP
   answers WRITEs once it has their data), cleared; 0 none */
uint32_t ps2_offload_write_error(int sock, const uint8_t file_id[16]);
/* the drive test in the folder of path, on the IOP (a file named smbd-bench* opened for writing); its results
   as text, len bytes from offset, padded with spaces */
void ps2_bench_start(const char *path);
void ps2_bench_text(unsigned char *buf, size_t len, unsigned long long offset);
/* A large file's table of segment sums (.NAME.smbdsum beside it, made in the background when no file is open on
   the IOP): the IOP sends the file's READs without summing their data. Its name hidden from listings; dropped
   when the file is opened for writing or deleted, renamed with it; wanted again after a write. */
int ps2_sums_hidden(const char *name);
void ps2_sums_drop(const char *path);
void ps2_sums_renamed(const char *from, const char *to);
void ps2_sums_want(const char *path);
#endif
int share_available(int index);
/* 1 and the device a share's folder is on, or 0 when the share is not there now (a device may be 0) */
int share_device(int index, unsigned long long *device);
int share_find(const char *name); /* an available share's index, or -1 */

/* The request handlers, on the console's own file system (fs.c). */
extern struct smb2_server_request_handlers smbd_handlers;

extern int smbd_trace;

/* The console's name on the network (names.c): NetBIOS form, also the SMB and srvsvc server name. */
extern char smbd_name[16];
void names_set(const char *console_name);
const char *names_label(void);
void names_start(void);
struct in_addr;
int names_address(struct in_addr peer, struct in_addr *out);

/* WS-Discovery (wsd.c): the console in Windows' Network view. */
void wsd_start(void);

/* The srvsvc pipe on IPC$ (rpc.c), which lists the shares. */
int rpc_init(void);
int rpc_is_pipe(const char *name);
void *rpc_pipe_open(void);
void rpc_pipe_close(void *pipe);
int rpc_pipe_write(void *pipe, const uint8_t *buf, size_t len);
size_t rpc_pipe_read(void *pipe, uint8_t *buf, size_t max, int *more);

void smbd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef _EE
/* The PS2 (ps2.c): IOP modules, memory cards and the network up; < 0 if there is no network. */
int ps2_init(const char *self); /* self: the ELF's path (argv[0]): ps2-smbd.cfg is read from its folder */
#endif

/* The PS2 (EE) side of the server: the IOP modules, the network up by DHCP, and what the PS2's C library
   lacks. The shares are named after their devices: the memory cards (\\<ip>\mc0, \mc1), the USB drives
   (\usb0, \usb1) and, on a fat PS2, the hard drive: APA as \hdd0 (and \hdd1), its PFS partitions the
   folders, or FAT/exFAT as \ata0 (and \ata1). The hard drive's shares are there only when the drive is;
   a slim has none. srvsvc lists them (src/rpc.c); no discovery. */

/* fileXio directly, for what POSIX has no call for: mounting PFS, the drive's devctls, its partition list */
#define NEWLIB_PORT_AWARE

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <dirent.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdarg.h>
#include <time.h>

#include <kernel.h>
#include <debug.h>
#include <iopcontrol.h>
#include <iopheap.h>
#include <loadfile.h>
#include <sbv_patches.h>
#include <sifrpc.h>
#include <sifcmd.h>
#include <libmc.h>
#ifdef SMBD_PS2_IOP_STACK
/* lwIP on the IOP (make ps2 PS2_IOPSTACK=1): the sockets are RPCs to ps2ips.irx, which runs ps2ip-nm.irx's
   lwIP next to SMAP; libsmb2 is built with PS2RPC. ps2ip_getconfig() and ps2ip_setconfig() reach it
   through the C library (sys/socket.h). */
#include <ps2ips.h>
#include <tcpip.h>
#else
#include <netman.h>
#include <ps2ip.h>
#endif
#include <ps2sdkapi.h>
#include <fileXio_rpc.h>
#include <io_common.h>
#include <hdd-ioctl.h>

#include "smbd.h"
#include "sys/statvfs.h"

/* the IOP modules, embedded (Makefile: bin2c) */
#define IRX(name) extern unsigned char name##_irx[]; extern unsigned int size_##name##_irx
IRX(IOMANX);
IRX(FILEXIO);
IRX(SIO2MAN);
IRX(MCMAN);
IRX(MCSERV);
IRX(BDM);
IRX(BDMFS_FATFS);
IRX(USBD);
IRX(USBMASS_BD);
IRX(ATA_BD);
IRX(PS2HDD);
IRX(PS2FS);
#ifdef SMBD_PS2_IOP_STACK
IRX(PS2IP_NM);
IRX(PS2IPS);
#endif
#undef IRX
extern unsigned char DEV9_irx[];
extern unsigned int size_DEV9_irx;
extern unsigned char NETMAN_irx[];
extern unsigned int size_NETMAN_irx;
extern unsigned char SMAP_irx[];
extern unsigned int size_SMAP_irx;

static int have_ata; /* ata_bd stayed: a fat PS2 */

static void wake(s32 alarm_id, u16 time, void *common)
{
	(void)alarm_id;
	(void)time;
	iWakeupThread(*(int *)common);
}

static void sleep_1s(void)
{
	int thread = GetThreadId();

	SetAlarm(1000 * 16, wake, &thread);
	SleepThread();
}

/* Polls check() once a second for up to 30 seconds. */
static int wait_for(int (*check)(void))
{
	int thread = GetThreadId();

	for (int i = 0; !check(); i++) {
		if (i >= 30)
			return -1;
		SetAlarm(1000 * 16, wake, &thread);
		SleepThread();
	}
	return 0;
}

#ifndef SMBD_PS2_IOP_STACK
static int link_up(void)
{
	return NetManIoctl(NETMAN_NETIF_IOCTL_GET_LINK_STATUS, NULL, 0, NULL, 0) == NETMAN_NETIF_ETH_LINK_STATE_UP;
}
#endif

static int dhcp_bound(void)
{
	t_ip_info info;

	return ps2ip_getconfig("sm0", &info) >= 0 && info.dhcp_enabled && info.dhcp_status == DHCP_STATE_BOUND;
}

static void say(const char *fmt, const char *arg)
{
	scr_printf(fmt, arg);
	printf(fmt, arg);
}

/* ---- ps2-smbd.cfg, next to the ELF: the address and the login -----------------------------------------
   Lines of KEY = value, # for comments: IP (an address, or dhcp), NETMASK, GW, USERNAME, PASSWORD. Read once
   at start, once the drives' drivers are loaded; what it does not set keeps the built-in value (make ps2
   PS2_IP=... PS2_GW=..., else DHCP; login ps2 / ps2). */
#define CONFIG_NAME "ps2-smbd.cfg"

#ifdef SMBD_PS2_IP
static char net_ip[16] = SMBD_PS2_IP, net_mask[16] = SMBD_PS2_NETMASK, net_gw[16] = SMBD_PS2_GW;
#else
static char net_ip[16] = "", net_mask[16] = "255.255.255.0", net_gw[16] = "0.0.0.0"; /* no address: DHCP */
#endif
static int config_password; /* the password is the file's: not shown on the screen */

static int valid_ip(const char *s)
{
	unsigned int a, b, c, d;
	char extra;

	return sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 && a < 256 && b < 256 && c < 256 && d < 256;
}

static char *trim(char *s)
{
	char *e;

	while (*s == ' ' || *s == '\t')
		s++;
	e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
		*--e = 0;
	return s;
}

/* the file in the ELF's folder, and that folder: "mass:/x.elf" gives "mass:/ps2-smbd.cfg"; a hard drive
   partition as launchers name it, "hdd0:PART:pfs:/APPS/x.elf", as the server's paths do, "hdd0:/PART/APPS/..."
   (open() mounts it) */
static int config_name(const char *self, char *out, size_t size, char *dir, size_t dir_size)
{
	const char *pfs, *cut;

	if (self == NULL || *self == 0)
		return -1;
	if (!strncmp(self, "hdd", 3) && self[4] == ':' && (pfs = strstr(self, ":pfs:")) != NULL && pfs > self + 5) {
		const char *part = self + 5, *rest = pfs + 5, *slash = strrchr(rest, '/');
		int plen = (int)(pfs - part), dlen = slash ? (int)(slash - rest) : 0;

		while (dlen > 0 && *rest == '/') {
			rest++;
			dlen--;
		}
		snprintf(dir, dir_size, "%.5s/%.*s%s%.*s", self, plen, part, dlen ? "/" : "", dlen, rest);
	} else {
		cut = strrchr(self, '/');
		if (cut == NULL && (cut = strchr(self, ':')) == NULL)
			return -1;
		snprintf(dir, dir_size, "%.*s", (int)(cut - self + 1), self);
	}
	snprintf(out, size, "%s%s%s", dir, dir[strlen(dir) - 1] == '/' || dir[strlen(dir) - 1] == ':' ? "" : "/",
	         CONFIG_NAME);
	return 0;
}

static void config_load(const char *self)
{
	char path[192], dir[176], buf[2048], line[128], *p, *next;
	struct stat st;
	int fd, n, tries, lineno = 0;

	if (config_name(self, path, sizeof(path), dir, sizeof(dir)) < 0) {
		say("%s\n", "no " CONFIG_NAME ": the ELF's folder is not known");
		return;
	}
	/* a USB drive is mounted a moment after its driver is loaded: its folder waited for */
	if (!strncmp(dir, "mass", 4) || !strncmp(dir, "usb", 3))
		for (tries = 0; stat(dir, &st) < 0 && tries < 10; tries++)
			sleep_1s();
	if ((fd = open(path, O_RDONLY)) < 0) {
		say("no %s: built-in settings\n", path);
		return;
	}
	n = (int)read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 0) {
		say("%s could not be read\n", path);
		return;
	}
	buf[n] = 0;
	say("settings from %s\n", path);
	for (p = buf; p != NULL && *p; p = next) {
		char *key, *value, *eq;

		lineno++;
		next = strchr(p, '\n');
		if (next != NULL)
			*next++ = 0;
		if ((eq = strchr(p, '#')) != NULL)
			*eq = 0;
		key = trim(p);
		if (*key == 0)
			continue;
		if ((eq = strchr(key, '=')) == NULL) {
			snprintf(line, sizeof(line), "line %d: no '=' (KEY = value)", lineno);
			say("%s\n", line);
			continue;
		}
		*eq = 0;
		value = trim(eq + 1);
		key = trim(key);
		if (!strcasecmp(key, "IP") && !strcasecmp(value, "dhcp")) {
			net_ip[0] = 0;
		} else if (!strcasecmp(key, "IP") || !strcasecmp(key, "NETMASK") || !strcasecmp(key, "GW") ||
		           !strcasecmp(key, "GATEWAY")) {
			char *to = !strcasecmp(key, "IP") ? net_ip : !strcasecmp(key, "NETMASK") ? net_mask : net_gw;

			if (!valid_ip(value)) {
				snprintf(line, sizeof(line), "line %d: %s: not an address: %.40s", lineno, key, value);
				say("%s\n", line);
				continue;
			}
			snprintf(to, 16, "%s", value);
		} else if (!strcasecmp(key, "USERNAME") || !strcasecmp(key, "USER") || !strcasecmp(key, "PASSWORD")) {
			int is_user = strcasecmp(key, "PASSWORD") != 0;

			if (*value == 0 || strlen(value) >= sizeof(smbd_user)) {
				snprintf(line, sizeof(line), "line %d: %s: empty or too long", lineno, key);
				say("%s\n", line);
				continue;
			}
			snprintf(is_user ? smbd_user : smbd_password, sizeof(smbd_user), "%s", value);
			if (!is_user)
				config_password = 1;
		} else {
			snprintf(line, sizeof(line), "line %d: unknown setting %.40s", lineno, key);
			say("%s\n", line);
		}
	}
}

/* A fixed address (IP in ps2-smbd.cfg, or make ps2 PS2_IP=a.b.c.d PS2_GW=...), or DHCP when none is given.
   PCSX2's DEV9 sends the PS2's frames out of a host interface with pcap, so the host's own DHCP server on it
   never sees them. */
#ifdef SMBD_PS2_LOGHOST
/* "a.b.c.d" as an address in network order (for a sockaddr_in) */
static uint32_t dotted_net(const char *text)
{
	unsigned int a = 0, b = 0, c = 0, d = 0;

	sscanf(text, "%u.%u.%u.%u", &a, &b, &c, &d);
	return (uint32_t)(a & 255) | (uint32_t)(b & 255) << 8 | (uint32_t)(c & 255) << 16 | (uint32_t)(d & 255) << 24;
}
#endif

#ifndef SMBD_PS2_IOP_STACK
static void dotted(const char *text, struct ip4_addr *out)
{
	unsigned int a = 0, b = 0, c = 0, d = 0;

	sscanf(text, "%u.%u.%u.%u", &a, &b, &c, &d);
	IP4_ADDR(out, a, b, c, d);
}

static int static_address(struct ip4_addr *ip, struct ip4_addr *mask, struct ip4_addr *gw)
{
	if (net_ip[0] == 0)
		return 0;
	dotted(net_ip, ip);
	dotted(net_mask, mask);
	dotted(net_gw, gw);
	return 1;
}
#endif

/* The shares besides the memory cards: the USB drives always, as one may be plugged in later; the hard
   drive's only when it is there. BDM mounts a drive's FAT/exFAT from a thread of its own, so ata0: may take
   a moment after ata_bd. */
static void add_shares(void)
{
	char name[8], root[8];

	shares_add("usb0", "usb0:/");
	shares_add("usb1", "usb1:/");
	if (!have_ata)
		return;
	for (int unit = 0; unit < 2; unit++) {
		snprintf(root, sizeof(root), "hdd%d:", unit);
		if (fileXioDevctl(root, HDIOC_STATUS, NULL, 0, NULL, 0) == 0) { /* APA, formatted and well */
			snprintf(name, sizeof(name), "hdd%d", unit);
			snprintf(root, sizeof(root), "hdd%d:/", unit);
			shares_add(name, root);
		}
	}
	for (int unit = 0; unit < 2; unit++) {
		int fd = -1;

		snprintf(root, sizeof(root), "ata%d:/", unit);
		for (int i = 0; i < (unit ? 1 : 3) && (fd = fileXioDopen(root)) < 0; i++)
			sleep_1s();
		if (fd >= 0) {
			fileXioDclose(fd);
			snprintf(name, sizeof(name), "ata%d", unit);
			shares_add(name, root);
		}
	}
}

int ps2ip_set_safe_mtu(const char *ifname); /* in our libps2ip (src/ps2ip_mtu.c) */

int ps2_init(const char *self)
{
#ifndef SMBD_PS2_IOP_STACK
	struct ip4_addr ip, mask, gw;
#endif
	t_ip_info info;
	int fixed, mtu = -1;

	sceSifInitRpc(0);
	while (!SifIopReset("", 0))
		;
	while (!SifIopSync())
		;
	sceSifInitRpc(0);
	SifLoadFileInit();
	SifInitIopHeap();
	sbv_patch_enable_lmb();

	init_scr();
	scr_printf("\n\n\n"); /* below the top of the picture, which a TV cuts off */
	say("%s\n", "ps2-smbd, libsmb2 " SMBD_VERSION);

	/* ps2sdk's own file and memory card modules: the C library reaches the cards through fileXio */
	SifExecModuleBuffer(IOMANX_irx, size_IOMANX_irx, 0, NULL, NULL);
	SifExecModuleBuffer(FILEXIO_irx, size_FILEXIO_irx, 0, NULL, NULL);
	SifExecModuleBuffer(SIO2MAN_irx, size_SIO2MAN_irx, 0, NULL, NULL);
	SifExecModuleBuffer(MCMAN_irx, size_MCMAN_irx, 0, NULL, NULL);
	SifExecModuleBuffer(MCSERV_irx, size_MCSERV_irx, 0, NULL, NULL);
	if (mcInit(MC_TYPE_XMC) < 0)
		say("%s\n", "memory cards: mcInit failed");

	/* FAT and exFAT drives through the block device manager: the USB drives as usb0: and usb1:, numbered in
	   the order they are found rather than by port */
	SifExecModuleBuffer(BDM_irx, size_BDM_irx, 0, NULL, NULL);
	SifExecModuleBuffer(BDMFS_FATFS_irx, size_BDMFS_FATFS_irx, 0, NULL, NULL);
	SifExecModuleBuffer(USBD_irx, size_USBD_irx, 0, NULL, NULL);
	SifExecModuleBuffer(USBMASS_BD_irx, size_USBMASS_BD_irx, 0, NULL, NULL);

	SifExecModuleBuffer(DEV9_irx, size_DEV9_irx, 0, NULL, NULL);
	SifExecModuleBuffer(NETMAN_irx, size_NETMAN_irx, 0, NULL, NULL);
	SifExecModuleBuffer(SMAP_irx, size_SMAP_irx, 0, NULL, NULL);
	/* a fat PS2's hard drive, on DEV9 too: FAT/exFAT as ata0: and ata1: (ata_bd, through BDM), APA as hdd0:
	   and hdd1: (ps2hdd, on ata_bd's ATA driver) with each PFS partition mounted as pfs0:..pfs3: (ps2fs).
	   On a slim, which has no ATA, ata_bd does not stay and ps2hdd, missing its ATA driver, does not load.
	   make ps2 PS2_NOHDD=1 leaves them out: in PCSX2 without a hard drive image, ata_bd waits a minute. */
#ifndef SMBD_PS2_NO_HDD
	{
		static char hdd_args[] = "-o\0" "8\0" "-n\0" "20";
		static char pfs_args[] = "-m\0" "4\0" "-o\0" "12\0" "-n\0" "40";
		int ret = -1;

		if (SifExecModuleBuffer(ATA_BD_irx, size_ATA_BD_irx, 0, NULL, &ret) >= 0 && ret >= 0) {
			have_ata = 1;
			if (SifExecModuleBuffer(PS2HDD_irx, size_PS2HDD_irx, sizeof(hdd_args), hdd_args, &ret) >= 0 && ret >= 0)
				SifExecModuleBuffer(PS2FS_irx, size_PS2FS_irx, sizeof(pfs_args), pfs_args, &ret);
		}
	}
#endif
	/* the address and the login (USB drives and the hard drive are there now) */
	config_load(self);
#ifdef SMBD_PS2_IOP_STACK
	/* lwIP on the IOP: its address as ps2ip-nm.irx's arguments (none: DHCP below), then the RPC server */
	{
		char nm_args[48];
		int nm_len, ret = -1;

		fixed = net_ip[0] != 0;
		nm_len = snprintf(nm_args, sizeof(nm_args), "%s", fixed ? net_ip : "0.0.0.0") + 1;
		nm_len += snprintf(nm_args + nm_len, sizeof(nm_args) - nm_len, "%s", fixed ? net_mask : "255.255.255.0") + 1;
		nm_len += snprintf(nm_args + nm_len, sizeof(nm_args) - nm_len, "%s", fixed ? net_gw : "0.0.0.0") + 1;
		if (SifExecModuleBuffer(PS2IP_NM_irx, size_PS2IP_NM_irx, nm_len, nm_args, &ret) < 0 || ret < 0 ||
		    SifExecModuleBuffer(PS2IPS_irx, size_PS2IPS_irx, 0, NULL, &ret) < 0 || ret < 0 || ps2ip_init() < 0) {
			say("%s\n", "lwIP on the IOP did not start");
			return -1;
		}
	}
	if (!fixed && ps2ip_getconfig("sm0", &info) >= 0) {
		info.dhcp_enabled = 1;
		ps2ip_setconfig(&info);
		say("%s\n", "waiting for a DHCP lease...");
		if (wait_for(dhcp_bound) < 0) {
			say("%s\n", "no DHCP lease");
			return -1;
		}
	}
#else
	NetManInit();

	ip4_addr_set_zero(&ip);
	ip4_addr_set_zero(&mask);
	ip4_addr_set_zero(&gw);
	fixed = static_address(&ip, &mask, &gw);
	ps2ipInit(&ip, &mask, &gw);
	if (!fixed && ps2ip_getconfig("sm0", &info) >= 0) {
		info.dhcp_enabled = 1;
		ps2ip_setconfig(&info);
	}
	say("%s\n", "waiting for the network link...");
	if (wait_for(link_up) < 0) {
		say("%s\n", "no network link");
		return -1;
	}
	if (!fixed) {
		say("%s\n", "waiting for a DHCP lease...");
		if (wait_for(dhcp_bound) < 0) {
			say("%s\n", "no DHCP lease");
			return -1;
		}
	}
	/* frames short of a cache line the IOP's DMA must not share (src/ps2ip_mtu.c, ps2sdk issue #980) */
	mtu = ps2ip_set_safe_mtu("sm0");
#endif
	ps2ip_getconfig("sm0", &info);
	{
		const unsigned char *a = (const unsigned char *)&info.ipaddr; /* network order in both stacks */
		char ip[16];

		char list[160] = "";
		size_t used = 0;

		add_shares();
		snprintf(ip, sizeof(ip), "%d.%d.%d.%d", a[0], a[1], a[2], a[3]);
		for (int i = 0; i < smbd_share_count && used < sizeof(list); i++)
			used += (size_t)snprintf(list + used, sizeof(list) - used, " \\\\%s\\%s", ip, smbd_shares[i].name);
		say("serving%s\n", list);
		if (mtu > 0 && mtu < 1500) {
			char line[48];

			snprintf(line, sizeof(line), "MTU %d (TCP MSS %d)", mtu, mtu - 40);
			say("%s\n", line);
		}
		{
			char login[160];

			snprintf(login, sizeof(login), "login %s / %s", smbd_user,
			         config_password ? "(the password in " CONFIG_NAME ")" : smbd_password);
			say("%s\n", login);
		}
	}
#ifdef SMBD_PS2_SELFTEST
	{
		void ps2_selftest(void);

		ps2_selftest();
	}
#endif
	return 0;
}

#ifdef SMBD_PS2_SELFTEST
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

/* What the C library makes of the memory card paths (make ps2 with -DSMBD_PS2_SELFTEST). */
void ps2_selftest(void)
{
	static const char *paths[] = {"mc0:", "mc0:/", "mc0:/."};
	struct stat st;
	int type = 0, free_clusters = 0, format = 0, ret = 0;

	for (int port = 0; port < 2; port++) {
		mcGetInfo(port, 0, &type, &free_clusters, &format);
		mcSync(0, NULL, &ret);
		printf("SELFTEST mcGetInfo(%d) ret %d type %d free %d format %d\n", port, ret, type, free_clusters, format);
		if (ret == -2 && type == MC_TYPE_PS2) {
			/* only in this test build: PCSX2's fresh card images are unformatted */
			mcFormat(port, 0);
			mcSync(0, NULL, &ret);
			printf("SELFTEST mcFormat(%d) = %d\n", port, ret);
		}
	}

	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		DIR *d;
		int r = stat(paths[i], &st);

		printf("SELFTEST stat(%s) = %d errno %d mode %o\n", paths[i], r, r ? errno : 0, r ? 0 : st.st_mode);
		d = opendir(paths[i]);
		printf("SELFTEST opendir(%s) = %p errno %d\n", paths[i], (void *)d, d ? 0 : errno);
		if (d) {
			struct dirent *e;
			int n = 0;

			while ((e = readdir(d)) && n++ < 8)
				printf("SELFTEST   %s\n", e->d_name);
			closedir(d);
		}
	}
	{
		int fd = open("mc0:/smbtest.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);

		printf("SELFTEST open(mc0:/smbtest.txt, w) = %d errno %d\n", fd, fd < 0 ? errno : 0);
		if (fd >= 0) {
			printf("SELFTEST write = %d\n", (int)write(fd, "hi\n", 3));
			close(fd);
			printf("SELFTEST stat after = %d\n", stat("mc0:/smbtest.txt", &st));
		}
	}
	{
		static const char *names[] = {"mc0:/x2.bin", "mc0:/smbtest.txt", "mc0:/ps2test.bin", "mc0:/win2016"};

		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			int r = stat(names[i], &st);
			int fd = open(names[i], O_RDONLY);
			char buf[8];

			printf("SELFTEST stat(%s) = %d errno %d mode %o size %ld\n", names[i], r, r ? errno : 0,
			       r ? 0 : st.st_mode, r ? 0L : (long)st.st_size);
			printf("SELFTEST   open(O_RDONLY) = %d errno %d", fd, fd < 0 ? errno : 0);
			if (fd >= 0) {
				printf(" read %d", (int)read(fd, buf, sizeof(buf)));
				close(fd);
			}
			printf("\n");
		}
		printf("SELFTEST rename(x3.bin, r3.bin) = %d errno %d\n", rename("mc0:/x3.bin", "mc0:/r3.bin"), errno);
		printf("SELFTEST rename(r3.bin, x3.bin) = %d errno %d\n", rename("mc0:/r3.bin", "mc0:/x3.bin"), errno);
		/* the empty folders the C library's unlink() left of x2.bin, q.bin and p.bin */
		printf("SELFTEST rmdir(x2.bin) = %d errno %d\n", rmdir("mc0:/x2.bin"), errno);
		printf("SELFTEST rmdir(q.bin) = %d errno %d\n", rmdir("mc0:/q.bin"), errno);
		printf("SELFTEST rmdir(p.bin) = %d errno %d\n", rmdir("mc0:/p.bin"), errno);
		{
			int fd = open("mc0:/del.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);

			if (fd >= 0) {
				write(fd, "x", 1);
				close(fd);
			}
		}
		printf("SELFTEST unlink(del.bin) = %d errno %d\n", unlink("mc0:/del.bin"), errno);
		printf("SELFTEST stat(del.bin) after = %d errno %d\n", stat("mc0:/del.bin", &st), errno);
	}
	{
		int __real_stat(const char *path, struct stat *st);
		int r = __real_stat("mc0:/nope.bin", &st);

		printf("SELFTEST real stat(missing) = %d mode %o\n", r, st.st_mode);
		r = stat("mc0:/nope.bin", &st);
		printf("SELFTEST stat(missing) = %d errno %d\n", r, r ? errno : 0);
		r = stat("mc0:/x1.bin", &st);
		printf("SELFTEST stat(x1.bin) = %d errno %d mode %o size %ld\n", r, r ? errno : 0, r ? 0 : st.st_mode, r ? 0L : (long)st.st_size);
	}
	{
		static const struct { const char *name; int flags; } opens[] = {
			{"mc0:/x1.bin", O_RDWR | O_CREAT | O_EXCL},
			{"mc0:/x2.bin", O_RDWR | O_CREAT},
			{"mc0:/x3.bin", O_WRONLY | O_CREAT | O_EXCL},
		};

		for (unsigned i = 0; i < sizeof(opens) / sizeof(opens[0]); i++) {
			int fd = open(opens[i].name, opens[i].flags, 0644);

			printf("SELFTEST open(%s, %#x) = %d errno %d\n", opens[i].name, opens[i].flags, fd, fd < 0 ? errno : 0);
			if (fd >= 0) {
				int r = fchmod(fd, 0644);

				printf("SELFTEST   fchmod = %d errno %d\n", r, r ? errno : 0);
				r = fstat(fd, &st);
				printf("SELFTEST   fstat = %d errno %d size %ld\n", r, r ? errno : 0, r ? 0L : (long)st.st_size);
				printf("SELFTEST   pwrite = %d\n", (int)pwrite(fd, "abc", 3, 0));
				close(fd);
			}
		}
	}
}
#endif

/* ---- the APA hard drive: hdd0:/PART/x is x on the PFS partition PART -------------------------------------

   The hdd0 share's folders are the drive's PFS partitions. PFS needs a partition mounted (pfsN:) before its
   files can be reached, so the server's paths, "hdd0:/PART/x", are turned into "pfsN:/x" here, PART mounted
   on first use on one of PFS_SLOTS mount points, the least recently used one given up when all are taken
   (and not in use: ps2fs refuses to unmount a partition with open files). The partitions themselves are
   folders that cannot be made, removed or renamed from here. Every C library call the server makes with a
   path comes through here (Makefile: -Wl,--wrap=...). */

#define FS_TYPE_PFS 0x0100
#define PFS_SLOTS 4

enum { HDD_NO = -1, HDD_FAILED = -2, HDD_PATH = 0, HDD_ROOT = 1, HDD_PARTITION = 2 };

static struct {
	char part[48]; /* "hdd0:PART", "" when the slot is free */
	unsigned int used;
} pfs_slots[PFS_SLOTS];
static unsigned int pfs_clock;

static int pfs_mount(const char *part)
{
	char mp[8];
	int slot = -1;

	for (int i = 0; i < PFS_SLOTS; i++) {
		if (!strcmp(pfs_slots[i].part, part)) {
			pfs_slots[i].used = ++pfs_clock;
			return i;
		}
	}
	for (int i = 0; i < PFS_SLOTS && slot < 0; i++) {
		if (!pfs_slots[i].part[0])
			slot = i;
	}
	while (slot < 0) {
		int oldest = -1;

		for (int i = 0; i < PFS_SLOTS; i++) {
			if (pfs_slots[i].part[0] && pfs_slots[i].used != 0 &&
			    (oldest < 0 || pfs_slots[i].used < pfs_slots[oldest].used))
				oldest = i;
		}
		if (oldest < 0) {
			/* all in use: let them be tried again next time */
			for (int i = 0; i < PFS_SLOTS; i++)
				pfs_slots[i].used = pfs_slots[i].used ? pfs_slots[i].used : 1;
			errno = EBUSY;
			return -1;
		}
		snprintf(mp, sizeof(mp), "pfs%d:", oldest);
		if (fileXioUmount(mp) >= 0) {
			pfs_slots[oldest].part[0] = 0;
			slot = oldest;
		} else {
			pfs_slots[oldest].used = 0; /* busy: skip it this time round */
		}
	}
	for (int i = 0; i < PFS_SLOTS; i++)
		pfs_slots[i].used = pfs_slots[i].used ? pfs_slots[i].used : 1;
	snprintf(mp, sizeof(mp), "pfs%d:", slot);
	if (fileXioMount(mp, part, FIO_MT_RDWR) < 0) {
		errno = ENOENT;
		return -1;
	}
	snprintf(pfs_slots[slot].part, sizeof(pfs_slots[slot].part), "%s", part);
	pfs_slots[slot].used = ++pfs_clock;
	return slot;
}

/* What a path is: not on the hard drive (HDD_NO), the share's root (HDD_ROOT), a partition (HDD_PARTITION,
   *part "hdd0:PART"), or a path in one (HDD_PATH: mounted, *out "pfsN:/x"; also a partition when mount is
   set). HDD_FAILED with errno set when the partition cannot be mounted. */
static int hdd_path(const char *path, char *out, size_t size, char *part, size_t part_size, int mount)
{
	const char *name, *rest;
	size_t len;
	int slot;

	if (strncmp(path, "hdd", 3) != 0 || (path[3] != '0' && path[3] != '1') || path[4] != ':')
		return HDD_NO;
	for (name = path + 5; *name == '/'; name++)
		;
	if (!*name)
		return HDD_ROOT;
	rest = strchr(name, '/');
	len = rest ? (size_t)(rest - name) : strlen(name);
	for (rest = name + len; *rest == '/'; rest++)
		;
	if ((size_t)snprintf(part, part_size, "hdd%c:%.*s", path[3], (int)len, name) >= part_size) {
		errno = ENAMETOOLONG;
		return HDD_FAILED;
	}
	if (!*rest && !mount)
		return HDD_PARTITION;
	if ((slot = pfs_mount(part)) < 0)
		return HDD_FAILED;
	if ((size_t)snprintf(out, size, "pfs%d:/%s", slot, rest) >= size) {
		errno = ENAMETOOLONG;
		return HDD_FAILED;
	}
	return HDD_PATH;
}

/* the PS2's clock times: sec, min, hour, day, month, year (little endian) after a byte, in Japan's time */
static time_t ps2_time(const unsigned char *t)
{
	int year = t[6] | t[7] << 8, month = t[5], day = t[4];
	long days;

	if (year < 1970 || month < 1 || month > 12 || day < 1)
		return 0;
	year -= month <= 2;
	days = 365L * year + year / 4 - year / 100 + year / 400 + (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 +
	       day - 1 - 719468;
	return (time_t)(days * 86400 + t[3] * 3600 + t[2] * 60 + t[1] - 9 * 3600);
}

static int hdd_stat_root(const char *path, struct stat *st)
{
	char dev[6];

	snprintf(dev, sizeof(dev), "%.5s", path);
	if (fileXioDevctl(dev, HDIOC_STATUS, NULL, 0, NULL, 0) != 0) {
		errno = ENOENT;
		return -1;
	}
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFDIR | 0777;
	return 0;
}

/* a partition: a folder, when it is PFS; no need to mount it to say so */
static int hdd_stat_partition(const char *part, struct stat *st)
{
	static iox_stat_t ist __attribute__((aligned(64)));

	if (fileXioGetStat(part, &ist) < 0 || ist.mode != FS_TYPE_PFS || (ist.attr & 1)) {
		errno = ENOENT;
		return -1;
	}
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFDIR | 0777;
	st->st_ctime = ps2_time(ist.ctime);
	st->st_mtime = st->st_atime = ps2_time(ist.mtime) ? ps2_time(ist.mtime) : st->st_ctime;
	return 0;
}

/* The root's listing: the drive's PFS partitions, main ones only (not their sub-partitions). */
struct hdd_dir {
	iox_dirent_t entry; /* first: fileXio wants it aligned */
	struct dirent out;
	int fd;
};
static struct hdd_dir *hdd_dirs[4];

static DIR *hdd_opendir(const char *path)
{
	struct hdd_dir *d;
	char dev[6];
	unsigned i;

	for (i = 0; i < 4 && hdd_dirs[i]; i++)
		;
	if (i == 4) {
		errno = EMFILE;
		return NULL;
	}
	if (!(d = memalign(64, sizeof(*d)))) {
		errno = ENOMEM;
		return NULL;
	}
	memset(d, 0, sizeof(*d));
	snprintf(dev, sizeof(dev), "%.5s", path);
	if ((d->fd = fileXioDopen(dev)) < 0) {
		free(d);
		errno = ENOENT;
		return NULL;
	}
	hdd_dirs[i] = d;
	return (DIR *)d;
}

static int hdd_dir_index(DIR *dir)
{
	for (int i = 0; i < 4; i++) {
		if (hdd_dirs[i] && (DIR *)hdd_dirs[i] == dir)
			return i;
	}
	return -1;
}

DIR *__real_opendir(const char *path);
DIR *__wrap_opendir(const char *path)
{
	char out[1100], part[48];

	switch (hdd_path(path, out, sizeof(out), part, sizeof(part), 1)) {
	case HDD_ROOT: return hdd_opendir(path);
	case HDD_PATH: return __real_opendir(out);
	case HDD_FAILED: return NULL;
	default: return __real_opendir(path);
	}
}

struct dirent *__real_readdir(DIR *dir);
struct dirent *__wrap_readdir(DIR *dir)
{
	int i = hdd_dir_index(dir);
	struct hdd_dir *d;

	if (i < 0)
		return __real_readdir(dir);
	d = hdd_dirs[i];
	while (fileXioDread(d->fd, &d->entry) > 0) {
		if (d->entry.stat.mode != FS_TYPE_PFS || (d->entry.stat.attr & 1))
			continue;
		snprintf(d->out.d_name, sizeof(d->out.d_name), "%s", d->entry.name);
		d->out.d_type = DT_DIR;
		return &d->out;
	}
	return NULL;
}

int __real_closedir(DIR *dir);
int __wrap_closedir(DIR *dir)
{
	int i = hdd_dir_index(dir);

	if (i < 0)
		return __real_closedir(dir);
	fileXioDclose(hdd_dirs[i]->fd);
	free(hdd_dirs[i]);
	hdd_dirs[i] = NULL;
	return 0;
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...)
{
	char out[1100], part[48];
	va_list ap;
	int mode;

	va_start(ap, flags);
	mode = va_arg(ap, int);
	va_end(ap);
	switch (hdd_path(path, out, sizeof(out), part, sizeof(part), 0)) {
	case HDD_ROOT:
	case HDD_PARTITION: errno = EISDIR; return -1;
	case HDD_PATH: return __real_open(out, flags, mode);
	case HDD_FAILED: return -1;
	default: return __real_open(path, flags, mode);
	}
}

/* a path for a call that changes something: not the root or a partition itself */
static int hdd_changing(const char **path, char *out, size_t size)
{
	char part[48];

	switch (hdd_path(*path, out, size, part, sizeof(part), 0)) {
	case HDD_ROOT:
	case HDD_PARTITION: errno = EACCES; return -1;
	case HDD_PATH: *path = out; return 0;
	case HDD_FAILED: return -1;
	default: return 0;
	}
}

int __real_mkdir(const char *path, mode_t mode);
int __wrap_mkdir(const char *path, mode_t mode)
{
	char out[1100];

	return hdd_changing(&path, out, sizeof(out)) < 0 ? -1 : __real_mkdir(path, mode);
}

int __real_chmod(const char *path, mode_t mode);
int __wrap_chmod(const char *path, mode_t mode)
{
	char out[1100];

	return hdd_changing(&path, out, sizeof(out)) < 0 ? -1 : __real_chmod(path, mode);
}

int __real_utimes(const char *path, const struct timeval tv[2]);
int __wrap_utimes(const char *path, const struct timeval tv[2])
{
	char out[1100];

	return hdd_changing(&path, out, sizeof(out)) < 0 ? -1 : __real_utimes(path, tv);
}

static int mc_path(const char *path, const char **rest);

/* On a memory card, stat() of a name that is not there succeeds: in PCSX2 with no file type, on a real card
   as a folder. So a memory card's answer is checked against the card's own directory (libmc): the name
   must be listed. */
static int mc_listed(const char *path)
{
	static sceMcTblGetDir entry;
	const char *rest;
	int port = mc_path(path, &rest), ret = 0;

	if (port < 0)
		return 1;
	while (rest[0] == '/' && rest[1] == '/')
		rest++;
	if (!rest[0] || !strcmp(rest, "/"))
		return 1; /* the card's root */
	if (mcGetDir(port, 0, rest, 0, 1, &entry) < 0)
		return 0;
	mcSync(0, NULL, &ret);
	return ret > 0;
}

static int stat_checked(int (*real)(const char *, struct stat *), const char *path, struct stat *st)
{
	int r;

	memset(st, 0, sizeof(*st));
	r = real(path, st);
	if (r == 0 && ((st->st_mode & S_IFMT) == 0 || !mc_listed(path))) {
		errno = ENOENT;
		return -1;
	}
	return r;
}

/* stat() and lstat(): the root and the partitions answered here */
static int hdd_stat(const char **path, char *out, size_t size, struct stat *st)
{
	char part[48];

	switch (hdd_path(*path, out, size, part, sizeof(part), 0)) {
	case HDD_ROOT: return hdd_stat_root(*path, st);
	case HDD_PARTITION: return hdd_stat_partition(part, st);
	case HDD_PATH: *path = out; return 1;
	case HDD_FAILED: return -1;
	default: return 1;
	}
}

int __real_lstat(const char *path, struct stat *st);
int __wrap_lstat(const char *path, struct stat *st)
{
	char out[1100];
	int r = hdd_stat(&path, out, sizeof(out), st);

	return r <= 0 ? r : stat_checked(__real_lstat, path, st);
}

/* PFS free space; the partition's size from the drive (its sub-partitions too) */
static int pfs_statvfs(const char *part, int slot, struct statvfs *buf)
{
	static iox_stat_t ist __attribute__((aligned(64)));
	char mp[8];
	long zone, free_zones;
	unsigned long long sectors = 0;
	int fd;

	snprintf(mp, sizeof(mp), "pfs%d:", slot);
	zone = fileXioDevctl(mp, PDIOC_ZONESZ, NULL, 0, NULL, 0);
	free_zones = fileXioDevctl(mp, PDIOC_ZONEFREE, NULL, 0, NULL, 0);
	if (zone <= 0 || free_zones < 0)
		return -1;
	if (fileXioGetStat(part, &ist) >= 0 && (fd = fileXioOpen(part, O_RDONLY)) >= 0) {
		for (unsigned int i = 0; i <= ist.private_0; i++) {
			int n = fileXioIoctl2(fd, HIOCGETSIZE, &i, 4, NULL, 0);

			sectors += n > 0 ? (unsigned)n : 0;
		}
		fileXioClose(fd);
	}
	buf->f_bsize = buf->f_frsize = (unsigned long)zone;
	buf->f_bfree = buf->f_bavail = (unsigned long)free_zones;
	buf->f_blocks = (unsigned long)(sectors * 512 / (unsigned long)zone);
	if (buf->f_blocks < buf->f_bfree)
		buf->f_blocks = buf->f_bfree;
	return 0;
}

/* the whole drive, for its root */
static int hdd_statvfs_root(const char *path, struct statvfs *buf)
{
	char dev[6];
	int total;
	unsigned int free_sectors = 0;

	snprintf(dev, sizeof(dev), "%.5s", path);
	total = fileXioDevctl(dev, HDIOC_TOTALSECTOR, NULL, 0, NULL, 0);
	if (total <= 0)
		return -1;
	fileXioDevctl(dev, HDIOC_FREESECTOR, NULL, 0, &free_sectors, sizeof(free_sectors));
	buf->f_bsize = buf->f_frsize = 4096;
	buf->f_blocks = (unsigned)total / 8;
	buf->f_bfree = buf->f_bavail = free_sectors / 8;
	return 0;
}

/* ---- what the C library lacks --------------------------------------------------------------------------- */

/* "mc0:/a/b" -> port 0 and "/a/b"; -1 for a path not on a memory card */
static int mc_path(const char *path, const char **rest)
{
	if (strncmp(path, "mc", 2) != 0 || (path[2] != '0' && path[2] != '1') || path[3] != ':')
		return -1;
	*rest = path[4] ? path + 4 : "/";
	return path[2] - '0';
}

static int mc_errno(int ret)
{
	switch (ret) {
	case -3: return ENOSPC;
	case -4: return ENOENT;
	case -5: return EACCES;
	case -6: return ENOTEMPTY;
	default: return EIO;
	}
}

/* On a memory card the C library's unlink() leaves an empty directory in the file's place, and rmdir()
   and rename() are not there at all (ENOSYS): use libmc. Linked with -Wl,--wrap=unlink,--wrap=rmdir,
   --wrap=rename. */
static int mc_delete(const char *path)
{
	const char *rest;
	int port = mc_path(path, &rest), ret;

	mcDelete(port, 0, rest);
	mcSync(0, NULL, &ret);
	if (ret < 0) {
		errno = mc_errno(ret);
		return -1;
	}
	return 0;
}

int __real_unlink(const char *path);
int __wrap_unlink(const char *path)
{
	const char *rest;
	char out[1100];

	if (hdd_changing(&path, out, sizeof(out)) < 0)
		return -1;

	return mc_path(path, &rest) < 0 ? __real_unlink(path) : mc_delete(path);
}

int __real_rmdir(const char *path);
int __wrap_rmdir(const char *path)
{
	const char *rest;
	char out[1100];

	if (hdd_changing(&path, out, sizeof(out)) < 0)
		return -1;

	return mc_path(path, &rest) < 0 ? __real_rmdir(path) : mc_delete(path);
}

/* the card renames within a folder only: the new name has no path */
int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to)
{
	const char *rest_from, *rest_to, *slash_from, *slash_to;
	char part_from[48], part_to[48], out_from[1100], out_to[1100];
	int port, ret;
	int hdd_from = hdd_path(from, out_from, sizeof(out_from), part_from, sizeof(part_from), 0);
	int hdd_to = hdd_path(to, out_to, sizeof(out_to), part_to, sizeof(part_to), 0);

	if (hdd_from == HDD_FAILED || hdd_to == HDD_FAILED)
		return -1;
	if (hdd_from != HDD_NO || hdd_to != HDD_NO) {
		/* within one partition only; hdd_path() mounted it for both */
		if (hdd_from != HDD_PATH || hdd_to != HDD_PATH) {
			errno = hdd_from == HDD_PATH || hdd_to == HDD_PATH ? EXDEV : EACCES;
			return -1;
		}
		if (strcmp(part_from, part_to) != 0) {
			errno = EXDEV;
			return -1;
		}
		return __real_rename(out_from, out_to);
	}
	port = mc_path(from, &rest_from);
	if (port < 0)
		return __real_rename(from, to);
	if (mc_path(to, &rest_to) != port) {
		errno = EXDEV;
		return -1;
	}
	slash_from = strrchr(rest_from, '/');
	slash_to = strrchr(rest_to, '/');
	if (!slash_from || !slash_to || slash_from - rest_from != slash_to - rest_to ||
	    strncmp(rest_from, rest_to, (size_t)(slash_from - rest_from)) != 0) {
		errno = EXDEV;
		return -1;
	}
	mcRename(port, 0, rest_from, slash_to + 1);
	mcSync(0, NULL, &ret);
	if (ret < 0) {
		errno = mc_errno(ret);
		return -1;
	}
	return 0;
}

/* stat() through stat_checked(): a missing file on a memory card is ENOENT, not a success that would have
   the server open it without O_CREAT, or take it for a folder. Linked with -Wl,--wrap=stat. */
int __real_stat(const char *path, struct stat *st);
int __wrap_stat(const char *path, struct stat *st)
{
	char out[1100];
	int r = hdd_stat(&path, out, sizeof(out), st);

	if (r <= 0)
		return r;
	return stat_checked(__real_stat, path, st);
}

/* The C library's lseek() is 32 bits wide, and an ISO on a USB drive is often larger: lseek64 past 2 GB.
   Only there: the memory cards' driver has no 64-bit seek, and every read and write on them failed. */
static int seek_to(int fd, off_t offset)
{
	if (offset < 0x80000000LL)
		return lseek(fd, (long)offset, SEEK_SET) < 0 ? -1 : 0;
	return lseek64(fd, offset, SEEK_SET) < 0 ? -1 : 0;
}

ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
	if (seek_to(fd, offset) < 0)
		return -1;
	return read(fd, buf, count);
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset)
{
	if (seek_to(fd, offset) < 0)
		return -1;
	return write(fd, buf, count);
}

/* A memory card's (or a PFS partition's, or the hard drive's) free space, in its 1 KiB clusters. The size is taken to be that of a standard 8 MB card. */
int statvfs(const char *path, struct statvfs *buf)
{
	int type, free_clusters, format, ret;
	int port;
	char out[1100], part[48];

	switch (hdd_path(path, out, sizeof(out), part, sizeof(part), 1)) {
	case HDD_ROOT: return hdd_statvfs_root(path, buf);
	case HDD_PATH: return pfs_statvfs(part, out[3] - '0', buf);
	case HDD_FAILED: return -1;
	default: break;
	}
	/* a USB drive or the hard drive's FAT/exFAT (our bdmfs_fatfs): its devctl, the volume's clusters, those free
	   and their size (Windows saw 0 bytes free, and Explorer refuses a copy it thinks will not fit) */
	if (!strncmp(path, "ata", 3) || !strncmp(path, "usb", 3) || !strncmp(path, "mass", 4)) {
		const char *colon = strchr(path, ':');
		uint64_t o[3];
		char dev[16];

		if (colon == NULL || (size_t)(colon - path) + 2 > sizeof(dev))
			return -1;
		memcpy(dev, path, colon - path + 1);
		dev[colon - path + 1] = 0;
		if (fileXioDevctl(dev, 0x0110 /* BDMFS_DEVCTL_GETFREE */, NULL, 0, o, sizeof(o)) != 0 || o[2] == 0)
			return -1;
		buf->f_bsize = buf->f_frsize = (unsigned long)o[2];
		buf->f_blocks = (unsigned long)o[0];
		buf->f_bfree = buf->f_bavail = (unsigned long)o[1];
		return 0;
	}
	if (strncmp(path, "mc0:", 4) == 0)
		port = 0;
	else if (strncmp(path, "mc1:", 4) == 0)
		port = 1;
	else
		return -1;
	if (mcGetInfo(port, 0, &type, &free_clusters, &format) < 0)
		return -1;
	mcSync(0, NULL, &ret);
	if (ret < -1 || type != MC_TYPE_PS2)
		return -1;
	buf->f_bsize = buf->f_frsize = 1024;
	buf->f_blocks = 8192;
	buf->f_bfree = buf->f_bavail = (unsigned long)free_clusters;
	return 0;
}

/* The largest block the heap can give now, in KiB: a trace build logs it as connections come and go, to
   see memory leaked or broken up. Halving down from 32 MiB, then up again in 4 KiB steps. */
unsigned long ps2_heap_largest_kb(void)
{
	size_t lo = 0, hi = 32u << 20;

	while (hi - lo > 4096) {
		size_t mid = lo + (hi - lo) / 2;
		void *p = malloc(mid);

		if (p) {
			free(p);
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return (unsigned long)(lo >> 10);
}

/* our bdmfs_fatfs' ioctl (patches/ps2sdk-bdmfs-sizeops.patch): a file made exactly this long */
#define BDMFS_IOCTL_TRUNCATE 0x0102

int ps2_ftruncate(int fd, uint64_t size)
{
	int iop = ps2sdk_get_iop_fd(fd), r;
	char drv[8];

	/* a file on our bdmfs_fatfs (USB drives, the hard drive's FAT/exFAT): its ioctl, which ps2sdk's would take
	   for a no-op (unknown ioctls answer 0 there) */
	memset(drv, 0, sizeof(drv));
	if (iop >= 0 && fileXioIoctl2(iop, 0x0003 /* USBMASS_IOCTL_GET_DRIVERNAME */, NULL, 0, drv, sizeof(drv) - 1) >= 0 &&
	    (!strncmp(drv, "ata", 3) || !strncmp(drv, "usb", 3))) {
		if ((r = fileXioIoctl2(iop, BDMFS_IOCTL_TRUNCATE, &size, sizeof(size), NULL, 0)) == 0)
			return 0;
		errno = r < 0 ? -r : EIO;
		return -1;
	}
	return ftruncate(fd, (off_t)size);
}

#ifdef SMBD_PS2_OFFLOAD
/* make ps2 PS2_IOPSTACK=1 PS2_OFFLOAD=1: SMB2 READs answered on the IOP, without the EE. Our ps2ips.irx reads
   each client's SMB2 stream itself (patches/ps2sdk-ps2ips-zzoffload.patch), answers the plain unsigned READs of
   the files registered here and passes on the rest. The calls are ours, not in ps2sdk's headers. */
#define OFFLOAD_OP_ENABLE 1
#define OFFLOAD_OP_REGISTER 2
#define OFFLOAD_OP_UNREGISTER 3
#define OFFLOAD_OP_STATS 4
#define OFFLOAD_OP_BULK 5
int ps2ip_offload(int op, int iop_socket, void *arg, int arglen);

/* ---- WRITE buffers' data moved into line for the IOP (ps2ips' OFFLOAD_OP_EE_SHIFT): a TCP payload lies at 2 mod 4
   in its frame, and the IOP's DMA from the network adapter leaves the data 1-3 bytes later than the hard drive's
   DMA wants it. The IOP sends a buffer here as a SIF command's extra data (into a slot), a thread moves it (the
   EE is idle during an upload; the IOP took a third of its time for this) and sends it back the same way. ---- */
#define EE_SHIFT_CMD 0x80000017 /* ps2ip_rpc.h's OFFLOAD_EE_SHIFT_CMD, _DONE */
#define EE_SHIFT_DONE 0x80000018
#define EE_SHIFT_SLOT (32 * 1024 + 128)
extern void *_gp;

struct ee_shift_pkt {
	SifCmdHeader_t hdr;
	uint32_t seq, iop_addr, off, shift, len, slot, pad[2];
} __attribute__((aligned(16)));

#define EE_SHIFT_SLOTS 8 /* one a ring buffer of the IOP's (its RING_BUFS) */
#define EE_SHIFT_Q 16
static unsigned char ee_shift_slots[EE_SHIFT_SLOTS][EE_SHIFT_SLOT] __attribute__((aligned(64)));
static unsigned char ee_shift_stack[8 * 1024] __attribute__((aligned(16)));
static struct ee_shift_pkt ee_shift_reply[EE_SHIFT_SLOTS] __attribute__((aligned(64))); /* (DMA'd later) */
static struct {
	uint32_t seq, iop_addr, off, shift, len, slot;
} ee_shift_q[EE_SHIFT_Q];
static volatile unsigned int ee_shift_head, ee_shift_tail;
static int ee_shift_sema = -1;
static volatile uint32_t ee_shift_done_count, ee_shift_retries, ee_shift_dropped;

/* the IOP's command (in the SIF interrupt): queued for the thread */
static void ee_shift_cmd(void *data, void *harg)
{
	const struct ee_shift_pkt *p = (const struct ee_shift_pkt *)data;
	unsigned int h = ee_shift_head;

	(void)harg;
	if (h - ee_shift_tail < EE_SHIFT_Q && p->slot < EE_SHIFT_SLOTS) {
		ee_shift_q[h % EE_SHIFT_Q].seq = p->seq;
		ee_shift_q[h % EE_SHIFT_Q].iop_addr = p->iop_addr;
		ee_shift_q[h % EE_SHIFT_Q].off = p->off;
		ee_shift_q[h % EE_SHIFT_Q].shift = p->shift;
		ee_shift_q[h % EE_SHIFT_Q].len = p->len;
		ee_shift_q[h % EE_SHIFT_Q].slot = p->slot;
		ee_shift_head = h + 1;
		iSignalSema(ee_shift_sema);
	} else {
		ee_shift_dropped++; /* (the IOP waits a second, then moves it itself) */
	}
}

static int ee_shift_prio = 100;

static void ee_shift_thread(void *arg)
{
	(void)arg;
	for (;;) {
		WaitSema(ee_shift_sema);
		while (ee_shift_tail != ee_shift_head) {
			unsigned int t = ee_shift_tail % EE_SHIFT_Q;
			struct ee_shift_pkt *reply = &ee_shift_reply[ee_shift_q[t].slot];
			unsigned char *slot = ee_shift_slots[ee_shift_q[t].slot];
			uint32_t off = ee_shift_q[t].off, len = ee_shift_q[t].len, shift = ee_shift_q[t].shift;
			uint32_t in = (off + shift + len + 15) & ~15u, out = (off + len + 15) & ~15u;

			if (in > EE_SHIFT_SLOT)
				in = EE_SHIFT_SLOT;
			/* the DMA wrote memory past the cache: what the cache holds of the slot is old */
			InvalidDCache(slot, slot + ((in + 63) & ~63u) - 1);
			memmove(slot + off, slot + off + shift, len);
			SyncDCache(slot, slot + ((out + 63) & ~63u) - 1);
			reply->seq = ee_shift_q[t].seq;
			reply->slot = ee_shift_q[t].slot;
			while (sceSifSendCmd(EE_SHIFT_DONE, reply, sizeof(*reply), slot,
			                     (void *)(uintptr_t)ee_shift_q[t].iop_addr, (int)out) == 0) {
				ee_shift_retries++;
				RotateThreadReadyQueue(ee_shift_prio); /* (the SIF DMA queue full: the others first) */
			}
			ee_shift_tail++;
			ee_shift_done_count++;
		}
	}
}

/* the thread and the command handler, then the IOP told where the slots are */
static void ee_shift_start(int s)
{
	static int started;
	uint32_t a[2 + EE_SHIFT_SLOTS];
	int i;

	if (!started) {
		ee_sema_t sema;
		ee_thread_t th;
		int tid;

		memset(&sema, 0, sizeof(sema));
		sema.init_count = 0;
		sema.max_count = EE_SHIFT_Q;
		if ((ee_shift_sema = CreateSema(&sema)) < 0)
			return;
		memset(&th, 0, sizeof(th));
		th.func = (void *)ee_shift_thread;
		th.stack = ee_shift_stack;
		th.stack_size = sizeof(ee_shift_stack);
		th.gp_reg = &_gp;
		/* just below the server's thread: it runs while the server waits on the IOP (mostly), and a SIF queue
		   kept full cannot starve the server (whose RPCs the IOP's WRITE replies wait on) */
		{
			ee_thread_status_t me;

			if (ReferThreadStatus(GetThreadId(), &me) >= 0 && me.current_priority < 120)
				ee_shift_prio = me.current_priority + 1;
		}
		th.initial_priority = ee_shift_prio;
		if ((tid = CreateThread(&th)) < 0 || StartThread(tid, NULL) < 0)
			return;
		sceSifAddCmdHandler(EE_SHIFT_CMD, ee_shift_cmd, NULL);
		started = 1;
	}
	a[0] = EE_SHIFT_SLOT;
	a[1] = EE_SHIFT_SLOTS;
	for (i = 0; i < EE_SHIFT_SLOTS; i++)
		a[2 + i] = (uint32_t)(uintptr_t)ee_shift_slots[i] & 0x1fffffffu;
	ps2ip_offload(11 /* OFFLOAD_OP_EE_SHIFT */, s, a, sizeof(a));
}

void ps2_offload_connection(int fd)
{
	int s = ps2sdk_get_iop_fd(fd);
	uint32_t f[12] = { 0xFA11 };

	if (s < 0 || ps2ip_offload(OFFLOAD_OP_ENABLE, s, NULL, 0) < 0) {
		smbd_log("offload: not for socket %d", fd);
		return;
	}
	ee_shift_start(s);
	{
		uint32_t arm[2] = { 0xffffffffu, 0 }; /* ps2ip-nm's event trace armed (PS2_PROF builds) */

		ps2ip_offload(12 /* OFFLOAD_OP_TRACE */, s, arm, sizeof(arm));
	}
	/* a bulk send that failed since the last connection (ps2ip-nm keeps its record) */
	if (ps2ip_offload(OFFLOAD_OP_BULK, s, f, sizeof(f)) == 0 && f[0] != 0)
		smbd_log("offload: a bulk send failed (%lu): start %08lx acknowledged %08lx next %08lx sent %08lx end "
		         "%08lx, window %lu, %lu duplicate ACKs, %lu frames built, %ld us without progress; sent again "
		         "%lu times, %lu timeouts",
		         (unsigned long)f[0], (unsigned long)f[1], (unsigned long)f[2], (unsigned long)f[3],
		         (unsigned long)f[4], (unsigned long)f[5], (unsigned long)f[6], (unsigned long)(f[7] >> 16),
		         (unsigned long)(f[7] & 0xffff), (long)(int32_t)f[9], (unsigned long)(f[10] >> 16),
		         (unsigned long)(f[10] & 0xffff));
	/* and a bulk receive that failed */
	memset(f, 0, sizeof(f));
	f[0] = 0xFA12;
	if (ps2ip_offload(OFFLOAD_OP_BULK, s, f, sizeof(f)) == 0 && f[0] != 0)
		smbd_log("offload: a bulk receive failed (%lx): %lu bytes, %lu taken, window left %ld, %lu segments, last "
		         "segment at %ld from where it was, flags/length %08lx, %lu dropped, %lu waits, %lu to lwIP, %lu "
		         "copied in, ACKs failed/sent %08lx",
		         (unsigned long)f[0], (unsigned long)f[1], (unsigned long)f[2], (long)(int32_t)f[3],
		         (unsigned long)f[4], (long)(int32_t)f[5], (unsigned long)f[6], (unsigned long)f[7],
		         (unsigned long)f[8], (unsigned long)f[9], (unsigned long)f[10], (unsigned long)f[11]);
}

/* ---- tables of segment sums (ps2ips' SUMS_*): for a large file that does not change (a DVD image), the TCP sum of
   each SUMS_STEP bytes of it from SUMS_PHASE on, the data of the IOP's segments on its grid (ps2ip-nm), so that
   its READs are sent without summing their data on the IOP. .NAME.smbdsum beside the file: a header (magic, step,
   phase, the file's size and modification time, the count of whole cells), then a little-endian u16 per cell,
   the one's complement sum of the cell's bytes as 16-bit words, byte 2i the low byte (as ps2ip_chksum()). Made
   here by a thread of low priority, while no file is open on the IOP (its reads would hold up the IOP's). ---- */
#define SUMS_STEP 1460
#define SUMS_PHASE 2
#define SUMS_HDR 64
#define SUMS_MIN_SIZE (32 * 1024 * 1024)
#define SUMS_QUEUE 8
#define SUMS_CHUNK (256 * 1024)
#define SUMS_IDLE_S 5 /* no file open on the IOP for this long before building */
extern void *_gp;

static char sums_queue[SUMS_QUEUE][256];
static int sums_queued;
static volatile int sums_open_files;	/* files registered with the IOP now */
static volatile time_t sums_last_open;	/* when one was last */
static int sums_thread_started;
static unsigned char sums_stack[16 * 1024] __attribute__((aligned(16)));

/* path's table's name (".BASE.smbdsum" in its folder), with suffix: 0, or -1 when it does not fit */
static int sums_name(const char *path, const char *suffix, char *out, size_t size)
{
	const char *slash = strrchr(path, '/'), *colon = strrchr(path, ':');
	const char *base = (slash != NULL && (colon == NULL || slash > colon)) ? slash + 1 : colon != NULL ? colon + 1 : path;
	int n = snprintf(out, size, "%.*s.%s.smbdsum%s", (int)(base - path), path, base, suffix);

	return (n < 0 || (size_t)n >= size) ? -1 : 0;
}

int ps2_sums_hidden(const char *name)
{
	size_t n = strlen(name);

	return name[0] == '.' && ((n > 8 && !strcmp(name + n - 8, ".smbdsum")) || (n > 12 && !strcmp(name + n - 12, ".smbdsum.tmp")));
}

void ps2_sums_drop(const char *path)
{
	char t[300];

	if (sums_name(path, "", t, sizeof(t)) == 0)
		unlink(t);
}

void ps2_sums_renamed(const char *from, const char *to)
{
	char a[300], b[300];
	struct stat st;

	if (sums_name(from, "", a, sizeof(a)) == 0 && stat(a, &st) == 0) {
		if (sums_name(to, "", b, sizeof(b)) == 0 && rename(a, b) == 0)
			return;
		unlink(a);
	}
}

static void sums_header(uint32_t h[SUMS_HDR / 4], const struct stat *st)
{
	uint64_t size = (uint64_t)st->st_size, mtime = (uint64_t)st->st_mtime;

	memset(h, 0, SUMS_HDR);
	memcpy(&h[0], "SMBDSUM1", 8);
	h[2] = SUMS_STEP;
	h[3] = SUMS_PHASE;
	h[4] = (uint32_t)size;
	h[5] = (uint32_t)(size >> 32);
	h[6] = (uint32_t)mtime;
	h[7] = (uint32_t)(mtime >> 32);
	h[8] = size > SUMS_PHASE ? (uint32_t)((size - SUMS_PHASE) / SUMS_STEP) : 0;
}

/* 1 when path has its table and it is the file's as it is now */
static int sums_valid(const char *path)
{
	uint32_t want[SUMS_HDR / 4], have[SUMS_HDR / 4];
	char t[300];
	struct stat st, ts;
	int fd, ok = 0;

	if (stat(path, &st) < 0 || sums_name(path, "", t, sizeof(t)) < 0 || stat(t, &ts) < 0)
		return 0;
	sums_header(want, &st);
	if ((uint64_t)ts.st_size != SUMS_HDR + 2 * (uint64_t)want[8] || (fd = open(t, O_RDONLY)) < 0)
		return 0;
	ok = read(fd, have, SUMS_HDR) == SUMS_HDR && !memcmp(want, have, SUMS_HDR);
	close(fd);
	return ok;
}

/* the sum of n bytes (even) at p (2-byte aligned), as 16-bit little-endian words, folded later */
static uint32_t sums_words(const unsigned char *p, uint32_t n)
{
	const uint16_t *w = (const uint16_t *)(const void *)p;
	uint32_t s = 0, i;

	for (i = 0; i + 4 <= n / 2; i += 4)
		s += (uint32_t)w[i] + w[i + 1] + w[i + 2] + w[i + 3];
	for (; i < n / 2; i++)
		s += w[i];
	return s;
}

static uint16_t sums_fold(uint32_t s)
{
	s = (s >> 16) + (s & 0xffff);
	s = (s >> 16) + (s & 0xffff);
	return (uint16_t)s;
}

/* while a file is open on the IOP (or was lately), wait */
static void sums_wait_idle(void)
{
	while (sums_open_files > 0 || time(NULL) - sums_last_open < SUMS_IDLE_S)
		sleep(1);
}

/* path's table made (into .tmp, renamed at the end): 0, or -1 */
static int sums_build(const char *path)
{
	static unsigned char buf[SUMS_CHUNK] __attribute__((aligned(64)));
	static uint16_t out[2048];
	uint32_t h[SUMS_HDR / 4], cell = 0, outn = 0, count, made = 0;
	uint64_t pos = 0;
	char t[300], tmp[300];
	struct stat st, after;
	int fd, od = -1, ok = 0;
	ssize_t n;

	if (sums_name(path, "", t, sizeof(t)) < 0 || sums_name(path, ".tmp", tmp, sizeof(tmp)) < 0 ||
	    (fd = open(path, O_RDONLY)) < 0)
		return -1;
	if (fstat(fd, &st) < 0 || st.st_size < SUMS_MIN_SIZE)
		goto out;
	sums_header(h, &st);
	count = h[8];
	unlink(tmp);
	if ((od = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666)) < 0 || write(od, h, SUMS_HDR) != SUMS_HDR)
		goto out;
	/* each cell's words; chunks of an even size from an even place: no word is split between them */
	while (made < count && (n = read(fd, buf, SUMS_CHUNK)) > 0) {
		uint32_t i = 0;

		if (pos < SUMS_PHASE)
			i = (uint32_t)(SUMS_PHASE - pos);
		while (i + 1 < (uint32_t)n && made < count) {
			uint32_t in_cell = (uint32_t)((pos + i - SUMS_PHASE) % SUMS_STEP);
			uint32_t take = SUMS_STEP - in_cell;

			if (take > (uint32_t)n - i)
				take = ((uint32_t)n - i) & ~1u;
			cell += sums_words(buf + i, take);
			i += take;
			if (in_cell + take == SUMS_STEP) {
				out[outn++] = sums_fold(cell);
				cell = 0;
				made++;
				if (outn == sizeof(out) / sizeof(out[0])) {
					if (write(od, out, outn * 2) != (ssize_t)(outn * 2))
						goto out;
					outn = 0;
				}
			}
		}
		pos += (uint64_t)n;
		if (cell > 0x7fffffff)
			cell = sums_fold(cell);
		sums_wait_idle();	/* (a client reading meanwhile: its reads first) */
	}
	if (outn > 0 && write(od, out, outn * 2) != (ssize_t)(outn * 2))
		goto out;
	ok = made == count && fstat(fd, &after) == 0 && after.st_size == st.st_size && after.st_mtime == st.st_mtime;
out:
	close(fd);
	if (od >= 0)
		close(od);
	if (ok) {
		unlink(t);
		ok = rename(tmp, t) == 0;
	}
	if (!ok)
		unlink(tmp);
	smbd_log("table of segment sums for %s: %s (%lu cells)", path, ok ? "made" : "not made", (unsigned long)made);
	return ok ? 0 : -1;
}

static void sums_thread(void *arg)
{
	(void)arg;
	for (;;) {
		char path[256];

		sums_wait_idle();
		if (sums_queued == 0) {
			sleep(2);
			continue;
		}
		snprintf(path, sizeof(path), "%s", sums_queue[0]);
		memmove(sums_queue[0], sums_queue[1], sizeof(sums_queue[0]) * (SUMS_QUEUE - 1));
		sums_queued--;
		if (!sums_valid(path))
			sums_build(path);
	}
}

void ps2_sums_want(const char *path)
{
	int i;

	if (strncmp(path, "ata", 3) != 0 || strlen(path) >= sizeof(sums_queue[0]))
		return;
	for (i = 0; i < sums_queued; i++)
		if (!strcmp(sums_queue[i], path))
			return;
	if (sums_queued == SUMS_QUEUE)
		return;
	snprintf(sums_queue[sums_queued++], sizeof(sums_queue[0]), "%s", path);
	if (!sums_thread_started) {
		ee_thread_t th;
		int tid;

		memset(&th, 0, sizeof(th));
		th.func = (void *)sums_thread;
		th.stack = sums_stack;
		th.stack_size = sizeof(sums_stack);
		th.gp_reg = &_gp;
		th.initial_priority = 100;	/* below the server's: it runs while the server waits */
		if ((tid = CreateThread(&th)) >= 0 && StartThread(tid, NULL) >= 0)
			sums_thread_started = 1;
	}
}

int ps2_offload_register(int sock, const uint8_t file_id[16], uint64_t session_id, uint32_t tree_id, int fd,
                         const char *path, int writable)
{
	struct { /* ps2ips' offload_register_arg; the EE is little endian, as SMB2 is */
		uint8_t file_id[16];
		uint64_t session_id;
		uint32_t tree_id;
		int32_t fd;
		uint32_t flags; /* 1: OFFLOAD_FILE_WRITABLE */
		char path[256];
	} __attribute__((packed)) a;
	int s = ps2sdk_get_iop_fd(sock);

	memset(&a, 0, sizeof(a));
	memcpy(a.file_id, file_id, 16);
	a.session_id = session_id;
	a.tree_id = tree_id;
	a.fd = -1;
	a.flags = writable ? 1 : 0;
	/* a read-only file the IOP may read ahead itself, by this path with a descriptor of its own: the hard drive's
	   APA partitions by their PFS mount point (mounted: the file is open), the others as they are */
	if (path != NULL) {
		char pfs[sizeof(a.path)], part[48];

		if (!strncmp(path, "hdd", 3)) {
			if (hdd_path(path, pfs, sizeof(pfs), part, sizeof(part), 0) == HDD_PATH)
				strcpy(a.path, pfs);
		} else if (strlen(path) < sizeof(a.path) &&
		           (!strncmp(path, "usb", 3) || !strncmp(path, "mc", 2) || !strncmp(path, "ata", 3))) {
			strcpy(a.path, path);
		}
	}
	if (fd >= 0 && (a.fd = ps2sdk_get_iop_fd(fd)) < 0)
		return -1; /* not a file of the IOP's iomanX */
	/* a file on the hard drive read whole: its table of segment sums, or one made later */
	if (a.path[0] && !strncmp(a.path, "ata", 3)) {
		if (sums_valid(a.path))
			a.flags |= 2; /* OFFLOAD_FILE_SUMS */
		else {
			struct stat st;

			if (stat(a.path, &st) == 0 && st.st_size >= SUMS_MIN_SIZE)
				ps2_sums_want(a.path);
		}
	}
	if (s < 0 || ps2ip_offload(OFFLOAD_OP_REGISTER, s, &a, sizeof(a)) < 0)
		return -1;
	sums_open_files++;
	sums_last_open = time(NULL);
	return 0;
}

/* the drive test: ps2ips' offload_bench */
#define OFFLOAD_OP_BENCH 6
#define OFFLOAD_OP_BENCH_RESULT 7
struct offload_bench {
	uint32_t state, step, size;
	int32_t error;
	uint32_t chunk[4], us[8], cpu_ns[12], nb_us;
	int32_t nb_status;
	uint32_t nb_phase, nb_count, ee_buf;
	char dir[172];
};

/* The test's progress on the screen, read straight from the IOP's memory (the EE sees it at 0xbc000000): if the
   IOP hangs, the last line says where. */
static volatile uint32_t bench_iop;
static int bench_watching;
static unsigned char bench_watch_stack[16384] __attribute__((aligned(16)));
extern void *_gp;

static void bench_watch(void *arg)
{
	uint32_t last_step = ~0u, last_phase = ~0u, ticks = 0;

	(void)arg;
	for (;;) {
		volatile const struct offload_bench *b = (volatile const struct offload_bench *)(0xbc000000u | bench_iop);
		uint32_t state, step, phase, count;
		char line[96];

		/* the IOP's memory is in kernel space: a user-mode read is an address error (PCSX2 lets it pass) */
		{
			u32 user = (get_mips_cop_reg(0, COP0_REG_Status) >> 3) & 3;

			DI();
			ee_kmode_enter();
			state = b->state;
			step = b->step;
			phase = b->nb_phase;
			count = b->nb_count;
			if (user)
				ee_kmode_exit();
			EI();
		}

		if (step != last_step || phase != last_phase || (phase >= 2 && ++ticks % 5 == 0)) {
			snprintf(line, sizeof(line), "drive test: %lu passes done, ATA phase %lu, %lu sectors",
			         (unsigned long)step, (unsigned long)phase, (unsigned long)count);
			say("%s\n", line);
			last_step = step;
			last_phase = phase;
		}
		if (state == 2) {
			say("%s\n", "drive test done");
			break;
		}
		sleep_1s();
	}
	bench_watching = 0;
	ExitDeleteThread();
}

/* The EE's side of the drive test: what checksumming a read's data on the EE would cost. 32 KiB read straight from
   the IOP's memory (kernel space, uncached, over the bus to the IOP), the same summed in the EE's own memory
   (cached), and a buffer for the IOP to time a 32 KiB SIF DMA into. Times in ns, by the CPU's cycle counter. */
static unsigned char bench_ee_buf[32768] __attribute__((aligned(64)));
static uint32_t bench_ee_iop_ns, bench_ee_sum_ns;

static inline uint32_t ee_cycles(void)
{
	uint32_t c;

	__asm__ volatile("mfc0 %0, $9" : "=r"(c));
	return c;
}

static uint32_t ee_sum32(const volatile uint32_t *p, int words)
{
	uint32_t s = 0, c = 0;
	int i;

	for (i = 0; i < words; i += 4) {
		uint32_t w0 = p[i], w1 = p[i + 1], w2 = p[i + 2], w3 = p[i + 3];

		s += w0; c += s < w0;
		s += w1; c += s < w1;
		s += w2; c += s < w2;
		s += w3; c += s < w3;
	}
	return s + c;
}

static void bench_ee(void)
{
	volatile uint32_t sink;
	uint32_t t0, t1, user = (get_mips_cop_reg(0, COP0_REG_Status) >> 3) & 3;

	/* the IOP's memory, 1 MiB in (whatever is there): kernel mode, as the watcher found */
	DI();
	ee_kmode_enter();
	t0 = ee_cycles();
	sink = ee_sum32((const volatile uint32_t *)0xbc100000u, 8192);
	t1 = ee_cycles();
	if (user)
		ee_kmode_exit();
	EI();
	bench_ee_iop_ns = (uint32_t)((uint64_t)(t1 - t0) * 1000000 / 294912);
	/* the EE's own memory, cached (a second pass: the first fills the cache) */
	sink = ee_sum32((const volatile uint32_t *)(void *)bench_ee_buf, 8192);
	t0 = ee_cycles();
	sink = ee_sum32((const volatile uint32_t *)(void *)bench_ee_buf, 8192);
	t1 = ee_cycles();
	bench_ee_sum_ns = (uint32_t)((uint64_t)(t1 - t0) * 1000000 / 294912);
	(void)sink;
}

void ps2_bench_start(const char *path)
{
	struct offload_bench b;
	char pfs[256], part[48];
	const char *slash, *base = strrchr(path, '/');

	memset(&b, 0, sizeof(b));
	/* smbd-bench-nb*: the non-blocking ATA pass too */
	b.nb_phase = (base != NULL && !strncasecmp(base + 1, "smbd-bench-nb", 13)) ? 1 : 0;
	if (!strncmp(path, "hdd", 3) && hdd_path(path, pfs, sizeof(pfs), part, sizeof(part), 1) == HDD_PATH)
		path = pfs;
	slash = strrchr(path, '/');
	if (slash == NULL || (size_t)(slash - path) >= sizeof(b.dir))
		return;
	memcpy(b.dir, path, (size_t)(slash - path));
	bench_ee();
	FlushCache(0);
	b.ee_buf = (uint32_t)(uintptr_t)bench_ee_buf & 0x1fffffffu;
	if (ps2ip_offload(OFFLOAD_OP_BENCH, 0, &b, sizeof(b)) < 0) {
		smbd_log("drive test: not started (one runs already)");
		return;
	}
	bench_iop = *(uint32_t *)(void *)&b;	/* the IOP's struct, answered in place */
	smbd_log("drive test started");
	if (0 && !bench_watching && bench_iop != 0) {	/* the watcher off for now: under test (IOP hangs) */
		ee_thread_t th;
		int tid;

		memset(&th, 0, sizeof(th));
		th.func = (void *)bench_watch;
		th.stack = bench_watch_stack;
		th.stack_size = sizeof(bench_watch_stack);
		th.gp_reg = &_gp;
		th.initial_priority = 16;
		if ((tid = CreateThread(&th)) >= 0 && StartThread(tid, NULL) >= 0)
			bench_watching = 1;
	}
}

void ps2_bench_text(unsigned char *buf, size_t len, unsigned long long offset)
{
	static const char *const what[2] = { "write", "read" };
	struct offload_bench b;
	char text[1536];
	size_t used = 0, i;

	memset(&b, 0, sizeof(b));
	if (ps2ip_offload(OFFLOAD_OP_BENCH_RESULT, 0, &b, sizeof(b)) < 0 || b.state == 0) {
		used = (size_t)snprintf(text, sizeof(text), "no drive test run: open a file named smbd-bench* for writing\n");
	} else {
		b.dir[sizeof(b.dir) - 1] = 0;
		used = (size_t)snprintf(text, sizeof(text), "drive test in %s, %lu MiB a pass, on the IOP (no network): %s\n",
		                        b.dir, (unsigned long)(b.size >> 20), b.state == 1 ? "running" : "done");
		for (int k = 0; k < 2; k++)
			for (int c = 0; c < 4; c++) {
				uint32_t us = b.us[k * 4 + c];

				if (b.chunk[c] == 0 || used >= sizeof(text))
					continue;
				if (us)
					used += (size_t)snprintf(text + used, sizeof(text) - used, "%-5s %4lu KiB requests: %6lu kB/s\n",
					                         what[k], (unsigned long)(b.chunk[c] >> 10),
					                         (unsigned long)((unsigned long long)b.size * 1000000 / 1024 / us));
			}
		if (b.nb_us && used < sizeof(text))
			used += (size_t)snprintf(text + used, sizeof(text) - used,
			                         "read  %4lu KiB commands, own ATA steps (no waiting): %6lu kB/s, data %s\n",
			                         (unsigned long)(b.chunk[1] >> 10),
			                         (unsigned long)((unsigned long long)b.size * 1000000 / 1024 / b.nb_us),
			                         b.nb_status == 1 ? "matches" : "DIFFERS");
		else if (b.state == 2 && b.nb_status < 0 && used < sizeof(text))
			used += (size_t)snprintf(text + used, sizeof(text) - used, "own ATA steps: error %ld\n",
			                         (long)b.nb_status);
		if (b.cpu_ns[1] && used < sizeof(text))
			used += (size_t)snprintf(text + used, sizeof(text) - used,
			                         "IOP, ns each: semaphore signal+wait %lu, thread ping-pong (2 switches) %lu, "
			                         "DelayThread(100) %lu, clock read %lu, interrupts off+on %lu, memcpy 32 KiB %lu\n",
			                         (unsigned long)b.cpu_ns[0], (unsigned long)b.cpu_ns[1], (unsigned long)b.cpu_ns[2],
			                         (unsigned long)b.cpu_ns[3], (unsigned long)b.cpu_ns[4], (unsigned long)b.cpu_ns[5]);
		if (b.cpu_ns[6] && used < sizeof(text))
			used += (size_t)snprintf(text + used, sizeof(text) - used,
			                         "IOP, 32 KiB: TCP checksum lined up %lu ns (%lu kB/s), from 2 mod 4 %lu ns, copy with "
			                         "checksum into frames %lu ns (%lu kB/s); SPEED register read %lu ns\n",
			                         (unsigned long)b.cpu_ns[6],
			                         (unsigned long)(b.cpu_ns[6] ? 32768ull * 1000000000 / 1024 / b.cpu_ns[6] : 0),
			                         (unsigned long)b.cpu_ns[7], (unsigned long)b.cpu_ns[8],
			                         (unsigned long)(b.cpu_ns[8] ? 32120ull * 1000000000 / 1024 / b.cpu_ns[8] : 0),
			                         (unsigned long)b.cpu_ns[9]);
		if (used < sizeof(text))
			used += (size_t)snprintf(text + used, sizeof(text) - used,
			                         "EE, 32 KiB: summed from the IOP's memory %lu ns (%lu kB/s), summed in its own "
			                         "memory %lu ns (%lu kB/s); SIF DMA from the IOP %lu ns (%lu kB/s)\n",
			                         (unsigned long)bench_ee_iop_ns,
			                         (unsigned long)(bench_ee_iop_ns ? 32000000000ull / bench_ee_iop_ns : 0),
			                         (unsigned long)bench_ee_sum_ns,
			                         (unsigned long)(bench_ee_sum_ns ? 32000000000ull / bench_ee_sum_ns : 0),
			                         (unsigned long)b.cpu_ns[10],
			                         (unsigned long)(b.cpu_ns[10] ? 32000000000ull / b.cpu_ns[10] : 0));
		if (b.error && used < sizeof(text))
			used += (size_t)snprintf(text + used, sizeof(text) - used, "error %ld after %lu passes\n",
			                         (long)b.error, (unsigned long)b.step);
	}
	if (used > sizeof(text))
		used = sizeof(text);
	for (i = 0; i < len; i++)
		buf[i] = offset + i < used ? (unsigned char)text[offset + i] : (offset + i == len - 1 ? '\n' : ' ');
}

int ps2_offload_size(int sock, const uint8_t file_id[16], uint64_t *size)
{
	uint8_t arg[16];
	int s = ps2sdk_get_iop_fd(sock);

	memcpy(arg, file_id, 16);
	if (s < 0 || ps2ip_offload(9 /* OFFLOAD_OP_FILESIZE */, s, arg, sizeof(arg)) < 0)
		return -1;
	memcpy(size, arg, sizeof(*size));
	return 0;
}

uint32_t ps2_offload_write_error(int sock, const uint8_t file_id[16])
{
	uint8_t arg[16];
	int s = ps2sdk_get_iop_fd(sock), r;

	memcpy(arg, file_id, 16);
	if (s < 0)
		return 0;
	r = ps2ip_offload(13 /* OFFLOAD_OP_WR_ERROR */, s, arg, sizeof(arg));
	return r > 0 ? (uint32_t)r : r < -1 ? (uint32_t)r : 0;
}

int ps2_offload_setsize(int sock, const uint8_t file_id[16], uint64_t size)
{
	uint8_t arg[24];
	int s = ps2sdk_get_iop_fd(sock), r;

	memcpy(arg, file_id, 16);
	memcpy(arg + 16, &size, sizeof(size));
	if (s < 0)
		return -1;
	r = ps2ip_offload(10 /* OFFLOAD_OP_SETSIZE */, s, arg, sizeof(arg));
	return r == 0 ? 0 : r == -2 ? -2 : -1;
}

/* ps2ip-nm's event trace (PS2_PROF builds), when it has recorded: to usb0:/smbd-trace.bin, its events as they are
   (two u32 each: the IOP's 36.864 MHz clock, code << 24 | arg) */
static void trace_dump(int s)
{
	static uint32_t ev[38 * 2];
	uint32_t idx = 0;
	FILE *f = NULL;
	int n;

	for (;;) {
		ev[0] = idx;
		if ((n = ps2ip_offload(12 /* OFFLOAD_OP_TRACE */, s, ev, sizeof(ev))) <= 0)
			break;
		if (f == NULL && (idx > 0 || n == 38) && (f = fopen("usb0:/smbd-trace.bin", "wb")) == NULL)
			return;
		if (f != NULL)
			fwrite(ev, 8, (size_t)n, f);
		idx += (uint32_t)n;
		if (n < 38)
			break;
	}
	if (f != NULL) {
		fclose(f);
		smbd_log("event trace: %lu events to usb0:/smbd-trace.bin", (unsigned long)idx);
	}
}

void ps2_offload_unregister(int sock, const uint8_t file_id[16])
{
	uint8_t arg[16];
	uint32_t st[28] = { 0 }, b[73] = { 0 }; /* ps2ips' offload_stats; ps2ip-nm's bulk counters, the SMAP driver's timing */
	int s = ps2sdk_get_iop_fd(sock);

	if (sums_open_files > 0)
		sums_open_files--; /* (also when the connection is gone) */
	sums_last_open = time(NULL);
	if (s < 0)
		return;
	memcpy(arg, file_id, 16);
	ps2ip_offload(OFFLOAD_OP_UNREGISTER, s, arg, sizeof(arg));
	if (smbd_trace)
		trace_dump(s);
	if (smbd_trace && ps2ip_offload(OFFLOAD_OP_STATS, s, st, sizeof(st)) == 0 &&
	    ps2ip_offload(OFFLOAD_OP_BULK, s, b, sizeof(b)) == 0)
		smbd_log("offload on socket %d: %lu READs answered on the IOP (%lu KiB), %lu WRITEs taken (%lu KiB), %lu "
		         "PDUs to the EE, %lu drive errors; bulk: %lu segments in %lu ms, %lu of %lu pure ACKs taken, %lu "
		         "sent again, %lu timeouts, %lu waits for the drive, %lu sent from where the data lies; received past lwIP: %lu segments, %lu ACKs, %lu "
		         "dropped, %lu window updates, %lu frames to lwIP, %lu copied in, %lu waits for room, %lu ACKs when the client paused",
		         sock, (unsigned long)st[0], (unsigned long)st[1], (unsigned long)st[4], (unsigned long)st[5],
		         (unsigned long)st[2], (unsigned long)st[3],
		         (unsigned long)b[3], (unsigned long)b[6] / 1000, (unsigned long)b[1], (unsigned long)b[0],
		         (unsigned long)b[7], (unsigned long)b[8], (unsigned long)b[10], (unsigned long)b[18],
		         (unsigned long)b[11],
		         (unsigned long)b[12], (unsigned long)b[13], (unsigned long)b[14], (unsigned long)b[15],
		         (unsigned long)b[16], (unsigned long)b[17], (unsigned long)b[41]);
	/* the bulk sends' time (16-cycle units of 36.864 MHz: / 2304 is ms) */
	if (smbd_trace && b[3] != 0)
		smbd_log("bulk send time, ms: polling Rx %lu, drive pump %lu, building segments %lu, to the SMAP %lu, "
		         "idle (window full) %lu, waiting for data %lu",
		         (unsigned long)(b[19] / 2304), (unsigned long)(b[20] / 2304), (unsigned long)(b[21] / 2304),
		         (unsigned long)(b[22] / 2304), (unsigned long)(b[23] / 2304), (unsigned long)(b[24] / 2304));
	if (smbd_trace && b[3] != 0)
		smbd_log("SMAP driver time, ms: Tx DMA finish wait %lu (%lu of the finishes waited), its PIO tail and BD %lu, "
		         "sent BDs freed %lu, netman's queue %lu, next DMA started %lu, SmapTxDirect whole %lu, Rx handled %lu",
		         (unsigned long)(b[25] / 2304), (unsigned long)b[32], (unsigned long)(b[26] / 2304),
		         (unsigned long)(b[27] / 2304), (unsigned long)(b[28] / 2304), (unsigned long)(b[29] / 2304),
		         (unsigned long)(b[30] / 2304), (unsigned long)(b[31] / 2304));
	if (smbd_trace && b[3] != 0)
		smbd_log("bulk send loop: %lu passes, %lu only waiting for the SMAP (%lu ms), %lu segments the FIFO had no room for; "
		         "%lu segments summed by the file's table (%lu taken from tables in all, %lu table reads, %lu READs "
		         "a table could not serve)",
		         (unsigned long)b[33], (unsigned long)b[34], (unsigned long)(b[35] / 2304), (unsigned long)b[36],
		         (unsigned long)b[37], (unsigned long)st[6], (unsigned long)st[7], (unsigned long)st[8]);
	if (smbd_trace && b[3] != 0)
		smbd_log("bulk send passes whole %lu ms (of %lu ms sending), the source's release %lu ms, data ready %lu ms",
		         (unsigned long)(b[38] / 2304), (unsigned long)b[6] / 1000, (unsigned long)(b[39] / 2304),
		         (unsigned long)(b[40] / 2304));
	if (smbd_trace && st[11] != 0)
		smbd_log("writer thread: %lu buffers, %lu KiB in %lu ms writing (%lu kB/s while writing), %lu ms waiting for data",
		         (unsigned long)st[11], (unsigned long)st[14], (unsigned long)st[12] / 1000,
		         (unsigned long)(st[12] ? (uint64_t)st[14] * 1024000 / st[12] : 0), (unsigned long)st[13] / 1000);
	if (smbd_trace && (b[42] != 0 || b[43] != 0))
		smbd_log("bulk receive: %lu frames written over by SMAP before their data was read; SMAP's Rx read pointer at "
		         "2 mod 4: %s (read %08lx)",
		         (unsigned long)b[42], b[43] == 1 ? "taken (a payload can go lined up)" : b[43] == 2 ? "by words only" :
		                               b[43] == 3 ? "neither" : "not tried", (unsigned long)b[44]);
	if (smbd_trace && b[52] != 0 && (b[57] != 0 || b[59] != 0))
		smbd_log("bulk receive parts (16-cycle units, counts): next %lu look %lu big DMA %lu/%lu small DMA %lu/%lu check %lu "
		         "pump %lu window %lu; frames %lu, looks %lu, sink %lu, read %lu, done %lu, ack %lu, loop %lu",
		         (unsigned long)b[55], (unsigned long)b[56], (unsigned long)b[57], (unsigned long)b[58],
		         (unsigned long)b[59], (unsigned long)b[60], (unsigned long)b[61], (unsigned long)b[62],
		         (unsigned long)b[63], (unsigned long)b[52], (unsigned long)b[53], (unsigned long)b[47],
		         (unsigned long)b[46], (unsigned long)b[48], (unsigned long)b[49], (unsigned long)b[51]);
	if (smbd_trace && b[52] != 0 && b[57] != 0)
		smbd_log("bulk receive parts 2: small frames' bytes %lu; lent saved %lu, headers out and lent back %lu, room %lu; "
		         "whole DMA: before %lu, SpdDmaTransfer %lu, PIO tail %lu, stopped %lu",
		         (unsigned long)b[64], (unsigned long)b[65], (unsigned long)b[66], (unsigned long)b[67],
		         (unsigned long)b[68], (unsigned long)b[69], (unsigned long)b[70], (unsigned long)b[71]);
	if (smbd_trace && b[72] != 0)
		smbd_log("bulk receive: %lu frames taken by smap.irx's hand-written receive", (unsigned long)b[72]);
	if (smbd_trace && b[52] != 0 && b[51] != 0)
		smbd_log("bulk receive time, ms: frames' headers %lu, their data %lu, the sink and window %lu, freeing them %lu, "
		         "ACKs %lu, sleeping with nothing there %lu; the loop whole %lu; %lu frames in %lu looks, %lu in one DMA",
		         (unsigned long)(b[45] / 2304), (unsigned long)(b[46] / 2304), (unsigned long)(b[47] / 2304),
		         (unsigned long)(b[48] / 2304), (unsigned long)(b[49] / 2304), (unsigned long)(b[50] / 2304),
		         (unsigned long)(b[51] / 2304), (unsigned long)b[52], (unsigned long)b[53], (unsigned long)b[54]);
	if (smbd_trace && st[15] != 0)
		smbd_log("written past FatFs: %lu buffers in %lu ATA commands; ms starting them %lu, moving data %lu, waiting "
		         "for their end %lu; %lu steps, %lu with nothing ready",
		         (unsigned long)st[15], (unsigned long)st[16], (unsigned long)st[17] / 1000, (unsigned long)st[18] / 1000,
		         (unsigned long)st[19] / 1000, (unsigned long)st[20], (unsigned long)st[21]);
	if (smbd_trace && st[11] != 0)
		smbd_log("writer: ms moving data back into line %lu, growing the allocation %lu (%lu times); the EE moved %lu "
		         "buffers (%lu ms there and back, %lu without an answer)",
		         (unsigned long)st[22] / 1000, (unsigned long)st[23] / 1000, (unsigned long)st[24],
		         (unsigned long)st[25], (unsigned long)st[26] / 1000, (unsigned long)st[27]);
	if (smbd_trace && st[25] != 0)
		smbd_log("EE moving WRITE data into line: %lu sent back, %lu retries (SIF queue full), %lu requests dropped, "
		         "priority %d", (unsigned long)ee_shift_done_count, (unsigned long)ee_shift_retries,
		         (unsigned long)ee_shift_dropped, ee_shift_prio);
	if (smbd_trace)
		smbd_log("IOP memory: largest free block %lu KiB, %lu KiB free in all", (unsigned long)st[9] / 1024,
		         (unsigned long)st[10] / 1024);
}
#endif

#ifdef SMBD_PS2_EXEC
#include <elf-loader.h>

/* make ps2 PS2_EXEC=1, for testing new builds: reading a file named smbd-exec* (fs.c) runs it in place of
   this one, so a build uploaded to a share can be started without going to the PS2. ps2sdk's elf-loader
   has the IOP load it with the drivers loaded here (usb0: and the others), then resets the IOP and jumps
   to it; the screen's colour shows how far it got (magenta: the file could not be loaded). */
void ps2_exec(const char *path)
{
#ifdef SMBD_PS2_OFFLOAD
	uint32_t m[4] = { 0 };

	/* ps2ips' buffers given up first: the loader loads the program through the IOP as it is now, and an exec
	   after reads (the ring, the other buffers taken) has failed back to the browser */
	if (ps2ip_offload(8 /* OFFLOAD_OP_RELEASE */, 0, m, sizeof(m)) == 0)
		smbd_log("IOP memory before running it: largest free block %lu KiB, %lu KiB in all; after ps2ips let go of "
		         "its buffers %lu KiB, %lu KiB",
		         (unsigned long)m[0] / 1024, (unsigned long)m[1] / 1024, (unsigned long)m[2] / 1024,
		         (unsigned long)m[3] / 1024);
#endif
	smbd_log("running %s", path);
	sbv_patch_disable_prefix_check();
	LoadELFFromFile(path, 0, NULL);
	smbd_log("%s could not be run", path);
}
#endif

#ifdef SMBD_PS2_LOGHOST
/* The log, which on a PS2 has nowhere to go, to a computer: make ps2 PS2_LOGHOST=a.b.c.d (PS2_TRACE=1 to
   log every request too) and read it there with, for example, nc -klu 5140. A line a datagram, the
   milliseconds since start first. */
void ps2_log_udp(const char *line)
{
	static int fd = -1;
	static struct sockaddr_in to;
	char buf[600];
	int n;

	if (fd < 0) {
		if ((fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
			return;
		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_port = htons(5140);
		to.sin_addr.s_addr = dotted_net(SMBD_PS2_LOGHOST);
	}
	n = snprintf(buf, sizeof(buf), "%lu %s\n", (unsigned long)clock() * 1000 / CLOCKS_PER_SEC, line);
	sendto(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1), 0, (struct sockaddr *)&to, sizeof(to));
}
#endif

/* ---- no discovery on the PS2 ---------------------------------------------------------------------------- */

char smbd_name[16] = "PS2";

void names_set(const char *console_name)
{
	if (console_name && *console_name)
		snprintf(smbd_name, sizeof(smbd_name), "%s", console_name);
}

const char *names_label(void)
{
	return "ps2";
}

void names_start(void)
{
}

void wsd_start(void)
{
}

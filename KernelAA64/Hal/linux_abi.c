/**
 * Linux syscall numbers from x8, for PROCESS_TYPE_LINUX guests.
 * Each call lands on a kernel path that already exists. clone/futex are
 * the pthread piece: they share the process address space and block on
 * the scheduler lists that PE threads already use.
 */

#include <stdint.h>
#include <string.h>
#include <_null.h>
#include <process.h>
#include <loader.h>
#include <clean.h>
#include <Serv/sysserv.h>
#include <Hal/AA64/sched.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <Hal/AA64/aa64cpu.h>
#include <Mm/mmap.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Fs/vfs.h>
#include <Fs/pipe.h>
#include <Net/socket.h>
#include <Cap/capability.h>
#include <Drivers/uart.h>
#include <timer.h>
#include <Sync/futex.h>
#include <Mm/weight_store.h>
#include <fixup.h>
#include <Hal/linux_mm.h>
#include <Hal/linux_signal.h>
#include <Hal/linux_proc.h>
#include <Hal/linux_procfs.h>
#include <Ipc/binder.h>
#include <Sound/sound.h>
#include <Hal/linux_shm.h>
#include <Hal/linux_props.h>
#include <Fs/initrd.h>
#include <Fs/Fat/Fat.h>
#include <Hal/AA64/aa64smp.h>

#define LNX_ENOSYS 38
#define LNX_ESRCH 3
#define LNX_EAGAIN 11
#define LNX_ENOMEM 12
#define LNX_EFAULT 14
#define LNX_EINVAL 22
#define LNX_ENOTTY 25
#define LNX_EBADF 9
#define LNX_ENOENT 2
#define LNX_EIO 5
#define LNX_ETIMEDOUT 110
#define LNX_EMFILE 24
#define LNX_EEXIST 17
#define LNX_ECHILD 10
#define LNX_ENOTCONN 107
#define LNX_EPIPE 32
/* Linux syscall numbers from here call XenevaOS (Android/xewin/xewin.h) */
#define LNX_XENEVA_GATE 0x8000
extern int64_t AuXenevaGateCall(uint32_t n, int64_t a0, int64_t a1, int64_t a2, int64_t a3,
								int64_t a4, int64_t a5);
#define LNX_EOPNOTSUPP 95
#define LNX_EPERM 1
#define LNX_ESPIPE 29

#define LNX_O_DIRECTORY 040000
#define LNX_AT_EMPTY_PATH 0x1000
#define LNX_F_DUPFD 0
#define LNX_F_DUPFD_CLOEXEC 1030
#define LNX_STATX_BASIC (1u | 2u | 0x200u)

#define LNX_CLONE_VM 0x00000100
#define LNX_CLONE_FILES 0x00000400
#define LNX_CLONE_VFORK 0x00004000
#define LNX_O_CLOEXEC 0x80000
#define LNX_CLONE_SETTLS 0x00080000
#define LNX_CLONE_PARENT_SETTID 0x00100000
#define LNX_CLONE_CHILD_CLEARTID 0x00200000
#define LNX_CLONE_CHILD_SETTID 0x01000000

#define LNX_PROT_READ 1
#define LNX_MAP_FIXED 0x10
#define LNX_MAP_ANON 0x20

#define LNX_PR_SET_NAME 15
#define LNX_PR_GET_NAME 16
#define LNX_PR_SET_TAGGED_ADDR_CTRL 55
#define LNX_PR_GET_TAGGED_ADDR_CTRL 56

extern int hwrng_read_bytes(void* buf, unsigned int max);

static uint64_t enosys_seen[8];
static int pipe_seq;

/* AF_UNIX sockets (below) */
typedef struct _lnx_msg_ {
	struct _lnx_msg_* next;
	uint32_t len; /* bytes in data */
	uint32_t off; /* bytes already received (stream sockets) */
	uint8_t data[];
} lnx_msg;

typedef struct _lnx_unix_ {
	int type;	  /* SOCK_STREAM 1, SOCK_DGRAM 2, SOCK_SEQPACKET 5 */
	bool logd;	  /* /dev/socket/logdw */
	bool propsvc; /* /dev/socket/property_service */
	bool has_reply;
	uint32_t reply;
	/* one end of a socketpair: what the other end sent, oldest first */
	bool paired;
	bool peer_gone;
	struct _lnx_unix_* peer;
	lnx_msg* head;
	lnx_msg* tail;
	uint32_t queued;
} lnx_unix;
#define LNX_UNIX_QUEUE_MAX (256 * 1024)
static lnx_unix* linux_unixsock(AuVFSNode* node);
static int64_t linux_unix_send(lnx_unix* u, const void* iovv, int count);
static int64_t linux_unix_recv(AuProcess* proc, int fd, lnx_unix* u, const void* iovv, int count, bool dontwait,
							   uint32_t* trunc);
static void linux_note_map(AuProcess* proc, uint64_t start, size_t len, uint64_t off, const char* path);
static void linux_fill_stat(void* buf, AuVFSNode* node);
static int linux_lowest(AuProcess* proc, int fd);
bool AuLinuxAddrName(AuProcess* proc, uint64_t addr, char* out, size_t cap, uint64_t* file_off);

static AuProcess* linux_current(void) {
	AA64Thread* thr = AuGetCurrentThread();
	if (!thr)
		return NULL;
	AuProcess* proc = (AuProcess*)thr->procSlot;
	if (!proc)
		proc = AuProcessFindThread(thr);
	if (!proc)
		proc = AuProcessFindSubThread(thr);
	return proc;
}

static int64_t linux_enosys(uint64_t nr) {
	uint64_t bit = (uint64_t)1 << (nr & 63);
	uint64_t word = nr >> 6;
	if (word < 8 && (enosys_seen[word] & bit) == 0) {
		enosys_seen[word] |= bit;
		UARTDebugOut("[linux]: unimplemented syscall %d\r\n", (int)nr);
	}
	return -LNX_ENOSYS;
}

/*
 * Android's shared storage is XenevaOS's own file system: an app's
 * /storage/emulated/0 (and the older names for it, /sdcard,
 * /storage/self/primary, /mnt/sdcard) is "/". Apps and their libraries
 * compute folders from that prefix (a file right at "/" has no parent
 * folder to them), so they get Android's names and the kernel takes them
 * off here, where every path a guest passes is copied in.
 */
static const char* const lnx_storage_alias[] = {"/storage/emulated/0", "/storage/self/primary", "/sdcard",
												 "/mnt/sdcard"};

static void linux_storage_alias(char* path) {
	for (size_t i = 0; i < sizeof(lnx_storage_alias) / sizeof(lnx_storage_alias[0]); i++) {
		size_t n = strlen(lnx_storage_alias[i]);
		if (strncmp(path, lnx_storage_alias[i], n) != 0 || (path[n] != 0 && path[n] != '/'))
			continue;
		if (path[n] == 0) {
			path[0] = '/';
			path[1] = 0;
		} else
			memmove(path, path + n, strlen(path + n) + 1);
		return;
	}
}

/* the root of shared storage, by one of Android's names (a directory
 * opened so lists XenevaOS's files without Android's own trees) */
static bool linux_storage_root(const char* upath) {
	char p[64];
	size_t i;
	if (!upath)
		return false;
	for (i = 0; i < sizeof(p) - 1; i++) {
		p[i] = upath[i];
		if (!p[i])
			break;
	}
	p[i] = 0;
	while (i > 1 && p[i - 1] == '/')
		p[--i] = 0;
	for (size_t k = 0; k < sizeof(lnx_storage_alias) / sizeof(lnx_storage_alias[0]); k++)
		if (!strcmp(p, lnx_storage_alias[k]))
			return true;
	return false;
}

#define LNX_STORAGE_VIEW "/storage/emulated/0"

/* what shared storage does not show: Android's system trees, the APKs and
 * app data, the kernel's generated file systems, boot files */
static bool linux_storage_hidden(const char* name) {
	static const char* const hidden[] = {"system", "system_ext", "vendor", "product", "odm", "apex", "apps",
										 "data", "linkerconfig", "etc", "java", "proc", "dev", "sys", "efi"};
	for (size_t i = 0; i < sizeof(hidden) / sizeof(hidden[0]); i++) {
		const char* a = hidden[i];
		const char* b = name;
		while (*a && *b && (*b | 0x20) == *a)
			a++, b++;
		if (!*a && !*b)
			return true;
	}
	return false;
}

static int copy_user_str(char* dst, size_t cap, const char* src) {
	if (!src || !dst || cap == 0)
		return -LNX_EFAULT;
	for (size_t i = 0; i < cap - 1; i++) {
		char c = src[i];
		dst[i] = c;
		if (!c) {
			if (dst[0] == '/')
				linux_storage_alias(dst);
			return 0;
		}
	}
	dst[cap - 1] = 0;
	return -LNX_EINVAL;
}

static int linux_open_mode(int flags) {
	/* O_DIRECTORY is not a kernel open mode. Drop it so it cannot fail the open. */
	flags &= ~LNX_O_DIRECTORY;
	int mode = FILE_OPEN_READ_ONLY;
	int acc = flags & 3;
	if (acc == 1 || acc == 2)
		mode |= FILE_OPEN_WRITE;
	if (flags & 0100)
		mode |= FILE_OPEN_CREAT | FILE_OPEN_WRITE;
	return mode;
}

static int linux_domain(int domain) {
	if (domain == 2)
		return AF_INET;
	if (domain == 10)
		return AF_INET6;
	return -1;
}

static void linux_fix_sockaddr(sockaddr* dst, const sockaddr* src, socklen_t len) {
	memset(dst, 0, sizeof(sockaddr));
	if (!src || len < 2)
		return;
	memcpy(dst, src, len > sizeof(sockaddr) ? sizeof(sockaddr) : len);
	if (dst->sa_family == 2)
		dst->sa_family = AF_INET;
	else if (dst->sa_family == 10)
		dst->sa_family = AF_INET6;
}

typedef struct _lnx_eventfd_ {
	uint64_t counter;
} lnx_eventfd;

static int linux_is_eventfd(AuVFSNode* node) {
	return node && strcmp(node->filename, "eventfd") == 0;
}

/* a memfd_create descriptor: its node holds a shared memory object */
static LnxShm* linux_memfd(AuVFSNode* node) {
	if (node && node->flags == 0 && strcmp(node->filename, "memfd") == 0)
		return (LnxShm*)node->device;
	return NULL;
}

static int64_t memfd_resize(AuVFSNode* node, uint64_t size) {
	LnxShm* s = linux_memfd(node);
	if (!s)
		return -LNX_EINVAL;
	uint64_t cur = AuLinuxShmSize(s);
	if (*AuLinuxShmSeals(s) & (cur < size ? 0x0004u : cur > size ? 0x0002u : 0u))
		return -LNX_EPERM; /* F_SEAL_GROW / F_SEAL_SHRINK */
	if (!AuLinuxShmResize(s, size))
		return -LNX_ENOMEM;
	node->size = (uint32_t)size;
	return 0;
}

/* read / write at off (-1: at the position, which advances); writes grow it */
static int64_t memfd_io(AuVFSNode* node, void* buf, size_t len, int64_t off, bool write) {
	LnxShm* s = linux_memfd(node);
	uint64_t at = off < 0 ? node->pos : (uint64_t)off;
	if (write) {
		if (*AuLinuxShmSeals(s) & (0x0008u | 0x0010u))
			return -LNX_EPERM; /* F_SEAL_WRITE, F_SEAL_FUTURE_WRITE */
		if (at + len > AuLinuxShmSize(s)) {
			int64_t r = memfd_resize(node, at + len);
			if (r < 0)
				return r;
		}
	}
	size_t n = AuLinuxShmIO(s, at, buf, len, write);
	if (off < 0)
		node->pos = (uint32_t)(at + n);
	return (int64_t)n;
}

static int64_t linux_memfd_create(AuProcess* proc, const char* uname, uint32_t flags) {
	char name[64];
	if (copy_user_str(name, sizeof(name), uname) < 0)
		name[0] = 0;
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	LnxShm* shm = node ? AuLinuxShmCreate(name, 0) : NULL;
	if (!shm) {
		if (node)
			kfree(node);
		return -LNX_ENOMEM;
	}
	memset(node, 0, sizeof(AuVFSNode));
	strcpy(node->filename, "memfd");
	node->device = shm;
	proc->fds[fd] = node;
	char path[96];
	strcpy(path, "/memfd:");
	strncat(path, name, 64);
	strcat(path, " (deleted)");
	AuLinuxFdPathSet(proc, fd, path);
	AuLinuxSetCloexec(proc, fd, (flags & 1) != 0); /* MFD_CLOEXEC */
	/* without MFD_ALLOW_SEALING the seals are fixed: F_SEAL_SEAL */
	if (!(flags & 2))
		*AuLinuxShmSeals(shm) = 0x0001u;
	return fd;
}

/* ---- datafs: applications' data in memory ----
 * /data/data/... and /data/user/...: the FAT driver does not do what
 * programs do with their data (SQLite: writes at offsets, truncation,
 * a shared mapping of its -shm file; SharedPreferences: rename into
 * place). Files here are shared memory objects (Hal/linux_shm.c) opened as
 * memfd descriptors, so every memfd call works on them; directories are
 * names. Nothing survives a reboot yet. */
#define DATAFS_MAX 1024
typedef struct {
	char path[128];
	bool dir;
	LnxShm* shm; /* files */
	uint64_t ino;
} DataEnt;
static DataEnt* datafs;
static uint64_t datafs_ino = 0x44410000;

static bool datafs_owns(const char* path) {
	return !strncmp(path, "/data/data/", 11) || !strncmp(path, "/data/user/", 11);
}

static void datafs_norm(char* p) {
	size_t n = strlen(p);
	while (n > 1 && p[n - 1] == '/')
		p[--n] = 0;
}

static DataEnt* datafs_find(const char* path) {
	if (!datafs)
		return NULL;
	for (int i = 0; i < DATAFS_MAX; i++)
		if (datafs[i].path[0] && !strcmp(datafs[i].path, path))
			return &datafs[i];
	return NULL;
}

/* the parent of path exists (as a datafs directory, or the FAT /data/data) */
static bool datafs_parent_ok(const char* path) {
	char par[128];
	strncpy(par, path, sizeof(par) - 1);
	par[sizeof(par) - 1] = 0;
	char* slash = strrchr(par, '/');
	if (!slash || slash == par)
		return false;
	*slash = 0;
	if (!datafs_owns(par) || !strcmp(par, "/data/data") || !strcmp(par, "/data/user"))
		return true;
	DataEnt* e = datafs_find(par);
	return e && e->dir;
}

static DataEnt* datafs_add(const char* path, bool dir) {
	if (!datafs) {
		datafs = (DataEnt*)kmalloc(sizeof(DataEnt) * DATAFS_MAX);
		if (!datafs)
			return NULL;
		memset(datafs, 0, sizeof(DataEnt) * DATAFS_MAX);
	}
	if (strlen(path) >= sizeof(datafs[0].path))
		return NULL;
	for (int i = 0; i < DATAFS_MAX; i++) {
		if (datafs[i].path[0])
			continue;
		DataEnt* e = &datafs[i];
		strcpy(e->path, path);
		e->dir = dir;
		e->ino = ++datafs_ino;
		e->shm = dir ? NULL : AuLinuxShmCreate(path, 0);
		if (!dir && !e->shm) {
			e->path[0] = 0;
			return NULL;
		}
		return e;
	}
	return NULL;
}

static void datafs_drop(DataEnt* e) {
	if (e->shm)
		AuLinuxShmPut(e->shm); /* open descriptors keep it */
	memset(e, 0, sizeof(*e));
}

/* a stat of a datafs name */
static void datafs_stat(DataEnt* e, void* buf) {
	AuVFSNode fake;
	memset(&fake, 0, sizeof(fake));
	fake.flags = e->dir ? FS_FLAG_DIRECTORY : FS_FLAG_GENERAL;
	fake.size = e->shm ? (uint32_t)AuLinuxShmSize(e->shm) : 0;
	fake.first_block = (uint32_t)e->ino;
	linux_fill_stat(buf, &fake);
}

/* a directory descriptor: the listing walks the table */
typedef struct {
	char path[128];
	int next;
} DataDir;

static DataDir* datafs_dir(AuVFSNode* node) {
	if (node && node->flags == 0 && !strcmp(node->filename, "datadir"))
		return (DataDir*)node->device;
	return NULL;
}

static int64_t datafs_open(AuProcess* proc, const char* path, int flags) {
	DataEnt* e = datafs_find(path);
	bool creat = (flags & 0100) != 0, excl = (flags & 0200) != 0;
	if (e && creat && excl)
		return -LNX_EEXIST;
	if (!e) {
		if (!creat)
			return -LNX_ENOENT;
		if (!datafs_parent_ok(path))
			return -LNX_ENOENT;
		e = datafs_add(path, false);
		if (!e)
			return -LNX_ENOMEM;
	}
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	if (!node)
		return -LNX_ENOMEM;
	memset(node, 0, sizeof(AuVFSNode));
	if (e->dir) {
		DataDir* d = (DataDir*)kmalloc(sizeof(DataDir));
		if (!d) {
			kfree(node);
			return -LNX_ENOMEM;
		}
		strcpy(d->path, e->path);
		d->next = 0;
		strcpy(node->filename, "datadir");
		node->device = d;
	} else {
		if (flags & 01000) /* O_TRUNC */
			AuLinuxShmResize(e->shm, 0);
		AuLinuxShmGet(e->shm);
		strcpy(node->filename, "memfd");
		node->device = e->shm;
		node->size = (uint32_t)AuLinuxShmSize(e->shm);
		if (flags & 02000) /* O_APPEND: from the end (later appends write where it is) */
			node->pos = node->size;
	}
	node->first_block = (uint32_t)e->ino; /* st_ino: SQLite tells files apart by it */
	proc->fds[fd] = node;
	fd = (int)linux_lowest(proc, fd);
	AuLinuxFdPathSet(proc, fd, path);
	AuLinuxSetCloexec(proc, fd, (flags & LNX_O_CLOEXEC) != 0);
	AuLinuxSetNonblock(proc, fd, (flags & 0x800) != 0);
	return fd;
}

static int64_t datafs_rename(const char* from, const char* to) {
	DataEnt* e = datafs_find(from);
	if (!e)
		return -LNX_ENOENT;
	if (!datafs_parent_ok(to))
		return -LNX_ENOENT;
	DataEnt* old = datafs_find(to);
	if (old && old != e)
		datafs_drop(old);
	size_t fl = strlen(from);
	if (e->dir) {
		/* the children move along */
		for (int i = 0; i < DATAFS_MAX; i++) {
			DataEnt* c = &datafs[i];
			if (c != e && c->path[0] && !strncmp(c->path, from, fl) && c->path[fl] == '/') {
				char np[128];
				if (strlen(to) + strlen(c->path + fl) >= sizeof(np))
					return -LNX_EINVAL;
				strcpy(np, to);
				strcat(np, c->path + fl);
				strcpy(c->path, np);
			}
		}
	}
	strcpy(e->path, to);
	return 0;
}

/* ---- timerfd ---- */

typedef struct {
	uint64_t next_us;	  /* the next expiry (AuGetCurrentUS), 0: disarmed */
	uint64_t interval_us; /* 0: once */
	bool nonblock;
} lnx_timerfd;

static lnx_timerfd* linux_timerfd(AuVFSNode* node) {
	if (node && node->flags == 0 && strcmp(node->filename, "timerfd") == 0)
		return (lnx_timerfd*)node->device;
	return NULL;
}

/* expirations since the last read (the timer moves on) */
static uint64_t timerfd_take(lnx_timerfd* t) {
	uint64_t now = AuGetCurrentUS();
	if (!t->next_us || now < t->next_us)
		return 0;
	uint64_t n = 1;
	if (t->interval_us) {
		n += (now - t->next_us) / t->interval_us;
		t->next_us += n * t->interval_us;
	} else {
		t->next_us = 0;
	}
	return n;
}

static int64_t linux_timerfd_create(AuProcess* proc, int flags) {
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	lnx_timerfd* t = node ? (lnx_timerfd*)kmalloc(sizeof(lnx_timerfd)) : NULL;
	if (!t) {
		if (node)
			kfree(node);
		return -LNX_ENOMEM;
	}
	memset(node, 0, sizeof(AuVFSNode));
	memset(t, 0, sizeof(*t));
	t->nonblock = (flags & 0x800) != 0; /* TFD_NONBLOCK */
	strcpy(node->filename, "timerfd");
	node->device = t;
	proc->fds[fd] = node;
	AuLinuxSetCloexec(proc, fd, (flags & 0x80000) != 0); /* TFD_CLOEXEC */
	return fd;
}

static uint64_t ts_us(const int64_t* ts) {
	return (uint64_t)ts[0] * 1000000ULL + (uint64_t)ts[1] / 1000;
}

static void us_ts(uint64_t us, int64_t* ts) {
	ts[0] = (int64_t)(us / 1000000ULL);
	ts[1] = (int64_t)(us % 1000000ULL) * 1000;
}

/* timerfd_settime(fd, flags, new {interval, value}, old) */
static int64_t linux_timerfd_settime(AuProcess* proc, int fd, int flags, const int64_t* nv, int64_t* ov) {
	lnx_timerfd* t = (fd >= 0 && fd < FILE_DESC_PER_PROCESS) ? linux_timerfd(proc->fds[fd]) : NULL;
	if (!t)
		return -LNX_EINVAL;
	uint64_t now = AuGetCurrentUS();
	if (ov) {
		us_ts(t->interval_us, ov);
		us_ts(t->next_us > now ? t->next_us - now : 0, ov + 2);
	}
	if (!nv)
		return -LNX_EFAULT;
	t->interval_us = ts_us(nv);
	uint64_t value = ts_us(nv + 2);
	if (!value) {
		t->next_us = 0;
	} else if (flags & 1) { /* TFD_TIMER_ABSTIME: clocks here read the wall time */
		int64_t sec, nsec;
		AuGetWalltime(&sec, &nsec);
		uint64_t wall = (uint64_t)sec * 1000000ULL + (uint64_t)nsec / 1000;
		t->next_us = now + (value > wall ? value - wall : 0);
		if (t->next_us == 0)
			t->next_us = 1;
	} else {
		t->next_us = now + value;
	}
	return 0;
}

static int64_t linux_timerfd_read(AuVFSNode* node, void* buf, size_t len, int fd) {
	lnx_timerfd* t = linux_timerfd(node);
	if (len < 8)
		return -LNX_EINVAL;
	uint64_t n = timerfd_take(t);
	if (n) {
		AuLinuxWaitDone();
		memcpy(buf, &n, 8);
		return 8;
	}
	if (t->nonblock || !t->next_us)
		return t->nonblock ? -LNX_EAGAIN : -LNX_EINVAL;
	uint64_t now = AuGetCurrentUS();
	uint64_t ms = t->next_us > now ? (t->next_us - now + 999) / 1000 : 1;
	return AuLinuxWaitRestart((uint64_t)fd, ms > 50 ? 50 : ms);
}

static int linux_is_binder(AuVFSNode* node) {
	return node && node->flags == 0 && strcmp(node->filename, "binder") == 0;
}

/*
 * /dev/sound for Linux guests (Android's media player in AppHost). The
 * sound layer keys a client by thread: the thread that registers is the
 * one whose writes are heard. A guest gets the calls a player needs, with
 * XenevaOS's own codes and control block; nothing that writes through a
 * pointer it carries (the card list), and no query of a thread that never
 * registered (the layer would not find its DSP).
 */
static bool linux_is_sound(AuVFSNode* node) {
	return node && (node->flags & FS_FLAG_DEVICE) && node->iocontrol && strcmp(node->filename, "sound") == 0;
}

static int64_t linux_sound_ioctl(AuVFSNode* node, uint32_t code, void* uarg) {
	switch (code) {
	case 100: /* SOUND_REGISTER_SNDPLR */
	case 106: /* SOUND_SET_VOLUME */
	case 107: /* SOUND_GET_VOLUME */
	case 108: /* SOUND_MUTE_ENABLE */
	case 109: /* SOUND_MUTE_DISABLE */
	case 111: /* SOUND_UNREGISTER_SNDPLR */
		break;
	default:
		return -LNX_EINVAL;
	}
	AuFileIOControl ctl;
	memset(&ctl, 0, sizeof(ctl));
	if (uarg && __bordoisila_copy_from_user(&ctl, uarg, sizeof(ctl)))
		return -LNX_EFAULT;
	if (code == 100) {
		/* one registration per thread: a second would leave the first
		 * (and its page) in the list for good, so it replaces it */
		AuThread* t = AuGetCurrentThread();
		if (t)
			AuSoundRemoveDSP(t->thread_id);
	}
	int rc = AuVFSNodeIOControl(node, (int)code, &ctl);
	if (uarg && __bordoisila_copy_to_user(uarg, &ctl, sizeof(ctl)))
		return -LNX_EFAULT;
	return rc;
}

/* /dev/binder, /dev/hwbinder, /dev/vndbinder (or under /dev/binderfs) */
static int linux_binder_ctx(const char* path) {
	const char* n = NULL;
	if (strncmp(path, "/dev/binderfs/", 14) == 0)
		n = path + 14;
	else if (strncmp(path, "/dev/", 5) == 0)
		n = path + 5;
	if (!n)
		return -1;
	if (strcmp(n, "binder") == 0)
		return BINDER_CTX_BINDER;
	if (strcmp(n, "hwbinder") == 0)
		return BINDER_CTX_HWBINDER;
	if (strcmp(n, "vndbinder") == 0)
		return BINDER_CTX_VNDBINDER;
	return -1;
}

static int64_t linux_eventfd_write(AuVFSNode* node, const void* buf, size_t len) {
	lnx_eventfd* ev = node ? (lnx_eventfd*)node->device : NULL;
	if (!ev || !buf || len != 8)
		return -LNX_EINVAL;
	uint64_t add = 0;
	memcpy(&add, buf, 8);
	ev->counter += add;
	return 8;
}

static int64_t linux_eventfd_read(AuVFSNode* node, void* buf, size_t len) {
	lnx_eventfd* ev = node ? (lnx_eventfd*)node->device : NULL;
	if (!ev || !buf || len != 8)
		return -LNX_EINVAL;
	if (ev->counter == 0)
		return -LNX_EAGAIN;
	memcpy(buf, &ev->counter, 8);
	ev->counter = 0;
	return 8;
}

static int64_t linux_write_fd(int fd, const void* buf, size_t len) {
	AuProcess* proc = linux_current();
	if (!proc || fd < 0 || fd >= FILE_DESC_PER_PROCESS)
		return -LNX_EBADF;
	if (!buf && len)
		return -LNX_EFAULT;
	if (linux_memfd(proc->fds[fd]))
		return memfd_io(proc->fds[fd], (void*)buf, len, -1, true);
	/* stdout / stderr reach the serial log when they are a console, /dev/null
	 * (a desktop program) or nothing; a pipe or file gets the bytes only */
	AuVFSNode* out = proc->fds[fd];
	bool to_serial = (fd == 1 || fd == 2) &&
					 (!out || AuLinuxDevIs(out) || (out->flags & (FS_FLAG_DEVICE | FS_FLAG_TTY)));
	if (!to_serial && AuLinuxDevIs(out))
		return AuLinuxDevIO(out, (void*)buf, len, true);
	if (to_serial) {
		char tmp[128];
		size_t off = 0;
		const char* src = (const char*)buf;
		while (off < len) {
			size_t n = len - off;
			if (n > sizeof(tmp) - 1)
				n = sizeof(tmp) - 1;
			memcpy(tmp, src + off, n);
			tmp[n] = 0;
			UARTDebugOut("%s", tmp);
			off += n;
		}
		if (!out || AuLinuxDevIs(out))
			return (int64_t)len;
	}
	if (linux_is_eventfd(proc->fds[fd]))
		return linux_eventfd_write(proc->fds[fd], buf, len);
	if (linux_unixsock(proc->fds[fd])) {
		struct {
			const void* b;
			uint64_t l;
		} one = {buf, len};
		return linux_unix_send(linux_unixsock(proc->fds[fd]), &one, 1);
	}
	if (!proc->fds[fd])
		return -LNX_EBADF;
	size_t n = WriteFile(fd, (void*)buf, len);
	if (n == 0 && len)
		return -LNX_EIO;
	return (int64_t)n;
}

/*
 * A regular file read at a byte position. XenevaOS's FAT read keeps a
 * cluster cursor and resets the byte position after each read, so a read
 * ending inside a cluster made the next start at the following one (Java's
 * zip code, reading in small pieces, saw garbage). Linux guests' file
 * positions are this layer's: node->pos is the byte position, set by
 * lseek and moved by read; each read places the cursor there first.
 * off < 0: at node->pos, which advances; else at off (pread).
 */
static int64_t linux_file_read(AuVFSNode* node, void* buf, size_t len, int64_t off) {
	AuVFSNode* fsys = (AuVFSNode*)node->device;
	if (!fsys)
		fsys = AuVFSFind("/");
	uint64_t pos = off < 0 ? node->pos : (uint64_t)off;
	if (!fsys || pos >= node->size || !len)
		return 0;
	if (len > node->size - pos)
		len = (size_t)(node->size - pos);
	uint32_t keep_pos = node->pos;
	node->current = AuVFSGetBlockFor(fsys, node, pos);
	size_t got = AuVFSNodeRead(fsys, node, (uint64_t*)buf, (uint32_t)len);
	if (got > len)
		got = 0;
	node->pos = off < 0 ? (uint32_t)(pos + got) : keep_pos;
	return (int64_t)got;
}

static bool linux_is_regular(AuVFSNode* node) {
	return node && (node->flags & FS_FLAG_GENERAL) &&
		   !(node->flags & (FS_FLAG_DEVICE | FS_FLAG_PIPE | FS_FLAG_SOCKET | FS_FLAG_TTY | FS_FLAG_DIRECTORY));
}

static int64_t linux_read_fd(int fd, void* buf, size_t len) {
	if (fd < 0 || fd >= FILE_DESC_PER_PROCESS)
		return -LNX_EBADF;
	AuProcess* proc = linux_current();
	AuVFSNode* node = proc ? proc->fds[fd] : NULL;
	if (linux_is_eventfd(node))
		return linux_eventfd_read(node, buf, len);
	if (AuLinuxGenIs(node))
		return buf ? AuLinuxGenRead(node, buf, len, -1) : -LNX_EFAULT;
	if (linux_memfd(node))
		return buf ? memfd_io(node, buf, len, -1, false) : -LNX_EFAULT;
	if (AuLinuxDevIs(node))
		return buf ? AuLinuxDevIO(node, buf, len, false) : -LNX_EFAULT;
	if (linux_timerfd(node))
		return buf ? linux_timerfd_read(node, buf, len, fd) : -LNX_EFAULT;
	if (linux_unixsock(node) && linux_unixsock(node)->paired) {
		struct {
			void* b;
			uint64_t l;
		} one = {buf, len};
		return linux_unix_recv(proc, fd, linux_unixsock(node), &one, 1, false, NULL);
	}
	if (node && (node->flags & FS_FLAG_PIPE) && node->device &&
		AuPipeUnread((AuPipe*)node->device) == 0) {
		/* empty: end of file once nobody else holds the pipe (each
		 * descriptor of either end holds one reference), else wait */
		AuPipe* pp = (AuPipe*)node->device;
		if (pp->refcount <= 1)
			return 0;
		if (AuLinuxGetNonblock(proc, fd))
			return -LNX_EAGAIN;
		return AuLinuxWaitRestart((uint64_t)fd, 2);
	}
	AuLinuxWaitDone();
	if (linux_unixsock(node)) {
		lnx_unix* u = linux_unixsock(node);
		if (!u->has_reply || len < 4)
			return u->propsvc ? 0 : -LNX_EAGAIN;
		memcpy(buf, &u->reply, 4);
		u->has_reply = false;
		return 4;
	}
	if (!buf)
		return -LNX_EBADF;
	AuLinuxMmTouch(proc, (uint64_t)buf, len);
	if (linux_is_regular(node))
		return linux_file_read(node, buf, len, -1);
	size_t n = ReadFile(fd, buf, len);
	return (int64_t)n;
}

static int64_t linux_iov(int fd, void* iov, int count, int write) {
	if (!iov || count < 0)
		return -LNX_EINVAL;
	{
		/* a datagram socket takes the iovecs as one record */
		AuProcess* p = linux_current();
		lnx_unix* u = (p && fd >= 0 && fd < FILE_DESC_PER_PROCESS) ? linux_unixsock(p->fds[fd]) : NULL;
		if (u && write)
			return linux_unix_send(u, iov, count);
		if (u && u->paired)
			return linux_unix_recv(p, fd, u, iov, count, false, NULL);
	}
	typedef struct {
		void* base;
		uint64_t len;
	} lnx_iov;
	lnx_iov* v = (lnx_iov*)iov;
	int64_t total = 0;
	for (int i = 0; i < count; i++) {
		int64_t n = write ? linux_write_fd(fd, v[i].base, (size_t)v[i].len)
						  : linux_read_fd(fd, v[i].base, (size_t)v[i].len);
		if (n < 0)
			return total ? total : n;
		total += n;
		if ((uint64_t)n < v[i].len)
			break;
	}
	return total;
}

/* an inode number for a file: its first cluster on the file system (one
 * per file), else a hash of its name */
static uint64_t linux_ino(AuVFSNode* node) {
	if (!node)
		return 1;
	if (node->first_block)
		return node->first_block;
	uint64_t h = 1469598103934665603ULL;
	for (const char* c = node->filename; *c; c++)
		h = (h ^ (uint8_t)*c) * 1099511628211ULL;
	return h | 1ULL << 62;
}

static void linux_fill_stat(void* buf, AuVFSNode* node) {
	uint8_t raw[128];
	memset(raw, 0, sizeof(raw));
	uint32_t mode = node && (node->flags & FS_FLAG_DIRECTORY) ? 0040755 : 0100644;
	if (node && (node->flags & (FS_FLAG_TTY | FS_FLAG_DEVICE)))
		mode = 0020666;
	memcpy(raw + 16, &mode, 4);
	uint32_t nlink = 1;
	memcpy(raw + 20, &nlink, 4);
	int64_t size = node ? (int64_t)node->size : 0;
	memcpy(raw + 48, &size, 8);
	int32_t blksize = 4096;
	memcpy(raw + 56, &blksize, 4);
	/* st_dev, st_ino: the dynamic linker tells libraries apart by them */
	uint64_t dev = 0x801, ino = linux_ino(node);
	memcpy(raw + 0, &dev, 8);
	memcpy(raw + 8, &ino, 8);
	memcpy(buf, raw, sizeof(raw));
}

static int64_t linux_futex(uint32_t* uaddr, int op, uint32_t val, void* timeout,
						   uint32_t* uaddr2, uint32_t val3) {
	AuProcess* proc = linux_current();
	AA64Thread* thr = AuGetCurrentThread();
	if (!proc || !thr || !uaddr || ((uint64_t)uaddr & 3))
		return -LNX_EINVAL;
	int cmd = op & AU_FUTEX_CMD_MASK;

	if (cmd == AU_FUTEX_WAKE || cmd == AU_FUTEX_WAKE_BITSET) {
		uint32_t bits = cmd == AU_FUTEX_WAKE ? 0xffffffffu : val3;
		if (cmd == AU_FUTEX_WAKE_BITSET && bits == 0)
			return -LNX_EINVAL;
		return AuFutexWake(proc, uaddr, (int)val, bits);
	}

	if (cmd == AU_FUTEX_REQUEUE || cmd == AU_FUTEX_CMP_REQUEUE) {
		int nrequeue = (int)(int64_t)timeout;
		return AuFutexRequeue(proc, uaddr, (int)val, nrequeue, uaddr2,
							  val3, cmd == AU_FUTEX_CMP_REQUEUE);
	}

	if (cmd != AU_FUTEX_WAIT && cmd != AU_FUTEX_WAIT_BITSET)
		return -LNX_ENOSYS;

	uint32_t bitset = cmd == AU_FUTEX_WAIT ? 0xffffffffu : val3;
	if (cmd == AU_FUTEX_WAIT_BITSET && bitset == 0)
		return -LNX_EINVAL;

	uint64_t ms = 0;
	int timed = 0;
	if (timeout) {
		int64_t sec = ((int64_t*)timeout)[0];
		int64_t nsec = ((int64_t*)timeout)[1];
		if (sec < 0 || nsec < 0 || nsec >= 1000000000LL)
			return -LNX_EINVAL;
		if (cmd == AU_FUTEX_WAIT_BITSET) {
			/* FUTEX_WAIT_BITSET's timeout is a deadline (CLOCK_MONOTONIC, or
			 * CLOCK_REALTIME with FUTEX_CLOCK_REALTIME; clock_gettime gives
			 * every clock from the same source here): what is left of it */
			int64_t now_s = 0, now_ns = 0;
			AuGetWalltime(&now_s, &now_ns);
			int64_t left = (sec - now_s) * 1000000000LL + (nsec - now_ns);
			if (left <= 0)
				return -LNX_ETIMEDOUT;
			sec = left / 1000000000LL;
			nsec = left % 1000000000LL;
		}
		if (sec == 0 && nsec == 0)
			return -LNX_ETIMEDOUT;
		ms = (uint64_t)sec * 1000ULL;
		ms += ((uint64_t)nsec + 999999ULL) / 1000000ULL;
		if (ms == 0)
			ms = 1;
		timed = 1;
	}

	int r = AuFutexWait(proc, thr, uaddr, val, bitset, timed, ms);
	if (r == -AU_FUTEX_ETIMEDOUT)
		return -LNX_ETIMEDOUT;
	return r;
}

static void linux_write_tid(uint64_t ptr, uint32_t tid) {
	if (!ptr)
		return;
	*(uint32_t*)ptr = tid;
}

/*
 * Threads cloned without CLONE_FILES own a copy of the descriptor table
 * on Linux. Here every thread shares the process's one table, so such a
 * thread's close() must not reach it: bionic's crash handler runs its
 * pseudothread that way and closes descriptors 0..1023 "in its copy" --
 * which were the process's binder, Looper and socket descriptors. Its
 * closes succeed and change nothing (what it opens stays in the shared
 * table).
 */
#define LNX_PRIVATE_FILES_MAX 16
static AA64Thread* private_files[LNX_PRIVATE_FILES_MAX];

extern void AuLinuxSignalReportLastFault(AuProcess* proc);

static bool linux_private_files(AA64Thread* thr) {
	for (int i = 0; i < LNX_PRIVATE_FILES_MAX; i++)
		if (thr && private_files[i] == thr)
			return true;
	return false;
}

static void linux_set_private_files(AA64Thread* thr, bool on) {
	for (int i = 0; i < LNX_PRIVATE_FILES_MAX; i++) {
		if (on && !private_files[i]) {
			private_files[i] = thr;
			return;
		}
		if (!on && private_files[i] == thr)
			private_files[i] = NULL;
	}
}

static int64_t linux_clone(uint64_t flags, uint64_t newsp, uint64_t parent_tid, uint64_t tls,
						   uint64_t child_tid) {
	AuProcess* proc = linux_current();
	AA64Thread* parent = AuGetCurrentThread();
	AA64Registers* regs = AA64GetCurrentRegCtx();
	if (!proc || !parent || !regs)
		return -LNX_EFAULT;
	/* a new process: fork, or vfork (the child only execs or exits, so a
	 * copy serves as well as the shared space) */
	if ((flags & LNX_CLONE_VM) == 0 || (flags & LNX_CLONE_VFORK))
		return AuLinuxFork(proc, regs, flags, newsp, parent_tid, tls, child_tid);
	if (newsp == 0)
		return -LNX_ENOSYS;
	if (proc->num_thread >= MAX_THREADS_PER_PROCESS)
		return -LNX_EAGAIN;

	uint64_t top = AuCreateKernelStack(proc->cr3);
	top &= ~(uint64_t)15;
	AA64Registers* frame = (AA64Registers*)(top - sizeof(AA64Registers));
	memcpy(frame, regs, sizeof(AA64Registers));
	frame->x0 = 0;
	frame->EL0SP = (int64_t)newsp;

	/* AuCreateSubKthread publishes the child on the ready list. Keep it
	 * locked until its resume state, process membership and TIDs are
	 * initialized so another core cannot run a partially published child. */
	uint64_t sched_daif = AuSchedLock();
	AA64Thread* child = AuCreateSubKthread(AuProcessEntSubThread, (uint64_t)frame, proc->cr3, "lthr");
	child->threadType = THREAD_LEVEL_USER | THREAD_LEVEL_SUBTHREAD;
	child->procSlot = proc;
	child->justStored = true;
	child->elr_el1 = read_elr_el1();
	child->spsr_el1 = read_spsr_el1();
	child->sp = (uint64_t)frame;
	child->linux_tls = (flags & LNX_CLONE_SETTLS) ? tls : aa64_read_tpidr_el0();
	if (flags & LNX_CLONE_CHILD_CLEARTID)
		child->clear_child_tid = child_tid;
	proc->threads[proc->num_thread++] = child;
	AuLinuxSignalThreadNew(proc, parent->thread_id, child->thread_id);
	if (!(flags & LNX_CLONE_FILES)) {
		linux_set_private_files(child, true);
		/* bionic's crash handler: say what crashed */
		AuLinuxSignalReportLastFault(proc);
	}

	uint32_t tid = (uint32_t)AuLinuxTid(proc, child);
	if (flags & LNX_CLONE_PARENT_SETTID)
		linux_write_tid(parent_tid, tid);
	if (flags & LNX_CLONE_CHILD_SETTID)
		linux_write_tid(child_tid, tid);
	AuSchedUnlock(sched_daif);
	return (int64_t)tid;
}

static int64_t linux_exit(int group, int code) {
	AA64Thread* thr = AuGetCurrentThread();
	AuProcess* proc = linux_current();
	AA64Registers* regs = AA64GetCurrentRegCtx();
	if (!thr || !proc)
		return -LNX_EFAULT;
	linux_set_private_files(thr, false);
	if (thr->clear_child_tid) {
		uint32_t* word = (uint32_t*)thr->clear_child_tid;
		*word = 0;
		AuFutexWake(proc, word, 1, 0xffffffffu);
		thr->clear_child_tid = 0;
	}
	if (regs)
		regs->x0 = 0;
	if (group || thr == proc->main_thread) {
		if (regs) {
			char lib[48];
			uint64_t o = 0;
			if (!AuLinuxAddrName(proc, (uint64_t)regs->x30, lib, sizeof(lib), &o))
				strcpy(lib, "?");
			UARTDebugOut("[linux]: %s exits, status %d (pc %x lr %x %s+%x, tid %d)\r\n", proc->name, code, regs->elr,
						 regs->x30, lib, o, (int)thr->thread_id);
		}
		AuLinuxSetExitStatus(proc, (code & 0xff) << 8);
		/* any thread may end the group (ProcessExit knows only the main one) */
		AuLinuxExitCurrent(proc, regs);
		return 0;
	}
	AuLinuxSignalThreadGone(proc, thr->thread_id);
	AuExitSubThread(proc, thr, (int)thr->thread_id);
	if (regs)
		AuScheduleThread(regs);
	return 0;
}

/*
 * sched_setaffinity(tid, size, mask): one core binds the thread there (it
 * moves at its next reschedule; isolated cores take bound threads only);
 * a mask with core 0 or every core unbinds it. pthread_setaffinity_np
 * passes the target's tid, 0 means the caller
 */
static int64_t linux_setaffinity(int tid, size_t size, const void* umask) {
	uint64_t mask = 0;
	if (!umask || size < 1)
		return -LNX_EINVAL;
	if (__bordoisila_copy_from_user(&mask, (void*)umask, size < 8 ? size : 8))
		return -LNX_EFAULT;
	AA64Thread* self = AuGetCurrentThread();
	AuProcess* sproc = linux_current();
	AA64Thread* t = (tid == 0 || (self && (uint64_t)tid == AuLinuxTid(sproc, self)))
						? self
						: AuLinuxThreadByTid(sproc, (uint64_t)tid);
	if (!t)
		return -LNX_ESRCH;
	uint32_t ncpu = AA64SMPGetCPUCount();
	uint64_t all = ncpu >= 64 ? ~0ULL : ((1ULL << ncpu) - 1);
	mask &= all;
	if (!mask)
		return -LNX_EINVAL;
	int cpu = -1;
	if (!(mask & (mask - 1)))
		cpu = __builtin_ctzll(mask);
	else if (!(mask & 1))
		cpu = __builtin_ctzll(mask);
	return AuThreadSetAffinity(t, cpu) ? -LNX_EINVAL : 0;
}

/* reading a file at an offset for the kernel, its position kept */
typedef struct {
	int fd;
} LnxFileCtx;

static void linux_file_reader(void* c, uint64_t off, void* dst, size_t len) {
	LnxFileCtx* ctx = (LnxFileCtx*)c;
	AuProcess* proc = linux_current();
	AuVFSNode* node = proc ? proc->fds[ctx->fd] : NULL;
	if (!node || off >= node->size)
		return;
	if (off + len > node->size)
		len = (size_t)(node->size - off);
	/* straight to the file system: ReadFile takes user buffers only, dst
	 * is the kernel's view of the page. The descriptor's cursor (cluster,
	 * position, end flag) is put back afterwards. */
	AuVFSNode* fsys = (AuVFSNode*)node->device;
	if (!fsys)
		fsys = AuVFSFind("/");
	if (!fsys || !(node->flags & FS_FLAG_GENERAL))
		return;
	uint32_t pos = node->pos;
	uint64_t current = node->current;
	uint8_t eof = node->eof;
	node->current = AuVFSGetBlockFor(fsys, node, off);
	AuVFSNodeRead(fsys, node, (uint64_t*)dst, (uint32_t)len);
	node->pos = pos;
	node->current = current;
	node->eof = eof;
}

/*
 * Where a whole page of a mapped file already is: the file's cluster on
 * the ramdisk, when clusters are pages (4 KiB clusters, a page aligned
 * data area: mkfs.vfat's default for the images). 0: read it instead.
 */
extern size_t FatGetClusterFor(AuVFSNode* fs, AuVFSNode* file, uint64_t offset);

static uint64_t linux_file_page_phys(void* c, uint64_t off) {
	LnxFileCtx* ctx = (LnxFileCtx*)c;
	AuProcess* proc = linux_current();
	AuVFSNode* node = proc ? proc->fds[ctx->fd] : NULL;
	if (!node || !(node->flags & FS_FLAG_GENERAL) || off + PAGE_SIZE > node->size)
		return 0; /* the partial last page: its tail must read zeros */
	AuVFSNode* fsys = (AuVFSNode*)node->device;
	if (!fsys || fsys->get_blockfor != FatGetClusterFor)
		return 0;
	FatFS* fs = (FatFS*)fsys->device;
	if (!fs || fs->cluster_sz_in_bytes != PAGE_SIZE)
		return 0;
	uint32_t pos = node->pos;
	uint64_t current = node->current;
	uint8_t eof = node->eof;
	uint64_t cluster = AuVFSGetBlockFor(fsys, node, off);
	node->pos = pos;
	node->current = current;
	node->eof = eof;
	if (cluster < 2 || cluster >= 0x0FFFFFF7)
		return 0;
	uint64_t phys = AuRamdiskSectorPhys(fs->vdisk, FatClusterToSector32(fs, cluster));
	return (phys & PAGE_MASK) ? 0 : phys;
}

/* pread64 / pwrite64: at an offset, the descriptor's position untouched */
static int64_t linux_pio(AuProcess* proc, int fd, void* buf, size_t len, uint64_t off, bool write) {
	if (!proc || fd < 0 || fd >= FILE_DESC_PER_PROCESS || !proc->fds[fd])
		return -LNX_EBADF;
	AuVFSNode* node = proc->fds[fd];
	if (AuLinuxGenIs(node))
		return write ? -LNX_EBADF : AuLinuxGenRead(node, buf, len, (int64_t)off);
	if (linux_memfd(node))
		return memfd_io(node, buf, len, (int64_t)off, write);
	if (AuLinuxDevIs(node))
		return AuLinuxDevIO(node, buf, len, write);
	if (AuLinuxSpecialIs(node))
		return -LNX_ESPIPE;
	if (!write && linux_is_regular(node)) {
		AuLinuxMmTouch(proc, (uint64_t)buf, len);
		return linux_file_read(node, buf, len, (int64_t)off);
	}
	uint32_t pos = node->pos;
	if (!write && off >= node->size)
		return 0;
	if (FileSetOffset(fd, (size_t)off) < 0)
		return -LNX_EINVAL;
	int64_t n = write ? linux_write_fd(fd, buf, len) : linux_read_fd(fd, buf, len);
	FileSetOffset(fd, pos);
	return n;
}

static int64_t linux_mmap(uint64_t addr, size_t len, int prot, int flags, int fd, uint64_t off) {
	if (!len)
		return -LNX_EINVAL;
	/* anonymous memory: areas first, pages on first touch (Hal/linux_mm.c).
	 * MAP_FIXED anywhere (musl's at the brk too) replaces what was there. */
	if (flags & LNX_MAP_ANON)
		return AuLinuxMmap(linux_current(), addr, len, prot, flags);
	int mapfd = fd;
	if (mapfd >= 0 && mapfd < FILE_DESC_PER_PROCESS) {
		AuProcess* bproc = linux_current();
		if (bproc && linux_is_binder(bproc->fds[mapfd]))
			return AuBinderMmap(bproc->fds[mapfd]->device, bproc, len, prot);
		LnxShm* shm = bproc ? linux_memfd(bproc->fds[mapfd]) : NULL;
		if (shm) {
			/* F_SEAL_WRITE: no writable shared mapping */
			if ((*AuLinuxShmSeals(shm) & 0x0008u) && (prot & 2) && (flags & 1))
				return -LNX_EPERM;
			return AuLinuxShmMap(shm, bproc, addr, len, prot, flags, off);
		}
	}
	/* a /dev/wstoreN file maps the kernel weight cache itself: read only,
	 * zero copy, 2 MiB blocks, no page cache copy of the model */
	if (mapfd >= 0 && mapfd < FILE_DESC_PER_PROCESS) {
		AuProcess* proc = linux_current();
		uint64_t va = 0;
		int r = proc ? AuWeightStoreMmap(proc->fds[mapfd], off, len, &va) : 1;
		if (r == 0)
			return (int64_t)va;
		if (r < 0)
			return -LNX_ENOMEM;
	}
	/* a private copy of the file's bytes (Hal/linux_mm.c), placed like
	 * any mapping: the dynamic linker maps library segments with
	 * MAP_FIXED over its reservation */
	AuProcess* proc = linux_current();
	if (!proc || mapfd < 0 || mapfd >= FILE_DESC_PER_PROCESS || !proc->fds[mapfd])
		return -LNX_EBADF;
	LnxFileCtx ctx = {mapfd};
	/* MAP_SHARED and writable: a page of its own (writes must not reach
	 * the ramdisk's copy, nor be shared) -- the file's pages otherwise */
	bool shared_writable = (flags & 1) && (prot & 2);
	int64_t at = AuLinuxMmapFile(proc, addr, len, prot, flags, off, linux_file_reader,
								 shared_writable ? NULL : linux_file_page_phys, &ctx);
	if (at >= 0)
		linux_note_map(proc, (uint64_t)at, len, off, AuLinuxFdPath(proc, mapfd));
	return at;
}

/*
 * Which file a guest address came from, for fault reports: the last
 * LNX_MAPNOTE_MAX file mappings of all guests (process, range, file
 * offset, the end of the path). A fault prints "lib.so+offset".
 */
#define LNX_MAPNOTE_MAX 4096
typedef struct {
	int pid;
	uint64_t start, end, off;
	char name[40];
} lnx_mapnote;
static lnx_mapnote mapnotes[LNX_MAPNOTE_MAX];
static unsigned mapnote_next;

static void linux_note_map(AuProcess* proc, uint64_t start, size_t len, uint64_t off, const char* path) {
	if (!proc || !path)
		return;
	lnx_mapnote* n = &mapnotes[mapnote_next++ % LNX_MAPNOTE_MAX];
	n->pid = proc->proc_id;
	n->start = start;
	n->end = start + len;
	n->off = off;
	size_t l = strlen(path);
	const char* tail = l >= sizeof(n->name) ? path + l - (sizeof(n->name) - 1) : path;
	strcpy(n->name, tail);
}

/* "name+offset" of a guest address, or false */
bool AuLinuxAddrName(AuProcess* proc, uint64_t addr, char* out, size_t cap, uint64_t* file_off) {
	if (!proc || !out || cap < 2)
		return false;
	unsigned count = mapnote_next < LNX_MAPNOTE_MAX ? mapnote_next : LNX_MAPNOTE_MAX;
	for (unsigned k = 0; k < count; k++) {
		lnx_mapnote* n = &mapnotes[(mapnote_next - 1 - k) % LNX_MAPNOTE_MAX];
		if (n->pid != proc->proc_id || addr < n->start || addr >= n->end)
			continue;
		size_t l = strlen(n->name);
		if (l > cap - 1)
			l = cap - 1;
		memcpy(out, n->name, l);
		out[l] = 0;
		*file_off = n->off + (addr - n->start);
		return true;
	}
	return false;
}

static int64_t linux_clock(void* ts) {
	if (!ts)
		return -LNX_EFAULT;
	int64_t sec = 0;
	int64_t nsec = 0;
	AuGetWalltime(&sec, &nsec);
	((int64_t*)ts)[0] = sec;
	((int64_t*)ts)[1] = nsec;
	return 0;
}

static int64_t linux_sleep_ms(uint64_t ms) {
	AA64Registers* regs = AA64GetCurrentRegCtx();
	if (regs)
		regs->x0 = 0;
	if (ms == 0)
		return 0;
	ProcessSleep(ms);
	return 0;
}

typedef struct _lnx_epoll_item_ {
	int fd;
	uint32_t events;
	uint64_t data;
} lnx_epoll_item;

typedef struct _lnx_epoll_ {
	int count;
	lnx_epoll_item items[32];
} lnx_epoll;

static int fd_ready(AuProcess* proc, int fd, uint32_t events) {
	if (!proc || fd < 0 || fd >= FILE_DESC_PER_PROCESS || !proc->fds[fd])
		return 0;
	AuVFSNode* node = proc->fds[fd];
	int in = 1;
	int out = 1;
	int hup = 0;
	if (node->flags & FS_FLAG_PIPE) {
		AuPipe* pipe = (AuPipe*)node->device;
		in = pipe && AuPipeUnread(pipe) > 0;
	} else if (linux_is_eventfd(node)) {
		/* readable while the counter is not zero */
		lnx_eventfd* ev = (lnx_eventfd*)node->device;
		in = ev && ev->counter != 0;
	} else if (node->flags & FS_FLAG_SOCKET) {
		in = 0;
	} else if (linux_is_binder(node)) {
		in = AuBinderPollReady(node->device);
	} else if (linux_unixsock(node)) {
		lnx_unix* u = linux_unixsock(node);
		in = u->has_reply || u->head || u->peer_gone;
		if (u->peer_gone)
			hup = 1;
	} else if (linux_timerfd(node)) {
		lnx_timerfd* t = linux_timerfd(node);
		in = t->next_us && AuGetCurrentUS() >= t->next_us;
	}
	int re = 0;
	if ((events & 1) && in)
		re |= 1;
	if ((events & 4) && out)
		re |= 4;
	if (hup)
		re |= 0x10; /* POLLHUP, reported whatever was asked */
	return re;
}

static int64_t linux_epoll_create(void) {
	AuProcess* proc = linux_current();
	if (!proc)
		return -LNX_EFAULT;
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	lnx_epoll* ep = (lnx_epoll*)kmalloc(sizeof(lnx_epoll));
	memset(node, 0, sizeof(AuVFSNode));
	memset(ep, 0, sizeof(lnx_epoll));
	strcpy(node->filename, "epoll");
	node->device = ep;
	proc->fds[fd] = node;
	return fd;
}

static lnx_epoll* epoll_of(AuProcess* proc, int epfd) {
	if (!proc || epfd < 0 || epfd >= FILE_DESC_PER_PROCESS || !proc->fds[epfd])
		return NULL;
	AuVFSNode* node = proc->fds[epfd];
	if (strcmp(node->filename, "epoll") != 0)
		return NULL;
	return (lnx_epoll*)node->device;
}

static int64_t linux_epoll_ctl(int epfd, int op, int fd, void* event) {
	AuProcess* proc = linux_current();
	lnx_epoll* ep = epoll_of(proc, epfd);
	if (!ep || !event)
		return -LNX_EINVAL;
	/* struct epoll_event on arm64: events at 0, data at 8 (16 bytes; only
	 * x86_64 packs it to 12) */
	uint32_t events = *(uint32_t*)event;
	uint64_t data = *(uint64_t*)((uint8_t*)event + 8);
	if (op == 1) {
		if (ep->count >= 32)
			return -LNX_ENOMEM;
		ep->items[ep->count].fd = fd;
		ep->items[ep->count].events = events;
		ep->items[ep->count].data = data;
		ep->count++;
		return 0;
	}
	for (int i = 0; i < ep->count; i++) {
		if (ep->items[i].fd != fd)
			continue;
		if (op == 2) {
			ep->items[i] = ep->items[ep->count - 1];
			ep->count--;
			return 0;
		}
		if (op == 3) {
			ep->items[i].events = events;
			ep->items[i].data = data;
			return 0;
		}
	}
	return -LNX_ENOENT;
}

/* Waiting for descriptors: checked again every LNX_POLL_SLICE_MS until
 * the timeout (-1: none), so another thread's eventfd write or a pipe
 * filling is seen within a slice. */
#define LNX_POLL_SLICE_MS 2

static int64_t linux_epoll_wait(int epfd, void* events, int maxevents, int timeout) {
	AuProcess* proc = linux_current();
	lnx_epoll* ep = epoll_of(proc, epfd);
	if (!ep || !events || maxevents <= 0)
		return -LNX_EINVAL;
	{
		int n = 0;
		for (int i = 0; i < ep->count && n < maxevents; i++) {
			int re = fd_ready(proc, ep->items[i].fd, ep->items[i].events);
			if (!re)
				continue;
			uint8_t* dst = (uint8_t*)events + (size_t)n * 16;
			uint32_t ev32 = (uint32_t)re;
			memcpy(dst, &ev32, 4);
			memset(dst + 4, 0, 4);
			memcpy(dst + 8, &ep->items[i].data, 8);
			n++;
		}
		if (n) {
			AuLinuxWaitDone();
			return n;
		}
		if (AuLinuxWaitExpired(22, timeout))
			return 0;
		return AuLinuxWaitRestart((uint64_t)(int64_t)epfd, LNX_POLL_SLICE_MS);
	}
}

static int64_t linux_ppoll(void* fds, int nfds, void* ts) {
	AuProcess* proc = linux_current();
	if (!proc || !fds || nfds < 0)
		return -LNX_EINVAL;
	typedef struct {
		int fd;
		short events;
		short revents;
	} lnx_pollfd;
	lnx_pollfd* p = (lnx_pollfd*)fds;
	uint64_t ms = 0;
	if (ts) {
		int64_t sec = ((int64_t*)ts)[0];
		int64_t nsec = ((int64_t*)ts)[1];
		if (sec > 0 || nsec > 0)
			ms = (uint64_t)sec * 1000 + (uint64_t)nsec / 1000000;
	}
	/* no timeout: wait until something is ready */
	int64_t timeout = ts ? (int64_t)ms : -1;
	{
		int ready = 0;
		for (int i = 0; i < nfds; i++) {
			int re = fd_ready(proc, p[i].fd, (uint32_t)p[i].events);
			p[i].revents = (short)re;
			if (re)
				ready++;
		}
		if (ready) {
			AuLinuxWaitDone();
			return ready;
		}
		if (AuLinuxWaitExpired(73, timeout))
			return 0;
		return AuLinuxWaitRestart((uint64_t)fds, LNX_POLL_SLICE_MS);
	}
}

/*
 * AF_UNIX: only Android's log endpoint for now. liblog sends each record
 * to /dev/socket/logdw as one datagram (header: log id, tid, time; then
 * priority, tag, message); it is printed to the serial log. Connecting
 * anywhere else (the property service, statsd) is refused.
 */
static lnx_unix* linux_unixsock(AuVFSNode* node) {
	if (node && node->flags == 0 && strcmp(node->filename, "unixsock") == 0)
		return (lnx_unix*)node->device;
	return NULL;
}

static int64_t linux_unix_socket(AuProcess* proc, int type) {
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	lnx_unix* u = node ? (lnx_unix*)kmalloc(sizeof(lnx_unix)) : NULL;
	if (!u) {
		if (node)
			kfree(node);
		return -LNX_ENOMEM;
	}
	memset(node, 0, sizeof(AuVFSNode));
	memset(u, 0, sizeof(*u));
	u->type = type & 0xf;
	strcpy(node->filename, "unixsock");
	node->device = u;
	proc->fds[fd] = node;
	AuLinuxSetCloexec(proc, fd, (type & LNX_O_CLOEXEC) != 0);
	return fd;
}

static int64_t linux_unix_connect(lnx_unix* u, const uint8_t* addr, size_t len) {
	if (!addr || len < 3)
		return -LNX_EINVAL;
	char path[108];
	size_t n = len - 2 < sizeof(path) - 1 ? len - 2 : sizeof(path) - 1;
	memcpy(path, addr + 2, n);
	path[n] = 0;
	if (!strcmp(path, "/dev/socket/logdw")) {
		u->logd = true;
		return 0;
	}
	if (!strcmp(path, "/dev/socket/property_service")) {
		u->propsvc = true;
		return 0;
	}
	return -LNX_ENOENT; /* nothing listens there */
}

static size_t lnx_strnlen(const char* s, size_t max) {
	size_t n = 0;
	while (n < max && s[n])
		n++;
	return n;
}

/* one log record: printed as "P/tag(tid): message" */
static void logd_record(const uint8_t* rec, size_t len) {
	if (len < 13)
		return;
	uint8_t id = rec[0];
	uint16_t tid;
	memcpy(&tid, rec + 1, 2);
	if (id == 2 || id == 5 || id == 6)
		return; /* binary logs: events, stats, security (crash, 4, is text: the FATAL EXCEPTIONs) */
	const uint8_t* p = rec + 11;
	size_t left = len - 11;
	int prio = p[0];
	const char* tag = (const char*)p + 1;
	size_t taglen = lnx_strnlen(tag, left - 1);
	const char* msg = tag + taglen + 1;
	if (taglen + 2 > left)
		return;
	size_t msglen = lnx_strnlen(msg, left - 2 - taglen);
	while (msglen && (msg[msglen - 1] == '\n' || msg[msglen - 1] == 0))
		msglen--;
	static const char letters[] = "??VDIWEFS";
	/* the whole message, a line of the log per line of it */
	char head[72];
	int h = 0;
	head[h++] = prio < 9 ? letters[prio] : '?';
	head[h++] = '/';
	for (size_t i = 0; i < taglen && h < 60; i++)
		head[h++] = tag[i];
	head[h] = 0;
	size_t at = 0;
	do {
		char line[180];
		int k = 0;
		while (at < msglen && msg[at] != '\n' && k < (int)sizeof(line) - 1)
			line[k++] = msg[at++] == '\t' ? ' ' : msg[at - 1];
		line[k] = 0;
		UARTDebugOut("[logd] %s: %s\r\n", head, line);
		if (at < msglen && msg[at] == '\n')
			at++;
	} while (at < msglen);
	(void)tid;
}

/* a datagram from iovecs */
static int64_t linux_unix_send(lnx_unix* u, const void* iovv, int count) {
	typedef struct {
		void* base;
		uint64_t len;
	} lnx_iov;
	const lnx_iov* v = (const lnx_iov*)iovv;
	if (u->paired) {
		/* a record into the other end's queue */
		if (u->peer_gone || !u->peer)
			return -LNX_EPIPE;
		uint64_t total = 0;
		for (int i = 0; i < count; i++)
			total += v[i].len;
		if (total > LNX_UNIX_QUEUE_MAX)
			return -LNX_EINVAL;
		lnx_unix* to = u->peer;
		if (to->queued + total > LNX_UNIX_QUEUE_MAX)
			return -LNX_EAGAIN;
		if (total == 0 && to->type == 1)
			return 0;
		lnx_msg* m = (lnx_msg*)kmalloc(sizeof(lnx_msg) + (size_t)total + 1);
		if (!m)
			return -LNX_ENOMEM;
		m->next = NULL;
		m->len = (uint32_t)total;
		m->off = 0;
		size_t at = 0;
		for (int i = 0; i < count; i++) {
			if (v[i].len)
				memcpy(m->data + at, v[i].base, v[i].len);
			at += v[i].len;
		}
		if (to->tail)
			to->tail->next = m;
		else
			to->head = m;
		to->tail = m;
		to->queued += (uint32_t)total;
		return (int64_t)total;
	}
	uint8_t rec[4200]; /* liblog sends at most ~4 KiB */
	size_t n = 0, total = 0;
	for (int i = 0; i < count; i++) {
		total += v[i].len;
		size_t take = v[i].len < sizeof(rec) - n ? v[i].len : sizeof(rec) - n;
		memcpy(rec + n, v[i].base, take);
		n += take;
	}
	if (u->propsvc) {
		/* a property set: v2 (command 0x20001, then length-prefixed name and
		 * value, a 4-byte result back) or v1 (command 1, name[32], value[92]) */
		uint32_t cmd = 0;
		if (n >= 4)
			memcpy(&cmd, rec, 4);
		int r = -1;
		if (cmd == 0x00020001 && n >= 8) {
			uint32_t nl, vl;
			memcpy(&nl, rec + 4, 4);
			if (8 + nl + 4 <= n) {
				memcpy(&vl, rec + 8 + nl, 4);
				if (12 + nl + vl <= n)
					r = AuLinuxPropSet((const char*)rec + 8, nl, (const char*)rec + 12 + nl, vl);
			}
		} else if (cmd == 1 && n >= 128) {
			const char* nm = (const char*)rec + 4;
			const char* vv = (const char*)rec + 36;
			r = AuLinuxPropSet(nm, (uint32_t)lnx_strnlen(nm, 32), vv, (uint32_t)lnx_strnlen(vv, 92));
		}
		u->reply = r == 0 ? 0 : 0x18; /* PROP_SUCCESS, PROP_ERROR_SET_FAILED */
		u->has_reply = true;
		return (int64_t)total;
	}
	if (!u->logd)
		return -LNX_ENOTCONN;
	logd_record(rec, n);
	return (int64_t)total;
}

/*
 * A socketpair end's receive into iovecs: one record for datagram and
 * seqpacket sockets (the rest of a longer one is dropped, *trunc says how
 * long it was), bytes across records for stream sockets. Nothing queued:
 * end of file once the other end is closed, else wait (or EAGAIN).
 */
static int64_t linux_unix_recv(AuProcess* proc, int fd, lnx_unix* u, const void* iovv, int count, bool dontwait,
							   uint32_t* trunc) {
	typedef struct {
		void* base;
		uint64_t len;
	} lnx_iov;
	const lnx_iov* v = (const lnx_iov*)iovv;
	if (!u->head) {
		if (u->peer_gone)
			return 0;
		if (dontwait || AuLinuxGetNonblock(proc, fd))
			return -LNX_EAGAIN;
		return AuLinuxWaitRestart((uint64_t)fd, 2);
	}
	AuLinuxWaitDone();
	for (int i = 0; i < count; i++)
		if (v[i].base && v[i].len)
			AuLinuxMmTouch(proc, (uint64_t)v[i].base, (size_t)v[i].len);
	int64_t got = 0;
	int vi = 0;
	uint64_t vo = 0;
	while (u->head && vi < count) {
		lnx_msg* m = u->head;
		while (m->off < m->len && vi < count) {
			uint64_t room = v[vi].len - vo;
			uint64_t left = m->len - m->off;
			uint64_t n = room < left ? room : left;
			if (n)
				memcpy((uint8_t*)v[vi].base + vo, m->data + m->off, (size_t)n);
			m->off += (uint32_t)n;
			vo += n;
			got += (int64_t)n;
			if (vo >= v[vi].len) {
				vi++;
				vo = 0;
			}
		}
		bool whole = u->type != 1; /* a record is received whole or not at all */
		if (whole && trunc)
			*trunc = m->len;
		if (whole || m->off >= m->len) {
			u->head = m->next;
			if (!u->head)
				u->tail = NULL;
			u->queued -= m->len;
			kfree(m);
		}
		if (whole)
			break;
	}
	return got;
}

/* socketpair(AF_UNIX, type, 0, sv) */
static int64_t linux_socketpair(int domain, int type, int* sv) {
	AuProcess* proc = linux_current();
	if (domain != 1)
		return -LNX_EOPNOTSUPP;
	if (!proc || !sv)
		return -LNX_EFAULT;
	int a = (int)linux_unix_socket(proc, type);
	if (a < 0)
		return a;
	int b = (int)linux_unix_socket(proc, type);
	if (b < 0) {
		AuLinuxClose(proc, a);
		return b;
	}
	lnx_unix* ua = linux_unixsock(proc->fds[a]);
	lnx_unix* ub = linux_unixsock(proc->fds[b]);
	ua->paired = ub->paired = true;
	ua->peer = ub;
	ub->peer = ua;
	AuLinuxSetNonblock(proc, a, (type & 0x800) != 0);
	AuLinuxSetNonblock(proc, b, (type & 0x800) != 0);
	sv[0] = a;
	sv[1] = b;
	return 0;
}

/* the last descriptor of a unix socket closed: its peer sees the end */
void AuLinuxUnixRelease(void* sock) {
	lnx_unix* u = (lnx_unix*)sock;
	if (!u)
		return;
	if (u->peer) {
		u->peer->peer_gone = true;
		u->peer->peer = NULL;
		u->peer = NULL;
	}
	while (u->head) {
		lnx_msg* m = u->head;
		u->head = m->next;
		kfree(m);
	}
	u->tail = NULL;
	u->queued = 0;
}

static int64_t linux_socket_call(int domain, int type, int protocol) {
	if (domain == 1) /* AF_UNIX */
		return linux_unix_socket(linux_current(), type);
	int kern = linux_domain(domain);
	int kind = type & 0xff;
	int fd = AuCreateSocket(kern, kind, protocol);
	if (fd < 0)
		return -LNX_EINVAL;
	return fd;
}

/*
 * Linux gives a new descriptor the lowest free number; XenevaOS's
 * allocator starts at 3 (0..2 are a terminal's). A guest without stdio
 * (started from the desktop) reopens 0..2 itself and needs them back:
 * a new descriptor moves down to a free 0, 1 or 2.
 */
static int linux_lowest(AuProcess* proc, int fd) {
	if (!proc || fd < 3 || fd >= FILE_DESC_PER_PROCESS)
		return fd;
	for (int low = 0; low < 3; low++) {
		if (proc->fds[low] || proc->caps[low].valid)
			continue;
		proc->fds[low] = proc->fds[fd];
		proc->fds[fd] = NULL;
		if (proc->caps[fd].valid) {
			proc->caps[low] = proc->caps[fd];
			memset(&proc->caps[fd], 0, sizeof(proc->caps[fd]));
		}
		return low;
	}
	return fd;
}

static int64_t linux_dup_fd(AuProcess* proc, int oldfd) {
	if (!proc)
		return -LNX_EFAULT;
	int neu = AuProcessGetFileDesc(proc);
	if (neu < 0)
		return -LNX_EMFILE;
	if (oldfd >= 0 && oldfd < FILE_DESC_PER_PROCESS && AuLinuxSpecialIs(proc->fds[oldfd])) {
		/* the layer's own nodes have no capability: shared, counted */
		proc->fds[neu] = proc->fds[oldfd];
		proc->fds[neu]->fileCopyCount++;
		return neu;
	}
	if (BordoisilaCapDup(proc, oldfd, neu) != CAP_OK)
		return -LNX_EBADF;
	return neu;
}

/* getdents64: struct linux_dirent64 records (d_ino, d_off, d_reclen,
 * d_type, name) from the file system's directory reader; the position is
 * the reader's entry index, kept in the directory node (pos), all ones
 * once the end was reached */
static int64_t linux_getdents64(AuProcess* proc, int fd, uint8_t* buf, size_t cap) {
	if (!proc || fd < 0 || fd >= FILE_DESC_PER_PROCESS || !proc->fds[fd])
		return -LNX_EBADF;
	AuVFSNode* dir = proc->fds[fd];
	DataDir* dd = datafs_dir(dir);
	if (dd) {
		/* the table's names directly below the directory */
		if (!buf)
			return -LNX_EFAULT;
		size_t used = 0, dl = strlen(dd->path);
		for (; datafs && dd->next < DATAFS_MAX; dd->next++) {
			DataEnt* e = &datafs[dd->next];
			if (!e->path[0] || strncmp(e->path, dd->path, dl) || e->path[dl] != '/' || strchr(e->path + dl + 1, '/'))
				continue;
			const char* nm = e->path + dl + 1;
			size_t name = strlen(nm);
			size_t reclen = (19 + name + 1 + 7) & ~(size_t)7;
			if (used + reclen > cap)
				return used ? (int64_t)used : -LNX_EINVAL;
			uint8_t* r = buf + used;
			memset(r, 0, reclen);
			int64_t off = dd->next + 1;
			uint16_t rl = (uint16_t)reclen;
			memcpy(r, &e->ino, 8);
			memcpy(r + 8, &off, 8);
			memcpy(r + 16, &rl, 2);
			r[18] = e->dir ? 4 : 8;
			memcpy(r + 19, nm, name);
			used += reclen;
		}
		return (int64_t)used;
	}
	AuVFSNode* fsys = (AuVFSNode*)dir->device;
	if (!(dir->flags & FS_FLAG_DIRECTORY) || !fsys || !fsys->read_dir)
		return -20; /* ENOTDIR */
	if (!buf)
		return -LNX_EFAULT;
	size_t used = 0;
	const char* dpath = AuLinuxFdPath(proc, fd);
	bool storage_view = dpath && !strcmp(dpath, LNX_STORAGE_VIEW);
	while (dir->pos != 0xFFFFFFFFu) {
		AuDirectoryEntry e;
		memset(&e, 0, sizeof(e));
		e.index = (int)dir->pos;
		if (fsys->read_dir(fsys, dir, &e) != 0) {
			dir->pos = 0xFFFFFFFFu;
			break;
		}
		if (storage_view && linux_storage_hidden(e.filename)) {
			dir->pos = e.index < 0 ? 0xFFFFFFFFu : (uint32_t)e.index;
			continue;
		}
		size_t name = strlen(e.filename);
		size_t reclen = (19 + name + 1 + 7) & ~(size_t)7;
		if (used + reclen > cap) {
			if (!used)
				return -LNX_EINVAL; /* the buffer cannot hold one entry */
			break;	/* this one again next call */
		}
		uint64_t ino = (uint64_t)dir->pos + 1;
		int64_t off = e.index;
		uint16_t rl = (uint16_t)reclen;
		uint8_t type = (e.flags & FS_FLAG_DIRECTORY) ? 4 : 8; /* DT_DIR, DT_REG */
		uint8_t* r = buf + used;
		memset(r, 0, reclen);
		memcpy(r, &ino, 8);
		memcpy(r + 8, &off, 8);
		memcpy(r + 16, &rl, 2);
		r[18] = type;
		memcpy(r + 19, e.filename, name);
		used += reclen;
		dir->pos = e.index < 0 ? 0xFFFFFFFFu : (uint32_t)e.index;
	}
	return (int64_t)used;
}

static int64_t linux_fcntl(AuProcess* proc, int fd, int cmd, uint64_t arg) {
	if (!proc || fd < 0 || fd >= FILE_DESC_PER_PROCESS || !proc->fds[fd])
		return -LNX_EBADF;
	if (cmd == LNX_F_DUPFD || cmd == LNX_F_DUPFD_CLOEXEC) {
		int64_t nfd = linux_dup_fd(proc, fd);
		if (nfd >= 0) {
			AuLinuxFdPathSet(proc, (int)nfd, AuLinuxFdPath(proc, fd));
			AuLinuxSetCloexec(proc, (int)nfd, cmd == LNX_F_DUPFD_CLOEXEC);
		}
		return nfd;
	}
	if (cmd == 1033 || cmd == 1034) { /* F_ADD_SEALS / F_GET_SEALS */
		LnxShm* s = linux_memfd(proc->fds[fd]);
		if (!s)
			return -LNX_EINVAL;
		uint32_t* seals = AuLinuxShmSeals(s);
		if (cmd == 1034)
			return *seals;
		if (*seals & 0x0001u)
			return -LNX_EPERM; /* F_SEAL_SEAL */
		*seals |= (uint32_t)arg;
		return 0;
	}
	/* record locks (F_GETLK 5, F_SETLK 6, F_SETLKW 7; the OFD ones 36..38):
	 * one process's POSIX locks never conflict with each other, and no two
	 * processes share a file here yet -- every lock is granted, a test
	 * finds the range free. SQLite reads l_type back from F_GETLK. */
	if (cmd == 5 || cmd == 36) {
		if (!arg)
			return -LNX_EFAULT;
		int16_t unlck = 2; /* struct flock.l_type = F_UNLCK */
		memcpy((void*)arg, &unlck, 2);
		return 0;
	}
	if (cmd == 6 || cmd == 7 || cmd == 37 || cmd == 38)
		return arg ? 0 : -LNX_EFAULT;
	if (cmd == 3) /* F_GETFL: read-write, and O_NONBLOCK */
		return 2 | (AuLinuxGetNonblock(proc, fd) ? 0x800 : 0);
	if (cmd == 4) { /* F_SETFL */
		AuLinuxSetNonblock(proc, fd, (arg & 0x800) != 0);
		return 0;
	}
	if (cmd == 1) /* F_GETFD */
		return AuLinuxGetCloexec(proc, fd) ? 1 : 0;
	if (cmd == 2) { /* F_SETFD */
		AuLinuxSetCloexec(proc, fd, (arg & 1) != 0);
		return 0;
	}
	return 0;
}

static int64_t linux_brk(AuProcess* proc, uint64_t req) {
	if (!proc)
		return -LNX_EFAULT;
	if (!proc->proc_mem_heap)
		proc->proc_mem_heap = PROCESS_BREAK_ADDRESS;
	uint64_t cur = proc->proc_mem_heap;
	if (req == 0 || req <= cur)
		return (int64_t)cur;
	size_t diff = PAGE_ALIGN((size_t)(req - cur));
	uint64_t got = GetProcessHeapMem(diff);
	if (got == 0 || got == (uint64_t)-1) {
		proc->proc_mem_heap = cur;
		return (int64_t)cur;
	}
	proc->proc_mem_heap = req;
	return (int64_t)req;
}

/* x86 CreateDir returns 0, or -1 when the fs or create fails. AA64 has no CreateDir. */
static int64_t linux_mkdir(const char* userpath) {
	char path[128];
	int rc = copy_user_str(path, sizeof(path), userpath);
	if (rc < 0)
		return rc;
	if (datafs_owns(path)) {
		datafs_norm(path);
		if (datafs_find(path))
			return -LNX_EEXIST;
		if (!datafs_parent_ok(path))
			return -LNX_ENOENT;
		return datafs_add(path, true) ? 0 : -LNX_ENOMEM;
	}
	if (AuVFSOpen(path))
		return -LNX_EEXIST;
	/* the parent must be there: the FAT driver would otherwise make the
	 * last component in the root (File.mkdirs() tries the deepest folder
	 * first and builds the chain only after ENOENT) */
	{
		char parent[128];
		strcpy(parent, path);
		size_t n = strlen(parent);
		while (n > 1 && parent[n - 1] == '/')
			parent[--n] = 0;
		char* slash = strrchr(parent, '/');
		if (slash && slash != parent) {
			*slash = 0;
			if (!AuVFSOpen(parent))
				return -LNX_ENOENT;
		}
	}
	AuVFSNode* fsys = AuVFSFind(path);
	if (!fsys)
		return -LNX_ENOENT;
	AuVFSNode* dir = AuVFSCreateDir(fsys, path);
	if (!dir)
		return -LNX_ENOENT;
	kfree(dir);
	return 0;
}

/*
 * rename: the FAT driver has no rename, so a copy and a removal -- the
 * file's bytes into a new file at the destination (replacing what was
 * there), then the source goes. Enough for the small files programs
 * rename into place (SharedPreferences, journals); directories: EXDEV.
 */
#define LNX_RENAME_MAX (32u * 1024u * 1024u)
static int64_t linux_rename(const char* uold, const char* unew) {
	char from[128], to[128];
	int rc = copy_user_str(from, sizeof(from), uold);
	if (rc < 0)
		return rc;
	rc = copy_user_str(to, sizeof(to), unew);
	if (rc < 0)
		return rc;
	if (!strcmp(from, to))
		return 0;
	if (datafs_owns(from) || datafs_owns(to)) {
		datafs_norm(from);
		datafs_norm(to);
		if (!datafs_owns(from) || !datafs_owns(to))
			return -18; /* EXDEV: across file systems */
		return datafs_rename(from, to);
	}
	AuVFSNode* src = AuVFSOpen(from);
	if (!src)
		return -LNX_ENOENT;
	AuVFSNode* fsys = (AuVFSNode*)src->device;
	if (!fsys)
		fsys = AuVFSFind(from);
	if ((src->flags & FS_FLAG_DIRECTORY) || !fsys) {
		kfree(src);
		return -18; /* EXDEV */
	}
	uint64_t size = src->size;
	if (size > LNX_RENAME_MAX) {
		kfree(src);
		return -LNX_ENOMEM;
	}
	uint8_t* data = size ? (uint8_t*)kmalloc((size_t)size + PAGE_SIZE) : NULL;
	if (size && !data) {
		kfree(src);
		return -LNX_ENOMEM;
	}
	uint64_t got = 0;
	if (size) {
		src->current = AuVFSGetBlockFor(fsys, src, 0);
		got = AuVFSNodeRead(fsys, src, (uint64_t*)data, (uint32_t)size);
	}
	kfree(src);
	if (got != size) {
		if (data)
			kfree(data);
		return -LNX_EIO;
	}
	if (AuVFSOpen(to))
		RemoveFile(to);
	AuVFSNode* dst = AuVFSCreateFile(fsys, to);
	if (!dst) {
		if (data)
			kfree(data);
		return -LNX_EIO;
	}
	uint8_t* page = (uint8_t*)P2V((size_t)AuPmmngrAllocPage(AURORA_PAGE_NORMAL));
	for (uint64_t off = 0; off < size; off += PAGE_SIZE) {
		uint32_t chunk = (uint32_t)(size - off > PAGE_SIZE ? PAGE_SIZE : size - off);
		memset(page, 0, PAGE_SIZE);
		memcpy(page, data + off, chunk);
		AuVFSNodeWrite(fsys, dst, (uint64_t*)page, chunk);
	}
	AuPmmngrReleasePage((uint64_t)V2P((size_t)page));
	kfree(dst);
	if (data)
		kfree(data);
	RemoveFile(from);
	return 0;
}

static int64_t linux_readlink(const char* userpath, char* buf, size_t cap) {
	char path[128];
	int rc = copy_user_str(path, sizeof(path), userpath);
	if (rc < 0)
		return rc;
	if (strncmp(path, "/proc/self/fd/", 14) == 0) {
		int fd = 0;
		for (const char* c = path + 14; *c >= '0' && *c <= '9'; c++)
			fd = fd * 10 + (*c - '0');
		const char* p = AuLinuxFdPath(linux_current(), fd);
		if (!p)
			return -LNX_ENOENT;
		size_t n = strlen(p);
		size_t copy = n < cap ? n : cap;
		memcpy(buf, p, copy);
		return (int64_t)copy;
	}
	if (strcmp(path, "/proc/self/exe") != 0)
		return -LNX_ENOENT;
	if (!buf || cap == 0)
		return -LNX_EINVAL;
	AuProcess* self = linux_current();
	const char* target = (self && self->linux_exe) ? self->linux_exe : "/servo.elf";
	size_t n = strlen(target);
	size_t copy = n < cap ? n : cap;
	memcpy(buf, target, copy);
	if (cap > n)
		buf[n] = 0;
	return (int64_t)copy;
}

/* musl: statx(dirfd, path, flags, mask, statxbuf) so the buffer is x4, not x2. */
static int64_t linux_statx(uint64_t dirfd, const char* userpath, uint64_t flags, void* buf) {
	if (!buf)
		return -LNX_EFAULT;
	char path[128];
	int rc = copy_user_str(path, sizeof(path), userpath);
	if (rc < 0)
		return rc;
	AuVFSNode* node = NULL;
	if (path[0] == 0) {
		if ((flags & LNX_AT_EMPTY_PATH) == 0)
			return -LNX_ENOENT;
		AuProcess* proc = linux_current();
		int fd = (int)dirfd;
		if (!proc || fd < 0 || fd >= FILE_DESC_PER_PROCESS || !proc->fds[fd])
			return -LNX_EBADF;
		node = proc->fds[fd];
	} else if (datafs_owns(path)) {
		static AuVFSNode fake;
		datafs_norm(path);
		DataEnt* e = datafs_find(path);
		if (!e)
			return -LNX_ENOENT;
		memset(&fake, 0, sizeof(fake));
		fake.flags = e->dir ? FS_FLAG_DIRECTORY : FS_FLAG_GENERAL;
		fake.size = e->shm ? (uint32_t)AuLinuxShmSize(e->shm) : 0;
		fake.first_block = (uint32_t)e->ino;
		node = &fake;
	} else {
		bool dir;
		int pr = AuLinuxProcStat(linux_current(), path, &dir);
		if (pr < 0)
			return pr;
		if (pr == 0) {
			static AuVFSNode fake_file, fake_dir;
			fake_dir.flags = FS_FLAG_DIRECTORY;
			node = dir ? &fake_dir : &fake_file;
		} else {
			node = AuVFSOpen(path);
		}
		if (!node)
			return -LNX_ENOENT;
	}
	uint8_t raw[256];
	memset(raw, 0, sizeof(raw));
	uint32_t mask = LNX_STATX_BASIC;
	uint32_t blk = 4096;
	uint16_t mode = (node && (node->flags & FS_FLAG_DIRECTORY)) ? 0040644 : 0100644;
	uint64_t sz = node ? (uint64_t)node->size : 0;
	if (linux_memfd(node))
		sz = AuLinuxShmSize(linux_memfd(node));
	memcpy(raw + 0, &mask, 4);
	memcpy(raw + 4, &blk, 4);
	memcpy(raw + 28, &mode, 2);
	memcpy(raw + 40, &sz, 8);
	/* stx_ino (STATX_INO) and the device, as stat gives them */
	uint64_t ino = linux_ino(node);
	mask |= 0x100;
	memcpy(raw + 0, &mask, 4);
	memcpy(raw + 32, &ino, 8);
	uint32_t dev_major = 8, dev_minor = 1;
	memcpy(raw + 136, &dev_major, 4);
	memcpy(raw + 140, &dev_minor, 4);
	memcpy(buf, raw, sizeof(raw));
	return 0;
}

static int64_t linux_eventfd(uint64_t init) {
	AuProcess* proc = linux_current();
	if (!proc)
		return -LNX_EFAULT;
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	lnx_eventfd* ev = (lnx_eventfd*)kmalloc(sizeof(lnx_eventfd));
	if (!node || !ev) {
		if (node)
			kfree(node);
		if (ev)
			kfree(ev);
		return -LNX_ENOMEM;
	}
	memset(node, 0, sizeof(AuVFSNode));
	strcpy(node->filename, "eventfd");
	node->device = ev;
	ev->counter = init;
	proc->fds[fd] = node;
	return fd;
}

int64_t AuLinuxSyscall(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
					   uint64_t a5) {
	AuProcess* proc = linux_current();
	AA64Thread* thr = AuGetCurrentThread();
	/* signals (Hal/linux_signal.c): actions, masks, kill / tgkill, return */
	{
		bool handled = false;
		int64_t r = AuLinuxSignalSyscall(proc, nr, a0, a1, a2, a3,
										 thr ? (AA64Registers*)thr->syscall_regs : NULL, &handled);
		if (handled)
			return r;
	}
	/* XenevaOS's own calls, for guests that are desktop clients
	 * (Hal/systable.c AuXenevaGateCall) */
	if (nr >= LNX_XENEVA_GATE && nr < LNX_XENEVA_GATE + 512)
		return AuXenevaGateCall((uint32_t)(nr - LNX_XENEVA_GATE), (int64_t)a0, (int64_t)a1,
								(int64_t)a2, (int64_t)a3, (int64_t)a4, (int64_t)a5);
	switch ((int)nr) {
	case 17: {
		char* buf = (char*)a0;
		size_t cap = (size_t)a1;
		if (!buf || cap < 2)
			return -LNX_EINVAL;
		buf[0] = '/';
		buf[1] = 0;
		return 2;
	}
	case 19:
		return linux_eventfd(a0);
	case 20:
		return linux_epoll_create();
	case 21:
		return linux_epoll_ctl((int)a0, (int)a1, (int)a2, (void*)a3);
	case 22:
		return linux_epoll_wait((int)a0, (void*)a1, (int)a2, (int)a3);
	case 23: {
		int64_t nfd = linux_dup_fd(proc, (int)a0);
		if (nfd >= 0) {
			AuLinuxFdPathSet(proc, (int)nfd, AuLinuxFdPath(proc, (int)a0));
			AuLinuxSetCloexec(proc, (int)nfd, false);
		}
		return nfd;
	}
	case 24: { /* dup3(old, new, flags): exactly at new, what was there closed */
		int ofd = (int)a0, nfd = (int)a1;
		if (!proc || ofd < 0 || ofd >= FILE_DESC_PER_PROCESS || !proc->fds[ofd] || nfd < 0 ||
			nfd >= FILE_DESC_PER_PROCESS)
			return -LNX_EBADF;
		if (ofd == nfd)
			return -LNX_EINVAL;
		if (proc->fds[nfd])
			AuLinuxClose(proc, nfd);
		if (AuLinuxSpecialIs(proc->fds[ofd])) {
			proc->fds[nfd] = proc->fds[ofd];
			proc->fds[nfd]->fileCopyCount++;
		} else if (BordoisilaCapDup(proc, ofd, nfd) != CAP_OK) {
			return -LNX_EBADF;
		}
		AuLinuxFdPathSet(proc, nfd, AuLinuxFdPath(proc, ofd));
		AuLinuxSetCloexec(proc, nfd, (a2 & LNX_O_CLOEXEC) != 0);
		return nfd;
	}
	case 43:   /* statfs(path, buf) */
	case 44: { /* fstatfs(fd, buf): an ext4-like file system, 4 KiB blocks */
		uint64_t* sf = (uint64_t*)a1;
		if (!sf)
			return -LNX_EFAULT;
		memset(sf, 0, 120);
		sf[0] = 0xEF53;	   /* f_type */
		if (nr == 43) {
			/* selinuxfs (Hal/linux_procfs.c) says what it is */
			char sp[64];
			if (copy_user_str(sp, sizeof(sp), (const char*)a0) == 0 &&
				!strncmp(sp, "/sys/fs/selinux", 15))
				sf[0] = 0xf97cff8c;
		}
		sf[1] = 4096;	   /* f_bsize */
		sf[2] = 1 << 20;   /* f_blocks */
		sf[3] = 1 << 19;   /* f_bfree */
		sf[4] = 1 << 19;   /* f_bavail */
		sf[5] = 1 << 16;   /* f_files */
		sf[6] = 1 << 15;   /* f_ffree */
		sf[8] = 255;	   /* f_namelen */
		sf[9] = 4096;	   /* f_frsize */
		return 0;
	}
	case 25:
		return linux_fcntl(proc, (int)a0, (int)a1, a2);
	case 29: /* ioctl */
		if (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS && linux_is_binder(proc->fds[(int)a0]))
			return AuBinderIoctl(proc->fds[(int)a0]->device, (uint32_t)a1, a2, a0);
		if (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS && linux_is_sound(proc->fds[(int)a0]))
			return linux_sound_ioctl(proc->fds[(int)a0], (uint32_t)a1, (void*)a2);
		return -LNX_ENOTTY;
	case 34:
		return linux_mkdir((const char*)a1);
	case 35: { /* unlinkat(dirfd, path, flags): AT_REMOVEDIR or not, the same removal */
		char path[128];
		int rc = copy_user_str(path, sizeof(path), (const char*)a1);
		if (rc < 0)
			return rc;
		if (datafs_owns(path)) {
			datafs_norm(path);
			DataEnt* e = datafs_find(path);
			if (!e)
				return -LNX_ENOENT;
			datafs_drop(e);
			return 0;
		}
		if (!AuVFSOpen(path))
			return -LNX_ENOENT;
		return RemoveFile(path) == 0 ? 0 : -LNX_EIO;
	}
	case 38:  /* renameat(olddirfd, old, newdirfd, new) */
	case 276: /* renameat2(..., flags) */
		return linux_rename((const char*)a1, (const char*)a3);
	case 82: /* fsync */
	case 83: /* fdatasync: the FAT driver writes through, nothing is held back */
		if (!proc || (int)a0 < 0 || (int)a0 >= FILE_DESC_PER_PROCESS || !proc->fds[(int)a0])
			return -LNX_EBADF;
		return 0;
	case 52: /* fchmod */
	case 53: /* fchmodat */
	case 54: /* fchownat */
	case 55: /* fchown */
		/* FAT keeps no owners or modes: every file is everyone's */
		return 0;
	case 48:
	case 56: {
		char path[128];
		int rc = copy_user_str(path, sizeof(path), (const char*)(nr == 56 ? a1 : a1));
		if (rc < 0)
			return rc;
		if (nr == 48 && datafs_owns(path)) {
			datafs_norm(path);
			return datafs_find(path) ? 0 : -LNX_ENOENT;
		}
		if (nr == 48) {
			bool dir;
			int pr = AuLinuxProcStat(proc, path, &dir);
			if (pr != 1)
				return pr;
			AuVFSNode* node = AuVFSOpen(path);
			return node ? 0 : -LNX_ENOENT;
		}
		if (nr == 56 && datafs_owns(path)) {
			datafs_norm(path);
			return datafs_open(proc, path, (int)a2);
		}
		{
			/* binder devices (Ipc/binder.c) */
			int bctx = linux_binder_ctx(path);
			if (bctx >= 0) {
				int bfd = AuProcessGetFileDesc(proc);
				if (bfd < 0)
					return -LNX_EMFILE;
				AuVFSNode* bn = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
				void* bp = bn ? AuBinderOpen(proc, bctx, ((int)a2 & 0x800) != 0) : NULL;
				if (!bp) {
					if (bn)
						kfree(bn);
					return -LNX_ENOMEM;
				}
				memset(bn, 0, sizeof(AuVFSNode));
				strcpy(bn->filename, "binder");
				bn->device = bp;
				proc->fds[bfd] = bn;
				AuLinuxFdPathSet(proc, bfd, path);
				AuLinuxSetCloexec(proc, bfd, ((int)a2 & LNX_O_CLOEXEC) != 0);
				return bfd;
			}
		}
		{
			/* /proc, /sys, /dev/null and kin: generated (Hal/linux_procfs.c) */
			int64_t g = AuLinuxProcOpen(proc, path);
			if (g == 1)
				g = AuLinuxDevOpen(proc, path);
			if (g != 1) {
				if (g >= 0) {
					g = linux_lowest(proc, (int)g);
					AuLinuxSetCloexec(proc, (int)g, ((int)a2 & LNX_O_CLOEXEC) != 0);
				}
				return g;
			}
		}
		if ((int)a2 & LNX_O_DIRECTORY) {
			/* opendir(): the file system's directory listing */
			int dfd = OpenDir(path);
			if (dfd >= 0 && proc && proc->fds[dfd])
				proc->fds[dfd]->pos = 0;
			if (dfd >= 0)
				AuLinuxFdPathSet(proc, dfd, linux_storage_root((const char*)a1) ? LNX_STORAGE_VIEW : path);
			if (dfd >= 0)
				AuLinuxSetCloexec(proc, dfd, ((int)a2 & LNX_O_CLOEXEC) != 0);
			return dfd < 0 ? -LNX_ENOENT : dfd;
		}
		int fd = OpenFile(path, linux_open_mode((int)a2));
		if (fd >= 0)
			fd = linux_lowest(proc, fd);
		if (fd >= 0 && path[0] == '/')
			AuLinuxFdPathSet(proc, fd, path);
		if (fd >= 0) {
			AuLinuxSetCloexec(proc, fd, ((int)a2 & LNX_O_CLOEXEC) != 0);
			AuLinuxSetNonblock(proc, fd, ((int)a2 & 0x800) != 0);
		}
		return fd < 0 ? -LNX_ENOENT : fd;
	}
	case 57:
		if (linux_private_files(thr))
			return 0; /* its own copy of the table, as far as it knows */
		AuLinuxSetCloexec(proc, (int)a0, false);
		AuLinuxSetNonblock(proc, (int)a0, false);
		return AuLinuxClose(proc, (int)a0);
	case 59: {
		if (!proc)
			return -LNX_EFAULT;
		char pname[16];
		pname[0] = 'p';
		pname[1] = '0' + (pipe_seq % 10);
		pname[2] = 0;
		pipe_seq++;
		int created = AuCreatePipe(pname, 4096);
		if (created < 0)
			return -LNX_ENOMEM;
		int neu = AuProcessGetFileDesc(proc);
		if (neu < 0 || BordoisilaCapDup(proc, created, neu) != CAP_OK)
			return -LNX_EMFILE;
		int* out = (int*)a0;
		out[0] = created;
		out[1] = neu;
		AuLinuxSetCloexec(proc, created, (a1 & LNX_O_CLOEXEC) != 0);
		AuLinuxSetCloexec(proc, neu, (a1 & LNX_O_CLOEXEC) != 0);
		AuLinuxSetNonblock(proc, created, (a1 & 0x800) != 0);
		AuLinuxSetNonblock(proc, neu, (a1 & 0x800) != 0);
		return 0;
	}
	case 61:
		return linux_getdents64(proc, (int)a0, (uint8_t*)a1, (size_t)a2);
	case 62: {
		int64_t off = (int64_t)a1;
		int whence = (int)a2;
		AuVFSNode* node = NULL;
		if (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS)
			node = proc->fds[(int)a0];
		if (!node)
			return -LNX_EBADF;
		if (whence == 1)
			off += (int64_t)node->pos;
		else if (whence == 2)
			off += linux_memfd(node) ? (int64_t)AuLinuxShmSize(linux_memfd(node)) : (int64_t)node->size;
		else if (whence != 0)
			return -LNX_EINVAL;
		if (off < 0)
			return -LNX_EINVAL;
		if (AuLinuxGenIs(node) || linux_memfd(node) || linux_is_regular(node)) {
			node->pos = (uint32_t)off;
			return off;
		}
		if (AuLinuxSpecialIs(node))
			return -LNX_ESPIPE;
		if (FileSetOffset((int)a0, (size_t)off) < 0)
			return -LNX_EINVAL;
		return off;
	}
	case 63:
		return linux_read_fd((int)a0, (void*)a1, (size_t)a2);
	case 67:
		return linux_pio(proc, (int)a0, (void*)a1, (size_t)a2, a3, false);
	case 68:
		return linux_pio(proc, (int)a0, (void*)a1, (size_t)a2, a3, true);
	case 64:
		return linux_write_fd((int)a0, (const void*)a1, (size_t)a2);
	case 65:
		return linux_iov((int)a0, (void*)a1, (int)a2, 0);
	case 66:
		return linux_iov((int)a0, (void*)a1, (int)a2, 1);
	case 73:
		return linux_ppoll((void*)a0, (int)a1, (void*)a2);
	case 78:
		return linux_readlink((const char*)a1, (char*)a2, (size_t)a3);
	case 79:
	case 80: {
		AuVFSNode* node = NULL;
		if (nr == 80) {
			if (!proc || (int)a0 < 0 || (int)a0 >= FILE_DESC_PER_PROCESS || !proc->fds[(int)a0])
				return -LNX_EBADF;
			node = proc->fds[(int)a0];
			if (linux_memfd(node))
				node->size = (uint32_t)AuLinuxShmSize(linux_memfd(node));
			linux_fill_stat((void*)a1, node);
			return 0;
		}
		char path[128];
		if (copy_user_str(path, sizeof(path), (const char*)a1) < 0)
			return -LNX_EFAULT;
		if (datafs_owns(path)) {
			datafs_norm(path);
			DataEnt* e = datafs_find(path);
			if (!e)
				return -LNX_ENOENT;
			datafs_stat(e, (void*)a2);
			return 0;
		}
		{
			bool dir;
			int pr = AuLinuxProcStat(proc, path, &dir);
			if (pr != 1) {
				if (pr < 0)
					return pr;
				AuVFSNode fake;
				memset(&fake, 0, sizeof(fake));
				fake.flags = dir ? FS_FLAG_DIRECTORY : 0;
				strncpy(fake.filename, path, sizeof(fake.filename) - 1);
				linux_fill_stat((void*)a2, &fake);
				return 0;
			}
		}
		node = AuVFSOpen(path);
		if (!node)
			return -LNX_ENOENT;
		linux_fill_stat((void*)a2, node);
		return 0;
	}
	case 93:
		return linux_exit(0, (int)a0);
	case 94:
		return linux_exit(1, (int)a0);
	case 96:
		if (!thr)
			return -LNX_EFAULT;
		thr->clear_child_tid = a0;
		return (int64_t)AuLinuxTid(proc, thr);
	case 98:
		return linux_futex((uint32_t*)a0,
						   (int)a1,
						   (uint32_t)a2,
						   (void*)a3,
						   (uint32_t*)a4,
						   (uint32_t)a5);
	case 99:
	case 100:
	case 132:
	case 134:
	case 135:
	case 160:
		if (nr == 160) {
			char* u = (char*)a0;
			if (!u)
				return -LNX_EFAULT;
			memset(u, 0, 65 * 5);
			strcpy(u, "Linux");
			strcpy(u + 65, "xeneva");
			strcpy(u + 130, "6.1.0-xeneva");
			strcpy(u + 195, "xeneva");
			strcpy(u + 260, "aarch64");
			return 0;
		}
		return 0;
	case 101:
	case 115: {
		/* nanosleep(req, rem) uses x0. clock_nanosleep(clk, flags, req, rem) uses x2. */
		uint64_t ts_arg = nr == 115 ? a2 : a0;
		if (!ts_arg)
			return 0;
		int64_t sec = ((int64_t*)ts_arg)[0];
		int64_t nsec = ((int64_t*)ts_arg)[1];
		uint64_t ms = (uint64_t)sec * 1000 + (uint64_t)nsec / 1000000;
		return linux_sleep_ms(ms);
	}
	case 114:
		if (a1)
			memset((void*)a1, 0, 16);
		return 0;
	case 113:
	case 169:
		if (nr == 169) {
			int64_t sec = 0;
			int64_t nsec = 0;
			if (!a0)
				return -LNX_EFAULT;
			AuGetWalltime(&sec, &nsec);
			((int64_t*)a0)[0] = sec;
			((int64_t*)a0)[1] = nsec / 1000;
			return 0;
		}
		return linux_clock((void*)a1);
	case 119:
	case 120:
	case 130:
	case 139:
		return 0;
	case 122:
		return linux_setaffinity((int)a0, (size_t)a1, (const void*)a2);
	case 163: /* getrlimit(resource, rlim) */
		if (a1) {
			uint64_t inf = (int)a0 == 3 ? (uint64_t)PROCESS_USER_STACK_SZ : ~(uint64_t)0;
			memcpy((void*)a1, &inf, 8);
			memcpy((uint8_t*)a1 + 8, &inf, 8);
		}
		return 0;
	case 123: {
		/* sched_getaffinity(pid, cpusetsize, mask): every online core, so
		 * programs size their thread pools for the machine. pid is ignored */
		if (!a2 || a1 < 8)
			return -LNX_EINVAL;
		uint32_t ncpu = AA64SMPGetCPUCount();
		memset((void*)a2, 0, (size_t)a1);
		*(uint64_t*)a2 = ncpu >= 64 ? ~0ULL : ((1ULL << ncpu) - 1);
		return 8;
	}
	case 124: {
		AA64Registers* regs = AA64GetCurrentRegCtx();
		if (regs)
			regs->x0 = 0;
		AuScheduleThread(regs);
		return 0;
	}
	case 167:
		if (!thr)
			return -LNX_EFAULT;
		if ((int)a0 == LNX_PR_SET_NAME && a1) {
			memset(thr->name, 0, sizeof(thr->name));
			for (int i = 0; i < 7; i++) {
				char c = ((char*)a1)[i];
				thr->name[i] = c;
				if (!c)
					break;
			}
			return 0;
		}
		if ((int)a0 == LNX_PR_GET_NAME && a1) {
			memset((void*)a1, 0, 16);
			memcpy((void*)a1, thr->name, 8);
			return 0;
		}
		/* PR_SET / PR_GET_TAGGED_ADDR_CTRL: the tagged address ABI (top
		 * byte ignore, untagging in syscalls) is not there yet. Saying so
		 * keeps bionic from tagging its heap pointers. */
		if ((int)a0 == LNX_PR_SET_TAGGED_ADDR_CTRL || (int)a0 == LNX_PR_GET_TAGGED_ADDR_CTRL)
			return -LNX_EINVAL;
		return 0;
	case 154: /* setpgid: every process leads its own group for now */
		return 0;
	case 155: /* getpgid(pid) */
	case 156: /* getsid(pid) */
		return a0 ? (int64_t)a0 : (proc ? proc->proc_id : 1);
	case 157: /* setsid */
		return proc ? proc->proc_id : 1;
	case 172:
		return proc ? proc->proc_id : 1;
	case 173: /* getppid: a parent outside the Linux processes is init */
		return proc && proc->linux_ppid ? proc->linux_ppid : 1;
	case 174:
	case 175:
	case 176:
	case 177:
		return 0;
	case 178:
		return thr ? (int64_t)AuLinuxTid(proc, thr) : -LNX_EFAULT;
	case 179: /* sysinfo */
		if (a0) {
			uint8_t* si = (uint8_t*)a0;
			memset(si, 0, 112);
			AuPmmStats st;
			AuPmmngrGetStats(&st);
			int64_t up = (int64_t)(AuGetCurrentUS() / 1000000);
			uint64_t total = st.managed_pages * PAGE_SIZE, freeb = st.free_pages * PAGE_SIZE;
			uint16_t procs = (uint16_t)AuProcGetNumProcessCount();
			uint32_t unit = 1;
			memcpy(si + 0, &up, 8);
			memcpy(si + 32, &total, 8);
			memcpy(si + 40, &freeb, 8);
			memcpy(si + 80, &procs, 2);
			memcpy(si + 104, &unit, 4);
		}
		return 0;
	case 198:
		return linux_socket_call((int)a0, (int)a1, (int)a2);
	case 199:
		return linux_socketpair((int)a0, (int)a1, (int*)a3);
	case 209: { /* getsockopt(fd, level, name, value, len) */
		lnx_unix* us = (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS)
						   ? linux_unixsock(proc->fds[(int)a0])
						   : NULL;
		if (!a3 || !a4)
			return -LNX_EFAULT;
		uint32_t cap = *(uint32_t*)a4;
		int32_t val[3] = {0, 0, 0};
		uint32_t n = 4;
		if ((int)a1 == 1) { /* SOL_SOCKET */
			switch ((int)a2) {
			case 3: /* SO_TYPE */
				val[0] = us ? us->type : 1;
				break;
			case 7: /* SO_SNDBUF */
			case 8: /* SO_RCVBUF */
				val[0] = us ? LNX_UNIX_QUEUE_MAX : 212992;
				break;
			case 17: /* SO_PEERCRED: pid, uid, gid of this process (pairs are in-process) */
				val[0] = proc ? (int32_t)proc->proc_id : 0;
				n = 12;
				break;
			default: /* SO_ERROR and the rest: 0 */
				break;
			}
		}
		if (n > cap)
			n = cap;
		memcpy((void*)a3, val, n);
		*(uint32_t*)a4 = n;
		return 0;
	}
	case 200:
	case 203: {
		lnx_unix* ux = (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS)
						   ? linux_unixsock(proc->fds[(int)a0])
						   : NULL;
		if (ux)
			return nr == 203 ? linux_unix_connect(ux, (const uint8_t*)a1, (size_t)a2) : 0;
		sockaddr local;
		linux_fix_sockaddr(&local, (const sockaddr*)a1, (socklen_t)a2);
		int rc = nr == 200 ? NetBind((int)a0, &local, (socklen_t)a2)
						   : NetConnect((int)a0, &local, (socklen_t)a2);
		return rc < 0 ? rc : 0;
	}
	case 201:
		return NetListen((int)a0, (int)a1) < 0 ? -LNX_EINVAL : 0;
	case 202:
	case 242:
		return NetAccept((int)a0, (sockaddr*)a1, (socklen_t*)a2);
	case 206:
	case 207:
	case 211:
	case 212: {
		iovec one;
		msghdr msg;
		memset(&msg, 0, sizeof(msg));
		lnx_unix* us = (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS)
						   ? linux_unixsock(proc->fds[(int)a0])
						   : NULL;
		if (us && us->paired && (nr == 207 || nr == 212)) {
			int flags = (int)(nr == 207 ? a3 : a2);
			bool dontwait = (flags & 0x40) != 0; /* MSG_DONTWAIT */
			uint32_t whole = 0;
			if (nr == 207) {
				struct {
					void* b;
					uint64_t l;
				} one1 = {(void*)a1, a2};
				int64_t r = linux_unix_recv(proc, (int)a0, us, &one1, 1, dontwait, &whole);
				if (r >= 0 && a4 && a5) /* no address: an unnamed peer */
					*(uint32_t*)a5 = 0;
				return r;
			}
			uint64_t iov, cnt;
			memcpy(&iov, (uint8_t*)a1 + 16, 8);
			memcpy(&cnt, (uint8_t*)a1 + 24, 8);
			int64_t r = linux_unix_recv(proc, (int)a0, us, (const void*)iov, (int)cnt, dontwait, &whole);
			if (r >= 0) {
				uint32_t mflags = whole > (uint64_t)r ? 0x20 : 0; /* MSG_TRUNC */
				memset((uint8_t*)a1 + 8, 0, 4);	/* msg_namelen */
				memset((uint8_t*)a1 + 40, 0, 8); /* msg_controllen: no ancillary data */
				memcpy((uint8_t*)a1 + 48, &mflags, 4);
			}
			return r;
		}
		if (us) {
			if (nr == 211) { /* sendmsg: iov at +16, count at +24 */
				uint64_t iov, cnt;
				memcpy(&iov, (uint8_t*)a1 + 16, 8);
				memcpy(&cnt, (uint8_t*)a1 + 24, 8);
				return linux_unix_send(us, (const void*)iov, (int)cnt);
			}
			if (nr == 206) {
				struct {
					void* b;
					uint64_t l;
				} one1 = {(void*)a1, a2};
				return linux_unix_send(us, &one1, 1);
			}
			/* the property service's answer */
			if (us->has_reply) {
				void* dst = NULL;
				size_t cap = 0;
				if (nr == 207) {
					dst = (void*)a1;
					cap = (size_t)a2;
				} else if (nr == 212) {
					uint64_t iov;
					memcpy(&iov, (uint8_t*)a1 + 16, 8);
					memcpy(&dst, (void*)iov, 8);
					memcpy(&cap, (uint8_t*)iov + 8, 8);
				}
				if (dst && cap >= 4) {
					memcpy(dst, &us->reply, 4);
					us->has_reply = false;
					return 4;
				}
			}
			return -LNX_EAGAIN; /* nothing to receive */
		}
		if (nr == 211 || nr == 212)
			return (nr == 211 ? NetSend : NetReceive)((int)a0, (msghdr*)a1, (int)a2);
		one.iov_base = (void*)a1;
		one.iov_len = (size_t)a2;
		msg.msg_iov = &one;
		msg.msg_iovlen = 1;
		if (nr == 206) {
			sockaddr local;
			linux_fix_sockaddr(&local, (const sockaddr*)a4, (socklen_t)a5);
			msg.msg_name = a4 ? &local : NULL;
			msg.msg_namelen = (socklen_t)a5;
			return NetSend((int)a0, &msg, (int)a3);
		}
		msg.msg_name = (void*)a4;
		msg.msg_namelen = (socklen_t)a5;
		return NetReceive((int)a0, &msg, (int)a3);
	}
	case 208: {
		if (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS && linux_unixsock(proc->fds[(int)a0]))
			return 0; /* buffer sizes and the like: unix sockets keep their own */
		/* musl and Rust pass Linux SOL_SOCKET (1). The kernel constant is 0. */
		int level = (int)a1;
		if (level == 1)
			level = 0;
		return AuSocketSetOpt((int)a0, level, (int)a2, (const void*)a3, (socklen_t)a4) < 0
				   ? -LNX_EINVAL
				   : 0;
	}
	case 210:
		return 0;
	case 214:
		return linux_brk(proc, a0);
	case 215:
		if (AuWeightStoreMunmap(a0, (uint64_t)a1) == 0)
			return 0;
		if (AuLinuxMunmap(proc, a0, (size_t)a1))
			return 0;
		UnmapMemMapping((void*)a0, (size_t)a1);
		return 0;
	case 216: /* mremap(old, old_len, new_len, flags, new_addr) */
		return AuLinuxMremap(proc, a0, (size_t)a1, (size_t)a2, (int)a3, a4);
	case 220:
		return linux_clone(a0, a1, a2, a3, a4);
	case 222:
		return linux_mmap(a0, (size_t)a1, (int)a2, (int)a3, (int)a4, a5);
	case 226:
		return AuLinuxMprotect(proc, a0, (size_t)a1, (int)a2);
	case 233:
		return AuLinuxMadvise(proc, a0, (size_t)a1, (int)a2);
	case 283:
		return 0;
	case 260: /* wait4(pid, status, options, rusage) */
		if (a3)
			memset((void*)a3, 0, 144);
		return AuLinuxWait4(proc, (int)a0, (int*)a1, (int)a2, a0);
	case 221:
		return AuLinuxExecve(proc, (const char*)a0, (char**)a1, (char**)a2);
	case 85: /* timerfd_create(clock, flags) */
		return proc ? linux_timerfd_create(proc, (int)a1) : -LNX_EFAULT;
	case 86: /* timerfd_settime(fd, flags, new, old) */
		return proc ? linux_timerfd_settime(proc, (int)a0, (int)a1, (const int64_t*)a2, (int64_t*)a3)
					: -LNX_EFAULT;
	case 87: { /* timerfd_gettime(fd, cur) */
		lnx_timerfd* t = (proc && (int)a0 >= 0 && (int)a0 < FILE_DESC_PER_PROCESS)
							 ? linux_timerfd(proc->fds[(int)a0])
							 : NULL;
		if (!t || !a1)
			return -LNX_EINVAL;
		uint64_t now = AuGetCurrentUS();
		us_ts(t->interval_us, (int64_t*)a1);
		us_ts(t->next_us > now ? t->next_us - now : 0, (int64_t*)a1 + 2);
		return 0;
	}
	/* scheduling: every thread SCHED_OTHER at the normal priority */
	case 118: /* sched_setparam */
	case 140: /* setpriority */
		return 0;
	case 121: /* sched_getparam(pid, param) */
		if (a1)
			memset((void*)a1, 0, 4);
		return 0;
	case 141: /* getpriority: 20 - nice */
		return 20;
	case 279: /* memfd_create(name, flags) */
		return proc ? linux_memfd_create(proc, (const char*)a0, (uint32_t)a1) : -LNX_EFAULT;
	case 46: /* ftruncate(fd, length) */
		if (!proc || (int)a0 < 0 || (int)a0 >= FILE_DESC_PER_PROCESS || !proc->fds[(int)a0])
			return -LNX_EBADF;
		if (linux_memfd(proc->fds[(int)a0]))
			return memfd_resize(proc->fds[(int)a0], a1);
		return -LNX_EINVAL;
	case 47: /* fallocate(fd, mode, offset, len) */
		if (!proc || (int)a0 < 0 || (int)a0 >= FILE_DESC_PER_PROCESS || !proc->fds[(int)a0])
			return -LNX_EBADF;
		if (linux_memfd(proc->fds[(int)a0])) {
			LnxShm* s = linux_memfd(proc->fds[(int)a0]);
			if (a1 == 0 && a2 + a3 > AuLinuxShmSize(s))
				return memfd_resize(proc->fds[(int)a0], a2 + a3);
			return 0;
		}
		return -LNX_EOPNOTSUPP;
	case 261: /* prlimit64(pid, resource, new, old) */
		if (a3) {
			/* RLIMIT_STACK: the main thread's stack is what it is */
			uint64_t v = (int)a1 == 3 ? (uint64_t)PROCESS_USER_STACK_SZ : ~(uint64_t)0;
			memcpy((void*)a3, &v, 8);
			memcpy((uint8_t*)a3 + 8, &v, 8);
		}
		return 0;
	case 278: {
		int n = hwrng_read_bytes((void*)a0, (unsigned int)a1);
		if (n > 0)
			return n;
		uint8_t* dst = (uint8_t*)a0;
		uint64_t tick = AuGetCurrentUS();
		for (size_t i = 0; i < (size_t)a1; i++) {
			tick = tick * 6364136223846793005ULL + 1;
			dst[i] = (uint8_t)(tick >> 33);
		}
		return (int64_t)a1;
	}
	case 291:
		return linux_statx(a0, (const char*)a1, a2, (void*)a4);
	case 293:
	case 435:
		return linux_enosys(nr);
	default:
		return linux_enosys(nr);
	}
}

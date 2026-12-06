/**
 * Static AArch64 ELF loader for PROCESS_TYPE_LINUX guests.
 * Header, program headers, and PT_LOAD bytes come from the file page cache.
 * No dynamic linker and no contiguous copy of the file.
 */

#include <loader.h>
#include <Hal/sched.h>
#include <Mm/kmalloc.h>
#include <Mm/mmfile.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <string.h>
#include <_null.h>
#include <Hal/lowlevel.h>

#define ELF_MAG0 0x7f
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define ET_EXEC 2
#define ET_DYN 3
#define EM_AARCH64 183
#define PT_LOAD 1
#define PT_INTERP 3
#define ELF_PAGE 0x400000

typedef struct _elf64_ehdr_ {
	uint8_t e_ident[16];
	uint16_t e_type;
	uint16_t e_machine;
	uint32_t e_version;
	uint64_t e_entry;
	uint64_t e_phoff;
	uint64_t e_shoff;
	uint32_t e_flags;
	uint16_t e_ehsize;
	uint16_t e_phentsize;
	uint16_t e_phnum;
	uint16_t e_shentsize;
	uint16_t e_shnum;
	uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct _elf64_phdr_ {
	uint32_t p_type;
	uint32_t p_flags;
	uint64_t p_offset;
	uint64_t p_vaddr;
	uint64_t p_paddr;
	uint64_t p_filesz;
	uint64_t p_memsz;
	uint64_t p_align;
} Elf64_Phdr;

extern int hwrng_read_bytes(void* buf, unsigned int max);

/* Linux HWCAP bits for what this CPU has: FP, ASIMD, AES, PMULL, SHA1,
 * SHA2, CRC32, ATOMICS (ID_AA64PFR0_EL1, ID_AA64ISAR0_EL1) */
static uint64_t elf_hwcap(void) {
	uint64_t pfr0, isar0, cap = 0;
	__asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
	__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
	if (((pfr0 >> 16) & 0xF) != 0xF)
		cap |= 1ULL << 0; /* FP */
	if (((pfr0 >> 20) & 0xF) != 0xF)
		cap |= 1ULL << 1; /* ASIMD */
	uint64_t aes = (isar0 >> 4) & 0xF;
	if (aes >= 1)
		cap |= 1ULL << 3; /* AES */
	if (aes >= 2)
		cap |= 1ULL << 4; /* PMULL */
	if ((isar0 >> 8) & 0xF)
		cap |= 1ULL << 5; /* SHA1 */
	if ((isar0 >> 12) & 0xF)
		cap |= 1ULL << 6; /* SHA2 */
	if ((isar0 >> 16) & 0xF)
		cap |= 1ULL << 7; /* CRC32 */
	if (((isar0 >> 20) & 0xF) >= 2)
		cap |= 1ULL << 8; /* ATOMICS (LSE) */
	return cap;
}

/* Page list is appended in pageIndex order. hint walks forward with the file. */
static AuMMPageCache* elf_find_page(AuMMFileBack* fb, AuMMPageCache** hint, size_t page_index) {
	AuMMPageCache* cache = (hint && *hint) ? *hint : fb->pageCache;
	if (cache && cache->pageIndex > page_index)
		cache = fb->pageCache;
	for (; cache; cache = cache->next) {
		if (cache->pageIndex == page_index) {
			if (hint)
				*hint = cache;
			return cache;
		}
		if (cache->pageIndex > page_index)
			break;
	}
	for (cache = fb->pageCache; cache; cache = cache->next) {
		if (cache->pageIndex == page_index) {
			if (hint)
				*hint = cache;
			return cache;
		}
	}
	return NULL;
}

/* Copy [off, off+len) from the page cache. Missing pages are a failed load. */
static int elf_cache_copy(AuMMFileBack* fb, size_t image_len, AuMMPageCache** hint, uint64_t off,
						  void* dst, size_t len) {
	uint8_t* out = (uint8_t*)dst;
	if (!fb || !out)
		return -1;
	if (off > image_len || len > image_len - off)
		return -1;
	while (len) {
		size_t page_index = (size_t)(off / PAGE_SIZE);
		size_t page_off = (size_t)(off % PAGE_SIZE);
		size_t chunk = PAGE_SIZE - page_off;
		if (chunk > len)
			chunk = len;
		AuMMPageCache* cache = elf_find_page(fb, hint, page_index);
		if (!cache) {
			UARTDebugOut("[elf]: short page cache at %x\r\n", off);
			return -1;
		}
		memcpy(out, (uint8_t*)P2V(cache->physicalPage) + page_off, chunk);
		out += chunk;
		off += chunk;
		len -= chunk;
	}
	return 0;
}

/* Physical frame already installed at virt in this process, or 0. */
static uint64_t elf_existing_phys(uint64_t* root, uint64_t virt) {
	if (!root)
		return 0;
	const long i4 = (virt >> 39) & 0x1FF;
	const long i3 = (virt >> 30) & 0x1FF;
	const long i2 = (virt >> 21) & 0x1FF;
	const long i1 = (virt >> 12) & 0x1FF;
	if (!(root[i4] & 1))
		return 0;
	uint64_t* l3 = (uint64_t*)P2V(root[i4] & ~0xFFFULL);
	if (!(l3[i3] & 1))
		return 0;
	uint64_t* l2 = (uint64_t*)P2V(l3[i3] & ~0xFFFULL);
	if (!(l2[i2] & 1))
		return 0;
	uint64_t* l1 = (uint64_t*)P2V(l2[i2] & ~0xFFFULL);
	if (!(l1[i1] & 1))
		return 0;
	return l1[i1] & ~0xFFFULL;
}

static int elf_map_segment(AuProcess* proc, AuMMFileBack* fb, size_t image_len, AuMMPageCache** hint,
						   Elf64_Phdr* ph, uint64_t bias) {
	if (ph->p_offset > image_len || ph->p_filesz > image_len - ph->p_offset)
		return -1;
	if (ph->p_memsz < ph->p_filesz)
		return -1;

	uint64_t va = ph->p_vaddr + bias;
	uint64_t page_off = va & (PAGE_SIZE - 1);
	uint64_t map_va = va - page_off;
	uint64_t map_len = PAGE_ALIGN(ph->p_memsz + page_off);
	uint64_t file_off = ph->p_offset - page_off;

	for (uint64_t done = 0; done < map_len; done += PAGE_SIZE) {
		uint64_t page_va = map_va + done;
		/* .text, .rodata and .bss of a rust image share one page. A second
		 * map used to throw that frame away, so the strings were zeros. */
		uint64_t phys = elf_existing_phys(proc->cr3, page_va);
		int fresh = 0;
		if (!phys) {
			phys = (uint64_t)AuPmmngrAllocPageForOwner(AURORA_PAGE_NORMAL, proc->proc_id);
			if (!phys)
				return -1;
			memset((void*)P2V(phys), 0, PAGE_SIZE);
			fresh = 1;
		}
		uint64_t src = file_off + done;
		if (src < ph->p_offset + ph->p_filesz && src + PAGE_SIZE > ph->p_offset) {
			uint64_t copy_from = src < ph->p_offset ? ph->p_offset : src;
			uint64_t copy_to = src + PAGE_SIZE;
			uint64_t file_end = ph->p_offset + ph->p_filesz;
			if (copy_to > file_end)
				copy_to = file_end;
			if (copy_to > copy_from) {
				if (elf_cache_copy(fb,
								   image_len,
								   hint,
								   copy_from,
								   (uint8_t*)P2V(phys) + (copy_from - src),
								   (size_t)(copy_to - copy_from)) != 0) {
					if (fresh)
						AuPmmngrReleasePage(phys);
					return -1;
				}
				/* written through the direct map, fetched at the user VA */
				AA64DCacheCleanPoU((uint8_t*)P2V(phys) + (copy_from - src),
								   (size_t)(copy_to - copy_from));
			}
		}
		if (fresh &&
			!AuMapPageEx(proc->cr3, phys, page_va, PTE_NORMAL_MEM | PTE_AP_RW_USER)) {
			UARTDebugOut("[elf]: page %x already mapped\r\n", page_va);
			AuPmmngrReleasePage(phys);
			return -1;
		}
	}
	/* frames may have held another process's code: drop stale lines */
	AA64ICacheInvalidateAll();
	return 0;
}

uint64_t AuLinuxBuildUserStack(AuUserEntry* uentry) {
	uint64_t sp = uentry->rsp & ~(uint64_t)15;
	int argc = uentry->num_args;
	if (argc < 0)
		argc = 0;
	if (argc > 32)
		argc = 32;

	uint64_t argv_user[32];
	memset(argv_user, 0, sizeof(argv_user));
	int envc = uentry->linux_envc;
	if (envc < 0 || !uentry->linux_envp)
		envc = 0;
	if (envc > 48)
		envc = 48;
	uint64_t envp_user[48];
	for (int i = envc - 1; i >= 0; i--) {
		const char* e = uentry->linux_envp[i] ? uentry->linux_envp[i] : "";
		size_t len = strlen(e) + 1;
		sp -= len;
		memcpy((void*)sp, e, len);
		envp_user[i] = sp;
	}
	for (int i = argc - 1; i >= 0; i--) {
		char* str = uentry->argvs ? uentry->argvs[i] : "";
		if (!str)
			str = "";
		size_t len = strlen(str) + 1;
		sp -= len;
		memcpy((void*)sp, str, len);
		argv_user[i] = sp;
	}

	/* argv's strings, argv[0] lowest: /proc/<pid>/cmdline reads them */
	{
		AuThread* self = AuGetCurrentThread();
		AuProcess* lp = self ? (AuProcess*)self->procSlot : NULL;
		if (lp && argc > 0) {
			lp->linux_arg_start = (uint64_t)argv_user[0];
			lp->linux_arg_end = (uint64_t)argv_user[argc - 1] + strlen((char*)argv_user[argc - 1]) + 1;
		}
	}

	const char* execfn = uentry->linux_execfn ? uentry->linux_execfn : "/guest.elf";
	size_t execfn_len = strlen(execfn) + 1;
	sp -= execfn_len;
	memcpy((void*)sp, execfn, execfn_len);
	uint64_t execfn_user = sp;

	static const char platform[] = "aarch64";
	sp -= sizeof(platform);
	memcpy((void*)sp, platform, sizeof(platform));
	uint64_t platform_user = sp;

	/* AT_RANDOM: bionic seeds its stack protector and pointer guard from
	 * these 16 bytes, so they come from the hardware generator when there
	 * is one (mixed with the counter otherwise) */
	sp -= 16;
	uint64_t random_user = sp;
	uint64_t* rnd = (uint64_t*)sp;
	uint64_t cnt;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
	rnd[0] = 0xA5A5A5A5A5A5A5A5ULL ^ uentry->entrypoint ^ (cnt * 0x9E3779B97F4A7C15ULL);
	rnd[1] = 0x1234567890ABCDEFULL ^ (uint64_t)argc ^ (cnt << 17);
	hwrng_read_bytes(rnd, 16);

	sp &= ~(uint64_t)15;

	/* argc, argv, envp, auxv. AT_HWCAP from the CPU's ID registers
	 * (bionic picks its string and memory routines by it); AT_SECURE 0
	 * (bionic aborts when the kernel gives none) */
	uint64_t words[160];
	int n = 0;
	words[n++] = (uint64_t)argc;
	for (int i = 0; i < argc; i++)
		words[n++] = argv_user[i];
	words[n++] = 0;
	for (int i = 0; i < envc; i++)
		words[n++] = envp_user[i];
	words[n++] = 0;
	words[n++] = 3;
	words[n++] = uentry->linux_phdr;
	words[n++] = 4;
	words[n++] = uentry->linux_phent;
	words[n++] = 5;
	words[n++] = uentry->linux_phnum;
	words[n++] = 6;
	words[n++] = PAGE_SIZE;
	words[n++] = 7; /* AT_BASE: the interpreter, 0 without one */
	words[n++] = uentry->linux_base;
	words[n++] = 9; /* AT_ENTRY: the program's own entry */
	words[n++] = uentry->linux_entry ? uentry->linux_entry : uentry->entrypoint;
	words[n++] = 11;
	words[n++] = 0;
	words[n++] = 12;
	words[n++] = 0;
	words[n++] = 13;
	words[n++] = 0;
	words[n++] = 14;
	words[n++] = 0;
	words[n++] = 16;
	words[n++] = elf_hwcap();
	words[n++] = 15;
	words[n++] = platform_user;
	words[n++] = 23;
	words[n++] = 0;
	words[n++] = 26;
	words[n++] = 0;
	words[n++] = 17;
	words[n++] = 100;
	words[n++] = 25;
	words[n++] = random_user;
	words[n++] = 31;
	words[n++] = execfn_user;
	words[n++] = 0;
	words[n++] = 0;

	sp -= (uint64_t)n * sizeof(uint64_t);
	sp &= ~(uint64_t)15;
	memcpy((void*)sp, words, (size_t)n * sizeof(uint64_t));
	uentry->rsp = sp;
	return sp;
}

/* where a program's interpreter (the dynamic linker) is placed: above the
 * mmap window of Hal/linux_mm.c, below the sigreturn page */
#define ELF_INTERP_BASE 0x00007F7000000000ULL

/* a whole file in the page cache (as the loader keeps programs), for the
 * interpreter */
static int elf_cache_file(const char* path, AuMMFileBack** out, size_t* len) {
	AuMMFileBack* fb = AuMmngrFileCacheLookup(path);
	if (fb && fb->readComplete && fb->file) {
		*out = fb;
		*len = fb->file->size;
		return 0;
	}
	AuVFSNode* fsys = AuVFSFind((char*)path);
	AuVFSNode* file = AuVFSOpen((char*)path);
	if (!fsys || !file || (file->flags & FS_FLAG_DIRECTORY))
		return -1;
	if (!fb) {
		fb = (AuMMFileBack*)kmalloc(sizeof(AuMMFileBack));
		if (!fb)
			return -1;
		memset(fb, 0, sizeof(AuMMFileBack));
		file->flags |= FS_FLAG_CACHED;
		fb->file = file;
		AuMmngrAddFileBack(fb);
	}
	/* one block at a time through a 64 KiB bounce (blocks are clusters) */
	uint64_t bounce = AuPmmngrAllocPages(16, 1, 0, AURORA_PAGE_NORMAL);
	if (!bounce || bounce == PMM_INVALID_PHYS)
		return -1;
	uint8_t* buf = (uint8_t*)P2V(bounce);
	size_t file_offset = 0;
	while (file->eof != 1) {
		size_t got = AuVFSNodeReadBlock(fsys, file, (uint64_t*)buf);
		if (!got)
			break;
		size_t copied = 0;
		while (copied < got) {
			size_t index = (file_offset + copied) / PAGE_SIZE;
			size_t page_off = (file_offset + copied) % PAGE_SIZE;
			size_t chunk = PAGE_SIZE - page_off;
			if (chunk > got - copied)
				chunk = got - copied;
			AuMMPageCache* cache = NULL;
			if (fb->pageCacheLast && fb->pageCacheLast->pageIndex == index)
				cache = fb->pageCacheLast;
			if (!cache) {
				uint64_t phys = (uint64_t)AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
				memset((void*)P2V(phys), 0, PAGE_SIZE);
				cache = AuMmngrPageCacheCreate();
				cache->physicalPage = phys;
				cache->diskBlock = 0;
				cache->pageIndex = index;
				AuMmngrFileBackAddPageCache(fb, cache);
			}
			memcpy((uint8_t*)P2V(cache->physicalPage) + page_off, buf + copied, chunk);
			copied += chunk;
		}
		file_offset += got;
	}
	AuPmmngrReleasePages(bounce);
	fb->readComplete = true;
	*out = fb;
	*len = file->size ? file->size : file_offset;
	return 0;
}

/* the interpreter's PT_LOAD segments at ELF_INTERP_BASE; its entry */
static int elf_load_interp(AuProcess* proc, const char* path, uint64_t* entry) {
	AuMMFileBack* fb = NULL;
	size_t len = 0;
	AuMMPageCache* hint = NULL;
	if (elf_cache_file(path, &fb, &len) != 0) {
		UARTDebugOut("[elf]: interpreter %s not found\r\n", path);
		return -1;
	}
	Elf64_Ehdr eh;
	if (len < sizeof(eh) || elf_cache_copy(fb, len, &hint, 0, &eh, sizeof(eh)) != 0)
		return -1;
	if (eh.e_ident[0] != ELF_MAG0 || eh.e_ident[1] != 'E' || eh.e_machine != EM_AARCH64 ||
		eh.e_type != ET_DYN || eh.e_phentsize != sizeof(Elf64_Phdr) || !eh.e_phnum)
		return -1;
	size_t ph_bytes = (size_t)eh.e_phnum * sizeof(Elf64_Phdr);
	Elf64_Phdr* ph = (Elf64_Phdr*)kmalloc(ph_bytes);
	if (!ph || elf_cache_copy(fb, len, &hint, eh.e_phoff, ph, ph_bytes) != 0) {
		if (ph)
			kfree(ph);
		return -1;
	}
	for (uint16_t i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		if (elf_map_segment(proc, fb, len, &hint, &ph[i], ELF_INTERP_BASE) != 0) {
			kfree(ph);
			return -1;
		}
	}
	kfree(ph);
	*entry = ELF_INTERP_BASE + eh.e_entry;
	UARTDebugOut("[elf]: interpreter %s at %x, entry %x\r\n", path, ELF_INTERP_BASE, *entry);
	return 0;
}

static int elf_load(AuProcess* proc, AuMMFileBack* fb, size_t image_len, int argc, char** argv,
					const char* path, int envc, char** envp);

int AuLoadElfImage(AuProcess* proc, AuMMFileBack* fb, size_t image_len, int argc, char** argv) {
	return elf_load(proc, fb, image_len, argc, argv, argc > 0 && argv ? argv[0] : NULL, 0, NULL);
}

/* execve: the program at path into proc (its address space already the
 * new, empty one), argv / envp kernel copies (argv array freed here) */
int AuLinuxLoadProgram(AuProcess* proc, const char* path, int argc, char** argv, int envc,
					   char** envp) {
	AuMMFileBack* fb = NULL;
	size_t len = 0;
	if (elf_cache_file(path, &fb, &len) != 0)
		return -1;
	return elf_load(proc, fb, len, argc, argv, path, envc, envp);
}

uint64_t AuLinuxHwcap(void) {
	return elf_hwcap();
}

int AuLinuxCheckProgram(const char* path) {
	AuMMFileBack* fb = NULL;
	AuMMPageCache* hint = NULL;
	size_t len = 0;
	Elf64_Ehdr eh;
	if (!path || elf_cache_file(path, &fb, &len) != 0)
		return -1;
	if (len < sizeof(eh) || elf_cache_copy(fb, len, &hint, 0, &eh, sizeof(eh)) != 0)
		return -2;
	if (eh.e_ident[0] != ELF_MAG0 || eh.e_ident[1] != 'E' || eh.e_ident[2] != 'L' ||
		eh.e_ident[3] != 'F' || eh.e_ident[4] != ELFCLASS64 || eh.e_machine != EM_AARCH64 ||
		(eh.e_type != ET_EXEC && eh.e_type != ET_DYN))
		return -2;
	return 0;
}

/* a program that cannot load says where (the step number) */
#define ELF_FAIL(step)                                                              \
	do {                                                                            \
		UARTDebugOut("[elf]: %s: cannot load (step %d) \r\n", path ? path : "?", step); \
		return -1;                                                                  \
	} while (0)

static int elf_load(AuProcess* proc, AuMMFileBack* fb, size_t image_len, int argc, char** argv,
					const char* path, int envc, char** envp) {
	AuMMPageCache* hint = NULL;
	Elf64_Ehdr eh;
	if (!proc || !fb || image_len < sizeof(Elf64_Ehdr))
		ELF_FAIL(1);
	if (elf_cache_copy(fb, image_len, &hint, 0, &eh, sizeof(eh)) != 0)
		ELF_FAIL(2);

	if (eh.e_ident[0] != ELF_MAG0 || eh.e_ident[1] != 'E' || eh.e_ident[2] != 'L' ||
		eh.e_ident[3] != 'F' || eh.e_ident[4] != ELFCLASS64 || eh.e_ident[5] != ELFDATA2LSB)
		ELF_FAIL(3);
	if (eh.e_machine != EM_AARCH64 || (eh.e_type != ET_EXEC && eh.e_type != ET_DYN))
		ELF_FAIL(4);
	if (eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0)
		ELF_FAIL(5);
	if (eh.e_phoff > image_len || (size_t)eh.e_phnum * sizeof(Elf64_Phdr) > image_len - eh.e_phoff)
		ELF_FAIL(6);

	size_t ph_bytes = (size_t)eh.e_phnum * sizeof(Elf64_Phdr);
	Elf64_Phdr* ph = (Elf64_Phdr*)kmalloc(ph_bytes);
	if (!ph)
		ELF_FAIL(7);
	if (elf_cache_copy(fb, image_len, &hint, eh.e_phoff, ph, ph_bytes) != 0) {
		kfree(ph);
		ELF_FAIL(8);
	}

	/* a dynamically linked program names its interpreter */
	char interp[128];
	interp[0] = 0;
	for (uint16_t i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_INTERP) {
			size_t n = ph[i].p_filesz < sizeof(interp) - 1 ? ph[i].p_filesz : sizeof(interp) - 1;
			if (elf_cache_copy(fb, image_len, &hint, ph[i].p_offset, interp, n) != 0) {
				kfree(ph);
				ELF_FAIL(9);
			}
			interp[n] = 0;
		}
	}

	uint64_t min_va = ~0ULL;
	for (uint16_t i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < min_va)
			min_va = ph[i].p_vaddr;
	}
	if (min_va == ~0ULL) {
		kfree(ph);
		ELF_FAIL(10);
	}

	uint64_t bias = 0;
	if (eh.e_type == ET_DYN && min_va < 0x10000)
		bias = ELF_PAGE;

	for (uint16_t i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		if (elf_map_segment(proc, fb, image_len, &hint, &ph[i], bias) != 0) {
			kfree(ph);
			ELF_FAIL(11);
		}
	}
	/* AT_PHDR is the virtual address of the phdr table, not the file offset.
	 * musl walks that pointer at startup. File offset 0x40 faulted as VA 0x40. */
	uint64_t phdr_va = 0;
	int saw_phdr = 0;
	for (uint16_t i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == 6) { /* PT_PHDR */
			phdr_va = bias + ph[i].p_vaddr;
			saw_phdr = 1;
			break;
		}
	}
	if (!saw_phdr) {
		phdr_va = bias + eh.e_phoff;
		for (uint16_t i = 0; i < eh.e_phnum; i++) {
			if (ph[i].p_type != PT_LOAD)
				continue;
			if (eh.e_phoff < ph[i].p_offset)
				continue;
			if (eh.e_phoff >= ph[i].p_offset + ph[i].p_filesz)
				continue;
			phdr_va = bias + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
			break;
		}
	}
	kfree(ph);

	uint64_t entry = eh.e_entry + bias;
	uint64_t program_entry = entry, interp_base = 0;
	if (interp[0]) {
		if (elf_load_interp(proc, interp, &entry) != 0)
			ELF_FAIL(12);
		interp_base = ELF_INTERP_BASE;
	}
	UARTDebugOut("[elf]: entry %x phdr %x\r\n", entry, phdr_va);

	AuThread* thr = AuCreateKthread(AuProcessEntUser, proc->cr3, proc->name);
	thr->threadType = THREAD_LEVEL_USER;
	AuUserEntry* uentry = (AuUserEntry*)kmalloc(sizeof(AuUserEntry));
	memset(uentry, 0, sizeof(AuUserEntry));
	uentry->rsp = proc->_main_stack_;
	uentry->entrypoint = entry;
	uentry->stackBase = proc->_main_stack_;
	uentry->linux_phdr = phdr_va;
	uentry->linux_phent = eh.e_phentsize;
	uentry->linux_phnum = eh.e_phnum;
	uentry->linux_entry = program_entry;
	uentry->linux_base = interp_base;
	uentry->num_args = argc;
	/* the program's path: AT_EXECFN and /proc/self/exe */
	if (path) {
		size_t plen = strlen(path) + 1;
		uentry->linux_execfn = (char*)kmalloc(plen);
		if (uentry->linux_execfn)
			memcpy(uentry->linux_execfn, path, plen);
		if (proc->linux_exe)
			kfree(proc->linux_exe);
		proc->linux_exe = (char*)kmalloc(plen);
		if (proc->linux_exe)
			memcpy(proc->linux_exe, path, plen);
	}
	uentry->linux_envc = envc;
	uentry->linux_envp = envp;

	if (argc > 0 && argv) {
		char** kargv = (char**)kmalloc((size_t)argc * sizeof(char*));
		memset(kargv, 0, (size_t)argc * sizeof(char*));
		for (int i = 0; i < argc; i++) {
			size_t len = argv[i] ? strlen(argv[i]) : 0;
			kargv[i] = (char*)kmalloc(len + 1);
			if (argv[i])
				strcpy(kargv[i], argv[i]);
			else
				kargv[i][0] = 0;
		}
		kfree(argv);
		uentry->argvs = kargv;
	}

	thr->uentry = uentry;
	thr->procSlot = proc;
	proc->main_thread = thr;
	proc->type_flags |= PROCESS_TYPE_LINUX;
	return 0;
}

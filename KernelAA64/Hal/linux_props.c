/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

/*
 * Android system properties for Linux guests: the read-only property area
 * bionic maps at start-up. bionic reads /dev/__properties__ as one area
 * when it is a plain file (its "pre-split" layout), which is what this
 * builds, once, the first time a guest opens it:
 *
 *   header (128 bytes): bytes used, serial, magic "PROP", version
 *   data: a trie of name segments split at '.', each level a binary tree
 *         ordered by length then bytes; a node that ends a name points at
 *         the property's record (serial, 92-byte value, name)
 *
 * Offsets in the data are from its start; records are 4-byte aligned. The
 * values come from XenevaOS's defaults, then the image's build.prop files
 * (a name keeps its first value).
 *
 * Setting a property at run time (AuLinuxPropSet, the property service
 * socket in Hal/linux_abi.c): a new name is added to the trie and linked
 * last; a changed value follows bionic's lock-free order -- old value to
 * the dirty backup area, serial odd, new value, new serial -- and the
 * area's serial moves on, so readers in every process see it. ro.*
 * properties are set once, as Android's init does.
 */

#include <aurora.h>
#include <_null.h>
#include <string.h>
#include <Mm/kmalloc.h>
#include <Fs/vfs.h>
#include <Drivers/uart.h>
#include <Hal/linux_shm.h>
#include <Hal/linux_props.h>

#define PA_SIZE			(128 * 1024)
#define PA_HEADER		128
#define PA_DATA			(PA_SIZE - PA_HEADER)
#define PROP_AREA_MAGIC 0x504f5250u
#define PROP_AREA_VER	0xfc6ed0abu
#define PROP_VALUE_MAX	92

/* a trie node: name length, then the offsets of the record, the smaller
 * and larger siblings and the first child, then the segment */
#define BT_HDR 20

static uint8_t* area; /* the whole file */
static uint32_t used; /* bytes of data used */
static LnxShm* props;

static uint8_t* data(uint32_t off) {
	return area + PA_HEADER + off;
}

static uint32_t rd(uint32_t off) {
	uint32_t v;
	memcpy(&v, data(off), 4);
	return v;
}

static void wr(uint32_t off, uint32_t v) {
	memcpy(data(off), &v, 4);
}

static uint32_t alloc(uint32_t size) {
	size = (size + 3) & ~3u;
	if (used + size > PA_DATA)
		return 0;
	uint32_t off = used;
	used += size;
	return off;
}

static uint32_t new_bt(const char* name, uint32_t len) {
	uint32_t off = alloc(BT_HDR + len + 1);
	if (off) {
		wr(off, len);
		memcpy(data(off + BT_HDR), name, len);
		data(off + BT_HDR)[len] = 0;
	}
	return off;
}

static int cmp_name(const char* a, uint32_t alen, uint32_t bt) {
	uint32_t blen = rd(bt);
	if (alen != blen)
		return alen < blen ? -1 : 1;
	return strncmp(a, (const char*)data(bt + BT_HDR), alen);
}

/* the node for a segment in the tree rooted at root (made when missing) */
static uint32_t find_bt(uint32_t root, const char* name, uint32_t len) {
	uint32_t cur = root;
	while (1) {
		int c = cmp_name(name, len, cur);
		if (c == 0)
			return cur;
		uint32_t link = cur + (c < 0 ? 8 : 12); /* left, right */
		if (rd(link)) {
			cur = rd(link);
			continue;
		}
		uint32_t n = new_bt(name, len);
		if (n)
			wr(link, n);
		return n;
	}
}

/* add name=value; a name keeps its first value */
static void prop_add(const char* name, uint32_t namelen, const char* value, uint32_t vlen) {
	if (!namelen || namelen > 200)
		return;
	if (vlen >= PROP_VALUE_MAX)
		vlen = PROP_VALUE_MAX - 1; /* long values: cut */
	uint32_t cur = 0; /* the root node */
	const char* seg = name;
	const char* end = name + namelen;
	while (seg < end) {
		const char* dot = seg;
		while (dot < end && *dot != '.')
			dot++;
		uint32_t slen = (uint32_t)(dot - seg);
		if (!slen)
			return;
		uint32_t child = rd(cur + 16);
		if (!child) {
			child = new_bt(seg, slen);
			if (!child)
				return;
			wr(cur + 16, child);
			cur = child;
		} else {
			cur = find_bt(child, seg, slen);
			if (!cur)
				return;
		}
		seg = dot + 1;
	}
	if (rd(cur + 4))
		return; /* defined already */
	/* the record: serial (value length in the top byte), value, name */
	uint32_t pi = alloc(4 + PROP_VALUE_MAX + namelen + 1);
	if (!pi)
		return;
	wr(pi, vlen << 24);
	memcpy(data(pi + 4), value, vlen);
	data(pi + 4)[vlen] = 0;
	memcpy(data(pi + 4 + PROP_VALUE_MAX), name, namelen);
	data(pi + 4 + PROP_VALUE_MAX)[namelen] = 0;
	wr(cur + 4, pi);
}

static void prop_add_str(const char* name, const char* value) {
	prop_add(name, (uint32_t)strlen(name), value, (uint32_t)strlen(value));
}

/* a build.prop: "name=value" lines, '#' comments, import lines skipped */
static void load_file(const char* path) {
	AuVFSNode* node = AuVFSOpen((char*)path);
	if (!node)
		return;
	AuVFSNode* fsys = (AuVFSNode*)node->device;
	if (!fsys)
		fsys = AuVFSFind((char*)path);
	size_t size = node->size;
	char* text = (fsys && size && size < 256 * 1024) ? (char*)kmalloc(size + 1) : NULL;
	if (text) {
		size_t got = AuVFSNodeRead(fsys, node, (uint64_t*)text, (uint32_t)size);
		if (got > size)
			got = 0;
		text[got] = 0;
		int n = 0;
		for (char* line = text; *line;) {
			char* nl = line;
			while (*nl && *nl != '\n')
				nl++;
			char* next = *nl ? nl + 1 : nl;
			*nl = 0;
			while (*line == ' ' || *line == '\t')
				line++;
			char* eq = line;
			while (*eq && *eq != '=')
				eq++;
			if (*line && *line != '#' && *eq == '=') {
				char* k_end = eq;
				while (k_end > line && (k_end[-1] == ' ' || k_end[-1] == '\t'))
					k_end--;
				char* v = eq + 1;
				while (*v == ' ' || *v == '\t')
					v++;
				char* v_end = v + strlen(v);
				while (v_end > v && (v_end[-1] == '\r' || v_end[-1] == ' ' || v_end[-1] == '\t'))
					v_end--;
				prop_add(line, (uint32_t)(k_end - line), v, (uint32_t)(v_end - v));
				n++;
			}
			line = next;
		}
		UARTDebugOut("[linux]: properties from %s: %d \r\n", path, n);
		kfree(text);
	}
	if (node->fileCopyCount > 0)
		node->fileCopyCount--;
	else if (!(node->flags & (FS_FLAG_CACHED | FS_FLAG_DEVICE | FS_FLAG_FILE_SYSTEM)))
		kfree(node);
}

static const char* defaults[][2] = {
	{"ro.xeneva", "1"},
	{"ro.hardware", "xeneva"},
	{"ro.boot.hardware", "xeneva"},
	{"ro.debuggable", "1"},
	{"ro.secure", "0"},
	{"ro.adb.secure", "0"},
	{"ro.boot.selinux", "permissive"},
	{"ro.zygote", "zygote64"},
	{"persist.sys.timezone", "UTC"},
	{"ro.property_service.version", "2"},
	/* app_process's VM: the boot image Android/tools/bootimage.sh builds */
	{"dalvik.vm.boot-image", "/system/framework/boot.art:/system/framework/boot-framework.art"},
	{"dalvik.vm.usejit", "false"},
	{"dalvik.vm.heapsize", "256m"},
	{"ro.config.low_ram", "false"},
	/* what Android's init derives from the vendor's values at boot */
	{"ro.product.cpu.abi", "arm64-v8a"},
	{"ro.product.cpu.abilist", "arm64-v8a"},
	{"ro.product.cpu.abilist64", "arm64-v8a"},
	{"ro.product.cpu.abilist32", ""},
};

static const char* files[] = {
	"/system/build.prop",	   "/system_ext/etc/build.prop", "/vendor/build.prop",
	"/product/etc/build.prop", "/odm/etc/build.prop",
};

LnxShm* AuLinuxPropsArea(void) {
	if (props)
		return props;
	area = (uint8_t*)kmalloc(PA_SIZE);
	if (!area)
		return NULL;
	memset(area, 0, PA_SIZE);
	/* the root node, then the "dirty backup" value area writers use */
	used = BT_HDR + PROP_VALUE_MAX;
	for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
		prop_add_str(defaults[i][0], defaults[i][1]);
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
		load_file(files[i]);
	uint32_t hdr[4] = {used, 0, PROP_AREA_MAGIC, PROP_AREA_VER};
	memcpy(area, hdr, sizeof(hdr));
	props = AuLinuxShmCreate("__properties__", PA_SIZE);
	if (props) {
		AuLinuxShmIO(props, 0, area, PA_SIZE, true);
		/* read only for everyone: no writes, no size change */
		*AuLinuxShmSeals(props) = 0x0001u | 0x0002u | 0x0004u | 0x0008u;
	}
	/* the kernel's copy stays: property sets change both */
	UARTDebugOut("[linux]: property area built, %d bytes used \r\n", (int)used);
	return props;
}

/* the record of name, 0 when there is none */
static uint32_t prop_find(const char* name, uint32_t namelen) {
	uint32_t cur = 0;
	const char* seg = name;
	const char* end = name + namelen;
	while (seg < end) {
		const char* dot = seg;
		while (dot < end && *dot != '.')
			dot++;
		uint32_t slen = (uint32_t)(dot - seg);
		uint32_t n = rd(cur + 16);
		while (n) {
			int c = cmp_name(seg, slen, n);
			if (c == 0)
				break;
			n = rd(n + (c < 0 ? 8 : 12));
		}
		if (!n)
			return 0;
		cur = n;
		seg = dot + 1;
	}
	return rd(cur + 4);
}

/* bytes [off, off + len) of the file to the shared object */
static void sync(uint32_t off, uint32_t len) {
	AuLinuxShmIO(props, off, area + off, len, true);
}

static void bump_area_serial(void) {
	uint32_t serial;
	memcpy(&serial, area + 4, 4);
	serial++;
	memcpy(area + 4, &serial, 4);
	sync(4, 4);
}

int AuLinuxPropSet(const char* name, uint32_t namelen, const char* value, uint32_t vlen) {
	if (!AuLinuxPropsArea() || !area || !namelen || namelen > 200)
		return -1;
	if (vlen >= PROP_VALUE_MAX)
		return -1;
	uint32_t pi = prop_find(name, namelen);
	if (!pi) {
		uint32_t before = used;
		prop_add(name, namelen, value, vlen);
		if (used == before)
			return -1; /* full */
		/* the new nodes, then everything once more (the links among it) */
		memcpy(area, &used, 4);
		sync(0, PA_HEADER + used);
		bump_area_serial();
		return 0;
	}
	if (namelen > 3 && !strncmp(name, "ro.", 3))
		return -1; /* read only: set once */
	uint32_t serial = rd(pi);
	uint32_t old_len = serial >> 24;
	/* old value to the dirty backup area (right after the root node) */
	memcpy(data(BT_HDR), data(pi + 4), old_len + 1);
	sync(PA_HEADER + BT_HDR, old_len + 1);
	serial |= 1;
	wr(pi, serial);
	sync(PA_HEADER + pi, 4);
	memcpy(data(pi + 4), value, vlen);
	data(pi + 4)[vlen] = 0;
	sync(PA_HEADER + pi + 4, vlen + 1);
	wr(pi, (vlen << 24) | ((serial + 1) & 0xffffff));
	sync(PA_HEADER + pi, 4);
	bump_area_serial();
	return 0;
}

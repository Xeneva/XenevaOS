/**
* BSD 2-Clause License
*
* Copyright (c) 2023-2025, Manas Kamal Choudhury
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

#include "xnout.h"
#include "xnldr.h"
#include "video.h"
#include "file.h"
#include "clib.h"
#include "pe.h"
#include "physm.h"
#include "paging.h"
#include "lowlevel.h"
#include <aurora.h>

/* global variable */
EFI_HANDLE   gImageHandle;
EFI_SYSTEM_TABLE* gSystemTable;

// TODO : Look into this quirk between GNU-EFI and our build process on MSVC
#ifdef _MSC_VER
EFI_BOOT_SERVICES* gBS;
#endif

EFI_RUNTIME_SERVICES* gRS;
EFI_LOADED_IMAGE_PROTOCOL* xnldr2;
EFI_GRAPHICS_OUTPUT_PROTOCOL* gop;

/*
 * XEGUIDMatch -- compares two given GUID
 * @param guid1 -- GUID one
 * @param guid2 -- GUID two
 */
bool XEGUIDMatch(EFI_GUID guid1, EFI_GUID guid2) {
	bool first_part_good = (guid1.Data1 == guid2.Data1 && guid1.Data2 == guid2.Data2 &&
		guid1.Data3 == guid2.Data3);

	if (!first_part_good) return false;

	for (int i = 0; i < 8; ++i) 
		if (guid1.Data4[i] != guid2.Data4[i]) return false;

	return true;
}

/*
 * XEInitialiseLib -- initialise the UEFI library
 * @param ImageHandle -- Pointer to EFI_HANDLE
 * @param SystemTable -- Pointer to EFI_SYSTEM_TABLE
 */
EFI_STATUS XEInitialiseLib(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable) {
	gImageHandle = ImageHandle;
	gSystemTable = SystemTable;
#ifdef _MSC_VER
	gBS = gSystemTable->BootServices;
#endif
	gRS = gSystemTable->RuntimeServices;

	EFI_STATUS Status;
	EFI_GUID loadedimageprot = EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_LOADED_IMAGE_PROTOCOL* loadedimage = nullptr;
	if ((Status = gBS->HandleProtocol(gImageHandle, &loadedimageprot, (void**)&loadedimage)) != EFI_SUCCESS)
	{
		return Status;
	}
	xnldr2 = loadedimage;
	return EFI_SUCCESS;
}


typedef struct {
	CHAR16* Label;
}MENU_ITEM;

MENU_ITEM MenuItem[] = {
	{(CHAR16*)u"640x480"},
	{(CHAR16*)u"1024x768"},
	{(CHAR16*)u"1280x1024"},
	{(CHAR16*)u"1920x1080"}
};

#define MENU_SIZE (sizeof(MenuItem)/sizeof(MenuItem[0]))

/*
 * XEGetScreenResolutionMode -- Provides a selection based menu
 * to user of supported screen resolution by XenevaOS
 * @param SystemTable -- Pointer to EFI SYSTEM TABLE
 */
int XEGetScreenResolutionMode(EFI_SYSTEM_TABLE* SystemTable) {
	EFI_STATUS Status;
	UINTN SelectedIndex = 0;
	EFI_INPUT_KEY Key;
	while (1) {
		SystemTable->ConOut->SetCursorPosition(SystemTable->ConOut, 0, 0);
		XESetTextAttribute(0, EFI_WHITE);
		XEPrintf(u"XenevaOS loader (XNLDR) 2.0 \r\n");
		XESetTextAttribute(0, EFI_LIGHTGRAY);
		XEPrintf(u"Copyright (C) Manas Kamal Choudhury 2020-2025 \r\n");
		XEPrintf(u"Select a screen resolution:\r\n");
		XEPrintf(u"\r\n");
		for (UINTN i = 0; i < MENU_SIZE; i++) {
			if (i == SelectedIndex) {
				SystemTable->ConOut->SetAttribute(SystemTable->ConOut, EFI_WHITE | EFI_BACKGROUND_BLUE);
			}
			else {
				SystemTable->ConOut->SetAttribute(SystemTable->ConOut, EFI_LIGHTGRAY);
			}
			XEPrintf(u"%s\r\n", MenuItem[i].Label);
		}


		do {
			Status = SystemTable->ConIn->ReadKeyStroke(SystemTable->ConIn, &Key);
		} while (Status == EFI_NOT_READY);

		if (Key.ScanCode == SCAN_UP) {
			if (SelectedIndex > 0)
				SelectedIndex--;
		}
		else if (Key.ScanCode == SCAN_DOWN) {
			if (SelectedIndex < MENU_SIZE - 1) {
				SelectedIndex++;
			}
		}
		else if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
			break;
		}

		SystemTable->ConOut->ClearScreen(SystemTable->ConOut);
	}

	return SelectedIndex;
}

/*
 * XESetGraphicsMode -- Set the screen graphics mode based on user selection
 * from the menu
 * @param SystemTable -- Pointer to EFI SYSTEM TABLE
 * @param index -- User selection index
 */
UINTN XESetGraphicsMode( [[maybe_unused]] EFI_SYSTEM_TABLE* SystemTable, int index) {
	EFI_GRAPHICS_OUTPUT_PROTOCOL* GraphicsOutput;
	EFI_GUID gopguid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
	EFI_STATUS Status;
	// TODO: Are these default values correct?
	UINTN Mode = 0, MaxMode = 0;

	UINT32 dwidth = 0;
	UINT32 dheight = 0;

	switch (index) {
	case 1:
		dwidth = 1024, dheight = 768;
		break;
	case 2:
		dwidth = 1280, dheight = 1024;
		break;
	case 3:
		dwidth = 1920, dheight = 1080;
		break;
	default:
		dwidth = 640, dheight = 480;
		break;
	}

	Status = gBS->LocateProtocol(&gopguid, NULL, (VOID**)&GraphicsOutput);
	if (EFI_ERROR(Status)) {
		XEPrintf(u"XNLDR 2.0 Failed to locate Graphics Output protocol \r\n");
		return Status;
	}

	/* keep the current mode if the wanted one is not offered */
	Mode = GraphicsOutput->Mode->Mode;
	MaxMode = GraphicsOutput->Mode->MaxMode;
	XEPrintf(u"Available Screen Resolution:\r\n");
	for (UINTN i = 0; i < MaxMode; i++) {
		EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* Info;
		UINTN Size;
		Status = GraphicsOutput->QueryMode(GraphicsOutput, i, &Size, &Info);
		if (Info->HorizontalResolution == dwidth && Info->VerticalResolution == dheight)
			Mode = i;
	}

	Status = GraphicsOutput->SetMode(GraphicsOutput, Mode);
	gop = GraphicsOutput;
	Status = XEInitialiseGraphics(GraphicsOutput);
	return Mode;
}

EFI_STATUS efi_main_handler(EFI_HANDLE, EFI_SYSTEM_TABLE*);

extern "C" EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable)
{
	return efi_main_handler(ImageHandle, SystemTable);

}

/*
 * XEReadResolutionIndex -- the resolution menu index to boot with when
 * the ESP holds a NOMENU marker (headless and scripted runs): RESMODE
 * holds the index as one digit, 1024x768 otherwise
 */
static int XEReadResolutionIndex(EFI_HANDLE ImageHandle) {
	XEFile* rm = XEOpenAndReadFile(ImageHandle, (CHAR16*)L"\\RESMODE");
	if (rm && rm->kBuffer && rm->FileSize > 0) {
		char c = *(char*)rm->kBuffer;
		if (c >= '0' && c < (char)('0' + MENU_SIZE))
			return c - '0';
	}
	return 1;
}

/* highest physical address the firmware describes, at least 4 GiB (the
 * MMIO hole below 4 GiB is reached through the direct map too) */
static uint64_t XEHighestPhysical(const struct EfiMemoryMap* map) {
	uint64_t top = 0x100000000ULL;
	for (UINT64 off = 0; off + map->DescriptorSize <= map->MemMapSize; off += map->DescriptorSize) {
		EFI_MEMORY_DESCRIPTOR* d = (EFI_MEMORY_DESCRIPTOR*)((uint8_t*)map->memmap + off);
		uint64_t end = d->PhysicalStart + d->NumberOfPages * EFI_PAGE_SIZE;
		if (end > top)
			top = end;
	}
	return top;
}

/*
 * efi_main -- main entry of XNLDR 2.0
 * @param ImageHandle -- System parameter
 * @param SystemTable -- System parameter
 *
 * Loads \EFI\XENEVA\xnkrnl.exe and the initrd, leaves boot services and
 * hands the kernel the KERNEL_BOOT_INFO of BaseHdr/aurora.h, the same one
 * the AArch64 loader (BootAA64) builds: UEFI memory map, the loader's
 * allocation record, the physical direct map at 0xFFFF800000000000, the
 * GOP frame buffer, the RSDP and the initrd (driver_entry1, size in hid).
 */
EFI_STATUS efi_main_handler(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable) {
	EFI_STATUS Status;
	Status = XEInitialiseLib(ImageHandle, SystemTable);
	XEClearScreen();

	KERNEL_BOOT_INFO bootinfo;
	memset(&bootinfo, 0, sizeof(bootinfo));

	/* resolution: the menu, or RESMODE/1024x768 without one */
	int index;
	XEFile* nomenu = XEOpenAndReadFile(ImageHandle, (CHAR16*)L"\\NOMENU");
	if (nomenu)
		index = XEReadResolutionIndex(ImageHandle);
	else
		index = XEGetScreenResolutionMode(SystemTable);
	[[maybe_unused]] UINTN Mode = XESetGraphicsMode(SystemTable, index);
	XEGuiPrint("XenevaOS Loader 2.0 (XNLDR) x86_64 \n");
	XEGuiPrint("Copyright (C) Manas Kamal Choudhury 2020-2026\n");

	/* load all important files */
	XEFile* krnl = XEOpenAndReadFile(ImageHandle, (CHAR16*)L"\\EFI\\XENEVA\\xnkrnl.exe");
	if (!krnl) {
		XEGuiPrint("XNLDR: \\EFI\\XENEVA\\xnkrnl.exe not found \n");
		for (;;)
			;
	}
	XEFile* initrd = XEOpenAndReadFile(ImageHandle, (CHAR16*)L"\\initrd2.img");
	if (!initrd)
		initrd = XEOpenAndReadFile(ImageHandle, (CHAR16*)L"\\initrd.img");
	if (!initrd)
		XEGuiPrint("XNLDR: no initrd image, booting without one \n");

	uint8_t* allignedKernelBuffer = (uint8_t*)krnl->kBuffer;
	IMAGE_DOS_HEADER* dos_header = (IMAGE_DOS_HEADER*)allignedKernelBuffer;
	if (dos_header->e_magic != 0x5A4D) {
		XEGuiPrint("XNLDR: kernel image corrupted \n");
		for (;;)
			;
	}
	IMAGE_NT_HEADERS* nt_header = (IMAGE_NT_HEADERS*)(allignedKernelBuffer + dos_header->e_lfanew);
	VOID* entry = (VOID*)(nt_header->OptionalHeader.ImageBase + nt_header->OptionalHeader.AddressOfEntryPoint);

	XEGuiPrint("System files loaded successfully \n");
	EFI_CONFIGURATION_TABLE* configuration_tables = gSystemTable->ConfigurationTable;

	/* the ACPI 2.0 RSDP (physical) */
	void* xdsp_address = NULL;
	static EFI_GUID acpi_guid = EFI_ACPI_20_TABLE_GUID;
	for (unsigned i = 0; i < gSystemTable->NumberOfTableEntries; ++i) {
		if (XEGUIDMatch(acpi_guid, configuration_tables[i].VendorGuid))
			xdsp_address = configuration_tables[i].VendorTable;
	}

	const size_t EARLY_PAGE_STACK_SIZE = 1024 * 1024;
	EFI_PHYSICAL_ADDRESS earlyPhyPageStack = 0;
	if ((Status = SystemTable->BootServices->AllocatePages(
			AllocateAnyPages, EfiLoaderData, EARLY_PAGE_STACK_SIZE / EFI_PAGE_SIZE,
			(EFI_PHYSICAL_ADDRESS*)&earlyPhyPageStack)) != EFI_SUCCESS) {
		XEGuiPrint("Early Page Stack: allocation failed, %x", Status);
		for (;;)
			;
	}

	struct EfiMemoryMap map;
	map.MemMapSize = 0;
	map.MapKey = map.DescriptorSize = map.DescriptorVersion = 0;
	map.memmap = 0;
	Status = gSystemTable->BootServices->GetMemoryMap(&map.MemMapSize, nullptr, &map.MapKey,
													 &map.DescriptorSize, &map.DescriptorVersion);
	/* EFI_BUFFER_TOO_SMALL is the expected answer here: it reports the size */
	map.MemMapSize += 16 * map.DescriptorSize;
	VOID* Buffer = nullptr;
	Status = SystemTable->BootServices->AllocatePool(EfiLoaderData, map.MemMapSize, &Buffer);
	if (EFI_ERROR(Status)) {
		XEGuiPrint("Failed to allocate the memory map \n");
		for (;;)
			;
	}
	map.memmap = (EFI_MEMORY_DESCRIPTOR*)Buffer;
	UINT64 mapCapacity = map.MemMapSize;

	/* GetMemoryMap + ExitBootServices with retry: the map may change
	 * between the two calls (EFI_INVALID_PARAMETER), fetch it again */
	for (int retries = 0; retries < 16; ++retries) {
		map.MemMapSize = mapCapacity;
		Status = gSystemTable->BootServices->GetMemoryMap(&map.MemMapSize, map.memmap, &map.MapKey,
														 &map.DescriptorSize, &map.DescriptorVersion);
		if (Status == EFI_BUFFER_TOO_SMALL) {
			SystemTable->BootServices->FreePool(Buffer);
			mapCapacity = map.MemMapSize + 16 * map.DescriptorSize;
			Status = SystemTable->BootServices->AllocatePool(EfiLoaderData, mapCapacity, &Buffer);
			if (EFI_ERROR(Status)) {
				XEGuiPrint("Failed to reallocate the memory map \n");
				for (;;)
					;
			}
			map.memmap = (EFI_MEMORY_DESCRIPTOR*)Buffer;
			continue;
		}
		if (EFI_ERROR(Status))
			continue;
		Status = SystemTable->BootServices->ExitBootServices(ImageHandle, map.MapKey);
		if (Status == EFI_SUCCESS)
			break;
	}
	if (Status != EFI_SUCCESS) {
		XEGuiPrint("Exit Boot Service Failed \n");
		for (;;)
			;
	}

	/* Initialise the physical memory manager */
	XEInitialisePmmngr(map, (void*)earlyPhyPageStack, EARLY_PAGE_STACK_SIZE);

	/* initilise paging */
	XEInitialisePaging();

	[[maybe_unused]] void* base = XEPELoadImage(krnl->kBuffer);

	/* the kernel's boot stack, 1 MiB */
	void* stackaddr = (void*)0xFFFFA00000000000;
	XEPagingMap(stackaddr, PADDR_T_MAX, 0x100000, 0);
	memset(stackaddr, 0, 0x100000);

	/* every physical address at PHYSICAL_MEM_BASE (BaseHdr/Mm/vmmngr.h) */
	uint64_t direct_map_base = 0xFFFF800000000000ULL;
	uint64_t direct_map_size = XEPagingInstallPhysicalDirectMap(direct_map_base, XEHighestPhysical(&map));
	if (!direct_map_size) {
		XEGuiPrint("XNLDR: physical direct map failed \n");
		for (;;)
			;
	}
	XEGuiPrint("Physical direct map: %x bytes \n", direct_map_size);

	XEGuiPrint("Loading the kernel \n");
	bootinfo.boot_type = BOOT_UEFI_x64;
	bootinfo.allocated_stack = XEGetAlstackptr();
	bootinfo.reserved_mem_count = XEReserveMemCount();
	bootinfo.map = map.memmap;
	bootinfo.descriptor_size = map.DescriptorSize;
	bootinfo.mem_map_size = map.MemMapSize;
	bootinfo.physical_direct_map_base = direct_map_base;
	bootinfo.physical_direct_map_size = direct_map_size;
	bootinfo.graphics_framebuffer = XEGetFramebuffer();
	bootinfo.X_Resolution = XEGetScreenWidth();
	bootinfo.Y_Resolution = XEGetScreenHeight();
	bootinfo.DesktopOverrideWidth = 0;
	bootinfo.DesktopOverrideHeight = 0;
	bootinfo.fb_size = XEGetFramebufferSz();
	bootinfo.pixels_per_line = XEGetPixelsPerLine();
	bootinfo.redmask = XEGetRedMask();
	bootinfo.greenmask = XEGetGreenMask();
	bootinfo.bluemask = XEGetBlueMask();
	bootinfo.resvmask = XEGetResvMask();
	bootinfo.acpi_table_pointer = xdsp_address;
	bootinfo.kernel_size = krnl->FileSize;
	bootinfo.printf_gui = XEGuiPrint;
	bootinfo.psf_font_data = 0;
	bootinfo.driver_entry1 = initrd ? (uint8_t*)initrd->kBuffer : 0;
	bootinfo.apcode = 0;
	bootinfo.hid = initrd ? (uint32_t)initrd->FileSize : 0;
	bootinfo.uid = 0;
	bootinfo.cid = 0;

	XEGuiPrint("Jumping to kernel \n");
	call_kernel(&bootinfo, entry, stackaddr, 0x100000);
	for (;;)
		;
	return EFI_SUCCESS;
}

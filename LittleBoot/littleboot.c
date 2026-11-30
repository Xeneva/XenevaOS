/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2025, Manas Kamal Choudhury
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
 * LittleBoot -- is a small layer between non-uefi based bootloader and 
 * KernelAA64. Little boot is a flat binary that is loaded by non-uefi 
 * bootloader and follows Linux boot protocol. Little boot setup a very
 * minimal environment for the kernel.asm. It does ---
 * 
 * 1> Parsing DTB and loading the ramdisk
 * 2> Loading the kernel from ramdisk
 * 3> Setup Framebuffer for the kernel
 * 4> Maps the kernel to VA and prepare the KernelBootInfo
 * 5> Jumps to the kernel
 * 
 */

#include "littleboot.h"
#include "dtb.h"
#include "physm.h"
#include "vmmngr.h"
#include "ramdisk.h"
#include "aurora.h"
#include "gpio.h"

#define MBOX_REQUEST 0

#define MBOX_CH_POWER 0
#define MBOX_CH_FB    1
#define MBOX_CH_VUART 2
#define MBOX_CH_VCHIQ 3
#define MBOX_CH_LEDS  4
#define MBOX_CH_BTNS 5
#define MBOX_CH_TOUCH 6
#define MBOX_CH_COUNT 7
#define MBOX_CH_PROP 8

#define MBOX_TAG_GETSERIAL 0x1004
#define MBOX_TAG_SETCLKRATE 0x38002
#define MBOX_TAG_LAST 0

/* mailbox message buffer */
volatile unsigned int  __attribute__((aligned(16))) mbox[64];

#define VIDEOCORE_MBOX  LB_MBOX_BASE
#define MBOX_READ       ((volatile unsigned int*)(VIDEOCORE_MBOX+0x0))
#define MBOX_POLL       ((volatile unsigned int*)(VIDEOCORE_MBOX+0x10))
#define MBOX_SENDER     ((volatile unsigned int*)(VIDEOCORE_MBOX+0x14))
#define MBOX_STATUS     ((volatile unsigned int*)(VIDEOCORE_MBOX+0x18))
#define MBOX_CONFIG     ((volatile unsigned int*)(VIDEOCORE_MBOX+0x1C))
#define MBOX_WRITE      ((volatile unsigned int*)(VIDEOCORE_MBOX+0x20))
#define MBOX_RESPONSE   0x80000000
#define MBOX_FULL       0x80000000
#define MBOX_EMPTY      0x40000000

/**
 * Make a mailbox call. Returns 0 on failure, non-zero on success
 */
int mbox_call(unsigned char ch)
{
    /* the buffer is below 1 GiB; LB_MBOX_BUS_ALIAS turns its ARM address
     * into the bus address the VideoCore expects (0 on the Pi 3) */
    unsigned int r = (((unsigned int)((unsigned long)&mbox)&~0xF) | LB_MBOX_BUS_ALIAS | (ch&0xF));
    /* wait until we can write to the mailbox */
    do{asm volatile("nop");}while(*MBOX_STATUS & MBOX_FULL);
    /* write the address of our message to the mailbox with channel identifier */
    *MBOX_WRITE = r;
    /* now wait for the response */
    while(1) {
        /* is there a response? */
        do{asm volatile("nop");}while(*MBOX_STATUS & MBOX_EMPTY);
        /* is it a response to our message? */
        if(r == *MBOX_READ)
            /* is it a valid successful response? */
            return mbox[1]==MBOX_RESPONSE;
    }
    return 0;
}

#define MBOX_TAG_GETCLKRATE 0x30002
#define MBOX_CLOCK_CORE 4
#define LB_CONSOLE_BAUD 115200

#ifdef __TARGET_BUILD_RPI5__
/*
 * LBUartInit -- serial console on the Pi 5 debug UART, a PL011 clocked
 * from the fixed 9.216 MHz clk_uart. The firmware may already have it
 * running (uart_2ndstage=1): let its last bytes drain before the line
 * is reprogrammed to 115200 8N1.
 */
void LBUartInit(){
    /* divisor in 1/64ths: clock / (16 * baud), rounded */
    uint32_t div64 = (4 * BCM2712_UART_CLOCK + LB_CONSOLE_BAUD / 2) / LB_CONSOLE_BAUD;

    if (*UART0_CR & UART0_CR_UARTEN){
        while (*UART0_FR & UART0_FR_BUSY)
            asm volatile("nop");
    }
    *UART0_CR = 0;
    *UART0_IMSC = 0;           // no interrupts
    *UART0_ICR = 0x7FF;        // clear anything pending
    *UART0_IBRD = div64 >> 6;
    *UART0_FBRD = div64 & 0x3F;
    /* LCRH last: it latches IBRD/FBRD */
    *UART0_LCRH = UART0_LCRH_WLEN8 | UART0_LCRH_FEN;
    *UART0_CR = UART0_CR_UARTEN | UART0_CR_TXE | UART0_CR_RXE;
}
#else
/*
 * LBUartInit -- serial console on the mini UART (GPIO14/15, ALT5).
 * The PL011 is left to the Bluetooth controller. The mini UART baud
 * rate is derived from the VPU core clock; config.txt's enable_uart=1
 * pins that clock (250 MHz on the Pi 3) so the rate stays stable, and
 * the divisor is computed from what the firmware reports.
 */
void LBUartInit(){
    register uint32_t r;
    uint32_t core = 0;

    /* ask the firmware for the core clock the mini UART runs from */
    mbox[0] = 8*4;
    mbox[1] = MBOX_REQUEST;
    mbox[2] = MBOX_TAG_GETCLKRATE;
    mbox[3] = 8;
    mbox[4] = 0;
    mbox[5] = MBOX_CLOCK_CORE;
    mbox[6] = 0;
    mbox[7] = MBOX_TAG_LAST;
    if (mbox_call(MBOX_CH_PROP) && mbox[5] == MBOX_CLOCK_CORE)
        core = mbox[6];
    if (core == 0)
        core = 250000000;

    *AUX_ENABLES |= 1;     // enable the mini UART block
    *AUX_MU_CNTL = 0;      // transmitter and receiver off while configuring
    *AUX_MU_IER = 0;       // no interrupts
    *AUX_MU_LCR = 3;       // 8 data bits
    *AUX_MU_MCR = 0;
    *AUX_MU_IIR = 0xC6;    // clear both FIFOs
    /* baud = core / (8 * (reg + 1)), rounded to the nearest divisor */
    *AUX_MU_BAUD = (core + 4 * LB_CONSOLE_BAUD) / (8 * LB_CONSOLE_BAUD) - 1;

    /* GPIO14 (TXD1) / GPIO15 (RXD1) -> ALT5, no pulls */
    r=*GPFSEL1;
    r&=~((7<<12)|(7<<15)); // gpio14, gpio15
    r|=(2<<12)|(2<<15);    // alt5
    *GPFSEL1 = r;
    *GPPUD = 0;
    r=150; while(r--) { asm volatile("nop"); }
    *GPPUDCLK0 = (1<<14)|(1<<15);
    r=150; while(r--) { asm volatile("nop"); }
    *GPPUDCLK0 = 0;        // flush GPIO setup

    *AUX_MU_CNTL = 3;      // enable TX and RX
}
#endif

/*
 * LBUartPutc -- put a character to UART
 * @param c -- Character to put
 */
void LBUartPutc(char c){
#ifdef __TARGET_BUILD_RPI5__
   do{asm volatile("nop");}while(*UART0_FR & UART0_FR_TXFF);
   *UART0_DR = (uint32_t)(uint8_t)c;
#else
   do{asm volatile("nop");}while(!(*AUX_MU_LSR & AUX_MU_LSR_TX_EMPTY));
   *AUX_MU_IO = (uint32_t)(uint8_t)c;
#endif
   asm volatile ("isb\n");
}

/*
 * LBUartPutString -- print a string 
 * to UART
 * @param s -- String to print
 */
void LBUartPutString(const char* s){
    while(*s){
        if (*s =='\n'){
           LBUartPutc('\r');
           LBUartPutc('\n');
          // continue;
        }
        LBUartPutc(*s++);
    }
}

/*
 * LBUartPrintHex -- prints hexadecimal value
 * using serial UART
 * @param val -- value to print
 */
void LBUartPrintHex(uint64_t val){
    LBUartPutc('0');
    LBUartPutc('x');
    for (int i = 60; i >= 0; i -= 4){
        uint8_t nibble = (val >> i) & 0xF;
        char hex = (nibble < 10) ?('0' + nibble) : ('A' + (nibble-10));
        LBUartPutc(hex);
    }
    LBUartPutc('\r');
    LBUartPutc('\n');
}

/*
 * LBUartPrintInt -- prints integer 
 * through UART
 * @param value -- value to print
 */
void LBUartPrintInt(uint64_t value){
    char buffer[12];
    int i = 0; 
    bool is_negative = false;
    if (value == 0){
        LBUartPutc('0');
        return;
    }

    if (value < 0){
        is_negative = true;
        value = -value;
    }

    while (value > 0){
        buffer[i++] = '0' + (value % 10);
        value /= 10;
    }

    if (is_negative)
       buffer[i++] = '-';

    while(i--)
       LBUartPutc(buffer[i]);
    
}


/* ------------------------------------------------------------------
 * Physical memory map handed to the kernel
 * ------------------------------------------------------------------ */
memory_region_t usable_regions[MAX_MEMORY_REGN];
int usable_region_count = 0;

/* SDRAM as the device tree describes it, before reservations */
#define LB_MAX_RAM_RANGES 8
memory_region_t ram_ranges[LB_MAX_RAM_RANGES];
int ram_range_count = 0;

/* firmware reservations from the device tree */
#define LB_MAX_DTB_RESERVED 16
static memory_region_t dtb_reserved[LB_MAX_DTB_RESERVED];

typedef struct {
    uint64_t start;
    uint64_t end;
} lb_range_t;

extern char phys[];
extern char end[];

uint64_t pmmngrdata[1024*1024];

uint64_t mem_base;
uint64_t mem_end;
uint64_t mem_size;

#define LB_PAGE_ALIGN_DOWN(x) ((x) & ~0xFFFULL)
#define LB_PAGE_ALIGN_UP(x)   (((x) + 0xFFFULL) & ~0xFFFULL)
/* the direct map uses 2 MiB blocks: RAM outside whole blocks is not
 * mapped, so it must not be handed out either */
#define LB_BLOCK_ALIGN_DOWN(x) ((x) & ~0x1FFFFFULL)
#define LB_BLOCK_ALIGN_UP(x)   (((x) + 0x1FFFFFULL) & ~0x1FFFFFULL)

#define LB_MAX_RESERVED (5 + LB_MAX_DTB_RESERVED)

/* the framebuffer the firmware allocated, if it lies in SDRAM it must not
 * be handed out (set before LBInitializeMemoryMap runs) */
static uint64_t lb_fb_resv_start;
static uint64_t lb_fb_resv_end;

/*
 * LBInitializeMemoryMap -- usable RAM = every /memory range minus the
 * low memory below LittleBoot (firmware armstub / TF-A + spin tables),
 * LittleBoot itself (code, .bss, page tables), the device tree, the
 * initramfs and whatever the device tree reserves
 */
void LBInitializeMemoryMap(uint64_t dtb){
    ram_range_count = LBDTBGetMemoryRanges(ram_ranges, LB_MAX_RAM_RANGES);

    /* whole 2 MiB blocks only, sorted by base */
    int n = 0;
    for (int i = 0; i < ram_range_count; i++){
        uint64_t base = LB_BLOCK_ALIGN_UP(ram_ranges[i].base);
        uint64_t end = LB_BLOCK_ALIGN_DOWN(ram_ranges[i].base + ram_ranges[i].size);
        if (end <= base)
            continue;
        memory_region_t key;
        key.base = base;
        key.size = end - base;
        key.page_count = key.size / 0x1000;
        int j = n;
        while (j > 0 && ram_ranges[j - 1].base > key.base){
            ram_ranges[j] = ram_ranges[j - 1];
            j--;
        }
        ram_ranges[j] = key;
        n++;
    }
    ram_range_count = n;
    if (ram_range_count == 0){
        LBUartPutString("No usable RAM in the device tree \n");
        while(1);
    }

    mem_base = ram_ranges[0].base;
    mem_end = ram_ranges[ram_range_count - 1].base + ram_ranges[ram_range_count - 1].size;
    mem_size = 0;
    for (int i = 0; i < ram_range_count; i++)
        mem_size += ram_ranges[i].size;

    LBUartPutString("Memory end :");
    LBUartPrintHex(mem_end);

    lb_range_t resv[LB_MAX_RESERVED];
    int nresv = 0;
    resv[nresv].start = 0;
    resv[nresv++].end = (uint64_t)phys;
    resv[nresv].start = (uint64_t)phys;
    resv[nresv++].end = LB_PAGE_ALIGN_UP((uint64_t)end);
    resv[nresv].start = LB_PAGE_ALIGN_DOWN(dtb);
    resv[nresv++].end = LB_PAGE_ALIGN_UP(dtb + LBDTBGetTotalSize());
    if (LBRamdiskLocate()){
        resv[nresv].start = LB_PAGE_ALIGN_DOWN(LBRamdiskGetStartAddress());
        resv[nresv++].end = LB_PAGE_ALIGN_UP(LBRamdiskGetEndAddress());
    }
    /* on the Pi 3 the framebuffer sits in GPU memory, outside every RAM
     * range; where the Pi 5 firmware puts it is up to the firmware */
    if (lb_fb_resv_end > lb_fb_resv_start){
        resv[nresv].start = LB_PAGE_ALIGN_DOWN(lb_fb_resv_start);
        resv[nresv++].end = LB_PAGE_ALIGN_UP(lb_fb_resv_end);
    }
    int ndtb = LBDTBGetReservedRanges(dtb_reserved, LB_MAX_DTB_RESERVED);
    for (int i = 0; i < ndtb && nresv < LB_MAX_RESERVED; i++){
        resv[nresv].start = LB_PAGE_ALIGN_DOWN(dtb_reserved[i].base);
        resv[nresv++].end = LB_PAGE_ALIGN_UP(dtb_reserved[i].base + dtb_reserved[i].size);
    }

    /* sort by start address */
    for (int i = 1; i < nresv; i++){
        lb_range_t key = resv[i];
        int j = i;
        while (j > 0 && resv[j - 1].start > key.start){
            resv[j] = resv[j - 1];
            j--;
        }
        resv[j] = key;
    }

    for (int i = 0; i < nresv; i++){
        LBUartPutString("Reserved : ");
        LBUartPrintHex(resv[i].start);
        LBUartPutString("        -> ");
        LBUartPrintHex(resv[i].end);
    }

    usable_region_count = 0;
    for (int r = 0; r < ram_range_count; r++){
        uint64_t cur = ram_ranges[r].base;
        uint64_t rend = ram_ranges[r].base + ram_ranges[r].size;
        for (int i = 0; i < nresv && usable_region_count < MAX_MEMORY_REGN; i++){
            if (resv[i].end <= cur)
                continue;
            if (resv[i].start >= rend)
                break;
            if (resv[i].start > cur){
                usable_regions[usable_region_count].base = cur;
                usable_regions[usable_region_count].size = resv[i].start - cur;
                usable_regions[usable_region_count].page_count = (resv[i].start - cur) / 0x1000;
                usable_region_count++;
            }
            cur = resv[i].end;
        }
        if (cur < rend && usable_region_count < MAX_MEMORY_REGN){
            usable_regions[usable_region_count].base = cur;
            usable_regions[usable_region_count].size = rend - cur;
            usable_regions[usable_region_count].page_count = (rend - cur) / 0x1000;
            usable_region_count++;
        }
    }

    for (int i = 0; i < usable_region_count; i++){
        LBUartPutString("Usable : ");
        LBUartPrintHex(usable_regions[i].base);
        LBUartPutString("  size : ");
        LBUartPrintHex(usable_regions[i].size);
    }
}

/* ------------------------------------------------------------------
 * HDMI framebuffer through the VideoCore property mailbox
 * ------------------------------------------------------------------ */
#define MBOX_TAG_SET_PHYS_WH     0x48003
#define MBOX_TAG_SET_VIRT_WH     0x48004
#define MBOX_TAG_SET_DEPTH       0x48005
#define MBOX_TAG_SET_PIXEL_ORDER 0x48006
#define MBOX_TAG_SET_VIRT_OFFSET 0x48009
#define MBOX_TAG_ALLOCATE_BUFFER 0x40001
#define MBOX_TAG_GET_PITCH       0x40008

#ifndef LB_FB_WIDTH
#define LB_FB_WIDTH  1024
#endif
#ifndef LB_FB_HEIGHT
#define LB_FB_HEIGHT 768
#endif

typedef struct {
    uint64_t address;     /* ARM physical */
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t rgb;         /* 1: bytes R,G,B in memory, 0: B,G,R */
} lb_framebuffer_t;

static lb_framebuffer_t lbfb;

#define MBOX_TAG_GET_PHYS_WH 0x40003

#ifdef __TARGET_BUILD_RPI5__
#define MBOX_TAG_GET_NUM_DISPLAYS 0x40013
#define MBOX_TAG_SET_DISPLAY_NUM  0x48013

/*
 * LBSelectDisplay -- point the firmware's framebuffer calls at display 0.
 * The Pi 5 drives two HDMI outputs with one framebuffer each: the size
 * query and the allocation below apply to whichever display is selected,
 * so select one first, as Circle (CBcmFrameBuffer::SetDisplay) and Linux
 * (bcm2708_fb set_display_num) do on Pi 4 and later
 * @return number of displays the firmware reports, 0 on failure
 */
uint32_t LBSelectDisplay(){
    mbox[0] = 7 * 4;
    mbox[1] = MBOX_REQUEST;
    mbox[2] = MBOX_TAG_GET_NUM_DISPLAYS;
    mbox[3] = 4;
    mbox[4] = 0;
    mbox[5] = 0;
    mbox[6] = MBOX_TAG_LAST;
    uint32_t displays = mbox_call(MBOX_CH_PROP) ? mbox[5] : 0;

    mbox[0] = 7 * 4;
    mbox[1] = MBOX_REQUEST;
    mbox[2] = MBOX_TAG_SET_DISPLAY_NUM;
    mbox[3] = 4;
    mbox[4] = 0;
    mbox[5] = 0;
    mbox[6] = MBOX_TAG_LAST;
    if (!mbox_call(MBOX_CH_PROP))
        LBUartPutString("Framebuffer: selecting display 0 failed \n");
    return displays;
}
#endif

/*
 * LBGetDisplaySize -- size of the mode the firmware drives on HDMI
 * (from the monitor's EDID, or the forced mode in config.txt)
 * @return 1 on success
 */
int LBGetDisplaySize(uint32_t* width, uint32_t* height){
    mbox[0] = 8 * 4;
    mbox[1] = MBOX_REQUEST;
    mbox[2] = MBOX_TAG_GET_PHYS_WH;
    mbox[3] = 8;
    mbox[4] = 0;
    mbox[5] = 0;
    mbox[6] = 0;
    mbox[7] = MBOX_TAG_LAST;
    if (!mbox_call(MBOX_CH_PROP) || mbox[5] == 0 || mbox[6] == 0)
        return 0;
    *width = mbox[5];
    *height = mbox[6];
    return 1;
}

/*
 * LBFramebufferInitialize -- ask the VideoCore for a 32bpp framebuffer
 * scanned out on HDMI. Must run with the MMU off: the mailbox buffer is
 * read back by the GPU straight from memory.
 * @return 1 on success
 */
int LBFramebufferInitialize(uint32_t width, uint32_t height){
    int i = 0;
    mbox[i++] = 0;                       /* size, patched below */
    mbox[i++] = MBOX_REQUEST;

    mbox[i++] = MBOX_TAG_SET_PHYS_WH; mbox[i++] = 8; mbox[i++] = 8;
    int phys_wh = i; mbox[i++] = width; mbox[i++] = height;

    mbox[i++] = MBOX_TAG_SET_VIRT_WH; mbox[i++] = 8; mbox[i++] = 8;
    mbox[i++] = width; mbox[i++] = height;

    mbox[i++] = MBOX_TAG_SET_VIRT_OFFSET; mbox[i++] = 8; mbox[i++] = 8;
    mbox[i++] = 0; mbox[i++] = 0;

    mbox[i++] = MBOX_TAG_SET_DEPTH; mbox[i++] = 4; mbox[i++] = 4;
    int depth = i; mbox[i++] = 32;

    /* 0 = BGR: a 32-bit pixel reads as 0xAARRGGBB, Xeneva's format */
    mbox[i++] = MBOX_TAG_SET_PIXEL_ORDER; mbox[i++] = 4; mbox[i++] = 4;
    int order = i; mbox[i++] = 0;

    mbox[i++] = MBOX_TAG_ALLOCATE_BUFFER; mbox[i++] = 8; mbox[i++] = 8;
    int buf = i; mbox[i++] = 4096; mbox[i++] = 0;

    mbox[i++] = MBOX_TAG_GET_PITCH; mbox[i++] = 4; mbox[i++] = 4;
    int pitch = i; mbox[i++] = 0;

    mbox[i++] = MBOX_TAG_LAST;
    mbox[0] = i * 4;

    if (!mbox_call(MBOX_CH_PROP)){
        LBUartPutString("Framebuffer: mailbox request failed \n");
        return 0;
    }
    if (mbox[depth] != 32 || mbox[buf] == 0){
        LBUartPutString("Framebuffer: no 32bpp buffer \n");
        return 0;
    }

    lbfb.width = mbox[phys_wh];
    lbfb.height = mbox[phys_wh + 1];
    lbfb.rgb = mbox[order];
    /* bus address -> ARM physical (Linux bcm2708_fb: &= ~0xc0000000,
     * on the Pi 3 and the Pi 5 alike) */
    lbfb.address = mbox[buf] & 0x3FFFFFFF;
    lbfb.size = mbox[buf + 1];
    lbfb.pitch = mbox[pitch];

    LBUartPutString("Framebuffer : ");
    LBUartPrintHex(lbfb.address);
    LBUartPutString("Framebuffer size : ");
    LBUartPrintHex(lbfb.size);
    LBUartPutString("Framebuffer width : ");
    LBUartPrintInt(lbfb.width);
    LBUartPutString(" height : ");
    LBUartPrintInt(lbfb.height);
    LBUartPutString(" pitch : ");
    LBUartPrintInt(lbfb.pitch);
    LBUartPutString(lbfb.rgb ? " order : RGB\n" : " order : BGR\n");
    return 1;
}

/* ------------------------------------------------------------------
 * Boot progress on the HDMI screen
 *
 * Without a serial console (the Pi 5 debug UART needs a probe) the
 * framebuffer is the only sign of life: each stage paints one block
 * along the top edge, left to right, and a failure paints the whole
 * strip red. The kernel's console draws over it once it is up.
 * ------------------------------------------------------------------ */
#define LB_DIAG_BLOCK_W 40
#define LB_DIAG_GAP     6
#define LB_DIAG_ROWS    16
/* where the strip is reached once the MMU is on: the framebuffer is in
 * VideoCore memory, outside the SDRAM identity map. The mapping outlives
 * LittleBoot (the kernel paints on it until its console is up, then
 * unmaps it), so it must sit where the kernel maps nothing: not the
 * direct map (0xFFFF8...), the boot stack (0xFFFFA...), the kernel
 * stacks (KERNEL_STACK_LOCATION, 0xFFFFB...) or anything above */
#define LB_DIAG_VA      0xFFFF900000000000ULL

#define LB_DIAG_FB_OK      1   /* blue  -- framebuffer allocated */
#define LB_DIAG_MMU_ON     2   /* cyan  -- page tables live */
#define LB_DIAG_KERNEL     3   /* green -- xnkrnl.exe loaded */
#define LB_DIAG_JUMP       4   /* white -- entering the kernel */

static volatile uint32_t* lbdiag;  /* strip origin, 0 = no framebuffer */
static uint64_t lbdiag_pages;
static int lbdiag_mmu;

/* 0x00RRGGBB -> the framebuffer's pixel order */
static uint32_t LBDiagColor(uint32_t rgb){
    if (lbfb.rgb)
        rgb = ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
    return rgb | 0xFF000000;
}

static void LBDiagFill(uint32_t x0, uint32_t x1, uint32_t rgb){
    if (!lbdiag)
        return;
    if (x1 > lbfb.width)
        x1 = lbfb.width;
    uint32_t color = LBDiagColor(rgb);
    uint32_t stride = lbfb.pitch / 4;
    for (uint32_t y = 0; y < LB_DIAG_ROWS && y < lbfb.height; y++)
        for (uint32_t x = x0; x < x1; x++)
            lbdiag[y * stride + x] = color;
    /* mapped write-back once the MMU is on: push the strip to memory,
     * where the VideoCore scans it out */
    if (lbdiag_mmu)
        LBCacheCleanRange((uint64_t)lbdiag, (uint64_t)lbdiag + LB_DIAG_ROWS * lbfb.pitch);
}

/*
 * LBDiagStage -- paint the block of a boot stage
 * @param stage -- LB_DIAG_* stage number, 1 based
 * @param rgb -- block colour, 0x00RRGGBB
 */
static void LBDiagStage(int stage, uint32_t rgb){
    uint32_t x = (uint32_t)(stage - 1) * (LB_DIAG_BLOCK_W + LB_DIAG_GAP);
    LBDiagFill(x, x + LB_DIAG_BLOCK_W, rgb);
}

/*
 * LBDiagFail -- paint the whole progress strip red: LittleBoot gave up
 * (also called from the exception handlers)
 */
void LBDiagFail(){
    LBDiagFill(0, lbfb.width, 0xFF0000);
}

/*
 * LBDiagMap -- keep the strip reachable once the MMU is on: map its
 * rows of the framebuffer at LB_DIAG_VA
 */
static void LBDiagMap(){
    if (!lbdiag)
        return;
    uint64_t start = lbfb.address & ~0xFFFULL;
    uint64_t end = lbfb.address + LB_DIAG_ROWS * lbfb.pitch;
    lbdiag_pages = (end - start + 0xFFF) / 0x1000;
    for (uint64_t i = 0; i < lbdiag_pages; i++)
        LBPagingMap(LB_DIAG_VA + i * 0x1000, start + i * 0x1000);
    lbdiag = (volatile uint32_t*)(LB_DIAG_VA + (lbfb.address & 0xFFF));
    lbdiag_mmu = 1;
}

/*
 * LBDiagSwatches -- pure red, green and blue squares at the right end of
 * the strip: what they look like on screen gives away the framebuffer's
 * real channel order, whatever the firmware reported
 */
static void LBDiagSwatches(){
    static const uint32_t swatch[3] = { 0xFF0000, 0x00FF00, 0x0000FF };
    if (lbfb.width < 3 * (LB_DIAG_ROWS + LB_DIAG_GAP))
        return;
    uint32_t x = lbfb.width - 3 * (LB_DIAG_ROWS + LB_DIAG_GAP);
    for (int i = 0; i < 3; i++, x += LB_DIAG_ROWS + LB_DIAG_GAP)
        LBDiagFill(x, x + LB_DIAG_ROWS, swatch[i]);
}

/* ------------------------------------------------------------------
 * EL2 -> EL1
 * ------------------------------------------------------------------ */
void LBExitEL2(){
    uint64_t current_el;
    asm volatile ("mrs %0, CurrentEL" : "=r"(current_el));
    if (((current_el >> 2) & 3) != 2)
        return;

    asm volatile (
        /* EL1 sees the real MIDR/MPIDR */
        "mrs x0, midr_el1\n"
        "msr vpidr_el2, x0\n"
        "mrs x0, mpidr_el1\n"
        "msr vmpidr_el2, x0\n"
        /* EL1/EL0 may use the physical counter and timer, no virtual
         * offset: the kernel ticks on CNTV and measures with CNTPCT */
        "mrs x0, cnthctl_el2\n"
        "orr x0, x0, #3\n"
        "msr cnthctl_el2, x0\n"
        "msr cntvoff_el2, xzr\n"
        /* do not trap FP/SIMD or CP15 accesses to EL2 */
        "mov x0, #0x33ff\n"
        "msr cptr_el2, x0\n"
        "msr hstr_el2, xzr\n"
        /* SCTLR_EL1: RES1 bits, MMU/caches off until LBPagingInitialize */
        "ldr x0, =0x30d00800\n"
        "msr sctlr_el1, x0\n"
        /* HCR_EL2.RW: EL1 is AArch64 */
        "ldr x0, =0x80000000\n"
        "msr hcr_el2, x0\n"
        /* EL1h with DAIF masked */
        "mov x0, #0x3c5\n"
        "msr spsr_el2, x0\n"
        "mov x0, sp\n"
        "msr sp_el1, x0\n"
        "adr x0, 1f\n"
        "msr elr_el2, x0\n"
        "isb\n"
        "eret\n"
        "1:\n" ::: "x0", "memory", "cc"
    );
}

/* the structures the kernel receives; part of LittleBoot's reserved image */
static KERNEL_BOOT_INFO info;
static LittleBootProtocol lbp;

/*
 * LittleBootMain -- little boot main
 * entry point
 */
 void LittleBootMain(uint64_t dtb){
    LBExitEL2();
    LBUartInit();
    LBUartPutString("Little Boot 0.1 \n");
    LBUartPutString("Copyright (C) Manas Kamal Choudhury 2025 \n");
    LBUartPutString("Xeneva --build ARM64 \n");
#ifdef __TARGET_BUILD_RPI5__
    LBUartPutString("Board : Raspberry Pi 5 (BCM2712) \n");
#else
    LBUartPutString("Board : Raspberry Pi 3B/3B+ (BCM2837) \n");
#endif
    asm volatile ("msr daifset,#0x2 \n");
    LBExceptionSetup();
    LBUartPutString("Exception table setuped \n");
    LBDeviceTreeInitialize(dtb);
    LBUartPutString("Device tree initialized \n");

    /* the framebuffer comes first so the memory map can keep it out of
     * the allocator. The mailbox exchange has to happen while the MMU
     * (and with it the D-cache) is still off */
    /* never ask for more than the display shows: a small monitor gets its
     * own size, a big one the LB_FB_WIDTH x LB_FB_HEIGHT cap */
    uint32_t fbw = LB_FB_WIDTH, fbh = LB_FB_HEIGHT, dispw = 0, disph = 0;
#ifdef __TARGET_BUILD_RPI5__
    LBUartPutString("Displays : ");
    LBUartPrintInt(LBSelectDisplay());
    LBUartPutString("\n");
    /* the framebuffer is scanned out 1:1: it has to be exactly the size
     * of the mode on HDMI. Circle's policy (take the display's size, 640x480
     * when the firmware reports nothing sensible), except that small panels
     * keep their own size: Waveshare's 3.5" is 480x320, which the
     * compositor lays out natively */
    fbw = 640;
    fbh = 480;
    if (LBGetDisplaySize(&dispw, &disph) && dispw >= 320 && dispw <= 4096 &&
        disph >= 240 && disph <= 2160){
        fbw = dispw;
        fbh = disph;
    }
#if defined(LB_FB_FORCE_WIDTH) && defined(LB_FB_FORCE_HEIGHT)
    /* make FB_SIZE=WxH: a fixed framebuffer size, scaled to the mode by
     * the display pipeline */
    fbw = LB_FB_FORCE_WIDTH;
    fbh = LB_FB_FORCE_HEIGHT;
#endif
    LBUartPutString("Display : ");
    LBUartPrintInt(dispw);
    LBUartPutString(" x ");
    LBUartPrintInt(disph);
    LBUartPutString("\n");
#else
    if (LBGetDisplaySize(&dispw, &disph)){
        LBUartPutString("Display : ");
        LBUartPrintInt(dispw);
        LBUartPutString(" x ");
        LBUartPrintInt(disph);
        LBUartPutString("\n");
        if (dispw < fbw) fbw = dispw;
        if (disph < fbh) fbh = disph;
    }
#endif
    int have_fb = LBFramebufferInitialize(fbw, fbh);
    if (have_fb){
        /* MMU still off: the framebuffer is reached by physical address */
        lbdiag = (volatile uint32_t*)lbfb.address;
        LBDiagSwatches();
        LBDiagStage(LB_DIAG_FB_OK, 0x0040FF);
        lb_fb_resv_start = lbfb.address;
        lb_fb_resv_end = lbfb.address + lbfb.size;
    }

    LBInitializeMemoryMap(dtb);

    /* initialize temporary physical memory */
    /* 1MiB page data area: the free stack holds the lowest 256MiB of
     * usable pages, LittleBoot only needs a few MiB of them */
    LBInitializePmmngr(usable_regions, usable_region_count, pmmngrdata, 1024*1024);

    /* virtual memory initialize */
    LBPagingInitialize(ram_ranges, ram_range_count);

#ifdef LB_POISON_RAM
    /* test aid (make POISON=1): QEMU hands out zeroed RAM, real boards do
     * not. Fill every free page with junk so kernel code that relies on
     * zeroed memory fails in QEMU too */
    for (int r = 0; r < usable_region_count; r++){
        volatile uint64_t* p = (volatile uint64_t*)usable_regions[r].base;
        uint64_t n = usable_regions[r].size / 8;
        for (uint64_t i = 0; i < n; i++)
            p[i] = 0x7000969302000008ULL ^ (i << 12);
    }
    LBUartPutString("Free RAM poisoned \n");
#endif

    /* after the poison fill: the strip's page tables come out of the
     * same free RAM */
    LBDiagMap();
    LBDiagStage(LB_DIAG_MMU_ON, 0x00E0E0);

    /* read the kernel from the initramfs and load it into memory */
    LBRamdiskInitialize();
    if (!LBRamdiskGetKernelEntry()){
        LBUartPutString("No kernel to start (EFI/XENEVA/xnkrnl.exe) \n");
        LBDiagFail();
        while(1)
            asm volatile("wfe");
    }
    LBDiagStage(LB_DIAG_KERNEL, 0x00D040);
    uint64_t stackAddr = 0xFFFFA00000000000;
    for (int i = 0; i < 0x100000 / 4096; i++){
        LBPagingMap(stackAddr + i * 4096, LBPmmngrAlloc());
    }

    LBUartPutString("Stack mapped \r\n");

    memset(&lbp, 0, sizeof(LittleBootProtocol));
    lbp.initrd_start = LBRamdiskGetStartAddress();
    lbp.initrd_end = LBRamdiskGetEndAddress();
    lbp.device_tree_base = dtb;
    lbp.device_tree_end = dtb + LBDTBGetTotalSize();
    lbp.device_tree_sz = LBDTBGetTotalSize();

    lbp.littleBootStart = (uint64_t)phys;
    lbp.littleBootEnd = (uint64_t)end;
    lbp.usable_memory_map = &usable_regions;
    lbp.usable_region_count = usable_region_count;
    lbp.physical_start = mem_base;
    lbp.physical_end = mem_end;
    lbp.num_page_count = mem_size / 0x1000;
    /* the kernel continues the strip until its console is up */
    lbp.diag_strip = lbdiag_mmu ? (uint64_t)lbdiag : 0;

    LBUartPutString("LittleBoot Protocol prepared \r\n");

    memset(&info, 0, sizeof(KERNEL_BOOT_INFO));
    info.boot_type = BOOT_LITTLEBOOT_ARM64;
    info.physical_direct_map_base = LB_DIRECT_MAP_BASE;
    info.physical_direct_map_size = LB_DIRECT_MAP_SIZE;
    if (have_fb){
        info.graphics_framebuffer = (uint32_t*)lbfb.address;
        info.fb_size = lbfb.size;
        info.XResolution = lbfb.width;
        info.YResolution = lbfb.height;
        info.pixels_per_line = lbfb.pitch / 4;
        if (lbfb.rgb){
            info.redmask = 0x000000FF;
            info.bluemask = 0x00FF0000;
        } else {
            info.redmask = 0x00FF0000;
            info.bluemask = 0x000000FF;
        }
        info.greenmask = 0x0000FF00;
        info.resvmask = 0xFF000000;
    }
#if defined(LB_DESKTOP_WIDTH) && defined(LB_DESKTOP_HEIGHT)
    /* make DESKTOP_SIZE=WxH: the kernel draws the desktop at this size and
     * stretches it over the framebuffer */
    info.DesktopOverrideWidth = LB_DESKTOP_WIDTH;
    info.DesktopOverrideHeight = LB_DESKTOP_HEIGHT;
#endif
    info.driver_entry1 = (uint8_t*)&lbp;
    /* last: anything allocated after this is not reported to the kernel */
    info.allocatedStack = LBPmmngrGetAllocatedPtr();
    info.reserved_mem_count = LBPmmngrGetReservedMemCount();

    LBUartPutString("Kernel boot info : ");
    LBUartPrintHex((uint64_t)&info);

    /* FP/SIMD on for EL1/EL0: CPACR_EL1 is UNKNOWN out of reset on real
     * hardware (QEMU happens to set FPEN for direct kernel boot) and the
     * kernel's compiler may use SIMD registers before it enables them */
    asm volatile ("msr cpacr_el1, %0\n isb" :: "r"(3ULL << 20));

    /* thread id registers are UNKNOWN out of reset on real hardware (QEMU
     * zeroes them); the kernel reads TPIDR_EL1 as its per cpu pointer */
    asm volatile ("msr tpidr_el1, xzr\n msr tpidr_el0, xzr\n msr tpidrro_el0, xzr\n isb"
                  ::: "memory");
    /* generic timers off: their control registers are UNKNOWN out of
     * reset, and the kernel unmasks IRQs briefly before its interrupt
     * controller is set up */
    asm volatile ("msr cntv_ctl_el0, xzr\n msr cntp_ctl_el0, xzr\n isb" ::: "memory");

    LBDiagStage(LB_DIAG_JUMP, 0xFFFFFF);
    LBRamdiskJumpToKernel(stackAddr, 0x100000, &info);
    while(1);
 }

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
#ifndef __RPI3BP_PM_H__
#define __RPI3BP_PM_H__

#include <stdint.h>
#include <stdbool.h>
#include <aurora.h>

/* BCM2835 power manager (PM) block: watchdog, reset and halt */
#define RPI_PM_BASE			0x3F100000ULL
#define RPI_WDOG_MAX_MS		15999 /* 20 bit counter at 65536 Hz */
#define RPI_WDOG_TIMEOUT_MS 15000
#define RPI_WDOG_PET_MS		1000

/*
 * AuRPIPMInitialize -- map the PM block, safe to call twice
 */
AU_EXTERN AU_EXPORT void AuRPIPMInitialize();

/*
 * AuRPIWatchdogStart -- arm the watchdog, the board resets after timeout_ms
 * without a AuRPIWatchdogPet
 */
AU_EXTERN AU_EXPORT void AuRPIWatchdogStart(uint32_t timeout_ms);

/*
 * AuRPIWatchdogPet -- restart the countdown, ignored once a reset or halt began
 */
AU_EXTERN AU_EXPORT void AuRPIWatchdogPet();

/*
 * AuRPIWatchdogStop -- disarm the watchdog
 */
AU_EXTERN AU_EXPORT void AuRPIWatchdogStop();

/*
 * AuRPIWatchdogRemainingMS -- time left before the reset, 0 when disarmed
 */
AU_EXTERN AU_EXPORT uint32_t AuRPIWatchdogRemainingMS();

/*
 * AuRPIReboot -- full reset through the watchdog, does not return
 */
AU_EXTERN AU_EXPORT void AuRPIReboot();

/*
 * AuRPIPowerOff -- reset into boot partition 63, which the firmware treats
 * as halt (the 3B+ has no PMIC to cut power), does not return
 */
AU_EXTERN AU_EXPORT void AuRPIPowerOff();

/*
 * AuRPIWatchdogStartThread -- start the kernel thread that arms the
 * watchdog and pets it; call after AuSchedulerInitialize
 */
extern void AuRPIWatchdogStartThread();

/*
 * AuRPIFirmwareNodeInitialize -- /dev/rpifw: ARM clock, temperature and
 * throttle state from the firmware
 */
extern void AuRPIFirmwareNodeInitialize();

#endif

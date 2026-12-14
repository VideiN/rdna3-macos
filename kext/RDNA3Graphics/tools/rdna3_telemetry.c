// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_telemetry: task 026 Stage R (answer 026-3 R-f) live telemetry. Once per interval it calls the private selector
// 97 (RDNA3_SEL_SMU_METRICS: one SMU metrics table read on the MP1 main mailbox, PCI PMCSR / IOPM states, the Stage R
// pins and the pipe-0 scanout status; the kext also logs each sample to serial) and reads the IOPowerManagement state
// of the GPU's IOPCIDevice and of PhxAMDFB from the registry. Administrator only: run it with sudo.
//   rdna3_telemetry [--interval MS] [--count N] [--tag TEXT] [--stop] [--max-hot C] [--max-power W] [--rate-hz HZ]
//                   [--min-disp MHZ] [--detail]
// --detail (task 036): after each sample line, one indented line from the same table: the GFX clock target and its
//   averages before / after deep sleep, UCLK's, board power, and every nonzero ThrottlingPercentage[] by name.
// One line per sample. The stop-rule flags are judged against the first sample:
//   UCLK / FCLK  current clock below 95 % of its pin       PCIE  PcieRate / PcieWidth changed
//   D3           a D3hot entry counter rose, or PMCSR left D0, or an IOPM state dropped
//   UFLOW        OTG0 / HUBP0 underflow bit                 VMF   DCN_VM_FAULT_STATUS != 0
//   RATE         OTG0 frame rate outside --rate-hz +-8 % (default 60: 55.2..64.8 Hz; scanout live)   SMU   metrics read failed
//   CLK          DISPCLK or DPPCLK below --min-disp MHz while the scanout is live (task 027; default 0 = off)
//   TEMP         hotspot or memory temperature >= --max-hot (default 90 C; absolute, not against the first sample)
//   PWR          socket power >= --max-power W (default 0 = off; use it for the idle holds)
// --stop: exit 2 at the first flagged sample (after printing it). Exit 0 otherwise, 1 on setup errors.
//
// Build: clang -std=c11 -O2 -Wall -Wextra -Werror -I.. rdna3_telemetry.c -framework IOKit -framework CoreFoundation
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "amd/n48n_abi.h"

static io_connect_t c;
static io_service_t gpu;

static int open_conn(void)
{
	gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!gpu) {
		printf("RDNA3Graphics not found\n");
		return -1;
	}
	kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), PHXN_UC_TYPE, &c);
	if (kr) {
		printf("IOServiceOpen kr 0x%x\n", kr);
		return -1;
	}
	uint64_t hin[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR}, hout[4] = {0};
	uint32_t hn = 4;
	kr = IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, hin, 2, hout, &hn);
	if (kr) {
		printf("HELLO kr 0x%x\n", kr);
		return -1;
	}
	return 0;
}

// IOPowerManagement.CurrentPowerState of a registry entry, -1 if absent
static int pm_state(io_registry_entry_t e)
{
	if (!e)
		return -1;
	int v = -1;
	CFTypeRef p = IORegistryEntryCreateCFProperty(e, CFSTR("IOPowerManagement"), kCFAllocatorDefault, 0);
	if (p && CFGetTypeID(p) == CFDictionaryGetTypeID()) {
		CFTypeRef n = CFDictionaryGetValue((CFDictionaryRef)p, CFSTR("CurrentPowerState"));
		if (n && CFGetTypeID(n) == CFNumberGetTypeID())
			CFNumberGetValue((CFNumberRef)n, kCFNumberIntType, &v);
	}
	if (p)
		CFRelease(p);
	return v;
}
static int pm_of_class(const char *cls)
{
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(cls));
	const int v = pm_state(s);
	if (s)
		IOObjectRelease(s);
	return v;
}
static int pm_of_pci(void)
{
	io_registry_entry_t parent = 0;
	if (IORegistryEntryGetParentEntry(gpu, kIOServicePlane, &parent) != KERN_SUCCESS)
		return -1;
	const int v = pm_state(parent);
	IOObjectRelease(parent);
	return v;
}

static uint16_t u16(const uint8_t *b) { return (uint16_t)(b[0] | (b[1] << 8)); }
static uint32_t u32(const uint8_t *b) { return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24); }

struct m {
	uint32_t clk[13], counter, d3e, d3x;
	uint16_t memPost, fclkPost, gfxAct, uclkAct, busy, temp[13], power;
	uint16_t gfxTgt, gfxPre, gfxPost, memPre, board;   // --detail
	uint8_t rate, width, thr, thrIdx, fanPwm, thrAll[22], vmaxThr;
	uint16_t fanRpm;
};
static void decode(const uint8_t *b, struct m *x)
{
	memset(x, 0, sizeof(*x));
	for (int i = 0; i < 13; i++) {
		x->clk[i] = u32(b + RDNA3_SMU_M_CURR_CLOCK + 4 * i);
		x->temp[i] = u16(b + RDNA3_SMU_M_TEMPERATURE + 2 * i);
	}
	x->memPost = u16(b + RDNA3_SMU_M_MEMCLK_POSTDS);
	x->fclkPost = u16(b + RDNA3_SMU_M_FCLK_POSTDS);
	x->busy = u16(b + RDNA3_SMU_M_PCIE_BUSY);
	x->counter = u32(b + RDNA3_SMU_M_COUNTER);
	x->gfxAct = u16(b + RDNA3_SMU_M_GFX_ACTIVITY);
	x->uclkAct = u16(b + RDNA3_SMU_M_UCLK_ACTIVITY);
	x->power = u16(b + RDNA3_SMU_M_SOCKET_POWER);
	x->rate = b[RDNA3_SMU_M_PCIE_RATE];
	x->width = b[RDNA3_SMU_M_PCIE_WIDTH];
	x->gfxTgt = u16(b + RDNA3_SMU_M_GFXCLK_TARGET);
	x->gfxPre = u16(b + RDNA3_SMU_M_GFXCLK_PREDS);
	x->gfxPost = u16(b + RDNA3_SMU_M_GFXCLK_POSTDS);
	x->memPre = u16(b + RDNA3_SMU_M_MEMCLK_PREDS);
	x->board = u16(b + RDNA3_SMU_M_BOARD_POWER);
	x->vmaxThr = b[RDNA3_SMU_M_VMAX_THROTTLING];
	for (int i = 0; i < 22; i++)
		x->thrAll[i] = b[RDNA3_SMU_M_THROTTLING + i];
	for (int i = 0; i < 22; i++)
		if (b[RDNA3_SMU_M_THROTTLING + i] > x->thr)
			x->thr = b[RDNA3_SMU_M_THROTTLING + i], x->thrIdx = (uint8_t)i;
	x->fanPwm = b[RDNA3_SMU_M_FAN_PWM];
	x->fanRpm = u16(b + RDNA3_SMU_M_FAN_RPM);
	for (int i = 0; i < 4; i++) {
		x->d3e += u32(b + RDNA3_SMU_M_D3HOT_ENTRY + 4 * i);
		x->d3x += u32(b + RDNA3_SMU_M_D3HOT_EXIT + 4 * i);
	}
}

int main(int argc, char **argv)
{
	uint32_t interval = 1000, count = 0;
	const char *tag = "";
	int stop = 0, allowDpm = 0, detail = 0;
	uint32_t maxHot = 90, maxPower = 0, rateHz = 60, minDisp = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--interval") && i + 1 < argc)
			interval = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--count") && i + 1 < argc)
			count = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--tag") && i + 1 < argc)
			tag = argv[++i];
		else if (!strcmp(argv[i], "--stop"))
			stop = 1;
		else if (!strcmp(argv[i], "--max-hot") && i + 1 < argc)
			maxHot = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--max-power") && i + 1 < argc)
			maxPower = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--rate-hz") && i + 1 < argc)
			rateHz = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--allow-dpm"))
			allowDpm = 1;   // task 030: -rdna3-lowpower boots: the intended UCLK / FCLK drop is no flag
		else if (!strcmp(argv[i], "--min-disp") && i + 1 < argc)
			minDisp = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--detail"))
			detail = 1;
		else {
			printf("usage: %s [--interval MS] [--count N] [--tag TEXT] [--stop] [--max-hot C] [--max-power W] [--rate-hz HZ] [--allow-dpm] "
			       "[--min-disp MHZ] [--detail]\n", argv[0]);
			return 1;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!interval)
		interval = 1000;
	if (open_conn())
		return 1;
	struct rdna3_smu_sample s, base;
	struct m b0, x;
	int haveBase = 0, pciPm0 = -1, fbPm0 = -1;
	uint64_t lastFrames = 0, lastUs = 0;
	unsigned flagged = 0;
	for (uint32_t n = 0; !count || n < count; n++) {
		size_t sz = sizeof(s);
		kern_return_t kr = IOConnectCallStructMethod(c, RDNA3_SEL_SMU_METRICS, NULL, 0, &s, &sz);
		const int pciPm = pm_of_pci(), fbPm = pm_of_class("PhxAMDFB");
		time_t now = time(NULL);
		struct tm tmv;
		localtime_r(&now, &tmv);
		char ts[16];
		strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
		if (kr || sz != sizeof(s) || s.version != RDNA3_SMU_SAMPLE_VERSION) {
			printf("%s %s #%u selector 97 kr 0x%x size %zu version %u -> FLAG SMU\n", ts, tag, n, kr, sz, s.version);
			if (stop)
				return 2;
			usleep(interval * 1000);
			continue;
		}
		decode(s.smu, &x);
		if (!haveBase && s.status == 0) {
			base = s;
			b0 = x;
			pciPm0 = pciPm;
			fbPm0 = fbPm;
			haveBase = 1;
		}
		const int live = s.scan[0] == 1;
		const uint64_t frames = s.scan[1] & 0xffffff;
		double hz = 0;
		if (lastUs && s.uptime_us > lastUs)
			hz = (double)((frames - lastFrames) & 0xffffff) * 1e6 / (double)(s.uptime_us - lastUs);
		char f[96] = "";
		if (s.status)
			strcat(f, " SMU");
		if (haveBase && !s.status) {
			if (!allowDpm && s.uclk_pin_mhz && x.clk[2] * 100ull < s.uclk_pin_mhz * 95ull)
				strcat(f, " UCLK");
			if (!allowDpm && s.fclk_pin_mhz && x.clk[3] * 100ull < s.fclk_pin_mhz * 95ull)
				strcat(f, " FCLK");
			if (x.rate != b0.rate || x.width != b0.width)
				strcat(f, " PCIE");
		}
		if ((haveBase && !s.status && x.d3e > b0.d3e) || (s.pmcsr != 0xFFFFFFFFu && (s.pmcsr & 3)) ||
		    (haveBase && (pciPm < pciPm0 || fbPm < fbPm0)) || (haveBase && s.drv_pm_state < base.drv_pm_state))
			strcat(f, " D3");
		if (live && ((s.scan[3] & 0x400) || (s.scan[4] & 0x70000000ull)))
			strcat(f, " UFLOW");
		if (s.scan[8])
			strcat(f, " VMF");
		if (live && lastUs && rateHz && (hz < rateHz * 0.92 || hz > rateHz * 1.08))
			strcat(f, " RATE");
		if (live && minDisp && !s.status && (x.clk[8] < minDisp || x.clk[9] < minDisp))
			strcat(f, " CLK");
		if (!s.status && maxHot && (x.temp[1] >= maxHot || x.temp[4] >= maxHot))
			strcat(f, " TEMP");
		if (!s.status && maxPower && x.power >= maxPower)
			strcat(f, " PWR");
		printf("%s %s #%u up %llus | GFX %u SOC %u UCLK %u FCLK %u DCF %u DISP %u DPP %u DPREF %u MHz memPostDs %u act %u/%u%% | pcie %u/%u busy %u "
		       "| T edge %u hot %u mem %u C fan %u%% %u rpm | P %u W thr %u%% (#%u) | d3 %u/%u pmcsr 0x%x pm drv %u pci %d fb %d | scan %llu "
		       "%.2f Hz otg 0x%llx hubp 0x%llx vmf 0x%llx | pin 0x%x %u/%u%s%s\n",
		       ts, tag, n, (unsigned long long)(s.uptime_us / 1000000), x.clk[0], x.clk[1], x.clk[2], x.clk[3], x.clk[11], x.clk[8], x.clk[9], x.clk[10],
		       x.memPost, x.gfxAct, x.uclkAct, x.rate, x.width, x.busy, x.temp[0], x.temp[1], x.temp[4], x.fanPwm, x.fanRpm, x.power, x.thr, x.thrIdx,
		       x.d3e, x.d3x, s.pmcsr, s.drv_pm_state, pciPm, fbPm, (unsigned long long)s.scan[0], hz,
		       (unsigned long long)s.scan[2], (unsigned long long)s.scan[4], (unsigned long long)s.scan[8], s.pin,
		       s.uclk_pin_mhz, s.fclk_pin_mhz, f[0] ? " -> FLAG" : "", f);
		if (detail && !s.status) {
			static const char *const thrName[22] = {"EDGE", "HOTSPOT", "HOTSPOT_G", "HOTSPOT_M", "MEM", "VR_GFX", "VR_MEM0",
			                                        "VR_MEM1", "VR_SOC", "VR_U", "LIQUID0", "LIQUID1", "PLX", "TDC_GFX",
			                                        "TDC_SOC", "TDC_U", "PPT0", "PPT1", "PPT2", "PPT3", "FIT", "APCC_PLUS"};
			char t[400] = "";
			for (int i = 0; i < 22; i++)
				if (x.thrAll[i]) {
					char one[24];
					snprintf(one, sizeof(one), " %s %u%%", thrName[i], x.thrAll[i]);
					strncat(t, one, sizeof(t) - strlen(t) - 1);
				}
			printf("    detail: GFX target %u preDs %u postDs %u MHz | UCLK preDs %u postDs %u MHz | board %u W socket %u W | "
			       "throttling:%s%s | vmax %u%%\n",
			       x.gfxTgt, x.gfxPre, x.gfxPost, x.memPre, x.memPost, x.board, x.power, t[0] ? t : " none", "", x.vmaxThr);
		}
		lastFrames = frames;
		lastUs = s.uptime_us;
		if (f[0]) {
			flagged++;
			if (stop)
				return 2;
		}
		if (!count || n + 1 < count)
			usleep(interval * 1000);
	}
	printf("telemetry %s: %u samples, %u flagged\n", tag, count, flagged);
	return flagged ? 2 : 0;
}

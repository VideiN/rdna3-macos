// SPDX-License-Identifier: MIT
// RDNA3Graphics — DCN 3.2 display side channels for task 023 Stage C: HPD sense, DP AUX (native DPCD reads and
// I2C-over-AUX EDID) and the DC_I2C engine (HDMI DDC EDID), driven by the connector table read from the card's VBIOS.
//
// Adapted from Vermilion src/vermilion-boot/PhxDdc.h, PhxEdid.h and PhxDpcd.h (MIT, Copyright (c) 2026 Vermilion
// contributors), which follow Linux drivers/gpu/drm/amd/display/dc/dce/dce_aux.c, dce_i2c_hw.c, hw_ddc.c and
// link_ddc.c (MIT, Copyright Advanced Micro Devices, Inc.). The AUX defer / DMCU-owner handling there credits the method
// of RedNavi auxTransfer and RX4Darwin auxTransaction (BSD-3-Clause); no code of those is used.
// Changes: register dwords come from the IP-discovery-resolved dcn32::Regs table (no hard-coded BAR offsets); the
// connector table is a parameter (the VBIOS, vbios_obj.hpp), not Vermilion's board; the DP AUX engine gets the upstream
// link-encoder AUX init first (dcn32_dio_link_encoder.c enc32_hw_init + dcn10_aux_initialize: DPHY RX/TX controls and
// AUX_CONTROL.AUX_HPD_SEL = the connector's HPD), because on a cold boot (no GOP) AUX_HPD_SEL is 0; the I2C write path,
// SCDC and DDC/CI are left out (read-only: EDID only); EDID and DPCD decoders for the evidence summary.
//
// Writes, all restored or idempotent: SW arbitration of the engine (released on every path), DDCn_SETUP (restored),
// AUX_EN (left set, as Linux), the DP pad in AUX mode (left, as Linux), the AUX init values (as Linux, left). Nothing
// else: no HPD, DIG, PHY, OTG, clock or DMUB register.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amd/dcn32.hpp"
#include "amd/hwio.hpp"
#include "amd/vbios_obj.hpp"

namespace rdna3 {
namespace ddc {

constexpr unsigned kEngines = 5;   // DP_AUX0..4, DDC1..5, HPD0..4 on DCN 3.2

enum : int {
	kOk = 0,
	kErrArg = -1,
	kErrBusy = -2,        // engine not idle before we asked for it
	kErrNotGranted = -3,  // arbitration: hardware / DMCU / DMUB side owns it
	kErrTimeout = -4,     // no DONE, or AUX RX timeout
	kErrNack = -5,        // I2C NACK / aborted / AUX NACK
	kErrDefer = -6,       // the sink kept deferring
	kErrHpd = -7,         // AUX: HPD low during the transaction
	kErrHeader = -8,      // EDID header wrong
	kErrChecksum = -9,    // EDID block checksum wrong
	kErrShort = -10,      // DPCD reply shorter than asked
};
const char *errName(int rc);

struct Diag {
	uint32_t status;    // last SW_STATUS
	uint32_t arb;       // ARB value after the request
	uint32_t retries;   // AUX / I2C defers retried
	uint32_t timeouts;  // AUX timeouts retried
	uint32_t txns;      // engine runs
	uint32_t step;      // block / chunk where it stopped
};

struct Ctx {
	RegIo io;                       // by value: a Ctx is often built from a temporary
	const dcn32::Regs &r;
	const vbios::Connector *conn;   // the VBIOS table (pad ownership), may be null with n = 0
	unsigned n;
	uint32_t writes;
};

// HPD: SENSE (b1) of HPDn_DC_HPD_INT_STATUS.
bool hpdSensed(Ctx &c, unsigned hpd);

// enc32_hw_init + dcn10_aux_initialize for AUX engine eng serving HPD hpd. Returns the number of writes.
uint32_t auxInit(Ctx &c, unsigned eng, unsigned hpd);
// hw_ddc set_config(MODE_AUX) for a DP connector's pad, under Vermilion's ownership rule. kPad* bits.
enum : uint32_t { kPadNone = 0, kPadAux = 1, kPadSetMode = 2, kPadClearI2c = 4 };
uint32_t auxPadSetup(Ctx &c, unsigned eng);
bool auxPadOwned(const vbios::Connector *t, unsigned n, unsigned eng);

// One AUX request with Linux's retry rules (54 tries, defers 500 us / 1 ms, 3 timeout retries).
// action: 0x90 native read, 0x40 I2C write+MOT, 0x50 I2C read+MOT, 0x10 I2C read (stop).
int aux(Ctx &c, unsigned eng, uint8_t action, uint32_t addr, const uint8_t *wdata, uint8_t len, uint8_t *rdata,
        uint8_t cap, uint8_t *got, Diag *d);
int dpcdRead(Ctx &c, unsigned eng, uint32_t addr, uint8_t *buf, uint8_t n, Diag *d);
// DC_I2C: write the offset to 0x50, read n bytes, on DDC line `line` (0 = DDC1).
int ddcRead(Ctx &c, unsigned line, uint8_t offset, uint8_t *buf, unsigned n, Diag *d);
// EDID block 0 (+ block 1 when it announces an extension) over AUX engine (viaAux) or DDC line. *len = bytes read.
int readEdid(Ctx &c, bool viaAux, unsigned n, uint8_t out[256], unsigned *len, Diag *d);

// ---- EDID / DPCD decoders (pure) --------------------------------------------------------------------------------
bool edidBlockOk(const uint8_t *b);
struct EdidInfo {
	char vendor[4];        // PNP id
	uint16_t product;
	uint32_t serial;
	uint8_t week, version, revision;
	uint16_t year;
	char name[14];         // display product name descriptor (0xFC), "" if none
	uint8_t extensions;
	bool cta;              // block 1 is a CTA-861 extension
	// the first detailed timing descriptor (preferred mode)
	uint32_t pixelClockKhz;
	uint16_t hActive, vActive, hBlank, vBlank, hSync, hSyncW, vSync, vSyncW;
	uint32_t refreshMilliHz;
	uint16_t widthMm, heightMm;
	bool ok;
};
EdidInfo decodeEdid(const uint8_t *e, unsigned len);

struct DpcdInfo {
	uint8_t rev;                // 0x0000 (0x2200 when the extended field is present and larger)
	uint8_t maxLinkRate;        // 0x0001 / 0x2201: 0x06 RBR, 0x0A HBR, 0x14 HBR2, 0x1E HBR3
	uint8_t maxLanes;           // 0x0002 [4:0]
	bool enhancedFraming, tps3, tps4;
	bool extendedCaps;          // 0x000E bit 7
	uint8_t uhbr;               // 0x2215 128b/132b link rates (bit0 UHBR10, bit1 UHBR20, bit2 UHBR13.5), 0 if absent
	bool mst;                   // 0x0021 bit 0
	bool dsc;                   // 0x0060 bit 0
	uint8_t sinkCount;          // 0x0200 [5:0] | bit 7 << 6
	uint32_t maxLinkKbps() const;   // per lane, 8b/10b link symbol rate * 10 (kbps)
};
DpcdInfo decodeDpcd(const uint8_t caps[16], const uint8_t ext[16], bool extOk, uint8_t mstm, uint8_t dsc,
                    const uint8_t sink[2]);

}  // namespace ddc
}  // namespace rdna3

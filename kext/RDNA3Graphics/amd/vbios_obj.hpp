// SPDX-License-Identifier: MIT
// RDNA3Graphics — the board's display connectors from the VBIOS (AtomFirmware display object table v1.4 / v1.5).
//
// Adapted from Vermilion src/vermilion-boot/PhxVbios.h (MIT, Copyright (c) 2026 Vermilion contributors), itself a port
// of Linux drivers/gpu/drm/amd/display/dc/bios/bios_parser2.c and atomfirmware.h (MIT, Copyright Advanced Micro
// Devices, Inc.). Changes: rdna3 namespace, the connector also records the raw I2C / HPD record ids, a part-number
// scan, and the transmitter rule covers UNIPHY0..3 only (DCN 3.2 has DIG A..E).
//
// Pure and bounds-checked: the image comes from the card's ROM, and a bad image gives 0 connectors, never a fault.
// Rules (bios_parser2.c, checked by Vermilion on a 7900 XTX):
//   HPD index = HPD record pin id - 1; DDC / AUX index = I2C record line id & 0xF;
//   transmitter = base(encoder object id) + enum - 1, UNIPHY 0x1E -> 0, UNIPHY1 0x20 -> 2, UNIPHY2 0x21 -> 4,
//   UNIPHY3 0x22 -> 6.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna3 {
namespace vbios {

enum : uint8_t { kOther = 0, kDP = 1, kHDMI = 2 };

struct Connector {
	uint8_t path;          // display path index in the table
	uint8_t type;          // kDP / kHDMI / kOther
	uint8_t hpd;           // HPD index (HPDn_DC_HPD_*), 0xFF = none
	uint8_t line;          // DP: AUX engine; HDMI: DC_I2C DDC line (0 = DDC1); 0xFF = none
	int8_t transmitter;    // DIG back end, 0 = A; -1 = unknown
	uint8_t i2cId, hpdId;  // raw record ids (0 = no record)
	uint16_t connectorId;  // ATOM object ids
	uint16_t encoderId;
};

constexpr unsigned kMaxConnectors = 8;

inline bool rd16(const uint8_t *b, size_t len, size_t o, uint16_t *v)
{
	if (o + 2 > len)
		return false;
	*v = static_cast<uint16_t>(b[o] | (b[o + 1] << 8));
	return true;
}

inline int8_t transmitterOf(uint16_t encoderId)
{
	const unsigned id = encoderId & 0xFF, en = (encoderId >> 8) & 0xF;
	const int base = id == 0x1E ? 0 : id == 0x20 ? 2 : id == 0x21 ? 4 : id == 0x22 ? 6 : -1;
	if (base < 0 || en < 1 || en > 2)
		return -1;
	return static_cast<int8_t>(base + static_cast<int>(en) - 1);
}

// The ROM header ("ATOM" at +4) offset, or 0.
inline uint16_t romHeader(const uint8_t *b, size_t len)
{
	uint16_t rom = 0;
	if (!b || !rd16(b, len, 0x48, &rom) || rom + 8u > len)
		return 0;
	if (b[rom + 4] != 'A' || b[rom + 5] != 'T' || b[rom + 6] != 'O' || b[rom + 7] != 'M')
		return 0;
	return rom;
}

// Up to `max` connectors into `out`; returns the count (0 = no usable table).
inline unsigned parse(const uint8_t *b, size_t len, Connector *out, unsigned max)
{
	uint16_t master = 0, dobj = 0;
	const uint16_t rom = romHeader(b, len);
	if (!rom || !out || !rd16(b, len, rom + 32u, &master) || !master)
		return 0;
	if (!rd16(b, len, master + 4u + 2u * 22u, &dobj) || !dobj || dobj + 8u > len)   // data table 22: displayobjectinfo
		return 0;
	const uint8_t crev = b[dobj + 3];
	if (b[dobj + 2] != 1 || (crev != 4 && crev != 5))
		return 0;
	const unsigned npath = b[dobj + 6];
	unsigned n = 0;
	for (unsigned i = 0; i < npath && n < max; i++) {
		const size_t p = dobj + 8u + 16u * i;
		uint16_t oid = 0, rec = 0, enc = 0;
		if (!rd16(b, len, p, &oid) || !rd16(b, len, p + 2, &rec) || !rd16(b, len, p + 4, &enc))
			break;
		Connector c{static_cast<uint8_t>(i), kOther, 0xFF, 0xFF, transmitterOf(enc), 0, 0, oid, enc};
		const unsigned ctype = (oid >> 12) & 7, cid = oid & 0xFF;
		if (ctype == 3)   // GRAPH_OBJECT_TYPE_CONNECTOR: DISPLAYPORT 19, HDMI_TYPE_A 12
			c.type = cid == 19 ? kDP : cid == 12 ? kHDMI : kOther;
		if (rec) {
			size_t r = static_cast<size_t>(dobj) + rec;
			for (unsigned guard = 0; guard < 32 && r + 2 <= len; guard++) {
				const uint8_t rt = b[r], rs = b[r + 1];
				if (rt == 0xFF || rs < 2 || r + rs > len)
					break;
				if (rt == 1 && rs >= 4) {   // ATOM_I2C_RECORD_TYPE: i2c_id
					c.i2cId = b[r + 2];
					c.line = b[r + 2] & 0xF;
				}
				if (rt == 2 && rs >= 4 && b[r + 2] >= 1) {   // ATOM_HPD_INT_RECORD_TYPE: pin_id
					c.hpdId = b[r + 2];
					c.hpd = static_cast<uint8_t>(b[r + 2] - 1);
				}
				r += rs;
			}
		}
		out[n++] = c;
	}
	return n;
}

// The board part number ("113-..."), searched in the first 1 KiB like a human reading the ROM; "" if absent.
inline const char *partNumber(const uint8_t *b, size_t len, char *buf, size_t cap)
{
	if (cap)
		buf[0] = 0;
	const size_t lim = len < 0x400 ? len : 0x400;
	for (size_t i = 0; i + 4 <= lim; i++) {
		if (b[i] != '1' || b[i + 1] != '1' || b[i + 2] != '3' || b[i + 3] != '-')
			continue;
		size_t k = 0;
		while (i + k < lim && k + 1 < cap && b[i + k] >= 0x21 && b[i + k] < 0x7f) {
			buf[k] = static_cast<char>(b[i + k]);
			k++;
		}
		if (cap)
			buf[k] = 0;
		return buf;
	}
	return buf;
}

inline const char *typeName(uint8_t t) { return t == kDP ? "DP" : t == kHDMI ? "HDMI" : "other"; }

}  // namespace vbios
}  // namespace rdna3

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate amd/dcn32_regs.inc: the DCN 3.2 registers RDNA3Graphics tasks 023/024 touch, from Linux dcn_3_2_0_offset.h.

  gen_dcn32_regs.py <dcn_3_2_0_offset.h> > amd/dcn32_regs.inc

Each line is X(name, BASE_IDX, local dword offset, flags). kS = surveyed by Stage A (a read with no side effect),
kW = may be written in task 023 (the write allow-list is built from these). DATA registers (auto-incrementing index)
are kW only, never surveyed. Task 024: kL = a DP link-training register (DPn_DP_*), allow-listed at run time for the one
DIG instance Stage D drives only; kF = firmware-side only (DMUB REG_WAIT reads it; the host never reads or writes it).
test_dcn re-reads the header and checks every line.
"""
import re
import sys

FIXED = [('CC_DC_PIPE_DIS', 'S'), ('DMCUB_CNTL', 'SW'), ('DMCUB_CNTL2', 'SW'), ('DMCUB_SEC_CNTL', 'S'),
         ('DMCUB_SCRATCH0', 'SW'), ('DMCUB_SCRATCH1', 'S'), ('DMCUB_SCRATCH7', 'S'), ('DMCUB_SCRATCH14', 'SW'),
         ('DMCUB_SCRATCH15', 'SW'), ('DMCUB_GPINT_DATAIN1', 'SW'), ('DMCUB_INTERRUPT_STATUS', 'S')]
for box in ('INBOX1', 'OUTBOX0', 'OUTBOX1'):
    FIXED += [(f'DMCUB_{box}_{r}', 'SW') for r in ('BASE_ADDRESS', 'SIZE', 'WPTR', 'RPTR')]
FIXED += [(f'DMCUB_REGION3_CW{i}_TOP_ADDRESS', 'S' if i < 2 else 'SW') for i in range(8)]
for i in range(3, 7):
    FIXED += [(f'DMCUB_REGION3_CW{i}_{r}', 'SW') for r in ('OFFSET', 'OFFSET_HIGH', 'BASE_ADDRESS')]
FIXED += [('DMCUB_REGION5_OFFSET', 'SW'), ('DMCUB_REGION5_OFFSET_HIGH', 'SW'), ('DMCUB_REGION5_TOP_ADDRESS', 'SW'),
          ('DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR', 'S'), ('DMCUB_INST_FETCH_FAULT_ADDR', 'S'),
          ('DMCUB_DATA_WRITE_FAULT_ADDR', 'S'), ('DMCUB_TIMER_CURRENT', 'S'), ('MMHUBBUB_SOFT_RESET', 'SW'),
          ('DC_IP_REQUEST_CNTL', 'S'), ('DCHUBBUB_GLOBAL_TIMER_CNTL', 'S'), ('DENTIST_DISPCLK_CNTL', 'S'),
          ('MICROSECOND_TIME_BASE_DIV', 'S'), ('MILLISECOND_TIME_BASE_DIV', 'S'), ('DCCG_GATE_DISABLE_CNTL', 'S'),
          ('DCN_VM_FB_LOCATION_BASE', 'S'), ('DCN_VM_FB_LOCATION_TOP', 'S'), ('DCN_VM_FB_OFFSET', 'S')]
FIXED += [(f'OTG{i}_OTG_CONTROL', 'S') for i in range(4)]
FIXED += [('DC_GPIO_HPD_MASK', 'S'), ('DC_GPIO_HPD_A', 'S'), ('DC_GPIO_HPD_EN', 'S'), ('DC_GPIO_HPD_Y', 'S'),
          ('DC_GPIO_AUX_CTRL_5', 'SW'), ('DC_I2C_CONTROL', 'SW'), ('DC_I2C_ARBITRATION', 'SW'),
          ('DC_I2C_SW_STATUS', 'S'), ('DC_I2C_TRANSACTION0', 'SW'), ('DC_I2C_TRANSACTION1', 'SW'), ('DC_I2C_DATA', 'W')]
for n in range(5):
    FIXED += [(f'HPD{n}_DC_HPD_INT_STATUS', 'S'), (f'HPD{n}_DC_HPD_CONTROL', 'SW')]
for n in range(5):
    FIXED += [(f'DP_AUX{n}_AUX_{r}', f) for r, f in (('CONTROL', 'SW'), ('SW_CONTROL', 'SW'), ('ARB_CONTROL', 'SW'),
              ('INTERRUPT_CONTROL', 'SW'), ('SW_STATUS', 'S'), ('SW_DATA', 'W'), ('DPHY_TX_CONTROL', 'SW'),
              ('DPHY_RX_CONTROL0', 'SW'))]
for n in range(1, 6):
    FIXED += [(f'DC_GPIO_DDC{n}_MASK', 'SW'), (f'DC_I2C_DDC{n}_SPEED', 'SW'), (f'DC_I2C_DDC{n}_SETUP', 'SW')]

# Task 024 Stage D0: read-only probe of the DIG / DP / DIO / PHY symclk state of every link instance (survey only).
for n in range(5):
    FIXED += [(f'DIG{n}_DIG_{r}', 'S') for r in ('BE_CNTL', 'BE_EN_CNTL', 'FE_CNTL')]
    FIXED += [(f'DP{n}_DP_{r}', 'S' if r == 'VID_STREAM_CNTL' else 'SL') for r in ('LINK_CNTL', 'CONFIG',
              'VID_STREAM_CNTL', 'DPHY_INTERNAL_CTRL', 'LINK_FRAMING_CNTL', 'DPHY_CNTL', 'DPHY_TRAINING_PATTERN_SEL',
              'DPHY_PRBS_CNTL', 'DPHY_SCRAM_CNTL')]
for x in 'ABCDE':
    FIXED += [(f'DIO_LINK{x}_CNTL', 'S'), (f'PHY{x}SYMCLK_CLOCK_CNTL', 'S'), (f'SYMCLK{x}_CLOCK_ENABLE', 'S'),
              (f'UNIPHY{x}_CHANNEL_XBAR_CNTL', 'S')]
FIXED += [('DIO_CLK_CNTL', 'S'), ('DCIO_SOFT_RESET', 'S')] + [(f'DCCG_GATE_DISABLE_CNTL{i}', 'S') for i in (2, 3, 4, 5)]
# Task 024 Stage D (answer 024 #2): PHY SRAM status, read by the firmware only (DMUB REG_WAIT bits 28 / 29).
FIXED += [(f'DCIO_UNIPHY{n}_UNIPHY_MACRO_CNTL_RESERVED13', 'F') for n in range(5)]


def main():
    off, seg = {}, {}
    for line in open(sys.argv[1]):
        m = re.match(r'#define reg(\w+?)(_BASE_IDX)?\s+(0x[0-9a-fA-F]+|\d+)\s*$', line)
        if m:
            (seg if m.group(2) else off)[m.group(1)] = int(m.group(3), 0)
    print("// SPDX-License-Identifier: MIT")
    print("// Register offsets from Linux dcn_3_2_0_offset.h (MIT, Copyright Advanced Micro Devices, Inc.)")
    print("// generated from dcn_3_2_0_offset.h (Linux 368c8aaaef5e) by tools/gen_dcn32_regs.py; test_dcn re-checks it")
    print("// name, BASE_IDX, local dword offset, flags (kS = surveyed: read has no side effect; kW = written in task 023;")
    print("// kL = DP link training, one instance at run time (task 024); kF = firmware-side REG_WAIT only, never host I/O)")
    for name, f in FIXED:
        if name not in off or name not in seg:
            sys.exit(f"{name}: not in {sys.argv[1]}")
        fl = ' | '.join(x for x, c in (('kS', 'S'), ('kW', 'W'), ('kL', 'L'), ('kF', 'F')) if c in f)
        print(f'X({name}, {seg[name]}, 0x{off[name]:04x}, {fl})')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read-only inspection of macOS x86_64 kernel collections (Mach-O MH_FILESET), task 021.

  kc_extract.py list   <kc>                         fileset entries (bundle id, vmaddr, fileoff)
  kc_extract.py syms   <kc> <bundle-id>             defined external symbols of one entry
  kc_extract.py vtcheck <tahoe_fwd.h> <kc>...       resolve every forwarded vtable slot of a generated tahoe_fwd.h
                                                    (Vermilion) and compare the method name and arguments
  kc_extract.py vtlayout <kext-binary> <kc>... [--src <dir>]
                                                    every C++ vtable a built kext defines, slot by slot against the
                                                    vtable of its parent class in the collections: an overriding or
                                                    inherited entry must name the same method at the same slot. The
                                                    parents come from OSDefineMetaClassAnd*Structors(Class, Parent) in
                                                    <dir> (with "#define Old New" class renames); without --src they
                                                    are guessed from the shared inherited entries
  kc_extract.py linkgate <kext-binary> <kc>... -b <bundle-id>...
                                                    every undefined symbol of a built kext must be exported by the
                                                    kernel or by one of the given bundles (its OSBundleLibraries)
  kc_extract.py fieldcheck <kc>... [--negative]    task 022: every raw object field offset VermilionAccel's NMXAccel
                                                    reads or writes on the display / surface path (IOGraphicsAccelerator2,
                                                    IOAccelDisplayMachine, IOAccelDisplayPipe, IOAccelResource2,
                                                    IOAccelVidMemory) must appear, with the same width and meaning, in
                                                    the IOAcceleratorFamily2 method that owns the field (x86-64
                                                    disassembly through GNU objdump). --negative shifts every expected
                                                    offset by 8 and must fail (fields whose +8 neighbour is a field of
                                                    the same kind, e.g. resource +0xb8 / +0xc0, may still match)

Pointers inside a kernel collection are chained fixups (DYLD_CHAINED_PTR_64_KERNEL_CACHE): bits 0..29 target offset
from the base of the collection named by bits 30..31 (0 = boot KC, 1 = system/pageable KC, 2 = auxiliary KC).
Nothing is written; no external tools are needed (the demangler is optional: c++filt / llvm-cxxfilt if present),
except fieldcheck, which disassembles with GNU objdump (objdump / x86_64-linux-gnu-objdump, -b binary).
"""
import os
import re
import shutil
import struct
import subprocess
import sys

MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_FILESET_ENTRY = 0x80000035
N_EXT, N_TYPE, N_SECT, N_UNDF = 0x01, 0x0E, 0x0E, 0x00
N_STAB = 0xE0


class MachO:
    """One Mach-O image inside a file (base = file offset of its header)."""

    def __init__(self, data, base=0):
        self.data, self.base = data, base
        magic, _cpu, _sub, self.filetype, ncmds, _size, _flags, _res = struct.unpack_from("<IiiIIIII", data, base)
        if magic != MH_MAGIC_64:
            raise ValueError(f"not a 64-bit Mach-O at 0x{base:x}")
        self.segments, self.entries, self.symtab = [], [], None
        off = base + 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", data, off)
            if cmd == LC_SEGMENT_64:
                name = data[off + 8:off + 24].rstrip(b"\0").decode()
                vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, off + 24)
                self.segments.append((name, vmaddr, vmsize, fileoff, filesize))
            elif cmd == LC_SYMTAB:
                self.symtab = struct.unpack_from("<IIII", data, off + 8)
            elif cmd == LC_FILESET_ENTRY:
                vmaddr, fileoff, idoff = struct.unpack_from("<QQI", data, off + 8)
                eid = data[off + idoff:data.index(b"\0", off + idoff)].decode()
                self.entries.append((eid, vmaddr, fileoff))
            off += size

    def symbols(self):
        """(name, value, type) for every non-debug symbol; offsets in a KC are relative to the KC file."""
        if not self.symtab:
            return []
        symoff, nsyms, stroff, _strsize = self.symtab
        out = []
        for i in range(nsyms):
            strx, ntype, _sect, _desc, value = struct.unpack_from("<IBBHQ", self.data, symoff + 16 * i)
            if ntype & N_STAB:
                continue
            end = self.data.index(b"\0", stroff + strx)
            out.append((self.data[stroff + strx:end].decode(errors="replace"), value, ntype))
        return out

    def vm_to_file(self, addr):
        for _n, vm, vms, fo, fs in self.segments:
            if vm <= addr < vm + min(vms, fs) and fs:
                return fo + (addr - vm)
        return None


class KC:
    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        self.top = MachO(self.data)
        if not self.top.entries:
            raise ValueError(f"{path}: no LC_FILESET_ENTRY (not a kernel collection)")
        # the collection's base: the lowest segment vmaddr of the top-level header (where its mach_header is mapped)
        self.base = min(vm for _n, vm, _s, fo, _f in self.top.segments if fo == 0) if any(
            fo == 0 for _n, _v, _s, fo, _f in self.top.segments) else min(s[1] for s in self.top.segments)
        self.images = {eid: MachO(self.data, fo) for eid, _vm, fo in self.top.entries}
        self.addr2sym, self.sym2addr, self.exports = {}, {}, {}
        for eid, img in self.images.items():
            ex = set()
            for name, value, ntype in img.symbols():
                if (ntype & N_TYPE) == N_SECT and value:
                    self.addr2sym.setdefault(value, name)
                    self.sym2addr.setdefault(name, value)
                    if ntype & N_EXT:
                        ex.add(name)
            self.exports[eid] = ex

    def read_ptr(self, addr):
        fo = self.top.vm_to_file(addr)
        if fo is None:
            for img in self.images.values():
                fo = img.vm_to_file(addr)
                if fo is not None:
                    break
        if fo is None:
            return None
        return struct.unpack_from("<Q", self.data, fo)[0]


def decode_ptr(raw, kcs):
    """A vtable slot value -> absolute address (plain pointer, or chained kernel-cache fixup)."""
    if raw is None:
        return None
    if raw >> 40 == 0xFFFFFF:
        return raw
    target, level = raw & 0x3FFFFFFF, (raw >> 30) & 3
    bases = {0: None, 1: None, 2: None}
    for kc in kcs:
        bases[kc.level] = kc.base
    if bases.get(level) is None:
        return None
    return bases[level] + target


def demangle(names):
    tool = shutil.which("c++filt") or shutil.which("llvm-cxxfilt")
    if not tool:
        return {n: n for n in names}
    out = subprocess.run([tool], input="\n".join(n[1:] if n.startswith("__") else n for n in names),
                         capture_output=True, text=True).stdout.splitlines()
    return dict(zip(names, out))


def load_kcs(paths):
    kcs = []
    for p in paths:
        kc = KC(p)
        b = os.path.basename(p)
        kc.level = 0 if b.startswith("Boot") else 2 if b.startswith("Aux") else 1
        kcs.append(kc)
    return kcs


THUNK = re.compile(r"__attribute__\(\(naked\)\)\s+(.+?)\s+(\w+)::(\w+)\((.*?)\)\s*(const)?\s*\{\s*__asm__\(\"movq\s+(__ZTV\w+)@GOTPCREL\(%rip\), %r11\\n\\tjmpq \*(\d+)\(%r11\)\"\);")


def norm_args(s):
    s = re.sub(r"\b(a\d+)\b", "", s)
    s = s.replace("unsigned long long", "u64").replace("uint64_t", "u64").replace("unsigned int", "u32")
    s = re.sub(r"\s+", "", s).replace("const", "const ")
    return s.replace("(void)", "()")


def vtcheck(fwd, kcs):
    text = open(fwd).read()
    thunks = THUNK.findall(text)
    syms = {}
    for kc in kcs:
        for n, a in kc.sym2addr.items():
            syms.setdefault(n, a)
    a2s = {}
    for kc in kcs:
        a2s.update(kc.addr2sym)
    rows, targets = [], []
    for ret, cls, meth, args, const, vt, off in thunks:
        off = int(off)
        vtaddr = syms.get(vt[1:]) or syms.get(vt)   # symtab names carry one leading underscore
        tgt = None
        if vtaddr is not None:
            for kc in kcs:
                raw = kc.read_ptr(vtaddr + off)
                if raw is not None:
                    tgt = decode_ptr(raw, kcs)
                    break
        name = a2s.get(tgt) if tgt else None
        rows.append((cls, meth, args, const, vt, off, vtaddr, tgt, name))
        if name:
            targets.append(name)
    dm = demangle(sorted(set(targets)))
    ok = bad = 0
    for cls, meth, args, const, vt, off, vtaddr, tgt, name in rows:
        want = f"{meth}({norm_args(args)})"
        if vtaddr is None:
            st, got = "NO-VTABLE", "-"
        elif name is None:
            st, got = "UNRESOLVED", f"0x{tgt:x}" if tgt else "-"
        else:
            d = dm.get(name, name)
            m = re.search(r"::(\w+)\((.*)\)( const)?$", d)
            got = d
            if m and m.group(1) == meth and norm_args(m.group(2)) == norm_args(args):
                st = "OK"
            elif m and m.group(1) == meth:
                st = "ARGS?"
            else:
                st = "MISMATCH"
        ok += st == "OK"
        bad += st != "OK"
        print(f"{st:10} {cls}::{want} <- {vt}+{off} (slot {(off - 16) // 8}) = {got}")
    print(f"vtcheck: {len(rows)} thunks, {ok} OK, {bad} not OK")
    return 0 if rows and bad == 0 else 1


def undefined_syms(path):
    with open(path, "rb") as f:
        data = f.read()
    m = MachO(data)
    return sorted({n for n, _v, t in m.symbols() if (t & N_TYPE) == N_UNDF and t & N_EXT})


def linkgate(binary, kcs, bundles):
    avail, srcs = set(), []
    for kc in kcs:
        for eid, ex in kc.exports.items():
            if eid == "com.apple.kernel" or eid in bundles:
                avail |= ex
                srcs.append(eid)
    missing_b = [b for b in bundles if b not in srcs]
    und = undefined_syms(binary)
    miss = [s for s in und if s not in avail]
    for b in missing_b:
        print(f"BUNDLE-NOT-FOUND {b}")
    for s in miss:
        print(f"UNRESOLVED {s}")
    print(f"linkgate: {len(und)} undefined symbols, {len(und) - len(miss)} resolved by "
          f"{', '.join(sorted(set(srcs)))}; {len(miss)} unresolved; {len(missing_b)} bundles missing")
    return 0 if not miss and not missing_b else 1


def kext_vtables(path):
    """{vtable symbol: [slot symbol name or None]} of a linked MH_KEXT_BUNDLE (slots resolved through its relocations)."""
    with open(path, "rb") as f:
        data = f.read()
    m = MachO(data)
    syms = m.symbols()
    defined = sorted((v, n) for n, v, t in syms if (t & N_TYPE) == N_SECT)
    by_addr = {}
    for v, n in defined:
        by_addr.setdefault(v, n)
    # LC_DYSYMTAB relocations
    ncmds = struct.unpack_from("<I", data, 16)[0]
    off, dys = 32, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        if cmd == 0xB:
            dys = struct.unpack_from("<18I", data, off + 8)
        off += size
    symoff, nsyms, stroff, _ = m.symtab
    names = []
    for i in range(nsyms):
        strx = struct.unpack_from("<I", data, symoff + 16 * i)[0]
        names.append(data[stroff + strx:data.index(b"\0", stroff + strx)].decode(errors="replace"))
    ext, loc = {}, set()
    extreloff, nextrel, locreloff, nlocrel = dys[14], dys[15], dys[16], dys[17]
    for i in range(nextrel):
        a, info = struct.unpack_from("<iI", data, extreloff + 8 * i)
        if (info >> 27) & 1:
            ext[a] = names[info & 0xFFFFFF]
    for i in range(nlocrel):
        a, _info = struct.unpack_from("<iI", data, locreloff + 8 * i)
        loc.add(a)
    # r_address base: x86_64 kexts use the first segment (vmaddr 0) unless that resolves nothing
    out = {}
    starts = [v for v, _ in defined]
    for idx, (v, n) in enumerate(defined):
        if not n.startswith("__ZTV"):
            continue
        end = next((x for x in starts[idx + 1:] if x > v), v + 8 * 2048)
        fo = m.vm_to_file(v)
        slots = []
        for a in range(v + 16, end, 8):
            if a in ext:
                slots.append(ext[a])
            elif a in loc:
                raw = struct.unpack_from("<Q", data, fo + (a - v))[0]
                slots.append(by_addr.get(raw, f"0x{raw:x}"))
            else:
                break
        out[n] = slots
    return out


def method_key(dm):
    mm = re.search(r"::(~?\w+)\((.*)\)( const)?$", dm or "")
    return (mm.group(1), norm_args(mm.group(2)) + (mm.group(3) or "")) if mm else None


ENUM_TYPES = r"\b(eIOAccelSurfaceShapeBits|eLockType|eDoSwap|IOAccelStereoMode)\b"


def source_parents(src):
    ren, par = {}, {}
    for root, _d, fs in os.walk(src):
        for f in fs:
            if not f.endswith((".h", ".hpp", ".cpp")):
                continue
            t = open(os.path.join(root, f), errors="replace").read()
            for a, b in re.findall(r"^#define\s+(\w+)\s+(\w+)\s*$", t, re.M):
                ren[a] = b
            for c, p in re.findall(r"OSDefineMetaClassAnd(?:Abstract)?Structors\(\s*(\w+)\s*,\s*(\w+)\s*\)", t):
                par[c] = p
    out = {}
    for c, p in par.items():
        c, p = ren.get(c, c), ren.get(p, p)
        out[f"__ZTV{len(c)}{c}"] = f"__ZTV{len(p)}{p}"
    return out


def vtlayout(binary, kcs, src=None):
    kv = kext_vtables(binary)
    explicit = source_parents(src) if src else {}
    kcvt = {}
    for kc in kcs:
        starts = sorted(kc.addr2sym)
        import bisect
        for name, addr in kc.sym2addr.items():
            if name.lstrip("_").startswith("ZTV") and "MetaClass" not in name and name not in kcvt:
                # a vtable ends where the next symbol starts; a slot whose target has no symbol stays None
                j = bisect.bisect_right(starts, addr)
                end = starts[j] if j < len(starts) else addr + 16 + 8 * 4096
                slots, a = [], addr + 16
                while a < end and len(slots) < 4096:
                    raw = kc.read_ptr(a)
                    tgt = decode_ptr(raw, kcs) if raw else None
                    nm = None
                    if tgt:
                        for k in kcs:
                            nm = k.addr2sym.get(tgt)
                            if nm:
                                break
                    slots.append(nm)
                    a += 8
                while slots and slots[-1] is None:
                    slots.pop()
                kcvt[name] = slots
    allnames = set()
    for v in kv.values():
        allnames.update(x for x in v if not x.startswith("0x"))
    for v in kcvt.values():
        allnames.update(x for x in v if x)
    dm = demangle(sorted(allnames))
    def key(n):
        if not n:
            return None
        k = method_key(dm.get(n, n))
        if k and k[0].startswith("~"):
            return ("~", k[1])   # destructors carry the class name
        return k
    bad_total = checked = 0
    for vt, slots in sorted(kv.items()):
        if "MetaClass" in vt:
            continue   # OSMetaClass subclasses: generated by OSDefineMetaClass, same layout by construction
        ks = [key(x) for x in slots]
        # parent: the collection vtable sharing the most inherited (external) entries at the same index; on a tie the
        # longer (more derived) one
        best, score = None, (0, 0)
        if vt in explicit:
            pn = explicit[vt]
            if pn not in kcvt:
                print(f"NO-PARENT  {vt}: declared parent {pn} is not a vtable in the collections")
                bad_total += 1
                continue
            ps = kcvt[pn]
            best = pn
            score = (sum(1 for i, x in enumerate(slots[:len(ps)]) if ps[i] and x.lstrip("_") == ps[i].lstrip("_")), len(ps))
            if len(ps) > len(slots):
                print(f"SHORT      {vt}: {len(slots)} slots < parent {pn} {len(ps)} slots (kext built against an older layout?)")
                bad_total += 1
        for pn, ps in ([] if vt in explicit else kcvt.items()):
            if len(ps) > len(slots):
                continue   # a subclass vtable is never shorter than its parent's
            sc = (sum(1 for i, x in enumerate(slots[:len(ps)]) if ps[i] and x.lstrip("_") == ps[i].lstrip("_")), len(ps))
            if sc > score:
                best, score = pn, sc
        score = score[0]
        if not best:
            print(f"NO-PARENT  {vt} ({len(slots)} slots)")
            continue
        ps = kcvt[best]
        bad, enum_args = [], []
        for i in range(min(len(ps), len(slots))):
            a, b = ks[i], key(ps[i])
            if a is None or b is None:
                continue
            if a != b and not b[0].startswith("_RESERVED"):
                row = (i, dm.get(slots[i], slots[i]), dm.get(ps[i], ps[i]))
                # same method, an Apple enum parameter declared as unsigned int: one 32-bit integer either way (SysV)
                if a[0] == b[0] and re.sub(ENUM_TYPES, "u32", b[1]) == a[1]:
                    enum_args.append(row)
                else:
                    bad.append(row)
        checked += 1
        bad_total += len(bad)
        tag = "MISMATCH" if bad else "OK"
        print(f"{tag:9} {vt}: {len(slots)} slots vs parent {best} ({len(ps)} slots, {score} inherited)"
              + (f", {len(enum_args)} enum-as-u32 args" if enum_args else ""))
        for i, a, b in bad[:20]:
            print(f"   slot {i}: kext {a}  !=  parent {b}")
        for i, a, b in enum_args:
            print(f"   ENUMARG slot {i}: kext {a}  ~  parent {b}")
    print(f"vtlayout: {checked} vtables checked, {bad_total} slot mismatches")
    return 0 if checked and bad_total == 0 else 1


# (what NMXAccel assumes, nvrm-accel.cpp line; owning Apple method; regex over its disassembly)
# The offsets are those of Vermilion 9f138ed2 src/vermilion-accel/accel/nvrm-accel.cpp ("RE'd 26.7.1").
FIELDS = [
    ("sizeof(IOGraphicsAccelerator2) == 0xdd8 (re/IOGraphicsAccelerator2.h:75)",
     "__ZN22IOGraphicsAccelerator29MetaClassC2Ev", r"mov\s+\$0x{dd8:x},%ecx"),
    ("accel+0xc78 flags, bit 0x2 = enabled (:475)",
     "__ZN22IOGraphicsAccelerator217enableAcceleratorEv", r"orb\s+\$0x2,0x{c78:x}\(%r"),
    ("accel+0xcb0 config word (:520, read only)",
     "__ZN22IOGraphicsAccelerator225initializeConfigStructureEv", r"mov\s+%rcx,0x{cb0:x}\(%rdi\)"),
    ("dm+0x108 u32 pipe count, written (:526)",
     "__ZN21IOAccelDisplayMachine17found_framebufferEP13IOFramebuffer", r"incl\s+0x{108:x}\(%r"),
    ("dm+0x88+8*i pipe array (:448, :483, :524)",
     "__ZN21IOAccelDisplayMachine17found_framebufferEP13IOFramebuffer", r",0x{88:x}\(%r\w+,%r\w+,8\)"),
    ("dm+0x10c mode-change count (:421, read only)",
     "__ZN21IOAccelDisplayMachine24display_mode_will_changeEj", r"0x{10c:x}\(%r"),
    ("pipe+0x98 IOFramebuffer*, the receiver of the VBL registration (:459, :532, :598)",
     "__ZN18IOAccelDisplayPipe18enableVBLInterruptEv", r"mov\s+0x{98:x}\(%rdi\),%rdi"),
    ("pipe+0xd8 VBL cookie, written (:458)",
     "__ZN18IOAccelDisplayPipe20displayModeDidChangeEv", r"cmpq\s+\$0x0,0x{d8:x}\(%r"),
    ("pipe+0xd8 VBL cookie passed with pipe+0x98 to the framebuffer (enableVBLInterrupt)",
     "__ZN18IOAccelDisplayPipe18enableVBLInterruptEv", r"mov\s+0x{d8:x}\(%rdi\),%rsi"),
    ("pipe+0xe8 display-pipe user client (:491, read only)",
     "__ZN18IOAccelDisplayPipe15set_user_clientEP29IOAccelDisplayPipeUserClient2", r"mov\s+%rsi,0x{e8:x}\(%rdi\)"),
    ("pipe+0x298 u8 active (:449, read only)",
     "__ZN18IOAccelDisplayPipe20displayModeDidChangeEv", r"cmpb\s+\$0x0,0x{298:x}\(%r"),
    ("pipe+0x282 u8 WSAA defer (:486, read only)",
     "__ZN18IOAccelDisplayPipe17wsaaWillExitDeferEi", r"movb\s+\$0x1,0x{282:x}\(%r"),
    ("pipe+0x2a0 u32 notify armed (:492, read only)",
     "__ZN18IOAccelDisplayPipe20request_notify_gatedEPyP40IOAccelDisplayPipeRequestNotifyGatedArgs",
     r"movl\s+\$0x1,0x{2a0:x}\(%r"),
    ("pipe+0x2a8 u32 VBL enable count (:492, read only)",
     "__ZN18IOAccelDisplayPipe18enableVBLInterruptEv", r"0x{2a8:x}\(%rdi\)"),
    ("vidmem+0xc8 u64 physical base, written (:940, :1010, :1049)",
     "__ZN16IOAccelVidMemory18getPhysicalSegmentEyPy", r"add\s+0x{c8:x}\(%rdi\),%rax"),
    ("vidmem+0xc8 set from the physical address argument",
     "__ZN16IOAccelVidMemory19withPhysicalAddressEP22IOGraphicsAccelerator2yy", r"mov\s+%r\w+,0x{c8:x}\(%r"),
    ("resource+0x88 IOAccelVidMemory* (:951)",
     "__ZN16IOAccelResource211lock_vidmemEP4taskj", r"mov\s+0x{88:x}\(%r\w+\),%rdi"),
    ("resource+0xb0 u16 width (:1351, :2784)",
     "__ZN16IOAccelResource217initSurfaceBufferEP14IOAccelSurfacejjjjj", r"mov\s+%dx,0x{b0:x}\(%rdi\)"),
    ("resource+0xb2 u16 height (:1352, :2785)",
     "__ZN16IOAccelResource217initSurfaceBufferEP14IOAccelSurfacejjjjj", r"mov\s+%cx,0x{b2:x}\(%rdi\)"),
    ("resource+0xb8 row pitch (u64 in the family, read as u32 little-endian) (:1353, :2786)",
     "__ZN16IOAccelResource217initSurfaceBufferEP14IOAccelSurfacejjjjj", r"mov\s+%r\w+,0x{b8:x}\(%rdi\)"),
    ("resource+0xc0 (u64, read as u32) (:1346, read only)",
     "__ZN16IOAccelResource215getResourceInfoEP32IOAccelGetResourceInfoReturnDataPj", r"mov\s+0x{c0:x}\(%r\w+\),%r"),
]


def disassemble(kc, sym, maxlen=0x4000):
    """x86-64 disassembly of one function: from its symbol to the next symbol (at most maxlen bytes)."""
    tool = shutil.which("x86_64-linux-gnu-objdump") or shutil.which("objdump")
    if not tool:
        raise RuntimeError("fieldcheck needs GNU objdump")
    addr = kc.sym2addr.get(sym)
    if addr is None:
        return None
    if not hasattr(kc, "_sorted"):
        kc._sorted = sorted(kc.addr2sym)
    import bisect
    import tempfile
    i = bisect.bisect_right(kc._sorted, addr)
    n = min((kc._sorted[i] if i < len(kc._sorted) else addr + maxlen) - addr, maxlen)
    fo = None
    for img in [kc.top] + list(kc.images.values()):
        fo = img.vm_to_file(addr)
        if fo is not None:
            break
    if fo is None:
        return None
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(kc.data[fo:fo + n])
        path = f.name
    try:
        out = subprocess.run([tool, "-D", "-b", "binary", "-m", "i386:x86-64", f"--adjust-vma={addr:#x}", path],
                             capture_output=True, text=True, check=True).stdout
    finally:
        os.unlink(path)
    return [ln.split("\t")[-1].strip() for ln in out.splitlines() if ":\t" in ln]


def fieldcheck(kcs, negative=False):
    ok = bad = 0
    cache = {}
    for what, sym, pat in FIELDS:
        rx = re.compile(re.sub(r"\{([0-9a-f]+):x\}", lambda m: f"{int(m.group(1), 16) + (8 if negative else 0):x}", pat))
        lines = None
        for kc in kcs:
            if sym in kc.sym2addr:
                lines = cache.setdefault(sym, disassemble(kc, sym))
                break
        hit = next((ln for ln in lines or [] if rx.search(ln)), None)
        if hit:
            ok += 1
            print(f"OK        {what}\n            {sym}: {hit}")
        else:
            bad += 1
            print(f"MISMATCH  {what}\n            {sym}: {'symbol not found' if lines is None else 'no ' + rx.pattern}")
    print(f"fieldcheck{' (negative control, offsets +8)' if negative else ''}: {len(FIELDS)} fields, {ok} OK, {bad} mismatches")
    return 1 if bad else 0


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    cmd = argv[1]
    if cmd == "list":
        kc = KC(argv[2])
        print(f"{argv[2]}: base 0x{kc.base:x}, {len(kc.top.entries)} entries")
        for eid, vm, fo in kc.top.entries:
            print(f"  0x{vm:x} @0x{fo:x} {eid} ({len(kc.exports.get(eid, ()))} exports)")
        return 0
    if cmd == "syms":
        kc = KC(argv[2])
        for s in sorted(kc.exports.get(argv[3], ())):
            print(s)
        return 0
    if cmd == "vtcheck":
        return vtcheck(argv[2], load_kcs(argv[3:]))
    if cmd == "vtlayout":
        rest = argv[3:]
        src = None
        if "--src" in rest:
            i = rest.index("--src")
            src = rest[i + 1]
            rest = rest[:i] + rest[i + 2:]
        return vtlayout(argv[2], load_kcs(rest), src)
    if cmd == "fieldcheck":
        rest = [a for a in argv[2:] if a != "--negative"]
        return fieldcheck(load_kcs(rest), "--negative" in argv[2:])
    if cmd == "linkgate":
        rest = argv[3:]
        i = rest.index("-b")
        return linkgate(argv[2], load_kcs(rest[:i]), rest[i + 1:])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))

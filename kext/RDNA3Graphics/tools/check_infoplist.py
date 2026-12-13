#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Task 025: Info.plist personalities. RDNA3Graphics keeps its own match category; RDNA3FBSquatter must win the
IOFramebuffer category on the RX 7900 XTX over IONDRVFramebuffer (IONameMatch "display", score 20000) and nothing else."""
import plistlib, sys, re
fails = 0
def check(ok, what):
    global fails
    print(("  ok  " if ok else "  FAIL ") + what)
    fails += not ok
p = plistlib.load(open(sys.argv[1] if len(sys.argv) > 1 else 'Info.plist', 'rb'))
pers = p['IOKitPersonalities']
check(set(pers) == {'RDNA3Graphics', 'RDNA3FBSquatter'}, f"exactly two personalities ({sorted(pers)})")
g, s = pers.get('RDNA3Graphics', {}), pers.get('RDNA3FBSquatter', {})
check(g.get('IOMatchCategory') == 'RDNA3Graphics' and g.get('IOClass') == 'RDNA3Graphics', "RDNA3Graphics: own category")
want = {'CFBundleIdentifier': p['CFBundleIdentifier'], 'IOClass': 'RDNA3FBSquatter', 'IOMatchCategory': 'IOFramebuffer',
        'IONameMatch': 'display', 'IOPCIPrimaryMatch': '0x744c1002', 'IOProbeScore': 30000, 'IOProviderClass': 'IOPCIDevice'}
check(s == want, f"RDNA3FBSquatter personality exact ({s})")
check(s.get('IOProbeScore', 0) > 20000, "squatter score beats IONDRVFramebuffer (20000)")
check(g.get('IOPCIPrimaryMatch') == s.get('IOPCIPrimaryMatch'), "same device as RDNA3Graphics (1002:744c)")
check('IOResourceMatch' not in s and 'IOPropertyMatch' not in s, "no extra match keys")
src = open('iokit/RDNA3FBSquatter.cpp').read()
code = re.sub(r'//[^\n]*', '', src)   # comments may name what the code does not do
for a in ('-rdna3-nofb', '-rdna3-noaccel', '-phxfboff', '-rdna3-nosquat'):
    check(f'"{a}"' in src, f"probe backs off on {a}")
check('registerService' not in code and not re.search(r'\b(rreg|wreg|ioWrite|getDeviceMemory|map)\w*\(', code), "squatter touches no hardware, publishes nothing")
print(f"check_infoplist: {'PASS' if not fails else 'FAIL'} ({fails} failures)")
sys.exit(1 if fails else 0)

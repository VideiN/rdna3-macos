# Third-party notices

RDNA3Graphics reuses code from other projects under the licenses below. Each reused file keeps its SPDX line and
copyright notice and says what changed. Upstream Linux `amdgpu` (torvalds/linux 368c8aaaef5e) is the reference for
register values and sequences; no Linux source file is copied into this repository.

## Vermilion (MIT)

Source: the Vermilion project, `src/vermilion-boot` and `tools/phxctl` (MIT parts only).

| File in this repository | Taken from | Use |
|---|---|---|
| `kext/RDNA3Graphics/amd/vm_tables.hpp` | `src/vermilion-boot/PhxVmTables.h` | verbatim apart from the namespace and a header note |
| `kext/RDNA3Graphics/iokit/RDNA3UserVm.cpp` | `src/vermilion-boot/phx_vm.cpp`, `phx_queue.cpp` | adapted: VMID lending, TLB flush, retirement history |
| `kext/RDNA3Graphics/iokit/RDNA3UserClient.{hpp,cpp}` | `src/vermilion-boot/phx_client.cpp`, `phx_wait.cpp`, `phx_classes.cpp` | adapted: N48N user client selectors 0..8 |
| `kext/RDNA3Graphics/amd/gpuvm.{hpp,cpp}` | `src/vermilion-boot/phx_vm.cpp`, `phx_queue.cpp` | adapted: PTE encodings, LRU, fence history |
| `kext/RDNA3Graphics/tools/fd3_shader.h` | `tools/phxctl/fd3_shader.h` | verbatim with a header note |
| `kext/RDNA3Graphics/tools/rdna3_submit_test.c` | `tools/phxctl/submit_test.c` | adapted test flow |

Not used, by design: the PolyForm-Noncommercial parts (`src/vermilion-accel`, `src/metal-plugin`,
`nvrm_surfshare_abi.h`) and the LGPL `src/translator`.

```
MIT License

Copyright (c) 2026 Vermilion contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## nullarc (MIT, or at your option GPL-2.0-only)

`kext/RDNA3Graphics/amd/n48n_abi.h` is adapted from Vermilion `src/vermilion-boot/PhxNativeABI.h`, which derives
from nullarc. Under nullarc's terms it is MIT (below) or, at your option, GPL-2.0-only. Vermilion's changes and ours
are MIT.

```
MIT License

Copyright (c) 2026 luuumi-dev and the nullarc contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Navi48 project (BSD-3-Clause)

The N48N user-client layouts and selector numbers in `kext/RDNA3Graphics/amd/n48n_abi.h` follow Cobalt64's
`navi48-bringup` `Navi48NativeABI.h`, so they are additionally under this license:

```
BSD 3-Clause License

Copyright (c) 2026 the Navi48 project
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its
   contributors may be used to endorse or promote products derived from
   this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## Mesa RADV Darwin patches (MIT, as Mesa)

`patches/mesa/0018` and `0019` (rdna3-macos, MIT) apply on top of Mesa `f5cb8ee0` plus Vermilion's
`patches/mesa/0001..0017`, which this repository references but does not copy. Those 17 patches are MIT, as Mesa:
`0001..0009` are Cobalt64's Navi48-MacOS RADV Darwin backend (`LICENSES/MIT-Cobalt64.txt`; the same work is in
`twhippp/7000-macos` `mesa-patches/`), `0010..0017` are Vermilion's (`LICENSES/MIT-Vermilion.txt`). The Mesa tree and
the built `libvulkan_radeon.dylib` are not committed. `kext/RDNA3Graphics/tools/rdna3_vk_test.c` uses only the Khronos
Vulkan headers from the Mesa tree at build time (Apache-2.0 OR MIT, not copied).

Full license texts: [`LICENSES/`](LICENSES/) (summary in [`LICENSE`](LICENSE)).

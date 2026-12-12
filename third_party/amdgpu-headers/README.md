# amdgpu headers (MIT)

Verbatim copies from Linux upstream, used as the reference for RDNA3Graphics register offsets and the IP Discovery binary layout.
All three files carry AMD's MIT ("Permission is hereby granted, free of charge…") license header, which must be kept.

| File | Upstream path | sha256 |
|---|---|---|
| `discovery.h` | `drivers/gpu/drm/amd/include/discovery.h` | `014022c9f2d32ad93731767ece7f58655ce91693aa4f815d37783ce0184471c0` |
| `nbio_4_3_0_offset.h` | `drivers/gpu/drm/amd/include/asic_reg/nbio/nbio_4_3_0_offset.h` | `8d76c511512e3a8e82ef527b6f528fba819dd00b351a9892dde61c8537247ca6` |
| `nbio_4_3_0_sh_mask.h` | `drivers/gpu/drm/amd/include/asic_reg/nbio/nbio_4_3_0_sh_mask.h` | `18df5043b0a75e29054a87b709236dbbf9002b9b28c459d468c8e465fd03f1db` |

- Repository: https://github.com/torvalds/linux
- Commit: `368c8aaaef5e76664339c54d364cd65e0a1970b0` (master as of 2026-12-12T16:54:03Z)
- Fetched from `https://raw.githubusercontent.com/torvalds/linux/368c8aaaef5e76664339c54d364cd65e0a1970b0/<upstream path>` on 2026-12-13. The files are byte-identical to that commit.

The GPL-2.0 sources `amdgpu_discovery.c`, `amdgpu_device.c` and `nbio_v4_3.c` were *read* to confirm the protocol (memsize register, MM_INDEX access, checksum rules, table layout). They are **not** copied into this repository. The facts taken from them are cited in `kext/RDNA3Graphics/amd/navi31_regs.hpp` and `amd/discovery.hpp`.

The kext does not `#include` these headers yet: the handful of offsets it needs are restated, with cross-references, in `navi31_regs.hpp`.

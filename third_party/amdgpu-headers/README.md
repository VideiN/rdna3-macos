# amdgpu headers (MIT)

Verbatim copies from Linux upstream, used as the reference for RDNA3Graphics register offsets and the IP Discovery binary layout.
All files carry AMD's MIT ("Permission is hereby granted, free of charge…") license header, which must be kept.

| File | Upstream path | sha256 |
|---|---|---|
| `discovery.h` | `drivers/gpu/drm/amd/include/discovery.h` | `014022c9f2d32ad93731767ece7f58655ce91693aa4f815d37783ce0184471c0` |
| `nbio_4_3_0_offset.h` | `drivers/gpu/drm/amd/include/asic_reg/nbio/nbio_4_3_0_offset.h` | `8d76c511512e3a8e82ef527b6f528fba819dd00b351a9892dde61c8537247ca6` |
| `nbio_4_3_0_sh_mask.h` | `drivers/gpu/drm/amd/include/asic_reg/nbio/nbio_4_3_0_sh_mask.h` | `18df5043b0a75e29054a87b709236dbbf9002b9b28c459d468c8e465fd03f1db` |
| `vcn_4_0_0_offset.h` | `drivers/gpu/drm/amd/include/asic_reg/vcn/vcn_4_0_0_offset.h` | `32d4a6e10c1852591102a5dd4ad2905c4453663e0ec9fafbb21cbd31175cd0fe` |
| `vcn_4_0_0_sh_mask.h` | `drivers/gpu/drm/amd/include/asic_reg/vcn/vcn_4_0_0_sh_mask.h` | `a4bb1dadf3e9caa6188692c2e4a2b4ebc0faa7c7317809b0ec625b2f62ac6ee7` |
| `mmhub_3_0_0_offset.h` | `drivers/gpu/drm/amd/include/asic_reg/mmhub/mmhub_3_0_0_offset.h` | `b0ddff6c2f9f36ce4708d5a6ad3e66c4b8ce565cb68a141323f4556ce6f5315c` |
| `mmhub_3_0_0_sh_mask.h` | `drivers/gpu/drm/amd/include/asic_reg/mmhub/mmhub_3_0_0_sh_mask.h` | `698478e5ecacad56385ccb1206ded5496f5983d28ce2f637e94fd84e757760c2` |
| `psp_gfx_if.h` | `drivers/gpu/drm/amd/amdgpu/psp_gfx_if.h` | `0c96846c5d47eec842f9d669744b741e9131f9afe19ab0e99421394fd3888345` |
| `smu_v13_0_0_ppsmc.h` | `drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu_v13_0_0_ppsmc.h` | `bd5e5dfb7e65cd6c985e13afd42e41ec2881aa923310a48e32a7179fc298fa38` |

- Repository: https://github.com/torvalds/linux
- Commit: `368c8aaaef5e76664339c54d364cd65e0a1970b0` (master as of 2026-12-12T16:54:03Z)
- Fetched from `https://raw.githubusercontent.com/torvalds/linux/368c8aaaef5e76664339c54d364cd65e0a1970b0/<upstream path>` on 2026-12-13. The files are byte-identical to that commit.

The GPL-2.0 sources `amdgpu_discovery.c`, `amdgpu_device.c` and `nbio_v4_3.c` were *read* to confirm the protocol (memsize register, MM_INDEX access, checksum rules, table layout). They are **not** copied into this repository. The facts taken from them are cited in `kext/RDNA3Graphics/amd/navi31_regs.hpp` and `amd/discovery.hpp`.

The kext does not `#include` these headers yet: the handful of offsets it needs are restated, with cross-references, in `navi31_regs.hpp`.

Task 031 (VCN 4.0 / MMHUB 3.0) added the six VCN / MMHUB / PSP / SMU headers above, fetched the same way from the same commit on 2026-12-14. The MIT sources `vcn_v4_0.c`, `amdgpu_vcn.{c,h}`, `vcn_v2_0.c`, `mmhub_v3_0.c`, `gmc_v11_0.c` and `amdgpu_ucode.h` were read for the protocol; they are not copied here, and the facts taken from them are cited in `kext/RDNA3Graphics/amd/vcn4.hpp` and `amd/mmhub3.hpp`.

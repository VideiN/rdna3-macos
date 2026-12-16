# Shader translator (`libnvmtl_translate.dylib`): pointer, not a copy

The Metal plugin ([`../metal-plugin`](../metal-plugin)) and `kext/RDNA3Graphics/tools/rdna3_msl_test` load this
library at run time to translate Metal AIR (as LLVM IR text) into Vulkan SPIR-V, which RADV
(`libvulkan_radeon.dylib`, [`../../patches/mesa`](../../patches/mesa)) then compiles for the RX 7900 XTX.

**License of the library: LGPL-3.0-or-later.** [`LICENSE`](LICENSE) is the GNU LGPL 3.0 and [`COPYING`](COPYING) is
the GNU GPL 3.0 it builds on, both exactly as shipped with the source; they are also in
[`../../LICENSES/`](../../LICENSES). The files written by rdna3-macos in this directory (`build.sh`, `SOURCE.sha256`,
this README) are MIT.

## Where the source is

rdna3-macos does not vendor the translator (418 files, 13 MB). The exact source it is built from is:

| | |
|---|---|
| Repository | Vermilion, https://github.com/leolivm/vermilion.git |
| Commit | `9f138ed265c7c6e2bee3f239e72534fa3d1e7482` |
| Directory | `src/translator` (`translator/` = `metal2vulkan` core from NullMoth's `nvidia-macos-driver` tag `v2.6.5`, upstream https://github.com/steelbrain/metal2vulkan by Anees Iqbal; `wrapper/` = the `nvmtl_translate` C ABI with Vermilion's passes) |
| Changes by rdna3-macos | [`patches/0001`](patches): texture, sampler and buffer slots given by a function constant are also read when the AIR uses typed pointers (task 047; without it VideoToolbox's pixel transfer wrote nothing). [`patches/0002`](patches): a module that fails because a local union is also read by byte is tried once more with the union as an array of bytes (task 054: the iOS Simulator's ASTC decoder; a module that translates as written does not change). [`patches/0003`](patches): a module that fails because a missing visible function is called is tried once more with its constants followed through structs into helpers (task 055: RenderBox 27 in Icon Composer 2 drew nothing). [`patches/0004`](patches): the variant for pixel-coordinate samplers closes unused visible function references like the ordinary path (task 055: draws were dropped). LGPL-3.0-or-later |
| Manifest | [`SOURCE.sha256`](SOURCE.sha256): sha256 of all 418 files, paths relative to Vermilion's `src/` (`translator/...`); manifest sha256 `76682c894cfdcc9a2ed59a78b5ef08f204fca65dc17bc2efc26e795882a5e496` |

## Building, changing and replacing it (LGPL)

```sh
git clone https://github.com/leolivm/vermilion.git && git -C vermilion checkout 9f138ed265c7c6e2bee3f239e72534fa3d1e7482
userland/translator/build.sh vermilion/src/translator out/
```

`build.sh` checks the source against `SOURCE.sha256` (edit or drop that check when building a changed translator),
copies it to `<output>/translator-src`, applies `patches/*.patch` there,
runs `cargo build --release --locked --target x86_64-apple-darwin` in `wrapper/`, sets the install name to
`libnvmtl_translate.dylib` and signs it ad hoc. It needs Rust 1.87 or newer (task 020 built with 1.100.1, user-local
`rustup` under `~/build/rustup` + `~/build/cargo`) and network for the first fetch of the crates pinned in
`wrapper/Cargo.lock`.

The library is only ever `dlopen`ed by path (by the plugin from `NVMTLDriver.bundle/Contents/MacOS/`, by
`rdna3_msl_test` from `--xlate`), never linked: anyone may change the source, rebuild it with `build.sh` and drop the
result in place of ours. Its C ABI is `nvmtl_translate(ll_text, "vertex"|"fragment"|"kernel", &spv, &len, err,
err_len)` / `nvmtl_translate_free`, plus the `nvmtl_translate_set_*` knobs.

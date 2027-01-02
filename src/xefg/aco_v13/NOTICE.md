# Source and build notes

This snapshot is derived from [FakeMichau/dlssg-to-xefg at 7b98268](https://github.com/FakeMichau/dlssg-to-xefg/commit/7b98268dae7fd9adc9c972df01e9de7024a929e2). It adds dedicated GPU kernels for gfx1201 and experimental gfx1100 support, device checks, routing, diagnostics and documentation. The original [GPLv3 license](LICENSE) and source notices are retained.

The plugin build uses the pinned Vulkan-Headers and dxil-spirv submodules. The AMD D3D extension headers, Intel runtime DLLs, OptiScaler and game files are external dependencies. Obtain them from their respective providers.

## GPU resources

The two resource lists in [NativeAco.rc](src/NativeAco.rc) and [NativeAcoNavi31.rc](src/NativeAcoNavi31.rc) select the precompiled resources linked into the plugin. The Windows build consumes them directly. The [kernel sources](experiments/native-aco/kernels) and offline compiler scripts document parts of their generation. Rebuilding every GPU object independently also requires development fixtures and compiler builds not included here.

To verify all ELF and DXIL inputs against [the manifest](experiments/native-aco/resources.sha256), run `python experiments/native-aco/verify_resources.py` from the repository root. The two resource lists reference 253 unique files. Some IDs share a file. Maintainers can regenerate the list with `--write` after reviewing intentional resource changes.

The two Navi 31 fusion variants can be compiled from the public GLSL and validated through SPIR-V with Python 3, msgpack, glslangValidator and spirv-val. Run

```sh
python3 experiments/native-aco/rdna3/build.py --tail-spirv
```

The output is under `obj/rdna3/tail-spirv`. Kernel 758 is for 3840×2160 and 759 for 2560×1440. This step ends before driver-specific PAL packaging. The full offline pipeline in `rdna3/build.py` and `rdna3/images.py` additionally uses a custom Mesa 26.3.1 toolchain, PAL metadata, mapped shader inputs and historical development archives supplied through `--fixtures`. These inputs are external to the public checkout. The Windows DLL build uses the checked-in GPU resources directly.

## Measurements

The [replay host and build instructions](experiments/native-aco/rdna3/replay/README.md) describe the external reference inputs and the limits of the sampled comparisons. The linked reports are excerpts from earlier tests. Private traces, raw logs and development archives are excluded. The reports describe the tested builds, and do not certify a new local build.

# Mali-G615 Vulkan Wrapper (Poco X6 Pro 5G)

Custom Vulkan ICD wrapper and modular SPIR-V shader optimizer tailored for the **Arm Mali-G615 MC6** (Valhall Gen 4, CSF, TBDR) inside the **MediaTek Dimensity 8300-Ultra** (Poco X6 Pro 5G) running **stock Android**.

> **Note:** On stock unrooted Android, Arm's kernel driver is `mali_kbase` (not Linux `panthor`). This project wraps the vendor Vulkan driver (`/vendor/lib64/hw/vulkan.mt6897.so`) so you can intercept shaders, optimize SPIR-V for Mali Valhall before compilation, monitor TBDR render-pass stalls, and add game-specific workarounds.

## What's Included

- **Vulkan ICD Wrapper** (`src/vulkan_wrapper.cpp`)
  - Exports `vk_icdNegotiateLoaderICDInterfaceVersion`, `vk_icdGetInstanceProcAddr`, `vkGetInstanceProcAddr`, `vkGetDeviceProcAddr`.
  - Auto-loads `/vendor/lib64/hw/vulkan.mt6897.so` (with fallbacks to `vulkan.mali.so` and `libvulkan.so`).
  - Hooks `vkCreateShaderModule`, `vkCreateRenderPass`, `vkCreateGraphicsPipelines`, `vkCreateComputePipelines`, `vkCreateDevice`, and `vkGetPhysicalDeviceProperties`.
- **SPIR-V Shader Optimizer** (`src/spirv_optimizer.cpp`)
  - Header/capability audit (FP16, Int8, Subgroup).
  - Strips non-essential debug/name instructions (`OpName`, `OpMemberName`, `OpSource*`, `OpLine`, `OpNoLine`, `OpModuleProcessed`) while safely preserving `OpString`.
  - Strips `OpNop`.
  - Optional **Fragment FP16 Fast-Path pass** (`relax_fragment_precision=true`): adds `OpDecorate <id> RelaxedPrecision` to eligible non-built-in FP32 ALU result IDs in fragment shaders to unlock Mali Valhall's 2× FP16 throughput.
  - Per-shader telemetry (texture sample count, FP32 ALU count, branches, function calls).
- **TBDR Diagnostics & Pipeline Stall Profiler**
  - Flags expensive `LOAD_OP_LOAD` + `STORE_OP_STORE` depth/stencil render passes.
  - Experimental `optimize_transient_store_op` toggle to convert unused single-subpass depth/stencil stores to `DONT_CARE`.
  - Logs slow shader/pipeline compilations (> 16 ms by default).
- **Packaging & CI**
  - `meta.json` + `scripts/package_driver.py` builds an `adrenotools`-compatible `.zip`.
  - `.github/workflows/build.yml` builds `arm64-v8a` automatically using Android NDK r27c.

## Building

### Option A: GitHub Actions (No Local NDK Needed)
Push this directory to a GitHub repository. The workflow in `.github/workflows/build.yml` will build `libvulkan_mali_g615.so` for `arm64-v8a` and upload `mali-g615-vk-wrapper-arm64.zip` as a workflow artifact.

### Option B: Local Build (Android NDK r26+ & CMake 3.22+)
```bash
cmake -B build-android -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-29 \
  -DCMAKE_BUILD_TYPE=Release

cmake --build build-android --parallel

python3 scripts/package_driver.py \
  --so build-android/libvulkan_mali_g615.so \
  --meta meta.json \
  --out mali-g615-vk-wrapper-arm64.zip
```

### Host CLI Test (No NDK Needed)
```bash
cmake -B build-host -DBUILD_WRAPPER_SHARED=OFF -DBUILD_HOST_TESTS=ON
cmake --build build-host
./build-host/spirv_opt_cli shader.spv shader_opt.spv --relax-fp16
```

## Using on Poco X6 Pro 5G

1. Install the packaged `mali-g615-vk-wrapper-arm64.zip` in an emulator that supports custom Vulkan driver zips (`adrenotools`).
2. Copy `mali_g615.conf.example` to `/sdcard/mali_g615.conf` and toggle flags as needed.
3. Monitor logs via ADB:
   ```bash
   adb logcat -s MaliG615Vk
   ```

## Recommended Next Shader Optimization Passes

1. **SPIRV-Tools Integration** — link `SPIRV-Tools-opt` to run DCE, constant folding, dead branch elimination, and scalar replacement before Arm's compiler sees translated shaders.
2. **Per-Game Shader Hash Profiles** — hash incoming SPIR-V modules (FNV-1a / xxHash) to enable aggressive FP16 (`RelaxedPrecision`) or workarounds only for verified shaders.
3. **Subgroup & Shared Memory Tuning** — Mali Valhall warp width is 16; detect shaders assuming 32-lane warps and flag them in telemetry.
4. **Disk Pipeline Cache Warmup** — persist `VkPipelineCache` blobs per game to reduce compile stutter on subsequent launches.

#pragma once

#include <cstdint>
#include <string>

namespace mali_g615 {

struct WrapperConfig {
    // Logging
    bool enable_logging = true;
    bool log_shader_stats = true;
    bool log_slow_pipelines = true;
    uint32_t slow_pipeline_threshold_ms = 16;

    // SPIR-V optimizer passes
    bool enable_spirv_opt = true;
    bool strip_debug_info = true;          // Safe: removes OpName, OpLine, OpSource, etc.
    bool strip_nops = true;                // Safe: removes OpNop words
    bool relax_fragment_precision = false; // Aggressive: FP16 fast path hint in frag shaders
    bool dump_spirv_stats_only = false;    // Dry-run audit without rewriting bytecode

    // TBDR / RenderPass optimizations & diagnostics
    bool log_tbdr_warnings = true;
    bool optimize_transient_store_op = false; // Experimental: optimize unused depth/stencil stores

    // Compatibility toggles for Mali-G615 (Valhall CSF)
    bool force_disable_robust_buffer_access = false; // Testing only; may break games needing bounds checks
    bool override_subgroup_log = true;

    // Underlying system Mali Vulkan library search override (empty = auto-detect)
    std::string system_vulkan_path;
};

// Loads config from defaults, then optional config file (/sdcard/mali_g615.conf
// or MALI_G615_CONFIG env var), then environment variable overrides.
WrapperConfig load_config();

} // namespace mali_g615

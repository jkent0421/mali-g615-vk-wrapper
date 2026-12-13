#include "mali_g615_wrapper/config.h"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace mali_g615 {

namespace {

bool parse_bool(const std::string& val, bool fallback) {
    if (val == "1" || val == "true" || val == "TRUE" || val == "yes" || val == "on") {
        return true;
    }
    if (val == "0" || val == "false" || val == "FALSE" || val == "no" || val == "off") {
        return false;
    }
    return fallback;
}

std::string trim(const std::string& s) {
    const auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

void apply_kv(WrapperConfig& cfg, const std::string& key, const std::string& value) {
    if (key == "enable_logging") cfg.enable_logging = parse_bool(value, cfg.enable_logging);
    else if (key == "log_shader_stats") cfg.log_shader_stats = parse_bool(value, cfg.log_shader_stats);
    else if (key == "log_slow_pipelines") cfg.log_slow_pipelines = parse_bool(value, cfg.log_slow_pipelines);
    else if (key == "slow_pipeline_threshold_ms") {
        cfg.slow_pipeline_threshold_ms = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    } else if (key == "enable_spirv_opt") cfg.enable_spirv_opt = parse_bool(value, cfg.enable_spirv_opt);
    else if (key == "strip_debug_info") cfg.strip_debug_info = parse_bool(value, cfg.strip_debug_info);
    else if (key == "strip_nops") cfg.strip_nops = parse_bool(value, cfg.strip_nops);
    else if (key == "relax_fragment_precision") {
        cfg.relax_fragment_precision = parse_bool(value, cfg.relax_fragment_precision);
    } else if (key == "dump_spirv_stats_only") {
        cfg.dump_spirv_stats_only = parse_bool(value, cfg.dump_spirv_stats_only);
    } else if (key == "log_tbdr_warnings") cfg.log_tbdr_warnings = parse_bool(value, cfg.log_tbdr_warnings);
    else if (key == "optimize_transient_store_op") {
        cfg.optimize_transient_store_op = parse_bool(value, cfg.optimize_transient_store_op);
    } else if (key == "force_disable_robust_buffer_access") {
        cfg.force_disable_robust_buffer_access = parse_bool(value, cfg.force_disable_robust_buffer_access);
    } else if (key == "system_vulkan_path") {
        cfg.system_vulkan_path = value;
    }
}

void load_file(WrapperConfig& cfg, const char* path) {
    if (!path || path[0] == '\0') return;
    std::ifstream in(path);
    if (!in.is_open()) return;

    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        apply_kv(cfg, trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
}

void apply_env(WrapperConfig& cfg, const char* env_name, const char* key) {
    if (const char* v = std::getenv(env_name)) {
        apply_kv(cfg, key, v);
    }
}

} // namespace

WrapperConfig load_config() {
    WrapperConfig cfg;

    if (const char* custom_cfg = std::getenv("MALI_G615_CONFIG")) {
        load_file(cfg, custom_cfg);
    } else {
        load_file(cfg, "/sdcard/mali_g615.conf");
    }

    apply_env(cfg, "MALI_G615_LOG", "enable_logging");
    apply_env(cfg, "MALI_G615_SPIRV_OPT", "enable_spirv_opt");
    apply_env(cfg, "MALI_G615_STRIP_DEBUG", "strip_debug_info");
    apply_env(cfg, "MALI_G615_RELAX_FP16", "relax_fragment_precision");
    apply_env(cfg, "MALI_G615_TBDR_WARN", "log_tbdr_warnings");
    apply_env(cfg, "MALI_G615_OPT_STORE_OP", "optimize_transient_store_op");
    apply_env(cfg, "MALI_G615_SYSTEM_VK", "system_vulkan_path");

    return cfg;
}

} // namespace mali_g615

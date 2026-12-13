#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "mali_g615_wrapper/config.h"

namespace mali_g615 {

struct SpirvStats {
    bool valid = false;
    uint32_t version_major = 0;
    uint32_t version_minor = 0;
    uint32_t id_bound = 0;
    size_t original_words = 0;
    size_t optimized_words = 0;

    // Telemetry relevant to Arm Mali-G615 (Valhall CSF / TBDR)
    uint32_t execution_model = 0xFFFFFFFFu; // 0=Vertex, 4=Fragment, 5=GLCompute
    uint32_t stripped_debug_ops = 0;
    uint32_t stripped_nop_ops = 0;
    uint32_t relaxed_precision_added = 0;
    uint32_t image_sample_ops = 0;
    uint32_t alu_fp32_ops = 0;
    uint32_t branch_ops = 0;
    uint32_t function_calls = 0;
    bool uses_float16 = false;
    bool uses_int8 = false;
    bool uses_subgroup = false;
    bool modified = false;

    std::string execution_model_name() const;
    std::string summary() const;
};

struct SpirvOptResult {
    std::vector<uint32_t> words;
    SpirvStats stats;
};

class SpirvOptimizer {
public:
    explicit SpirvOptimizer(const WrapperConfig& config);

    // Analyzes and optionally transforms a SPIR-V module.
    // On invalid input, stats.valid == false and words is empty.
    SpirvOptResult optimize(const uint32_t* code, size_t byte_size) const;

private:
    WrapperConfig config_;
};

} // namespace mali_g615

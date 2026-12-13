#include "mali_g615_wrapper/spirv_optimizer.h"

#include <sstream>
#include <unordered_set>

namespace mali_g615 {

namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;
constexpr size_t kSpirvHeaderWords = 5;

// SPIR-V opcodes (subset used for Mali-G615 analysis & optimization)
constexpr uint16_t OpNop = 0;
constexpr uint16_t OpSourceContinued = 2;
constexpr uint16_t OpSource = 3;
constexpr uint16_t OpSourceExtension = 4;
constexpr uint16_t OpName = 5;
constexpr uint16_t OpMemberName = 6;
constexpr uint16_t OpLine = 8;
constexpr uint16_t OpEntryPoint = 15;
constexpr uint16_t OpCapability = 17;
constexpr uint16_t OpTypeFloat = 22;
constexpr uint16_t OpTypeVector = 23;
constexpr uint16_t OpFunctionCall = 57;
constexpr uint16_t OpDecorate = 71;
constexpr uint16_t OpImageSampleImplicitLod = 87;
constexpr uint16_t OpImageSampleExplicitLod = 88;
constexpr uint16_t OpImageSampleDrefImplicitLod = 89;
constexpr uint16_t OpImageSampleDrefExplicitLod = 90;
constexpr uint16_t OpImageSampleProjImplicitLod = 91;
constexpr uint16_t OpImageSampleProjExplicitLod = 92;
constexpr uint16_t OpFNegate = 127;
constexpr uint16_t OpFAdd = 129;
constexpr uint16_t OpFSub = 131;
constexpr uint16_t OpFMul = 133;
constexpr uint16_t OpFDiv = 136;
constexpr uint16_t OpVectorTimesScalar = 142;
constexpr uint16_t OpMatrixTimesScalar = 143;
constexpr uint16_t OpVectorTimesMatrix = 144;
constexpr uint16_t OpMatrixTimesVector = 145;
constexpr uint16_t OpMatrixTimesMatrix = 146;
constexpr uint16_t OpDot = 148;
constexpr uint16_t OpBranch = 249;
constexpr uint16_t OpBranchConditional = 250;
constexpr uint16_t OpSwitch = 251;
constexpr uint16_t OpNoLine = 317;
constexpr uint16_t OpModuleProcessed = 330;

// SPIR-V decorations
constexpr uint32_t DecorationRelaxedPrecision = 0;
constexpr uint32_t DecorationBuiltIn = 11;

// SPIR-V capabilities
constexpr uint32_t CapabilityFloat16 = 9;
constexpr uint32_t CapabilityInt8 = 39;
constexpr uint32_t CapabilityGroupNonUniform = 61;
constexpr uint32_t CapabilitySubgroupBallotKHR = 4423;

// SPIR-V execution models
constexpr uint32_t ExecutionModelFragment = 4;

bool is_debug_opcode(uint16_t op) {
    // Note: OpString is intentionally NOT stripped because NonSemantic.*
    // OpExtInst instructions may reference string IDs.
    switch (op) {
        case OpSourceContinued:
        case OpSource:
        case OpSourceExtension:
        case OpName:
        case OpMemberName:
        case OpLine:
        case OpNoLine:
        case OpModuleProcessed:
            return true;
        default:
            return false;
    }
}

bool is_image_sample_opcode(uint16_t op) {
    switch (op) {
        case OpImageSampleImplicitLod:
        case OpImageSampleExplicitLod:
        case OpImageSampleDrefImplicitLod:
        case OpImageSampleDrefExplicitLod:
        case OpImageSampleProjImplicitLod:
        case OpImageSampleProjExplicitLod:
            return true;
        default:
            return false;
    }
}

bool is_fp32_alu_opcode(uint16_t op) {
    switch (op) {
        case OpFNegate:
        case OpFAdd:
        case OpFSub:
        case OpFMul:
        case OpFDiv:
        case OpVectorTimesScalar:
        case OpMatrixTimesScalar:
        case OpVectorTimesMatrix:
        case OpMatrixTimesVector:
        case OpMatrixTimesMatrix:
        case OpDot:
            return true;
        default:
            return false;
    }
}

bool is_type_or_const_or_later_opcode(uint16_t op) {
    // Annotations end before Types/Constants/Globals/Functions begin (OpTypeVoid = 19)
    return op >= 19 && op != OpDecorate && op != OpLine && op != OpNoLine && op != OpNop;
}

} // namespace

std::string SpirvStats::execution_model_name() const {
    switch (execution_model) {
        case 0: return "Vert";
        case 1: return "TessCtrl";
        case 2: return "TessEval";
        case 3: return "Geom";
        case 4: return "Frag";
        case 5: return "Comp";
        default: return "Unknown";
    }
}

std::string SpirvStats::summary() const {
    std::ostringstream os;
    os << "[" << execution_model_name() << "] "
       << "words=" << original_words << "->" << optimized_words
       << " spv=" << version_major << "." << version_minor
       << " idBound=" << id_bound
       << " tex=" << image_sample_ops
       << " fp32Alu=" << alu_fp32_ops
       << " br=" << branch_ops
       << " calls=" << function_calls
       << " strippedDbg=" << stripped_debug_ops
       << " strippedNop=" << stripped_nop_ops
       << " relaxedAdded=" << relaxed_precision_added
       << (uses_float16 ? " fp16" : "")
       << (uses_subgroup ? " subgrp" : "");
    return os.str();
}

SpirvOptimizer::SpirvOptimizer(const WrapperConfig& config) : config_(config) {}

SpirvOptResult SpirvOptimizer::optimize(const uint32_t* code, size_t byte_size) const {
    SpirvOptResult result;

    if (!code || byte_size < kSpirvHeaderWords * sizeof(uint32_t) || (byte_size % sizeof(uint32_t)) != 0) {
        return result;
    }

    const size_t word_count = byte_size / sizeof(uint32_t);
    if (code[0] != kSpirvMagic) {
        return result;
    }

    result.stats.valid = true;
    result.stats.version_major = (code[1] >> 16) & 0xFFu;
    result.stats.version_minor = (code[1] >> 8) & 0xFFu;
    result.stats.id_bound = code[3];
    result.stats.original_words = word_count;

    // Pass 1: Analyze module metadata, FP32 types, existing decorations, and telemetry.
    std::unordered_set<uint32_t> fp32_types;
    std::unordered_set<uint32_t> already_relaxed;
    std::unordered_set<uint32_t> builtin_ids;
    std::vector<uint32_t> candidate_relax_ids;

    size_t idx = kSpirvHeaderWords;
    while (idx < word_count) {
        const uint32_t inst = code[idx];
        const uint16_t inst_words = static_cast<uint16_t>(inst >> 16);
        const uint16_t opcode = static_cast<uint16_t>(inst & 0xFFFFu);

        if (inst_words == 0 || idx + inst_words > word_count) {
            result.stats.valid = false;
            return result;
        }

        if (opcode == OpCapability && inst_words >= 2) {
            const uint32_t cap = code[idx + 1];
            if (cap == CapabilityFloat16) result.stats.uses_float16 = true;
            else if (cap == CapabilityInt8) result.stats.uses_int8 = true;
            else if (cap == CapabilityGroupNonUniform || cap == CapabilitySubgroupBallotKHR) {
                result.stats.uses_subgroup = true;
            }
        } else if (opcode == OpEntryPoint && inst_words >= 2) {
            result.stats.execution_model = code[idx + 1];
        } else if (opcode == OpTypeFloat && inst_words >= 3) {
            if (code[idx + 2] == 32) {
                fp32_types.insert(code[idx + 1]);
            }
        } else if (opcode == OpTypeVector && inst_words >= 4) {
            if (fp32_types.count(code[idx + 2]) > 0) {
                fp32_types.insert(code[idx + 1]);
            }
        } else if (opcode == OpDecorate && inst_words >= 3) {
            const uint32_t target = code[idx + 1];
            const uint32_t decoration = code[idx + 2];
            if (decoration == DecorationRelaxedPrecision) {
                already_relaxed.insert(target);
            } else if (decoration == DecorationBuiltIn) {
                builtin_ids.insert(target);
            }
        } else if (is_image_sample_opcode(opcode)) {
            ++result.stats.image_sample_ops;
        } else if (is_fp32_alu_opcode(opcode)) {
            ++result.stats.alu_fp32_ops;
            if (inst_words >= 3 && fp32_types.count(code[idx + 1]) > 0) {
                const uint32_t res_id = code[idx + 2];
                if (already_relaxed.count(res_id) == 0 && builtin_ids.count(res_id) == 0) {
                    candidate_relax_ids.push_back(res_id);
                }
            }
        } else if (opcode == OpBranch || opcode == OpBranchConditional || opcode == OpSwitch) {
            ++result.stats.branch_ops;
        } else if (opcode == OpFunctionCall) {
            ++result.stats.function_calls;
        }

        idx += inst_words;
    }

    const bool do_rewrite = config_.enable_spirv_opt && !config_.dump_spirv_stats_only;
    if (!do_rewrite) {
        result.stats.optimized_words = word_count;
        return result;
    }

    const bool do_relax_fp16 =
        config_.relax_fragment_precision &&
        result.stats.execution_model == ExecutionModelFragment &&
        !candidate_relax_ids.empty();

    // Pass 2: Emit optimized SPIR-V word stream.
    result.words.reserve(word_count + (do_relax_fp16 ? candidate_relax_ids.size() * 3 : 0));
    for (size_t h = 0; h < kSpirvHeaderWords; ++h) {
        result.words.push_back(code[h]);
    }

    bool inserted_relaxed = false;
    idx = kSpirvHeaderWords;
    while (idx < word_count) {
        const uint32_t inst = code[idx];
        const uint16_t inst_words = static_cast<uint16_t>(inst >> 16);
        const uint16_t opcode = static_cast<uint16_t>(inst & 0xFFFFu);

        if (config_.strip_nops && opcode == OpNop) {
            ++result.stats.stripped_nop_ops;
            result.stats.modified = true;
            idx += inst_words;
            continue;
        }

        if (config_.strip_debug_info && is_debug_opcode(opcode)) {
            ++result.stats.stripped_debug_ops;
            result.stats.modified = true;
            idx += inst_words;
            continue;
        }

        if (do_relax_fp16 && !inserted_relaxed && is_type_or_const_or_later_opcode(opcode)) {
            for (uint32_t target_id : candidate_relax_ids) {
                // OpDecorate <Target> RelaxedPrecision (wordCount=3, opcode=71)
                result.words.push_back((3u << 16) | OpDecorate);
                result.words.push_back(target_id);
                result.words.push_back(DecorationRelaxedPrecision);
                ++result.stats.relaxed_precision_added;
            }
            inserted_relaxed = true;
            result.stats.modified = true;
        }

        result.words.insert(result.words.end(), code + idx, code + idx + inst_words);
        idx += inst_words;
    }

    result.stats.optimized_words = result.words.size();
    if (!result.stats.modified) {
        // Avoid holding a redundant copy when nothing changed
        result.words.clear();
    }
    return result;
}

} // namespace mali_g615

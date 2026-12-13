#include <cstdint>
#include <cstdio>
#include <fstream>
#include <vector>

#include "mali_g615_wrapper/config.h"
#include "mali_g615_wrapper/spirv_optimizer.h"

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <input.spv> [output.spv] [--relax-fp16]\n", argv[0]);
        return 1;
    }

    const char* input_path = argv[1];
    const char* output_path = nullptr;
    mali_g615::WrapperConfig cfg = mali_g615::load_config();

    for (int i = 2; i < argc; ++i) {
        std::string arg(argv[i]);
        if (arg == "--relax-fp16") {
            cfg.relax_fragment_precision = true;
        } else {
            output_path = argv[i];
        }
    }

    std::ifstream in(input_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        std::fprintf(stderr, "Failed to open %s\n", input_path);
        return 1;
    }

    const std::streamsize size = in.tellg();
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    if (!in.read(reinterpret_cast<char*>(buf.data()), size)) {
        std::fprintf(stderr, "Failed to read %s\n", input_path);
        return 1;
    }

    mali_g615::SpirvOptimizer opt(cfg);
    auto res = opt.optimize(reinterpret_cast<const uint32_t*>(buf.data()), buf.size());
    if (!res.stats.valid) {
        std::fprintf(stderr, "Invalid SPIR-V module: %s\n", input_path);
        return 2;
    }

    std::printf("%s\n", res.stats.summary().c_str());

    if (output_path) {
        std::ofstream out(output_path, std::ios::binary);
        if (!out.is_open()) {
            std::fprintf(stderr, "Failed to write %s\n", output_path);
            return 1;
        }
        if (res.stats.modified && !res.words.empty()) {
            out.write(reinterpret_cast<const char*>(res.words.data()),
                      static_cast<std::streamsize>(res.words.size() * sizeof(uint32_t)));
        } else {
            out.write(reinterpret_cast<const char*>(buf.data()), size);
        }
    }

    return 0;
}

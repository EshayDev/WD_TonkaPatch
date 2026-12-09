// Dev check: builds the virtual patch1 the plugin would serve, without the
// game, and writes it out as a real archive so tools/ can compare it with the
// Python reference build.  Usage: data-check <data_win64> <out_dir> <cache>
#include <cstdio>

#include <exception>
#include <fstream>
#include <string>

#include "gamedata/archive.hpp"
#include "gamedata/virtual_patch.hpp"

namespace {
    auto slurp(const std::filesystem::path &path) -> std::string {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), {}};
    }
} // namespace

auto main(int argc, char **argv) -> int {
    if (argc != 4) {
        std::fprintf(stderr, "usage: data-check <data_win64> <out_dir> <cache>\n");
        return 2;
    }
    try {
        const std::filesystem::path root = TONKAPATCH_SOURCE_DIR;
        const auto towers = slurp(root / "data/tower_fast_travel.json");
        const auto tuning = slurp(root / "data/world_tuning.json");

        gamedata::BuildInput input;
        input.data_dir = argv[1];
        input.cache    = argv[3];
        input.features = {true, true, true, true, true, true, true, true, true, true, true, true};
        input.towers_spec = towers;
        input.tuning_spec = tuning;
        input.version     = "data-check";
        const auto patch  = gamedata::build_virtual_patch(input);

        const std::filesystem::path out = argv[2];
        std::filesystem::create_directories(out);
        std::ofstream(out / "patch1.fat", std::ios::binary)
            .write(reinterpret_cast<const char *>(patch.fat.data()),
                   static_cast<std::streamsize>(patch.fat.size()));
        auto real = gamedata::read_file(input.data_dir / "patch1.dat");
        real.resize(patch.tail_at, 0);
        real.insert(real.end(), patch.tail.begin(), patch.tail.end());
        std::ofstream(out / "patch1.dat", std::ios::binary)
            .write(reinterpret_cast<const char *>(real.data()),
                   static_cast<std::streamsize>(real.size()));
        std::printf("resources=%zu cache=%d dat_real=%llu tail_at=%llu tail=%zu fat=%zu\n",
                    patch.resources, patch.from_cache ? 1 : 0,
                    static_cast<unsigned long long>(patch.dat_real),
                    static_cast<unsigned long long>(patch.tail_at), patch.tail.size(),
                    patch.fat.size());
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}

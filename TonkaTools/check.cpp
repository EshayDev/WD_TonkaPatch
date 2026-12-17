// Exercise the loader against synthetic FAT8 archives in the test output tree.
#include <Windows.h>
#include <cstdint>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
constexpr DWORD key = 0x12345678;

void archive(const fs::path &dir, const char *name, char payload) {
    const DWORD fat[] {0x46415433, 8, 0x00320504, 1, key, 8, 1, 0, 0};
    std::ofstream(dir / (std::string(name) + ".fat"), std::ios::binary)
        .write(reinterpret_cast<const char *>(fat), sizeof fat);
    std::ofstream(dir / (std::string(name) + ".dat"), std::ios::binary).put(payload);
}

bool read_at(const fs::path &file, LONGLONG pos, void *out, DWORD length) {
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER offset {};
    offset.QuadPart = pos;
    DWORD read {};
    bool ok = SetFilePointerEx(h, offset, nullptr, FILE_BEGIN) &&
              ReadFile(h, out, length, &read, nullptr) && read == length;
    CloseHandle(h);
    return ok;
}

int wmain(int argc, wchar_t **argv) {
    if (argc != 2) return 1;
    const auto bin = fs::absolute(argv[0]).parent_path();
    const auto data = bin.parent_path() / "data_win64";
    const auto mods = data / "TonkaTools";
    fs::create_directories(mods / "second");
    archive(data, "patch", 'P');
    archive(data, "patch1", 'S');
    archive(mods, "first", 'A');
    archive(mods / "second", "second", 'B');
    archive(mods, "disabled", 'C');
    const auto plugin = bin / "WD_TonkaTools.asi";
    fs::copy_file(argv[1], plugin, fs::copy_options::overwrite_existing);
    std::ofstream(bin / "WD_TonkaTools.ini")
        << "[Logging]\nEnabled=true\n[Loader]\nAutoLoad=true\nSyncDLCEntities=false\n"
           "[Disabled]\nEnabled=false\n[Second]\nEnabled=true\n[First]\nEnabled=true\n";
    auto init = reinterpret_cast<void (*)()>(GetProcAddress(LoadLibraryW(plugin.c_str()), "InitializeASI"));
    if (!init) return 2;
    init();
    DWORD stock {}, entry[4] {};
    if (!read_at(data / "patch1.fat", 16, &stock, sizeof stock) || stock == key) return 3;
    if (!read_at(data / "patch.fat", 16, entry, sizeof entry) || entry[0] != key) return 4;
    char value {};
    const auto offset = (LONGLONG(entry[3]) << 3) | (entry[2] >> 29);
    if (!read_at(data / "patch.dat", offset, &value, 1) || value != 'B') return 5;
    return 0;
}

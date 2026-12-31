#include "bedrock_lod/seed_probe.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_set>

#include <fcntl.h>
#include <unistd.h>

namespace bedrock_lod::seedprobe {
namespace {

// The kernel refuses to copy from an unmapped address into a pipe, which makes any read safe.
struct Memory {
    int fd[2]{-1, -1};
    Memory() {
        if (::pipe(fd) != 0) fd[0] = fd[1] = -1;
    }
    ~Memory() {
        if (fd[0] >= 0) ::close(fd[0]), ::close(fd[1]);
    }
    // Reads as much as is mapped, returns the number of bytes.
    size_t read(uintptr_t address, void* out, size_t size) const {
        if (fd[0] < 0) return 0;
        size_t done = 0;
        while (done < size) {
            const size_t step = std::min<size_t>(size - done, 0x1000 - ((address + done) & 0xFFF));
            const ssize_t n = ::write(fd[1], reinterpret_cast<const void*>(address + done), step);
            if (n <= 0 || ::read(fd[0], static_cast<char*>(out) + done, static_cast<size_t>(n)) != n) break;
            done += static_cast<size_t>(n);
        }
        return done;
    }
    template <typename T>
    bool get(uintptr_t address, T& out) const {
        return read(address, &out, sizeof(T)) == sizeof(T);
    }
};

// Android tags the top byte of heap pointers.
uintptr_t untag(uint64_t value) { return static_cast<uintptr_t>(value & 0x00FFFFFFFFFFFFFFull); }
bool looksLikePointer(uintptr_t p) { return p > 0x10000 && p < 0x0001000000000000ull && (p & 7) == 0; }

std::string typeName(const Memory& memory, uintptr_t vtable) {
    uint64_t info = 0, name = 0;
    if (!memory.get(vtable - 8, info) || !memory.get(untag(info) + 8, name)) return {};
    char text[128]{};
    const size_t n = memory.read(untag(name), text, sizeof(text) - 1);
    const std::string out(text, strnlen(text, n));
    for (char c : out) {
        if (c < 0x20 || c > 0x7E) return {};
    }
    return out;
}

// C++ type of the object at `object`, if its vtable is in the game.
std::string objectType(const Memory& memory, uintptr_t object, const Image& image) {
    uint64_t vtable = 0;
    if (!memory.get(object, vtable) || !image.contains(untag(vtable))) return {};
    return typeName(memory, untag(vtable));
}

// Breadth-first over everything reachable in `depth` pointers. `visit` gets each block of words.
template <typename Visit>
void walk(const Memory& memory, uintptr_t root, bool fromLevel, size_t depth, size_t maxBlocks, Visit&& visit) {
    if (!root) return;
    std::deque<std::pair<uintptr_t, std::vector<uint32_t>>> queue{{untag(root), {}}};
    std::unordered_set<uintptr_t> seen{untag(root)};
    std::vector<uint64_t> block;
    for (size_t visited = 0; !queue.empty() && visited < maxBlocks; ++visited) {
        const auto [address, offsets] = std::move(queue.front());
        queue.pop_front();
        block.assign((offsets.empty() ? 0x3000 : 0x1000) / 8, 0);
        const size_t words = memory.read(address, block.data(), block.size() * 8) / 8;
        for (size_t i = 0; i < words; ++i) {
            Path path{fromLevel, offsets};
            path.offsets.push_back(static_cast<uint32_t>(i * 8));
            if (!visit(block.data(), words, i, path)) {
                std::fill(block.begin(), block.end(), 0);  // leave no copy of the value behind
                return;
            }
            const uintptr_t next = untag(block[i]);
            if (offsets.size() < depth && looksLikePointer(next) && seen.insert(next).second) {
                queue.emplace_back(next, std::move(path.offsets));
            }
        }
        std::fill(block.begin(), block.end(), 0);
    }
}

bool follow(const Memory& memory, uintptr_t player, uintptr_t level, const Path& path, uintptr_t& out) {
    uintptr_t address = untag(path.fromLevel ? level : player);
    if (!address || path.offsets.empty()) return false;
    for (size_t i = 0; i + 1 < path.offsets.size(); ++i) {
        uint64_t next = 0;
        if (!memory.get(address + path.offsets[i], next) || !looksLikePointer(untag(next))) return false;
        address = untag(next);
    }
    out = address + path.offsets.back();
    return true;
}

// libc++ std::string: short ones are inline (low bit of the first byte clear), long ones point out.
std::optional<std::string> textAt(const Memory& memory, uintptr_t address) {
    uint8_t raw[24]{};
    if (memory.read(address, raw, sizeof(raw)) != sizeof(raw)) return std::nullopt;
    std::string out;
    if ((raw[0] & 1) == 0) {
        const size_t size = raw[0] >> 1;
        if (size == 0 || size > 22) return std::nullopt;
        out.assign(reinterpret_cast<const char*>(raw + 1), size);
    } else {
        uint64_t size = 0, data = 0;
        std::memcpy(&size, raw + 8, 8);
        std::memcpy(&data, raw + 16, 8);
        if (size == 0 || size > 128) return std::nullopt;
        out.resize(size);
        if (memory.read(untag(data), out.data(), size) != size) return std::nullopt;
    }
    for (unsigned char c : out) {
        if (c < 0x20) return std::nullopt;
    }
    return out;
}

// The value of a getter that only loads and returns (ARM64), run without calling it.
bool evaluateGetter(const Memory& memory, const Image& image, uintptr_t function, uintptr_t object, uint64_t& out) {
    uint64_t reg[32]{};
    uint32_t known = 1;
    reg[0] = object;
    int loads = 0;
    for (int step = 0; step < 24; ++step, function += 4) {
        uint32_t op = 0;
        if (!image.isCode(function) || !memory.get(function, op)) return false;
        const uint32_t rd = op & 31, rn = (op >> 5) & 31, rm = (op >> 16) & 31;
        if (op == 0xD65F03C0u) {  // ret
            out = reg[0];
            return loads > 0;
        }
        if ((op & 0xFC000000u) == 0x14000000u) {  // b
            int64_t jump = op & 0x03FFFFFFu;
            if (jump & (1 << 25)) jump -= 1 << 26;
            function = static_cast<uintptr_t>(static_cast<int64_t>(function) + jump * 4) - 4;
        } else if ((op & 0xFFC00000u) == 0xF9400000u) {  // ldr x, [x, #imm]
            if (!(known & (1u << rn)) || !memory.get(untag(reg[rn]) + ((op >> 10) & 0xFFF) * 8, reg[rd])) return false;
            known |= 1u << rd;
            ++loads;
        } else if ((op & 0xFF800000u) == 0x91000000u) {  // add x, x, #imm
            if (!(known & (1u << rn))) return false;
            reg[rd] = reg[rn] + (static_cast<uint64_t>((op >> 10) & 0xFFF) << (((op >> 22) & 1) ? 12 : 0));
            known |= 1u << rd;
        } else if ((op & 0xFFE0FFE0u) == 0xAA0003E0u) {  // mov x, x
            if (!(known & (1u << rm))) return false;
            reg[rd] = reg[rm];
            known |= 1u << rd;
        } else if (op != 0xD503201Fu && (op & 0xFFFFFF3Fu) != 0xD503241Fu) {  // nop, bti
            return false;
        }
    }
    return false;
}

// Zero, flags, timestamps and pointers are not a seed.
bool plausibleSeed(const Memory& memory, uint64_t raw) {
    const auto value = static_cast<int64_t>(raw);
    if (value >= -0xFFFF && value <= 0xFFFF) return false;
    if (value >= 1577836800LL && value <= 2200000000LL) return false;
    uint64_t probe = 0;
    return !(looksLikePointer(untag(raw) & ~uintptr_t{7}) && memory.get(untag(raw) & ~uintptr_t{7}, probe));
}

} // namespace

bool Image::contains(uintptr_t p) const noexcept {
    for (const auto& [a, b] : all) {
        if (p >= a && p < b) return true;
    }
    return false;
}

bool Image::isCode(uintptr_t p) const noexcept {
    for (const auto& [a, b] : code) {
        if (p >= a && p < b) return true;
    }
    return false;
}

Image Image::game() {
    Image image;
    std::ifstream maps("/proc/self/maps");
    for (std::string line; std::getline(maps, line);) {
        if (line.find("libminecraftpe.so") == std::string::npos) continue;
        unsigned long long a = 0, b = 0;
        char perms[5]{};
        if (std::sscanf(line.c_str(), "%llx-%llx %4s", &a, &b, perms) != 3) continue;
        image.all.emplace_back(a, b);
        if (std::strchr(perms, 'x')) image.code.emplace_back(a, b);
    }
    return image;
}

uintptr_t findLevel(uintptr_t player, const Image& image, std::string* name) {
    Memory memory;
    std::vector<uint64_t> block(0x800 / 8, 0);
    const size_t words = memory.read(untag(player), block.data(), block.size() * 8) / 8;
    for (size_t i = 1; i < words; ++i) {
        const uintptr_t candidate = untag(block[i]);
        if (!looksLikePointer(candidate)) continue;
        const std::string type = objectType(memory, candidate, image);
        if (type.find("Level") == std::string::npos) continue;
        bool other = false;
        for (const char* not_ : {"Chunk", "Data", "Storage", "Settings", "Listener", "Sound", "Event", "Renderer"}) {
            other = other || type.find(not_) != std::string::npos;
        }
        if (other) continue;
        if (name) *name = type;
        return candidate;
    }
    return 0;
}

std::vector<Path> find(uintptr_t player, uintptr_t level, int64_t seed, size_t maxPaths) {
    std::vector<Path> found;
    Memory memory;
    const auto match = [&](const uint64_t* block, size_t, size_t i, const Path& path) {
        if (static_cast<int64_t>(block[i]) == seed) found.push_back(path);
        return found.size() < maxPaths;
    };
    walk(memory, level, true, 3, 40000, match);
    if (found.size() < maxPaths) walk(memory, player, false, 2, 30000, match);
    // Drop paths through passing copies of the number.
    std::erase_if(found, [&](const Path& path) {
        uintptr_t address = 0;
        int64_t value = 0;
        return !follow(memory, player, level, path, address) || !memory.get(address, value) || value != seed;
    });
    return found;
}

std::vector<Path> findText(uintptr_t player, uintptr_t level, const std::string& text, size_t maxPaths) {
    std::vector<Path> found;
    if (text.empty() || text.size() > 128) return found;
    Memory memory;
    const auto match = [&](const uint64_t* block, size_t words, size_t i, const Path& path) {
        if (i + 2 >= words) return true;
        uint8_t raw[24];
        std::memcpy(raw, block + i, sizeof(raw));
        bool same = false;
        if ((raw[0] & 1) == 0) {
            same = text.size() <= 22 && (raw[0] >> 1) == text.size() &&
                   std::memcmp(raw + 1, text.data(), text.size()) == 0;
        } else if (block[i + 1] == text.size()) {
            std::string other(text.size(), '\0');
            same = memory.read(untag(block[i + 2]), other.data(), other.size()) == other.size() && other == text;
        }
        if (same) found.push_back(path);
        return found.size() < maxPaths;
    };
    walk(memory, level, true, 3, 40000, match);
    if (found.size() < maxPaths) walk(memory, player, false, 2, 30000, match);
    return found;
}

std::optional<int64_t> read(uintptr_t player, uintptr_t level, const std::vector<Path>& paths) {
    Memory memory;
    std::map<int64_t, size_t> votes;
    size_t total = 0;
    for (const Path& path : paths) {
        uintptr_t address = 0;
        int64_t value = 0;
        if (!follow(memory, player, level, path, address) || !memory.get(address, value)) continue;
        // Small numbers are counters and flags, not a randomly chosen seed.
        if (value != -1 && (value > 0xFFFF || value < -0xFFFF)) ++votes[value], ++total;
    }
    std::optional<int64_t> best;
    size_t count = 0;
    for (const auto& [value, n] : votes) {
        if (n > count) best = value, count = n;
    }
    // Half of the paths that give a number have to agree.
    if (count == 0 || count * 2 < total) return std::nullopt;
    return best;
}

std::optional<std::string> readText(uintptr_t player, uintptr_t level, const std::vector<Path>& paths) {
    Memory memory;
    std::map<std::string, size_t> votes;
    for (const Path& path : paths) {
        uintptr_t address = 0;
        if (!follow(memory, player, level, path, address)) continue;
        if (const auto text = textAt(memory, address)) ++votes[*text];
    }
    std::optional<std::string> best;
    size_t count = 0;
    for (const auto& [value, n] : votes) {
        if (n > count) best = value, count = n;
    }
    return best;
}

std::optional<int64_t> guess(uintptr_t level, const Image& image) {
    Memory memory;
    std::map<int64_t, size_t> votes;
    const auto consider = [&](uint64_t raw) {
        if (plausibleSeed(memory, raw)) ++votes[static_cast<int64_t>(raw)];
    };
    const auto getters = [&](uintptr_t object, size_t slots) {
        uint64_t vtable = 0;
        if (!memory.get(object, vtable) || !image.contains(untag(vtable))) return;
        for (size_t s = 2; s < slots; ++s) {
            uint64_t function = 0, value = 0;
            if (!memory.get(untag(vtable) + s * 8, function)) break;
            if (evaluateGetter(memory, image, untag(function), object, value)) consider(value);
        }
    };
    if (!level) return std::nullopt;
    getters(untag(level), 96);
    std::vector<uint64_t> block(0xD00 / 8, 0);
    const size_t words = memory.read(untag(level), block.data(), block.size() * 8) / 8;
    std::unordered_set<uintptr_t> seen;
    for (size_t i = 1; i < words; ++i) {
        const uintptr_t child = untag(block[i]);
        if (!looksLikePointer(child) || !seen.insert(child).second) continue;
        const std::string type = objectType(memory, child, image);
        if (type.find("LevelData") == std::string::npos && type.find("LevelSettings") == std::string::npos) continue;
        getters(child, 64);
        std::vector<uint64_t> data(0x300 / 8, 0);
        const size_t n = memory.read(child, data.data(), data.size() * 8) / 8;
        for (size_t k = 1; k < n; ++k) consider(data[k]);
    }
    int64_t best = 0;
    size_t count = 0;
    for (const auto& [value, n] : votes) {
        if (n > count) best = value, count = n;
    }
    // A single small number is too likely to be something else.
    if (count == 0 || (count < 2 && best < 1000000 && best > -1000000)) return std::nullopt;
    return best;
}

bool save(const std::string& file, const std::vector<Path>& paths) {
    std::ofstream out(file, std::ios::trunc);
    for (const Path& path : paths) {
        out << (path.fromLevel ? 'L' : 'P');
        for (uint32_t offset : path.offsets) out << ' ' << offset;
        out << '\n';
    }
    return static_cast<bool>(out);
}

std::vector<Path> load(const std::string& file) {
    std::vector<Path> paths;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        std::istringstream words(line);
        char root = 0;
        if (!(words >> root) || (root != 'L' && root != 'P')) continue;
        Path path{root == 'L', {}};
        for (uint32_t offset; words >> offset;) path.offsets.push_back(offset);
        if (!path.offsets.empty() && path.offsets.size() <= 4) paths.push_back(std::move(path));
    }
    return paths;
}

} // namespace bedrock_lod::seedprobe

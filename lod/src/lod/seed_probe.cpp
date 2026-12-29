#include "bedrock_lod/seed_probe.hpp"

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

struct Memory {
    int fd = ::open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    ~Memory() {
        if (fd >= 0) ::close(fd);
    }
    // Reads as much as is mapped, returns the number of bytes.
    size_t read(uintptr_t address, void* out, size_t size) const {
        if (fd < 0) return 0;
        size_t done = 0;
        while (done < size) {
            const size_t step = std::min<size_t>(size - done, 0x1000 - ((address + done) & 0xFFF));
            const ssize_t n = ::pread(fd, static_cast<char*>(out) + done, step, static_cast<off_t>(address + done));
            if (n <= 0) break;
            done += static_cast<size_t>(n);
        }
        return done;
    }
};

// Android tags the top byte of heap pointers.
uintptr_t untag(uint64_t value) { return static_cast<uintptr_t>(value & 0x00FFFFFFFFFFFFFFull); }
bool looksLikePointer(uintptr_t p) { return p > 0x10000 && p < 0x0001000000000000ull && (p & 7) == 0; }

} // namespace

std::vector<Path> find(uintptr_t root, int64_t seed, size_t maxPaths) {
    std::vector<Path> found;
    Memory memory;
    struct Node {
        uintptr_t address;
        Path path;
    };
    std::deque<Node> queue{{untag(root), {}}};
    std::unordered_set<uintptr_t> seen{untag(root)};
    // Player, then what it points to (the level), then what that points to (level data).
    std::vector<uint64_t> block;
    size_t visited = 0;
    while (!queue.empty() && found.size() < maxPaths && visited < 30000) {
        const Node node = std::move(queue.front());
        queue.pop_front();
        ++visited;
        const size_t depth = node.path.size();
        block.assign((depth == 1 ? 0x3000 : 0x1000) / 8, 0);
        const size_t words = memory.read(node.address, block.data(), block.size() * 8) / 8;
        for (size_t i = 0; i < words && found.size() < maxPaths; ++i) {
            Path path = node.path;
            path.push_back(static_cast<uint32_t>(i * 8));
            if (static_cast<int64_t>(block[i]) == seed) {
                found.push_back(std::move(path));
                continue;
            }
            const uintptr_t next = untag(block[i]);
            if (depth < 2 && looksLikePointer(next) && seen.insert(next).second) {
                queue.push_back({next, std::move(path)});
            }
        }
    }
    return found;
}

std::optional<int64_t> read(uintptr_t root, const std::vector<Path>& paths) {
    Memory memory;
    std::map<int64_t, size_t> votes;
    size_t readable = 0;
    for (const Path& path : paths) {
        if (path.empty()) continue;
        uintptr_t address = untag(root);
        bool ok = true;
        for (size_t i = 0; ok && i + 1 < path.size(); ++i) {
            uint64_t next = 0;
            ok = memory.read(address + path[i], &next, 8) == 8 && looksLikePointer(untag(next));
            address = untag(next);
        }
        int64_t value = 0;
        if (!ok || memory.read(address + path.back(), &value, 8) != 8) continue;
        ++readable;
        // Small numbers are counters and flags, not a randomly chosen seed.
        if (value != -1 && (value > 0xFFFF || value < -0xFFFF)) ++votes[value];
    }
    std::optional<int64_t> best;
    size_t count = 0;
    for (const auto& [value, n] : votes) {
        if (n > count) best = value, count = n;
    }
    // Half of the paths that still resolve have to agree.
    if (count == 0 || count * 2 < readable) return std::nullopt;
    return best;
}

bool save(const std::string& file, const std::vector<Path>& paths) {
    std::ofstream out(file, std::ios::trunc);
    for (const Path& path : paths) {
        for (uint32_t offset : path) out << offset << ' ';
        out << '\n';
    }
    return static_cast<bool>(out);
}

std::vector<Path> load(const std::string& file) {
    std::vector<Path> paths;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        std::istringstream words(line);
        Path path;
        for (uint32_t offset; words >> offset;) path.push_back(offset);
        if (!path.empty() && path.size() <= 3) paths.push_back(std::move(path));
    }
    return paths;
}

} // namespace bedrock_lod::seedprobe

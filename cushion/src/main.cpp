// Fast Cushion: clears the client's GameMode action timer before every entity
// interaction and logs each one, so the sit delay can be measured.
// Offsets are for libminecraftpe.so 1.26.70.03 arm64 (checked by GNU build id);
// they come from github.com/rahafburghli-wq/Fast-break-place.
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <link.h>
#include <string>

namespace {

constexpr std::uintptr_t kSurvivalStartDestroy = 0x0f9a0b34;  // vtable slot 2
constexpr std::uintptr_t kSurvivalStartBuild   = 0x0f9a0cdc;  // vtable slot 6
constexpr std::size_t    kInteractSlot         = 14;          // GameMode::interact
constexpr std::size_t    kLastBuildTime        = 0x88;
constexpr std::array<std::uint8_t, 20> kBuildId{0xc4, 0x9c, 0xfa, 0x3e, 0x05, 0x86, 0x91, 0x04, 0xc8, 0x91,
                                                0x54, 0x06, 0xb8, 0x86, 0x59, 0x45, 0xb9, 0xd9, 0xc8, 0xa7};

struct Segment { std::uintptr_t begin, end; bool exec; };
struct Image {
    std::uintptr_t base{0};
    Segment        seg[16]{};
    int            count{0};
    bool           idOk{false};
};

int findImage(dl_phdr_info* info, std::size_t, void* opaque) {
    if (!info->dlpi_name || !std::strstr(info->dlpi_name, "libminecraftpe.so")) return 0;
    auto& im = *static_cast<Image*>(opaque);
    im.base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        const std::uintptr_t a = im.base + ph.p_vaddr;
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_R) && im.count < 16) {
            im.seg[im.count++] = {a, a + ph.p_memsz, (ph.p_flags & PF_X) != 0};
        } else if (ph.p_type == PT_NOTE) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(a);
            const auto* end = p + ph.p_memsz;
            while (p + sizeof(ElfW(Nhdr)) <= end) {
                ElfW(Nhdr) h;
                std::memcpy(&h, p, sizeof(h));
                const auto* name = p + sizeof(h);
                const auto* desc = name + ((h.n_namesz + 3u) & ~3u);
                const auto* next = desc + ((h.n_descsz + 3u) & ~3u);
                if (next > end) break;
                if (h.n_type == NT_GNU_BUILD_ID && h.n_descsz == kBuildId.size()) {
                    im.idOk = std::memcmp(desc, kBuildId.data(), kBuildId.size()) == 0;
                }
                p = next;
            }
        }
    }
    return 1;
}

bool inText(const Image& im, std::uintptr_t a) {
    for (int i = 0; i < im.count; ++i)
        if (im.seg[i].exec && a >= im.seg[i].begin && a < im.seg[i].end) return true;
    return false;
}

// Finds SurvivalMode's vtable by its two known entries and returns interact().
std::uintptr_t findInteract(const Image& im) {
    for (int i = 0; i < im.count; ++i) {
        if (im.seg[i].exec) continue;
        for (std::uintptr_t a = (im.seg[i].begin + 7) & ~std::uintptr_t{7}; a + 8 <= im.seg[i].end; a += 8) {
            if (*reinterpret_cast<const std::uintptr_t*>(a) != im.base + kSurvivalStartBuild) continue;
            const auto* table = reinterpret_cast<const std::uintptr_t*>(a) - 6;
            if (reinterpret_cast<std::uintptr_t>(table) < im.seg[i].begin) continue;
            if (table[2] != im.base + kSurvivalStartDestroy) continue;
            if (reinterpret_cast<std::uintptr_t>(table + kInteractSlot + 1) > im.seg[i].end) continue;
            if (inText(im, table[kInteractSlot])) return table[kInteractSlot];
        }
    }
    return 0;
}

using InteractFn = std::uint64_t (*)(void*, void*, void*, void*);
InteractFn              gOriginal = nullptr;
pl::memory::HookHandle  gHook;
std::atomic_bool        gEnabled{true};
std::string             gLogPath;

void note(const char* text) {
    if (std::FILE* f = std::fopen(gLogPath.c_str(), "a")) {
        std::fprintf(f, "%s\n", text);
        std::fclose(f);
    }
}

std::uint64_t interactDetour(void* gameMode, void* actor, void* location, void* extra) {
    if (gEnabled.load(std::memory_order_relaxed) && gameMode) {
        const std::uint64_t zero = 0;
        std::memcpy(static_cast<char*>(gameMode) + kLastBuildTime, &zero, sizeof(zero));
    }
    const std::uint64_t result = gOriginal(gameMode, actor, location, extra);

    static std::chrono::steady_clock::time_point last{};
    static int lines = 0;
    const auto now = std::chrono::steady_clock::now();
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
    last = now;
    if (lines < 600) {
        ++lines;
        char text[160];
        std::snprintf(text, sizeof(text), "interact gap=%lldms result=0x%llx target=%p mod=%d",
                      ms > 100000 ? -1 : ms, static_cast<unsigned long long>(result), actor, gEnabled.load() ? 1 : 0);
        note(text);
    }
    return result;
}

class FastCushion {
public:
    static FastCushion& instance() {
        static FastCushion mod;
        return mod;
    }

    bool load() {
        auto* self = pl::mod::NativeMod::current();
        if (!self) return false;
        std::error_code ec;
        std::filesystem::create_directories(self->getDataDir(), ec);
        gLogPath = (self->getDataDir() / "cushion.log").string();
        if (std::FILE* f = std::fopen(gLogPath.c_str(), "w")) {
            std::fputs("=== Fast Cushion 0.1.0 ===\n", f);
            std::fclose(f);
        }
        pl::modmenu::ModuleBuilder("fast_cushion", "Fast Cushion")
            .modId(self->getId())
            .description("Test build: shortens the cushion sit delay and logs each tap.")
            .defaultEnabled(true)
            .onToggle([](std::string_view, bool on) {
                gEnabled = on;
                note(on ? "-- mod on" : "-- mod off");
            })
            .registerModule();
        return true;
    }

    bool enable() {
        Image im;
        dl_iterate_phdr(findImage, &im);
        if (!im.base || !im.idOk) {
            note("unsupported game version: needs 1.26.70.03 arm64. Nothing was changed.");
            return true;
        }
        const std::uintptr_t target = findInteract(im);
        if (!target) {
            note("GameMode::interact not found. Nothing was changed.");
            return true;
        }
        void* original = nullptr;
        pl::memory::HookHandle hook(reinterpret_cast<void*>(target), reinterpret_cast<void*>(interactDetour),
                                    &original);
        if (!hook.installed()) {
            note("hook failed");
            return true;
        }
        gOriginal = reinterpret_cast<InteractFn>(original);
        gHook = std::move(hook);
        char text[96];
        std::snprintf(text, sizeof(text), "ready: interact at +0x%llx", static_cast<unsigned long long>(target - im.base));
        note(text);
        return true;
    }

    bool disable() {
        gHook.reset();
        return true;
    }

    bool unload() { return true; }
};

}  // namespace

PL_REGISTER_MOD(FastCushion, FastCushion::instance());

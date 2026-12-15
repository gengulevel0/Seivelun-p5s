#pragma once

#include <atomic>
#include <cstdint>

namespace p5s::mods {

struct RdbLoaderStats {
    bool rdbHookActive = false;
    bool createFileHookActive = false;
    uint64_t rdbRedirectHits = 0;
};

class RdbLooseLoader {
public:
    static RdbLooseLoader& Get();

    bool Initialize();
    void Shutdown();

    RdbLoaderStats GetStats() const;

private:
    RdbLooseLoader() = default;

    void* m_rdbOpenTarget = nullptr;
    void* m_createFileWTarget = nullptr;
    bool m_initialized = false;

    std::atomic<uint64_t> m_redirectHits{0};
};

} // namespace p5s::mods

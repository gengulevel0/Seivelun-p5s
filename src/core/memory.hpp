#pragma once

#include <windows.h>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace p5s::core {

struct ModuleInfo {
    HMODULE handle = nullptr;
    uintptr_t base = 0;
    size_t size = 0;
    uint32_t timeDateStamp = 0;
    uint32_t checkSum = 0;
    std::string moduleName;
};

struct SectionInfo {
    std::string name;
    uintptr_t start = 0;
    size_t size = 0;
    uint32_t characteristics = 0;
};

class ScopedMemoryPatch {
public:
    ScopedMemoryPatch() = default;
    ~ScopedMemoryPatch();

    ScopedMemoryPatch(const ScopedMemoryPatch&) = delete;
    ScopedMemoryPatch& operator=(const ScopedMemoryPatch&) = delete;

    ScopedMemoryPatch(ScopedMemoryPatch&& other) noexcept;
    ScopedMemoryPatch& operator=(ScopedMemoryPatch&& other) noexcept;

    bool Apply(
        std::string name,
        uintptr_t address,
        const std::vector<uint8_t>& expectedOriginal,
        const std::vector<uint8_t>& patchBytes
    );

    bool Revert();
    bool IsApplied() const { return m_applied; }
    const std::string& Name() const { return m_name; }
    uintptr_t Address() const { return m_address; }

private:
    std::string m_name;
    uintptr_t m_address = 0;
    std::vector<uint8_t> m_original;
    bool m_applied = false;
};

namespace memory {

std::optional<ModuleInfo> GetMainModuleInfo();
std::vector<SectionInfo> GetModuleSections(HMODULE module);

// Pattern format: "48 8B 05 ? ? ? ? F3 0F 10" ('?' or '??' = wildcard)
std::vector<uintptr_t> PatternScan(uintptr_t start, size_t size, std::string_view pattern, size_t maxResults = 16);

// Scan readable sections for an exact 32-bit float (useful for diagnostic discovery of 60.0f / 1/60.0f)
std::vector<uintptr_t> ScanFloatValue(uintptr_t start, size_t size, float value, float epsilon = 1e-6f, size_t maxResults = 32);

bool SafeWriteBytes(uintptr_t address, const uint8_t* data, size_t length);
bool SafeReadBytes(uintptr_t address, uint8_t* outBuffer, size_t length);

} // namespace memory

} // namespace p5s::core

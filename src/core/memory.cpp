#include "core/memory.hpp"
#include "core/logger.hpp"

#include <psapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

namespace p5s::core {

ScopedMemoryPatch::~ScopedMemoryPatch() {
    Revert();
}

ScopedMemoryPatch::ScopedMemoryPatch(ScopedMemoryPatch&& other) noexcept
    : m_name(std::move(other.m_name)),
      m_address(other.m_address),
      m_original(std::move(other.m_original)),
      m_applied(other.m_applied) {
    other.m_applied = false;
    other.m_address = 0;
}

ScopedMemoryPatch& ScopedMemoryPatch::operator=(ScopedMemoryPatch&& other) noexcept {
    if (this != &other) {
        Revert();
        m_name = std::move(other.m_name);
        m_address = other.m_address;
        m_original = std::move(other.m_original);
        m_applied = other.m_applied;
        other.m_applied = false;
        other.m_address = 0;
    }
    return *this;
}

bool ScopedMemoryPatch::Apply(
    std::string name,
    uintptr_t address,
    const std::vector<uint8_t>& expectedOriginal,
    const std::vector<uint8_t>& patchBytes) {
    if (m_applied) {
        Revert();
    }
    if (address == 0 || patchBytes.empty()) {
        return false;
    }

    std::vector<uint8_t> current(patchBytes.size());
    if (!memory::SafeReadBytes(address, current.data(), current.size())) {
        LogError("[Patch:%s] Failed to read memory at 0x%llX", name.c_str(), static_cast<unsigned long long>(address));
        return false;
    }

    if (!expectedOriginal.empty()) {
        if (expectedOriginal.size() != current.size() ||
            std::memcmp(current.data(), expectedOriginal.data(), current.size()) != 0) {
            LogWarn("[Patch:%s] Original bytes mismatch at 0x%llX - skipping for safety", name.c_str(), static_cast<unsigned long long>(address));
            return false;
        }
    }

    if (!memory::SafeWriteBytes(address, patchBytes.data(), patchBytes.size())) {
        LogError("[Patch:%s] Failed to write patch bytes at 0x%llX", name.c_str(), static_cast<unsigned long long>(address));
        return false;
    }

    m_name = std::move(name);
    m_address = address;
    m_original = std::move(current);
    m_applied = true;
    LogInfo("[Patch:%s] Applied %zu bytes at 0x%llX", m_name.c_str(), patchBytes.size(), static_cast<unsigned long long>(address));
    return true;
}

bool ScopedMemoryPatch::Revert() {
    if (!m_applied || m_address == 0 || m_original.empty()) {
        return false;
    }
    const bool ok = memory::SafeWriteBytes(m_address, m_original.data(), m_original.size());
    if (ok) {
        LogInfo("[Patch:%s] Reverted at 0x%llX", m_name.c_str(), static_cast<unsigned long long>(m_address));
    }
    m_applied = false;
    return ok;
}

namespace memory {

std::optional<ModuleInfo> GetMainModuleInfo() {
    HMODULE hMod = GetModuleHandleW(nullptr);
    if (!hMod) {
        return std::nullopt;
    }

    MODULEINFO mi = {};
    if (!GetModuleInformation(GetCurrentProcess(), hMod, &mi, sizeof(mi))) {
        return std::nullopt;
    }

    ModuleInfo info;
    info.handle = hMod;
    info.base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
    info.size = static_cast<size_t>(mi.SizeOfImage);

    char nameBuf[MAX_PATH] = {};
    if (GetModuleBaseNameA(GetCurrentProcess(), hMod, nameBuf, MAX_PATH) > 0) {
        info.moduleName = nameBuf;
    }

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(info.base);
    if (dos && dos->e_magic == IMAGE_DOS_SIGNATURE) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(info.base + dos->e_lfanew);
        if (nt && nt->Signature == IMAGE_NT_SIGNATURE) {
            info.timeDateStamp = nt->FileHeader.TimeDateStamp;
            info.checkSum = nt->OptionalHeader.CheckSum;
        }
    }

    return info;
}

std::vector<SectionInfo> GetModuleSections(HMODULE module) {
    std::vector<SectionInfo> sections;
    if (!module) {
        return sections;
    }

    const auto base = reinterpret_cast<uintptr_t>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return sections;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return sections;
    }

    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        SectionInfo s;
        char nameBuf[9] = {};
        std::memcpy(nameBuf, sec->Name, 8);
        s.name = nameBuf;
        s.start = base + sec->VirtualAddress;
        s.size = sec->Misc.VirtualSize;
        s.characteristics = sec->Characteristics;
        sections.push_back(std::move(s));
    }

    return sections;
}

std::vector<uintptr_t> PatternScan(uintptr_t start, size_t size, std::string_view pattern, size_t maxResults) {
    std::vector<int> bytes;
    std::istringstream iss{std::string(pattern)};
    std::string tok;
    while (iss >> tok) {
        if (tok == "?" || tok == "??") {
            bytes.push_back(-1);
        } else {
            try {
                bytes.push_back(static_cast<int>(std::stoul(tok, nullptr, 16)));
            } catch (...) {
                return {};
            }
        }
    }

    std::vector<uintptr_t> results;
    if (bytes.empty() || size < bytes.size()) {
        return results;
    }

    const auto* data = reinterpret_cast<const uint8_t*>(start);
    const size_t patLen = bytes.size();
    const size_t scanEnd = size - patLen;

    MEMORY_BASIC_INFORMATION mbi = {};
    size_t offset = 0;
    while (offset <= scanEnd && results.size() < maxResults) {
        if (VirtualQuery(data + offset, &mbi, sizeof(mbi)) == 0) {
            break;
        }

        const uintptr_t regionStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regionEnd = regionStart + mbi.RegionSize;
        const size_t nextOffset = (regionEnd > start) ? static_cast<size_t>(regionEnd - start) : (offset + 4096);

        const bool readable = (mbi.State == MEM_COMMIT) &&
                              ((mbi.Protect & PAGE_GUARD) == 0) &&
                              ((mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0);

        if (readable) {
            const size_t limit = std::min(scanEnd, nextOffset > patLen ? nextOffset - patLen : 0);
            for (size_t i = offset; i <= limit; ++i) {
                bool matched = true;
                for (size_t j = 0; j < patLen; ++j) {
                    if (bytes[j] != -1 && data[i + j] != static_cast<uint8_t>(bytes[j])) {
                        matched = false;
                        break;
                    }
                }
                if (matched) {
                    results.push_back(start + i);
                    if (results.size() >= maxResults) {
                        break;
                    }
                }
            }
        }

        offset = nextOffset;
    }

    return results;
}

std::vector<uintptr_t> ScanFloatValue(uintptr_t start, size_t size, float value, float epsilon, size_t maxResults) {
    std::vector<uintptr_t> results;
    if (size < sizeof(float)) {
        return results;
    }

    const auto* data = reinterpret_cast<const uint8_t*>(start);
    MEMORY_BASIC_INFORMATION mbi = {};
    size_t offset = 0;

    while (offset + sizeof(float) <= size && results.size() < maxResults) {
        if (VirtualQuery(data + offset, &mbi, sizeof(mbi)) == 0) {
            break;
        }
        const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        const size_t nextOffset = (regionEnd > start) ? static_cast<size_t>(regionEnd - start) : (offset + 4096);

        const bool readable = (mbi.State == MEM_COMMIT) &&
                              ((mbi.Protect & PAGE_GUARD) == 0) &&
                              ((mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0);

        if (readable) {
            const size_t limit = std::min(size, nextOffset);
            for (size_t i = (offset + 3) & ~size_t(3); i + sizeof(float) <= limit; i += 4) {
                float candidate = 0.0f;
                std::memcpy(&candidate, data + i, sizeof(float));
                if (std::isfinite(candidate) && std::fabs(candidate - value) <= epsilon) {
                    results.push_back(start + i);
                    if (results.size() >= maxResults) {
                        break;
                    }
                }
            }
        }

        offset = nextOffset;
    }

    return results;
}

bool SafeReadBytes(uintptr_t address, uint8_t* outBuffer, size_t length) {
    SIZE_T bytesRead = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), outBuffer, length, &bytesRead) != FALSE &&
           bytesRead == length;
}

bool SafeWriteBytes(uintptr_t address, const uint8_t* data, size_t length) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(address), length, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(address), data, length);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), length);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(address), length, oldProtect, &dummy);
    return true;
}

} // namespace memory

} // namespace p5s::core

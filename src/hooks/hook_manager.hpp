#pragma once

#include <string_view>

namespace p5s::hooks {

class HookManager {
public:
    static bool Initialize();
    static void Shutdown();

    static bool CreateAndEnable(void* target, void* detour, void** original, std::string_view name);
    static bool DisableAndRemove(void* target, std::string_view name);
};

} // namespace p5s::hooks

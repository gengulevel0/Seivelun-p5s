#pragma once

#include <windows.h>
#include <string>

namespace p5s::proxy {

bool InitializeXInputProxy();
void ShutdownXInputProxy();
bool IsChainDllLoaded();
std::string GetChainDllPathUtf8();

} // namespace p5s::proxy

#pragma once

#include <Luau/BytecodeBuilder.h>
#include <Luau/BytecodeUtils.h>
#include <Luau/Compiler.h>
#include <ldo.h>
#include <lstate.h>
#include <lualib.h>

#include <string>

namespace Execution
{
bool TryGetCachedBytecode(const std::string& Source, std::string& OutBytecode);
std::string CompileScript(std::string Source);
void ExecuteBytecode(lua_State* L, const std::string& Bytecode);
void ExecuteScript(lua_State* L, std::string Script);
} // namespace Execution

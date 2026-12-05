#pragma once

#include <lua.h>

#include <optional>
#include <string>

namespace ResultChannel
{
    void Push(std::string result);
    std::optional<std::string> Wait(int timeoutMs);
    void RegisterLuaFunction(lua_State* L);
}

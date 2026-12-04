#pragma once

#include <lua.h>

namespace Script
{
// Captured once before any GC traversal. Calling GetService inside
// luaM_visitgco can trigger a collection and invalidate the object being
// visited, which silently drops scripts from the result.
struct CoreAnchors
{
    int GuiRef = LUA_NOREF;
    int PackagesRef = LUA_NOREF;
};

void CaptureCoreAnchors(lua_State* L, CoreAnchors& anchors);
void AppendCoreScripts(lua_State* L, int resultIndex, int& count);
bool ScriptUnderCore(lua_State* L, int idx, const CoreAnchors& anchors);
} // namespace Script

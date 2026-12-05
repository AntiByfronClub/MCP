#include "core/features/result_channel.hpp"

#include <lua.h>
#include <lualib.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <string>

namespace
{
std::mutex g_Mutex;
std::condition_variable g_CV;
std::queue<std::string> g_Queue;

int LuaResultFunction(lua_State* L)
{
    const char* Result = luaL_checkstring(L, 1);
    ResultChannel::Push(std::string(Result));
    return 0;
}
}

namespace ResultChannel
{
void Push(std::string Result)
{
    {
        std::lock_guard<std::mutex> Lock(g_Mutex);
        g_Queue.push(std::move(Result));
    }
    g_CV.notify_one();
}

std::optional<std::string> Wait(int TimeoutMs)
{
    std::unique_lock<std::mutex> Lock(g_Mutex);
    if (!g_CV.wait_for(Lock, std::chrono::milliseconds(TimeoutMs), [] { return !g_Queue.empty(); }))
        return std::nullopt;
    std::string Result = std::move(g_Queue.front());
    g_Queue.pop();
    return Result;
}

void RegisterLuaFunction(lua_State* L)
{
    lua_pushcfunction(L, LuaResultFunction, "__orion_result");
    lua_setglobal(L, "__orion_result");
}
}

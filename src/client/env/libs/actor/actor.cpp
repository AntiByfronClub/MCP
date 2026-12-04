#include "client/env/libs/actor/actor.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/cache/cache.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/crypt/crypt.hpp"
#include "client/env/libs/debug/debug.hpp"
#include "client/env/libs/file_dialog/file_dialog.hpp"
#include "client/env/libs/filesystem/filesystem.hpp"
#include "client/env/libs/http/http.hpp"
#include "client/env/libs/input/input.hpp"
#include "client/env/libs/instance/instance.hpp"
#include "client/env/libs/metatable/metatable.hpp"
#include "client/env/libs/misc/misc.hpp"
#include "client/env/libs/reflection/reflection.hpp"
#include "client/env/libs/regex/regex.hpp"
#include "client/env/libs/script/script.hpp"
#include "client/env/libs/signals/signals.hpp"
#include "client/env/libs/websocket/websocket.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "core/scheduler/scheduler.hpp"

#include <Windows.h>

#include <lapi.h>
#include <lgc.h>
#include <lobject.h>
#include <lstate.h>
#include <lualib.h>

#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static std::mutex g_actorMapMutex;
static std::unordered_map<global_State*, uintptr_t> g_actorPtrByGlobal;
static std::unordered_map<global_State*, lua_State*> g_actorMainThread;

static inline bool signal_safe_read(const void* address, void* output, size_t size)
{
    if (!address || !output || !size)
        return false;
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    if (start + size < start || start + size > end)
        return false;
    __try
    {
        memcpy(output, address, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

namespace Actor
{
static std::string s_isparallelBytecode;
static bool s_isparallelBytecodeReady = false;

static const char* isparallel_wrapper_src = R"LUA(
local parallel_threads = setmetatable({}, { __mode = "k" })

local ok1, _orig_desync = pcall(function()
    return task.desynchronize
end)
local ok2, _orig_sync = pcall(function()
    return task.synchronize
end)

if ok1 and _orig_desync then
    task.desynchronize = function(...)
        _orig_desync(...)
        parallel_threads[coroutine.running()] = true
    end
end

if ok2 and _orig_sync then
    task.synchronize = function(...)
        _orig_sync(...)
        parallel_threads[coroutine.running()] = nil
    end
end

isparallel = function()
    return parallel_threads[coroutine.running()] == true
end
)LUA";

static void inject_isparallel_wrapper(lua_State* thread, lua_State* L)
{
    if (!s_isparallelBytecodeReady)
        return;
    if (luau_load(thread, "=isparallel_init", s_isparallelBytecode.data(), s_isparallelBytecode.size(), NULL) != LUA_OK)
        return;
    task_scheduler::SetProtoCapabilities(clvalue(luaA_toobject(thread, -1))->l.p, &MaxCapabilities);
    lua_resume(thread, L, 0);
    lua_settop(thread, 0);
}

int getactors(lua_State* L)
{
    lua_newtable(L);
    int resultIdx = lua_gettop(L);
    int index = 0;

    lua_getglobal(L, "game");
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        return 1;
    }

    lua_getfield(L, -1, "GetDescendants");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        return 1;
    }

    lua_pushvalue(L, -2);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        lua_pop(L, 2);
        return 1;
    }
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 2);
        return 1;
    }

    int len = (int)lua_objlen(L, -1);
    for (int i = 1; i <= len; i++)
    {
        lua_rawgeti(L, -1, i);
        if (lua_isuserdata(L, -1))
        {
            lua_getfield(L, -1, "ClassName");
            if (lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), "Actor") == 0)
            {
                lua_pop(L, 1);
                lua_pushinteger(L, ++index);
                lua_insert(L, -2);
                lua_settable(L, resultIdx);
            }
            else
            {
                lua_pop(L, 2);
            }
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 2);
    return 1;
}

bool CheckMemory(uintptr_t address)
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFF)
        return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return true;
}

// __try cannot share a function frame with C++ objects that require
// unwinding (C2712), so the guarded read lives in its own function.
bool ReadParallelFlag(uintptr_t actorPtr)
{
    bool set = false;
    __try
    {
        set = *reinterpret_cast<const uint8_t*>(actorPtr + ParallelFlag) != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        set = false;
    }
    return set;
}

int isparallel(lua_State* L)
{
    bool parallel = false;

    if (L && L->userdata && L->global)
    {
        // Exploit / Roblox main VM states never run parallel Lua
        const bool isExploit =
            (L == Shared::ExploitThread) || (L == Shared::RobloxState) || (L == L->global->mainthread);

        if (!isExploit && !L->userdata->Actor.expired())
        {
            auto locked = L->userdata->Actor.lock();
            uintptr_t actorPtr = reinterpret_cast<uintptr_t>(locked.get());
            if (actorPtr && CheckMemory(actorPtr + ParallelFlag))
                parallel = ReadParallelFlag(actorPtr);
        }
    }

    lua_pushboolean(L, parallel ? 1 : 0);
    return 1;
}
int run_on_actor(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    luaL_checktype(L, 2, LUA_TSTRING);

    lua_getfield(L, 1, "ClassName");
    const auto class_name = std::string_view(lua_tolstring(L, -1, nullptr));
    lua_pop(L, 1);

    if (class_name != "Actor")
    {
        luaL_argerror(L, 1, "Actor expected");
        return 0;
    }

    const uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
    if (!ScriptContext)
        luaL_error(L, "run_on_actor: active ScriptContext is unavailable");
    void* actorUd = lua_touserdata(L, 1);
    const uintptr_t actorPtr = *reinterpret_cast<uintptr_t*>(actorUd);
    const int actorRef = lua_ref(L, 1);
    const std::string Code = lua_tostring(L, 2);

    lua_remove(L, 2);
    lua_remove(L, 1);
    int Args = lua_gettop(L);

    lua_getglobal(L, "Instance");
    lua_getfield(L, -1, "new");
    lua_pushstring(L, "LocalScript");
    lua_call(L, 1, 1);
    auto LocalScript = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
    lua_rawgeti(L, LUA_REGISTRYINDEX, actorRef);
    lua_setfield(L, -2, "Parent");
    lua_unref(L, actorRef);
    uintptr_t unused = 0;
    lua_State* ActorState =
        reinterpret_cast<lua_State*>(task_scheduler::GetLuaState(ScriptContext, unused, LocalScript));

    if (!ActorState || !CheckMemory(reinterpret_cast<uintptr_t>(ActorState)) || ActorState->tt != LUA_TTHREAD)
        luaL_error(L, "run_on_actor: Actor has no valid Lua state");

    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        g_actorPtrByGlobal[ActorState->global] = actorPtr;
        g_actorMainThread[ActorState->global] = ActorState;
    }

    auto NL = lua_newthread(ActorState);
    const int threadRef = lua_ref(ActorState, -1);
    lua_pop(ActorState, 1);
    Roblox::Void2(NL, actorUd);
    lua_pop(NL, 1);
    task_scheduler::SetThreadCapabilities(NL, 8, MaxCapabilities);
    luaL_sandboxthread(NL);
    lua_settop(NL, 0);

    lua_newtable(NL);
    lua_setglobal(NL, "_G");
    lua_newtable(NL);
    lua_setglobal(NL, "shared");
    using namespace module::core::environment;

    http.register_lib(NL);
    Crypt::register_lib(NL);
    Input::register_lib(NL);
    Debug::register_lib(NL);
    Cache::register_lib(NL);
    Signals::register_lib(NL);
    Script::register_lib(NL);
    Closures::register_lib(NL);
    Instance::register_lib(NL);
    Websocket::register_lib(NL);
    Metatable::register_lib(NL);
    Filesystem::register_lib(NL);
    Reflection::register_lib(NL);
    Miscellaneous::register_lib(NL);
    Regex::register_lib(NL);
    FileDialog::register_lib(NL);
    Actor::register_lib(NL);

    // Inject isparallel Lua wrapper (overrides C-level with coroutine-aware version)
    // The loaded code must run in Roblox's VM, which decodes client opcodes.

    // Deep copy helper
    std::function<void(lua_State*, lua_State*, int)> deepCopy = [&](lua_State* src, lua_State* dst, int idx)
    {
        int absIdx = lua_absindex(src, idx);
        switch (lua_type(src, absIdx))
        {
        case LUA_TTABLE:
        {
            lua_newtable(dst);
            lua_pushnil(src);
            while (lua_next(src, absIdx))
            {
                deepCopy(src, dst, -2);
                deepCopy(src, dst, -1);
                lua_settable(dst, -3);
                lua_pop(src, 1);
            }
            break;
        }
        case LUA_TUSERDATA:
        {
            if (strcmp(luaL_typename(src, absIdx), "Instance") == 0)
                Roblox::Void2(dst, lua_touserdata(src, absIdx));
            else
            {
                lua_pushvalue(src, absIdx);
                lua_xmove(src, dst, 1);
            }
            break;
        }
        case LUA_TSTRING:
        {
            size_t len = 0;
            const char* str = lua_tolstring(src, absIdx, &len);
            lua_pushlstring(dst, str, len);
            break;
        }
        case LUA_TNUMBER:
            lua_pushnumber(dst, lua_tonumber(src, absIdx));
            break;
        case LUA_TBOOLEAN:
            lua_pushboolean(dst, lua_toboolean(src, absIdx));
            break;
        case LUA_TNIL:
            lua_pushnil(dst);
            break;
        default:
            lua_pushvalue(src, absIdx);
            lua_xmove(src, dst, 1);
            break;
        }
    };

    const std::string WrappedCode = "task = table.clone(task)\n" + std::string(isparallel_wrapper_src) + "\n" + Code;
    std::string Bytecode = Execution::CompileScript(WrappedCode);
    int LoadResult = luau_load(NL, "@Actor", Bytecode.c_str(), Bytecode.size(), 0);
    if (LoadResult == LUA_OK)
    {
        if (Closure* Cl = clvalue(luaA_toobject(NL, -1)))
            if (Cl && Cl->l.p)
                task_scheduler::SetProtoCapabilities(Cl->l.p, &MaxCapabilities);
        for (int i{1}; i <= Args; i++)
            deepCopy(L, NL, i);
        lua_getglobal(NL, "task");
        lua_getfield(NL, -1, "defer");
        lua_remove(NL, -2);
        lua_insert(NL, 1);
        const int status = lua_pcall(NL, Args + 1, 0, 0);
        lua_unref(ActorState, threadRef);
        if (status != LUA_OK)
            luaL_error(L, "run_on_actor dispatch failed: %s", lua_tostring(NL, -1));
    }
    else
    {
        const char* err = lua_tostring(NL, -1);
        lua_unref(ActorState, threadRef);
        lua_pop(NL, 1);
        luaL_error(L, "%s", err);
        return 0;
    }
    return 0;
}

int runonactor(lua_State* L)
{
    return run_on_actor(L);
}

struct CommArg
{
    enum Type
    {
        NIL,
        BOOLEAN,
        NUMBER,
        STRING,
        USERDATA
    };
    Type type = NIL;
    bool boolVal = false;
    double numVal = 0;
    std::string strVal;
    void* udPtr = nullptr;
};

struct CommChannelData
{
    int channelRef;   // ref to channel table on main thread
    int signalRef;    // ref to .Event Signal on main thread
    lua_State* mainL; // the thread that created it
};

static std::mutex commMutex;
static std::unordered_map<int, CommChannelData> commIdToData;
static int nextCommId = 1;

static void DispatchFire(int commId, lua_State* callingL, int argStart, int nargs)
{
    CommChannelData channelData;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        auto it = commIdToData.find(commId);
        if (it == commIdToData.end())
            return;
        channelData = it->second;
    }

    // Collect args from calling thread's stack
    auto args = std::make_shared<std::vector<CommArg>>();
    for (int i = 0; i < nargs; i++)
    {
        int idx = argStart + i;
        CommArg arg;
        switch (lua_type(callingL, idx))
        {
        case LUA_TNIL:
            arg.type = CommArg::NIL;
            break;
        case LUA_TBOOLEAN:
            arg.type = CommArg::BOOLEAN;
            arg.boolVal = lua_toboolean(callingL, idx) != 0;
            break;
        case LUA_TNUMBER:
            arg.type = CommArg::NUMBER;
            arg.numVal = lua_tonumber(callingL, idx);
            break;
        case LUA_TSTRING:
        {
            size_t len = 0;
            const char* s = lua_tolstring(callingL, idx, &len);
            arg.type = CommArg::STRING;
            arg.strVal.assign(s, len);
            break;
        }
        case LUA_TUSERDATA:
        {
            arg.type = CommArg::USERDATA;
            arg.udPtr = lua_touserdata(callingL, idx);
            break;
        }
        default:
            arg.type = CommArg::NIL;
            break;
        }
        args->push_back(arg);
    }

    lua_State* mainL = channelData.mainL;
    int signalRef = channelData.signalRef;

    Shared::YieldQueue.emplace(
        [mainL, signalRef, args]()
        {
            lua_getref(mainL, signalRef);
            if (!lua_istable(mainL, -1))
            {
                lua_pop(mainL, 1);
                return;
            }

            lua_getfield(mainL, -1, "Fire");
            if (!lua_isfunction(mainL, -1))
            {
                lua_pop(mainL, 2);
                return;
            }

            // Stack: [Signal, Fire]
            lua_insert(mainL, 1);
            // Stack: [Fire, Signal]

            for (auto& arg : *args)
            {
                switch (arg.type)
                {
                case CommArg::NIL:
                    lua_pushnil(mainL);
                    break;
                case CommArg::BOOLEAN:
                    lua_pushboolean(mainL, arg.boolVal);
                    break;
                case CommArg::NUMBER:
                    lua_pushnumber(mainL, arg.numVal);
                    break;
                case CommArg::STRING:
                    lua_pushlstring(mainL, arg.strVal.data(), (int)arg.strVal.size());
                    break;
                case CommArg::USERDATA:
                    Roblox::Void2(mainL, arg.udPtr);
                    break;
                }
            }
            // Stack: [Fire, Signal, a1, a2, ..., aN]
            lua_call(mainL, (int)args->size() + 1, 0);
        });
}

static int comm_fire(lua_State* L)
{
    int commId = (int)lua_tointeger(L, lua_upvalueindex(1));
    int nargs = lua_gettop(L) - 1; // exclude self
    if (nargs < 0)
        nargs = 0;

    DispatchFire(commId, L, 2, nargs);
    return 0;
}

int create_comm_channel(lua_State* L)
{
    int commId;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        commId = nextCommId++;
    }

    lua_newtable(L);
    int objIdx = lua_gettop(L);

    // Create Signal for .Event
    lua_getglobal(L, "Signal");
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, "new");
        if (lua_isfunction(L, -1))
        {
            if (lua_pcall(L, 0, 1, 0) == LUA_OK)
            {
                lua_setfield(L, objIdx, "Event");
            }
            else
            {
                lua_pop(L, 1);
                lua_newtable(L);
                lua_setfield(L, objIdx, "Event");
            }
        }
        else
        {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_setfield(L, objIdx, "Event");
        }
    }
    else
    {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_setfield(L, objIdx, "Event");
    }

    // Ref the .Event Signal for cross-thread fire
    lua_getfield(L, objIdx, "Event");
    int signalRef = lua_ref(L, -1);
    lua_pop(L, 1);

    // Ref the channel object itself
    lua_pushvalue(L, objIdx);
    int channelRef = lua_ref(L, -1);
    lua_pop(L, 1);

    {
        std::lock_guard<std::mutex> lock(commMutex);
        commIdToData[commId] = {channelRef, signalRef, L};
    }

    // Fire function (works on main thread directly)
    lua_pushinteger(L, commId);
    lua_pushcclosure(L, comm_fire, "CommFire", 1);
    lua_setfield(L, objIdx, "Fire");

    lua_pushinteger(L, commId);
    lua_pushvalue(L, objIdx);
    return 2;
}

int get_comm_channel(lua_State* L)
{
    if (lua_gettop(L) < 1 || lua_isnil(L, 1))
    {
        lua_pushnil(L);
        return 1;
    }

    int commId = (int)lua_tointeger(L, 1);

    std::lock_guard<std::mutex> lock(commMutex);
    auto it = commIdToData.find(commId);
    if (it == commIdToData.end())
    {
        lua_pushnil(L);
        return 1;
    }

    // Same thread as creator — return ref directly
    if (L == it->second.mainL)
    {
        lua_getref(L, it->second.channelRef);
        return 1;
    }

    // Different thread (actor thread) — return proxy table with Fire
    lua_newtable(L);

    // Fire closure that dispatches via YieldQueue
    lua_pushinteger(L, commId);
    lua_pushcclosure(L, comm_fire, "CommFire", 1);
    lua_setfield(L, -2, "Fire");

    return 1;
}

int getactorthreads(lua_State* L)
{
    lua_newtable(L);
    int idx = 0;

    std::lock_guard<std::mutex> lock(g_actorMapMutex);
    for (auto it = g_actorMainThread.begin(); it != g_actorMainThread.end();)
    {
        lua_State* th = it->second;
        if (!th || !CheckMemory(reinterpret_cast<uintptr_t>(th)) || th->tt != LUA_TTHREAD || th->global == L->global)
        {
            it = g_actorMainThread.erase(it);
            continue;
        }
        lua_rawcheckstack(L, 2);
        lua_pushinteger(L, ++idx);
        setthvalue(L, L->top, th);
        incr_top(L);
        lua_settable(L, -3);
        ++it;
    }

    return 1;
}

int getactorfromthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTHREAD);
    lua_State* thread = lua_tothread(L, 1);
    if (!thread || !CheckMemory(reinterpret_cast<uintptr_t>(thread)) || thread->tt != LUA_TTHREAD)
    {
        lua_pushnil(L);
        return 1;
    }

    uintptr_t actorPtr = 0;
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        auto it = g_actorPtrByGlobal.find(thread->global);
        if (it != g_actorPtrByGlobal.end())
            actorPtr = it->second;
    }

    if (!actorPtr || !CheckMemory(actorPtr))
    {
        lua_pushnil(L);
        return 1;
    }

    lua_pushlightuserdata(L, reinterpret_cast<void*>(Roblox::PushInstance));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        return 1;
    }

    lua_pushlightuserdata(L, reinterpret_cast<void*>(actorPtr));
    lua_rawget(L, -2);
    lua_remove(L, -2);
    return 1;
}

int runonthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTHREAD);
    lua_State* targetL = lua_tothread(L, 1);
    size_t codeLen = 0;
    const char* code = luaL_checklstring(L, 2, &codeLen);

    if (!targetL || !CheckMemory(reinterpret_cast<uintptr_t>(targetL)) || targetL->tt != LUA_TTHREAD)
        luaL_argerror(L, 1, "invalid thread");

    std::string bytecode = Execution::CompileScript(std::string(code, codeLen));
    const uint8_t oldStatus = targetL->status;
    const int targetTop = lua_gettop(targetL);
    const int extraArgs = lua_gettop(L) - 2;

    targetL->status = 0;
    if (luau_load(targetL, "@runonthread", bytecode.data(), bytecode.size(), 0) != LUA_OK)
    {
        const char* err = lua_tostring(targetL, -1);
        std::string msg = err ? err : "failed to load script";
        lua_settop(targetL, targetTop);
        targetL->status = oldStatus;
        luaL_error(L, "%s", msg.c_str());
    }

    if (Closure* cl = clvalue(luaA_toobject(targetL, -1)))
        if (cl && cl->l.p)
            task_scheduler::SetProtoCapabilities(cl->l.p, &MaxCapabilities);

    for (int i = 3; i <= 2 + extraArgs; ++i)
    {
        lua_pushvalue(L, i);
        lua_xmove(L, targetL, 1);
    }

    const int status = lua_pcall(targetL, extraArgs, 0, 0);
    if (status != LUA_OK)
    {
        const char* err = lua_tostring(targetL, -1);
        std::string msg = err ? err : "runonthread execution failed";
        lua_settop(targetL, targetTop);
        targetL->status = oldStatus;
        luaL_error(L, "%s", msg.c_str());
    }

    lua_settop(targetL, targetTop);
    targetL->status = oldStatus;
    return 0;
}

void register_lib(lua_State* L)
{
    Environment->make_global(L, "getactors", Actor::getactors, funcnameinc++);
    Environment->make_global(L, "getactorthreads", Actor::getactorthreads, funcnameinc++);
    Environment->make_global(L, "getactorfromthread", Actor::getactorfromthread, funcnameinc++);
    Environment->make_global(L, "runonthread", Actor::runonthread, funcnameinc++);
    Environment->make_global(L, "run_on_thread", Actor::runonthread, funcnameinc++);
    Environment->make_global(L, "isparallel", Actor::isparallel, funcnameinc++);
    Environment->make_global(L, "checkparallel", Actor::isparallel, funcnameinc++);
    Environment->make_global(L, "run_on_actor", Actor::run_on_actor, funcnameinc++);
    Environment->make_global(L, "runonactor", Actor::runonactor, funcnameinc++);
    Environment->make_global(L, "create_comm_channel", Actor::create_comm_channel, funcnameinc++);
    Environment->make_global(L, "get_comm_channel", Actor::get_comm_channel, funcnameinc++);
    Environment->make_global(L, "createcommchannel", Actor::create_comm_channel, funcnameinc++);
    Environment->make_global(L, "getcommchannel", Actor::get_comm_channel, funcnameinc++);
}

void ResetLibraryState()
{
    std::lock_guard<std::mutex> lock(g_actorMapMutex);
    g_actorPtrByGlobal.clear();
    g_actorMainThread.clear();
}
} // namespace Actor

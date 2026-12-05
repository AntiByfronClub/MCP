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
static std::unordered_map<uintptr_t, lua_State*> g_actorStateByPtr;

static lua_State* TryGetLuaStateSafe(uintptr_t ScriptContext, uintptr_t InstancePtr)
{
    if (!ScriptContext || !InstancePtr)
        return nullptr;
    __try
    {
        uintptr_t unused = 0;
        return reinterpret_cast<lua_State*>(task_scheduler::GetLuaState(ScriptContext, unused, InstancePtr));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static const char* actor_signal_src = R"LUA(
local Signal = {}
Signal.__index = Signal

function Signal.new()
    local self = setmetatable({}, Signal)
    self._connections = {}
    return self
end

function Signal:Connect(callback)
    local connections = self._connections
    local conn = { Connected = true, _connected = true, _callback = callback, _signal = self }
    local function disconnect()
        if not conn.Connected then return end
        conn.Connected = false
        conn._connected = false
        for i = #connections, 1, -1 do
            if connections[i] == conn then
                table.remove(connections, i)
                break
            end
        end
    end
    conn.Disconnect = disconnect
    conn.Destroy = disconnect
    table.insert(connections, conn)
    return conn
end

function Signal:Once(callback)
    local conn
    conn = self:Connect(function(...)
        if conn then conn:Disconnect() end
        callback(...)
    end)
    return conn
end

function Signal:Fire(...)
    local snapshot = table.clone(self._connections)
    for i = 1, #snapshot do
        local conn = snapshot[i]
        if conn.Connected then
            task.spawn(conn._callback, ...)
        end
    end
end

function Signal:Wait()
    local thread = coroutine.running()
    local conn
    conn = self:Connect(function(...)
        if conn then conn:Disconnect() end
        if coroutine.status(thread) == "suspended" then
            task.spawn(thread, ...)
        end
    end)
    return coroutine.yield()
end

function Signal:DisconnectAll()
    local connections = self._connections
    for i = #connections, 1, -1 do
        connections[i].Connected = false
        connections[i]._connected = false
        connections[i] = nil
    end
end

Signal.Destroy = Signal.DisconnectAll
Signal = Signal
getgenv().Signal = Signal
)LUA";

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

    lua_State* ActorState = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        auto it = g_actorStateByPtr.find(actorPtr);
        if (it != g_actorStateByPtr.end() && it->second && CheckMemory(reinterpret_cast<uintptr_t>(it->second)) &&
            it->second->tt == LUA_TTHREAD)
        {
            ActorState = it->second;
        }
    }

    // 1. Try resolving the Actor's Lua state directly without creating any Instance
    //    (creating a LocalScript under the Actor triggers game.DescendantAdded).
    if (!ActorState)
    {
        lua_State* directState = TryGetLuaStateSafe(ScriptContext, actorPtr);
        if (directState && CheckMemory(reinterpret_cast<uintptr_t>(directState)) && directState->tt == LUA_TTHREAD &&
            directState->global != L->global)
        {
            ActorState = directState;
        }
    }

    // 2. If direct lookup returned main VM, look for an existing script descendant inside the Actor.
    if (!ActorState)
    {
        const int searchTop = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, actorRef);
        lua_getfield(L, -1, "GetDescendants");
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, -2);
            if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_istable(L, -1))
            {
                const int count = static_cast<int>(lua_objlen(L, -1));
                for (int i = 1; i <= count && !ActorState; ++i)
                {
                    lua_rawgeti(L, -1, i);
                    if (lua_isuserdata(L, -1))
                    {
                        lua_getfield(L, -1, "ClassName");
                        const char* cn = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
                        const bool isScript = cn && (strcmp(cn, "LocalScript") == 0 || strcmp(cn, "Script") == 0 ||
                                                     strcmp(cn, "ModuleScript") == 0);
                        lua_pop(L, 1);
                        if (isScript)
                        {
                            uintptr_t existingScript = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
                            lua_State* candidate = TryGetLuaStateSafe(ScriptContext, existingScript);
                            if (candidate && CheckMemory(reinterpret_cast<uintptr_t>(candidate)) &&
                                candidate->tt == LUA_TTHREAD && candidate->global != L->global)
                            {
                                ActorState = candidate;
                            }
                        }
                    }
                    lua_pop(L, 1);
                }
            }
        }
        lua_settop(L, searchTop);
    }

    // 3. Last-resort fallback: create a temporary LocalScript only if the Actor has no VM yet.
    if (!ActorState)
    {
        const int fallbackTop = lua_gettop(L);
        lua_getglobal(L, "Instance");
        lua_getfield(L, -1, "new");
        lua_pushstring(L, "LocalScript");
        lua_call(L, 1, 1);
        auto LocalScript = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
        lua_rawgeti(L, LUA_REGISTRYINDEX, actorRef);
        lua_setfield(L, -2, "Parent");
        ActorState = TryGetLuaStateSafe(ScriptContext, LocalScript);
        lua_pushnil(L);
        lua_setfield(L, -2, "Parent");
        lua_settop(L, fallbackTop);
    }

    lua_unref(L, actorRef);

    if (!ActorState || !CheckMemory(reinterpret_cast<uintptr_t>(ActorState)) || ActorState->tt != LUA_TTHREAD)
        luaL_error(L, "run_on_actor: Actor has no valid Lua state");

    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        g_actorPtrByGlobal[ActorState->global] = actorPtr;
        g_actorMainThread[ActorState->global] = ActorState;
        g_actorStateByPtr[actorPtr] = ActorState;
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
        case LUA_TVECTOR:
        {
            const float* v = lua_tovector(src, absIdx);
            if (v)
                lua_pushvector(dst, v[0], v[1], v[2]);
            else
                lua_pushnil(dst);
            break;
        }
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

    const std::string WrappedCode = "task = table.clone(task)\n" + std::string(actor_signal_src) + "\n" +
                                    std::string(isparallel_wrapper_src) + "\n" + Code;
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
        VECTOR,
        USERDATA
    };
    Type type = NIL;
    bool boolVal = false;
    double numVal = 0;
    float vecVal[3] = {0.f, 0.f, 0.f};
    std::string strVal;
    void* udPtr = nullptr;
};

struct CommSubscriber
{
    lua_State* L = nullptr;
    int signalRef = LUA_NOREF;
    int proxyRef = LUA_NOREF;
    bool isMain = false;
};

struct CommChannelData
{
    int channelRef = LUA_NOREF; // ref to channel table on main thread
    int signalRef = LUA_NOREF;  // ref to .Event Signal on main thread
    lua_State* mainL = nullptr; // the thread that created it
    std::vector<CommSubscriber> subscribers;
};

static std::mutex commMutex;
static std::unordered_map<int, CommChannelData> commIdToData;
static int nextCommId = 1;

static void PushCommArgs(lua_State* targetL, const std::vector<CommArg>& args)
{
    for (const auto& arg : args)
    {
        switch (arg.type)
        {
        case CommArg::NIL:
            lua_pushnil(targetL);
            break;
        case CommArg::BOOLEAN:
            lua_pushboolean(targetL, arg.boolVal);
            break;
        case CommArg::NUMBER:
            lua_pushnumber(targetL, arg.numVal);
            break;
        case CommArg::STRING:
            lua_pushlstring(targetL, arg.strVal.data(), static_cast<int>(arg.strVal.size()));
            break;
        case CommArg::VECTOR:
            lua_pushvector(targetL, arg.vecVal[0], arg.vecVal[1], arg.vecVal[2]);
            break;
        case CommArg::USERDATA:
            Roblox::Void2(targetL, arg.udPtr);
            break;
        }
    }
}

static void FireSignalViaTaskDefer(lua_State* vmMain, int signalRef, const std::vector<CommArg>& args)
{
    if (!vmMain || signalRef == LUA_NOREF || !CheckMemory(reinterpret_cast<uintptr_t>(vmMain)) ||
        vmMain->tt != LUA_TTHREAD)
        return;

    const int mainTop = lua_gettop(vmMain);
    lua_State* fireThread = lua_newthread(vmMain);
    if (!fireThread)
    {
        lua_settop(vmMain, mainTop);
        return;
    }
    task_scheduler::SetThreadCapabilities(fireThread, 8, MaxCapabilities);

    lua_getglobal(fireThread, "task");
    if (!lua_istable(fireThread, -1))
    {
        lua_settop(vmMain, mainTop);
        return;
    }
    lua_getfield(fireThread, -1, "defer");
    lua_remove(fireThread, -2); // pop task table
    if (!lua_isfunction(fireThread, -1))
    {
        lua_settop(vmMain, mainTop);
        return;
    }

    lua_getref(fireThread, signalRef);
    if (!lua_istable(fireThread, -1))
    {
        lua_settop(vmMain, mainTop);
        return;
    }

    lua_getfield(fireThread, -1, "Fire");
    if (!lua_isfunction(fireThread, -1))
    {
        lua_settop(vmMain, mainTop);
        return;
    }

    // Stack on fireThread: [task.defer, Signal, Fire] -> [task.defer, Fire, Signal]
    lua_insert(fireThread, -2);
    PushCommArgs(fireThread, args);
    lua_pcall(fireThread, static_cast<int>(args.size()) + 2, 0, 0);
    lua_settop(vmMain, mainTop);
}

static void FireSignalSafe(lua_State* vmMain, int signalRef, const std::vector<CommArg>& args)
{
    __try
    {
        FireSignalViaTaskDefer(vmMain, signalRef, args);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

static void DispatchFire(int commId, lua_State* callingL, int argStart, int nargs)
{
    lua_State* mainL = nullptr;
    int mainSignalRef = LUA_NOREF;
    std::vector<CommSubscriber> subs;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        auto it = commIdToData.find(commId);
        if (it == commIdToData.end())
            return;
        mainL = it->second.mainL;
        mainSignalRef = it->second.signalRef;
        subs = it->second.subscribers;
    }

    // Collect args from calling thread's stack
    auto args = std::make_shared<std::vector<CommArg>>();
    args->reserve(static_cast<size_t>(nargs));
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
        case LUA_TVECTOR:
        {
            const float* v = lua_tovector(callingL, idx);
            arg.type = CommArg::VECTOR;
            if (v)
            {
                arg.vecVal[0] = v[0];
                arg.vecVal[1] = v[1];
                arg.vecVal[2] = v[2];
            }
            break;
        }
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
        args->push_back(std::move(arg));
    }

    // Dispatch to main thread and any Actor subscribers via YieldQueue
    {
        std::lock_guard<std::mutex> qlock(Shared::YieldQueueMutex);
        Shared::YieldQueue.emplace(
            [mainL, mainSignalRef, subs, args]()
            {
                lua_State* mainRoot = (mainL && mainL->global) ? mainL->global->mainthread : mainL;
                FireSignalSafe(mainRoot, mainSignalRef, *args);
                for (const auto& sub : subs)
                {
                    if (!sub.isMain && sub.L && sub.signalRef != LUA_NOREF)
                        FireSignalSafe(sub.L, sub.signalRef, *args);
                }
            });
    }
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

    int mainChannelRef = LUA_NOREF;
    int existingProxyRef = LUA_NOREF;
    bool isSameVm = false;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        auto it = commIdToData.find(commId);
        if (it == commIdToData.end())
        {
            lua_pushnil(L);
            return 1;
        }
        if (L->global == it->second.mainL->global)
        {
            isSameVm = true;
            mainChannelRef = it->second.channelRef;
        }
        else
        {
            for (const auto& sub : it->second.subscribers)
            {
                if (sub.L && sub.L->global == L->global && sub.proxyRef != LUA_NOREF)
                {
                    existingProxyRef = sub.proxyRef;
                    break;
                }
            }
        }
    }

    if (isSameVm)
    {
        lua_getref(L, mainChannelRef);
        return 1;
    }

    if (existingProxyRef != LUA_NOREF)
    {
        lua_getref(L, existingProxyRef);
        return 1;
    }

    // Different VM (Actor thread) — build proxy table OUTSIDE commMutex so lua_pcall never holds lock
    lua_newtable(L);
    const int proxyIdx = lua_gettop(L);

    // Create a Signal on this Actor's VM for .Event
    lua_getglobal(L, "Signal");
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, "new");
        if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == LUA_OK)
        {
            lua_setfield(L, proxyIdx, "Event");
            lua_pop(L, 1); // pop Signal
        }
        else
        {
            lua_pop(L, 2);
            lua_newtable(L);
            lua_setfield(L, proxyIdx, "Event");
        }
    }
    else
    {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_setfield(L, proxyIdx, "Event");
    }

    lua_getfield(L, proxyIdx, "Event");
    const int actorSignalRef = lua_ref(L, -1);
    lua_pop(L, 1);

    lua_pushinteger(L, commId);
    lua_pushcclosure(L, comm_fire, "CommFire", 1);
    lua_setfield(L, proxyIdx, "Fire");

    lua_pushvalue(L, proxyIdx);
    const int proxyRef = lua_ref(L, -1);
    lua_pop(L, 1);

    lua_State* actorMain = (L && L->global && L->global->mainthread) ? L->global->mainthread : L;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        auto it = commIdToData.find(commId);
        if (it != commIdToData.end())
            it->second.subscribers.push_back({actorMain, actorSignalRef, proxyRef, false});
    }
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
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        g_actorPtrByGlobal.clear();
        g_actorMainThread.clear();
        g_actorStateByPtr.clear();
    }
    {
        std::lock_guard<std::mutex> lock(commMutex);
        commIdToData.clear();
    }
}
} // namespace Actor

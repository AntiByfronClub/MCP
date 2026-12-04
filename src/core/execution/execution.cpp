#include "core/execution/execution.hpp"

#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"

#include <mutex>
#include <unordered_map>

namespace
{
struct BytecodeCacheKey
{
    uint64_t hash;
    size_t length;
    bool operator==(const BytecodeCacheKey& o) const
    {
        return hash == o.hash && length == o.length;
    }
};

struct BytecodeCacheKeyHasher
{
    size_t operator()(const BytecodeCacheKey& k) const noexcept
    {
        return static_cast<size_t>(k.hash ^ (k.length * 0x9E3779B97F4A7C15ULL));
    }
};

uint64_t HashSourceFnv1a(const std::string& s)
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s)
    {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::mutex g_BytecodeCacheMutex;
std::unordered_map<BytecodeCacheKey, std::string, BytecodeCacheKeyHasher> g_BytecodeCache;
constexpr size_t kMaxCachedSourceBytes = 512 * 1024;
constexpr size_t kMaxCacheEntries = 48;
} // namespace

class BytecodeEncoder : public Luau::BytecodeEncoder
{
    inline void encode(uint32_t* data, size_t count) override
    {
        for (auto i = 0; i < count;)
        {
            uint8_t Opcode = LUAU_INSN_OP(data[i]);
            const auto LookupTable = reinterpret_cast<BYTE*>(Offsets::OpcodeLookupTable);
            uint8_t FinalOpcode = static_cast<uint8_t>(Opcode * ClientOffsets::Bytecode::OpcodeWireMultiplier);
            FinalOpcode = LookupTable[FinalOpcode];

            data[i] = (FinalOpcode) | (data[i] & ~0xFF);
            i += Luau::getOpLength(static_cast<LuauOpcode>(Opcode));
        }
    }
};

bool Execution::TryGetCachedBytecode(const std::string& Source, std::string& OutBytecode)
{
    if (Source.empty() || Source.size() > kMaxCachedSourceBytes)
        return false;

    const BytecodeCacheKey key{HashSourceFnv1a(Source), Source.size()};
    std::lock_guard<std::mutex> lock(g_BytecodeCacheMutex);
    auto it = g_BytecodeCache.find(key);
    if (it == g_BytecodeCache.end())
        return false;
    OutBytecode = it->second;
    return true;
}

std::string Execution::CompileScript(std::string Source)
{
    std::string Cached;
    if (TryGetCachedBytecode(Source, Cached))
        return Cached;

    auto BytecodeEncoding = BytecodeEncoder();
    static const char* CommonGlobals[] = {"Game",   "Workspace", "game", "plugin", "script",
                                          "shared", "workspace", "_G",   "_ENV",   nullptr};

    Luau::CompileOptions Options;
    Options.debugLevel = (Source.size() >= 65536) ? 1 : 2;
    Options.optimizationLevel = (Source.size() >= 262144) ? 2 : 1;
    Options.mutableGlobals = CommonGlobals;
    Options.vectorLib = "Vector3";
    Options.vectorCtor = "new";
    Options.vectorType = "Vector3";

    std::string Bytecode = Luau::compile(Source, Options, {}, &BytecodeEncoding);

    if (!Bytecode.empty() && Bytecode[0] != 0 && Source.size() <= kMaxCachedSourceBytes)
    {
        const BytecodeCacheKey key{HashSourceFnv1a(Source), Source.size()};
        std::lock_guard<std::mutex> lock(g_BytecodeCacheMutex);
        if (g_BytecodeCache.size() >= kMaxCacheEntries)
            g_BytecodeCache.clear();
        g_BytecodeCache.emplace(key, Bytecode);
    }

    return Bytecode;
}

void Execution::ExecuteBytecode(lua_State* L, const std::string& Bytecode)
{
    if (!L || Bytecode.empty())
        return;

    int OriginalTop = lua_gettop(L);
    lua_State* ExecutionThread = lua_newthread(L);
    if (!ExecutionThread)
    {
        LOGF("Execution", "lua_newthread returned null");
        lua_settop(L, OriginalTop);
        return;
    }

    luaL_sandboxthread(ExecutionThread);
    task_scheduler::SetThreadCapabilities(ExecutionThread, 8, MaxCapabilities);

    int LoadStatus = luau_load(ExecutionThread, "@Script", Bytecode.c_str(), Bytecode.length(), NULL);
    if (LoadStatus != LUA_OK)
    {
        const char* Error = lua_tostring(ExecutionThread, -1);
        LOGF("Execution", "Bytecode load failed (%d): %s", LoadStatus, Error ? Error : "non-string error");
        lua_pop(ExecutionThread, 1);
        lua_settop(L, OriginalTop);
        return;
    }

    Closure* Closure = clvalue(luaA_toobject(ExecutionThread, -1));
    task_scheduler::SetProtoCapabilities(Closure->l.p, &MaxCapabilities);

    lua_getglobal(ExecutionThread, "task");
    lua_getfield(ExecutionThread, -1, "defer");
    if (lua_isfunction(ExecutionThread, -1))
    {
        lua_remove(ExecutionThread, -2);
        lua_insert(ExecutionThread, -2);

        int Status = lua_pcall(ExecutionThread, 1, 0, 0);
        if (Status != LUA_OK)
        {
            const char* Error = lua_tostring(ExecutionThread, -1);
            LOGF("Execution", "task.defer failed (%d): %s", Status, Error ? Error : "non-string error");
            lua_pop(ExecutionThread, 1);
        }
    }
    else
    {
        lua_pop(ExecutionThread, 2);
        int Status = lua_pcall(ExecutionThread, 0, 0, 0);
        if (Status != LUA_OK)
        {
            const char* Error = lua_tostring(ExecutionThread, -1);
            LOGF("Execution", "Direct execution failed (%d): %s", Status, Error ? Error : "non-string error");
            lua_pop(ExecutionThread, 1);
        }
    }

    lua_settop(L, OriginalTop);
}

void Execution::ExecuteScript(lua_State* L, std::string Script)
{
    if (!L || Script.empty())
        return;

    std::string Bytecode = Execution::CompileScript(std::move(Script));
    ExecuteBytecode(L, Bytecode);
}

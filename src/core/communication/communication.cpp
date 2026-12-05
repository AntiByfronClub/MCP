#include "core/communication/communication.hpp"
#include "core/communication/protocol.hpp"
#include "core/diagnostics/log.hpp"
#include "core/execution/execution.hpp"
#include "core/features/hooks/hooks.hpp"
#include "core/features/remotes/remotes.hpp"
#include "core/features/result_channel.hpp"
#include "core/features/rspy/rspy.hpp"
#include "core/features/workspace/workspace_reader.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"

#include <WS2tcpip.h>
#include <WinSock2.h>
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{
constexpr size_t kTokenBytes = 32;
std::string g_Token;

std::string GenerateToken()
{
    static const char* const hex = "0123456789abcdef";
    std::random_device Device;
    std::string Token;
    Token.reserve(kTokenBytes);
    for (size_t I = 0; I < kTokenBytes; ++I)
        Token += hex[Device() & 0xF];
    return Token;
}

void WriteTokenFile(const std::string& Token)
{
    char Appdata[MAX_PATH]{};
    if (!GetEnvironmentVariableA("LOCALAPPDATA", Appdata, MAX_PATH) || Appdata[0] == '\0')
        return;
    const std::string Folder = std::string(Appdata) + "\\Orion";
    CreateDirectoryA(Folder.c_str(), nullptr);
    const std::string Path = Folder + "\\port.token";
    HANDLE File = CreateFileA(Path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (File == INVALID_HANDLE_VALUE)
        return;
    DWORD Written = 0;
    WriteFile(File, Token.data(), static_cast<DWORD>(Token.size()), &Written, nullptr);
    CloseHandle(File);
}

bool TokenMatches(const char* Received)
{
    if (g_Token.size() != kTokenBytes)
        return false;
    unsigned char Diff = 0;
    for (size_t I = 0; I < kTokenBytes; ++I)
        Diff |= static_cast<unsigned char>(Received[I]) ^ static_cast<unsigned char>(g_Token[I]);
    return Diff == 0;
}

bool ReadExact(SOCKET S, void* Buf, size_t Size)
{
    size_t Total = 0;
    char* Out = static_cast<char*>(Buf);
    while (Total < Size)
    {
        int R = recv(S, Out + Total, static_cast<int>(Size - Total), 0);
        if (R <= 0)
            return false;
        Total += static_cast<size_t>(R);
    }
    return true;
}

bool SendExact(SOCKET S, const void* Buf, size_t Size)
{
    size_t Total = 0;
    const char* In = static_cast<const char*>(Buf);
    while (Total < Size)
    {
        int R = send(S, In + Total, static_cast<int>(Size - Total), 0);
        if (R <= 0)
            return false;
        Total += static_cast<size_t>(R);
    }
    return true;
}

void SendResponse(SOCKET S, bool Ok, const std::string& Json)
{
    uint8_t Status = Ok ? ResponseStatus::OK : ResponseStatus::ERROR;
    uint32_t Len   = htonl(static_cast<uint32_t>(Json.size()));
    SendExact(S, &Status, 1);
    SendExact(S, &Len, 4);
    SendExact(S, Json.data(), Json.size());
}

std::string JsonStr(const std::string& S)
{
    std::string Out = "\"";
    for (char C : S)
    {
        if      (C == '"')  Out += "\\\"";
        else if (C == '\\') Out += "\\\\";
        else if (C == '\n') Out += "\\n";
        else if (C == '\r') Out += "\\r";
        else                Out += C;
    }
    Out += '"';
    return Out;
}

std::string JsonOk(const std::string& Payload)
{
    return "{\"ok\":true,\"result\":" + Payload + "}";
}

std::string JsonErr(const std::string& Msg)
{
    return "{\"ok\":false,\"error\":" + JsonStr(Msg) + "}";
}

std::string ExtractString(const std::string& Json, const std::string& Key)
{
    const std::string Search = "\"" + Key + "\":\"";
    auto Pos = Json.find(Search);
    if (Pos == std::string::npos)
        return {};
    Pos += Search.size();
    std::string Result;
    while (Pos < Json.size() && Json[Pos] != '"')
    {
        if (Json[Pos] == '\\' && Pos + 1 < Json.size())
        {
            ++Pos;
            if      (Json[Pos] == 'n')  Result += '\n';
            else if (Json[Pos] == 'r')  Result += '\r';
            else if (Json[Pos] == '"')  Result += '"';
            else if (Json[Pos] == '\\') Result += '\\';
            else                        Result += Json[Pos];
        }
        else
            Result += Json[Pos];
        ++Pos;
    }
    return Result;
}

int ExtractInt(const std::string& Json, const std::string& Key, int Default = 0)
{
    const std::string Search = "\"" + Key + "\":";
    auto Pos = Json.find(Search);
    if (Pos == std::string::npos)
        return Default;
    Pos += Search.size();
    while (Pos < Json.size() && Json[Pos] == ' ')
        ++Pos;
    if (Pos >= Json.size() || !isdigit(Json[Pos]))
        return Default;
    return std::stoi(Json.substr(Pos));
}

std::string ScriptsFolder()
{
    char Appdata[MAX_PATH]{};
    GetEnvironmentVariableA("LOCALAPPDATA", Appdata, MAX_PATH);
    return std::string(Appdata) + "\\Orion\\Scripts";
}

void EnsureScriptsFolder()
{
    fs::create_directories(ScriptsFolder());
}

std::string AutoexecPath()
{
    char Appdata[MAX_PATH]{};
    GetEnvironmentVariableA("LOCALAPPDATA", Appdata, MAX_PATH);
    return std::string(Appdata) + "\\Orion\\autoexec.lua";
}

std::string DispatchOp(OpCode Op, const std::string& Payload)
{
    switch (Op)
    {
    case OpCode::PING:
        return JsonOk("\"pong\"");

    case OpCode::EXECUTE:
    {
        const std::string Script = ExtractString(Payload, "script");
        if (Script.empty())
            return JsonErr("empty script");
        task_scheduler::RequestExecution(Script);
        return JsonOk("\"queued\"");
    }

    case OpCode::EXECUTE_ASYNC:
    {
        const std::string Script = ExtractString(Payload, "script");
        if (Script.empty())
            return JsonErr("empty script");
        task_scheduler::RequestExecution(Script);
        return JsonOk("\"fired\"");
    }

    case OpCode::EVAL:
    {
        const std::string Expr = ExtractString(Payload, "script");
        if (Expr.empty())
            return JsonErr("empty expression");
        std::ostringstream Wrapped;
        Wrapped << R"(__orion_result('{"ok":true,"value":"' .. tostring((function() )" << Expr << R"( end)()) .. '"}'))";
        task_scheduler::RequestExecution(Wrapped.str());
        auto Result = ResultChannel::Wait(5000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::ABORT:
        return JsonOk("\"not implemented\"");

    case OpCode::SAVE_SCRIPT:
    {
        EnsureScriptsFolder();
        const std::string Name   = ExtractString(Payload, "name");
        const std::string Script = ExtractString(Payload, "script");
        if (Name.empty() || Script.empty())
            return JsonErr("missing name or script");
        const std::string Path = ScriptsFolder() + "\\" + Name + ".lua";
        std::ofstream F(Path, std::ios::out | std::ios::trunc);
        if (!F)
            return JsonErr("failed to write file");
        F << Script;
        return JsonOk("\"saved\"");
    }

    case OpCode::LOAD_SCRIPT:
    {
        const std::string Name = ExtractString(Payload, "name");
        if (Name.empty())
            return JsonErr("missing name");
        const std::string Path = ScriptsFolder() + "\\" + Name + ".lua";
        std::ifstream F(Path);
        if (!F)
            return JsonErr("script not found");
        std::string Content((std::istreambuf_iterator<char>(F)), std::istreambuf_iterator<char>());
        return JsonOk(JsonStr(Content));
    }

    case OpCode::LIST_SCRIPTS:
    {
        EnsureScriptsFolder();
        std::ostringstream Out;
        Out << "[";
        bool First = true;
        for (const auto& Entry : fs::directory_iterator(ScriptsFolder()))
        {
            if (Entry.path().extension() == ".lua")
            {
                if (!First) Out << ",";
                Out << JsonStr(Entry.path().stem().string());
                First = false;
            }
        }
        Out << "]";
        return JsonOk(Out.str());
    }

    case OpCode::DELETE_SCRIPT:
    {
        const std::string Name = ExtractString(Payload, "name");
        if (Name.empty())
            return JsonErr("missing name");
        const std::string Path = ScriptsFolder() + "\\" + Name + ".lua";
        fs::remove(Path);
        return JsonOk("\"deleted\"");
    }

    case OpCode::SET_AUTOEXEC:
    {
        const std::string Script = ExtractString(Payload, "script");
        std::ofstream F(AutoexecPath(), std::ios::out | std::ios::trunc);
        if (!F)
            return JsonErr("failed to write autoexec");
            F << Script;
        return JsonOk("\"saved\"");
    }

    case OpCode::GET_AUTOEXEC:
    {
        std::ifstream F(AutoexecPath());
        if (!F)
            return JsonOk("\"\"");
        std::string Content((std::istreambuf_iterator<char>(F)), std::istreambuf_iterator<char>());
        return JsonOk(JsonStr(Content));
    }

    case OpCode::CLEAR_AUTOEXEC:
    {
        fs::remove(AutoexecPath());
        return JsonOk("\"cleared\"");
    }

    case OpCode::TESTUNC:
    {
        const std::string Func = ExtractString(Payload, "function");
        if (Func.empty())
            return JsonErr("missing function");
        std::ostringstream Script;
        Script << R"(__orion_result('{"ok":true,"exists":' .. tostring(type()" << Func << R"() == "function") .. '}'))";
        task_scheduler::RequestExecution(Script.str());
        auto Result = ResultChannel::Wait(5000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::TESTEXISTING:
    {
        const std::string FuncsJson = ExtractString(Payload, "functions");
        std::ostringstream Script;
        Script << R"(
local funcs = )" << FuncsJson << R"(
local results = {}
for _, name in ipairs(funcs) do
    local ok = pcall(function()
        local v = load("return " .. name)()
        results[#results+1] = '"' .. name .. '":' .. tostring(type(v) == "function")
    end)
    if not ok then
        results[#results+1] = '"' .. name .. '":false'
    end
end
__orion_result('{"ok":true,"results":{' .. table.concat(results, ",") .. '}}')
)";
        task_scheduler::RequestExecution(Script.str());
        auto Result = ResultChannel::Wait(8000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::RUN_UNC_SUITE:
    {
        const std::string Script = R"(
local unc = {
    "hookfunction","newcclosure","iscclosure","islclosure","isexecutorclosure",
    "checkcaller","clonefunction","loadstring","getgc","getgenv","getrenv",
    "getrobloxenv","getsenv","getstateenv","getfenv","setfenv",
    "getrawmetatable","setrawmetatable","setreadonly","isreadonly","makewriteable",
    "getnamecallmethod","setnamecallmethod","getspecialinfo",
    "getprops","gethiddenprop","sethiddenprop",
    "getconnections","getboundfunction","replicatesignal","firesignal","disableconnection","enableconnection",
    "fireclickdetector","firetouchinterest","fireproximityprompt",
    "getscripts","getloadedmodules","getrunningscripts",
    "decompile","dumpstring",
    "request","http_request",
    "readfile","writefile","appendfile","loadfile","listfiles","isfile","isfolder","makefolder","delfolder","delfile",
    "setclipboard","getclipboard",
    "setfpscap","getfpscap",
    "queue_on_teleport","queueonteleport",
    "getmouseposition","mouse1click","mouse1press","mouse1release","mouse2click","mouse2press","mouse2release","mousescroll","mousemoverel","mousemoveabs",
    "keypress","keyrelease","sendkey",
    "Drawing","cleardrawcache",
    "WebSocket",
    "getsynasset","getcustomasset",
    "crypt",
    "cache",
    "debug",
}
local results = {}
for _, name in ipairs(unc) do
    local exists = false
    pcall(function()
        local v = load("return " .. name)()
        exists = type(v) == "function" or type(v) == "table"
    end)
    results[#results+1] = '"' .. name .. '":' .. tostring(exists)
end
__orion_result('{"ok":true,"results":{' .. table.concat(results, ",") .. '}}')
)";
        task_scheduler::RequestExecution(Script);
        auto Result = ResultChannel::Wait(10000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::TEST_CUSTOM:
    {
        const std::string Expr = ExtractString(Payload, "expression");
        if (Expr.empty())
            return JsonErr("missing expression");
        std::ostringstream Script;
        Script << R"(
local ok, val = pcall(function() return )" << Expr << R"( end)
if ok then
    __orion_result('{"ok":true,"truthy":' .. tostring(val and val ~= false) .. '}')
else
    __orion_result('{"ok":false,"error":"' .. tostring(val) .. '"}')
end
)";
        task_scheduler::RequestExecution(Script.str());
        auto Result = ResultChannel::Wait(5000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::LISTFUNCS:
    {
        const std::string Script = R"(
local funcs = {}
for k, v in pairs(getgenv()) do
    if type(v) == "function" then
        funcs[#funcs+1] = '"' .. tostring(k) .. '"'
    end
end
__orion_result('{"ok":true,"functions":[' .. table.concat(funcs, ",") .. ']}')
)";
        task_scheduler::RequestExecution(Script);
        auto Result = ResultChannel::Wait(5000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::DECOMPILE:
    {
        const std::string Path = ExtractString(Payload, "path");
        if (Path.empty())
            return JsonErr("missing path");
        std::ostringstream Script;
        Script << R"(
local function escape(s)
    return tostring(s):gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n')
end
local ok, result = pcall(function()
    local inst = game.)" << Path << R"(
    return decompile(inst)
end)
if ok then
    __orion_result('{"ok":true,"source":"' .. escape(result) .. '"}')
else
    __orion_result('{"ok":false,"error":"' .. escape(tostring(result)) .. '"}')
end
)";
        task_scheduler::RequestExecution(Script.str());
        auto Result = ResultChannel::Wait(10000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::GET_GLOBALS:
    {
        const std::string Script = R"(
local function escape(s)
    return tostring(s):gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n')
end
local entries = {}
for k, v in pairs(getgenv()) do
    entries[#entries+1] = '"' .. escape(tostring(k)) .. '":"' .. escape(tostring(v)) .. '"'
end
__orion_result('{"ok":true,"globals":{' .. table.concat(entries, ",") .. '}}')
)";
        task_scheduler::RequestExecution(Script);
        auto Result = ResultChannel::Wait(5000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::GET_IDENTITY:
    {
        const std::string Script = R"(
local id = identifyexecutor and identifyexecutor() or "unknown"
local level = getcalllevel and getcalllevel() or -1
__orion_result('{"ok":true,"executor":"' .. tostring(id) .. '","level":' .. tostring(level) .. '}')
)";
        task_scheduler::RequestExecution(Script);
        auto Result = ResultChannel::Wait(3000);
        return Result.value_or(JsonErr("timeout"));
    }

    case OpCode::GET_CACHE_STATS:
        return JsonOk("\"not exposed\"");

    case OpCode::HOOK_CLOSURE:
    {
        const std::string Target = ExtractString(Payload, "target");
        const std::string Hook   = ExtractString(Payload, "hook");
        if (Target.empty() || Hook.empty())
            return JsonErr("missing target or hook");
        return Hooks::HookClosure(Target, Hook);
    }

    case OpCode::UNHOOK_CLOSURE:
    {
        const std::string Target = ExtractString(Payload, "target");
        if (Target.empty())
            return JsonErr("missing target");
        return Hooks::UnhookClosure(Target);
    }

    case OpCode::LIST_HOOKS:
        return Hooks::ListHooks();

    case OpCode::RSPY_START:
        return RSpy::Start();

    case OpCode::RSPY_STOP:
        return RSpy::Stop();

    case OpCode::RSPY_FLUSH:
        return RSpy::Flush();

    case OpCode::FIRE_REMOTE:
    {
        const std::string Path = ExtractString(Payload, "path");
        const std::string Args = ExtractString(Payload, "args");
        if (Path.empty())
            return JsonErr("missing path");
        return Remotes::FireRemote(Path, Args);
    }

    case OpCode::FIRE_REMOTE_ALL:
    {
        const std::string ClassName = ExtractString(Payload, "class");
        const std::string Args      = ExtractString(Payload, "args");
        if (ClassName.empty())
            return JsonErr("missing class");
        return Remotes::FireRemoteAll(ClassName, Args);
    }

    case OpCode::READ_WORKSPACE:
    {
        const std::string Path  = ExtractString(Payload, "path");
        const int         Depth = ExtractInt(Payload, "depth", 2);
        return WorkspaceReader::ReadWorkspace(Path.empty() ? "Workspace" : Path, Depth);
    }

    case OpCode::READ_INSTANCE:
    {
        const std::string Path = ExtractString(Payload, "path");
        if (Path.empty())
            return JsonErr("missing path");
        return WorkspaceReader::ReadInstance(Path);
    }

    case OpCode::READ_SCRIPTS:
        return WorkspaceReader::ReadScripts();

    case OpCode::GET_LOGS:
        return JsonOk("\"use diagnostics system\"");

    default:
        return JsonErr("unknown opcode");
    }
}

void HandleClient(SOCKET ClientSocket)
{
    char ReceivedToken[kTokenBytes]{};
    if (!ReadExact(ClientSocket, ReceivedToken, sizeof(ReceivedToken)) || !TokenMatches(ReceivedToken))
    {
        LOGF("Communication", "Rejected connection: bad token");
        closesocket(ClientSocket);
        return;
    }

    uint8_t OpByte = 0;
    if (!ReadExact(ClientSocket, &OpByte, 1))
    {
        closesocket(ClientSocket);
        return;
    }

    uint32_t NetLen = 0;
    if (!ReadExact(ClientSocket, &NetLen, sizeof(NetLen)))
    {
        closesocket(ClientSocket);
        return;
    }

    uint32_t PayloadLen = ntohl(NetLen);
    if (PayloadLen > 8 * 1024 * 1024)
    {
        closesocket(ClientSocket);
        return;
    }

    std::string Payload;
    if (PayloadLen > 0)
    {
        Payload.resize(PayloadLen);
        if (!ReadExact(ClientSocket, Payload.data(), PayloadLen))
        {
            closesocket(ClientSocket);
            return;
        }
    }

    const OpCode Op     = static_cast<OpCode>(OpByte);
    const std::string Response = DispatchOp(Op, Payload);
    SendResponse(ClientSocket, true, Response);
    closesocket(ClientSocket);
}

void TcpServer()
{
    WSADATA Wsa;
    if (WSAStartup(MAKEWORD(2, 2), &Wsa) != 0)
        return;

    g_Token = GenerateToken();
    WriteTokenFile(g_Token);

    addrinfo Hints{};
    addrinfo* Result = nullptr;
    Hints.ai_family   = AF_INET;
    Hints.ai_socktype = SOCK_STREAM;
    Hints.ai_protocol = IPPROTO_TCP;
    Hints.ai_flags    = AI_PASSIVE;

    if (getaddrinfo("127.0.0.1", "6969", &Hints, &Result) != 0)
    {
        WSACleanup();
        return;
    }

    SOCKET ListenSocket = socket(Result->ai_family, Result->ai_socktype, Result->ai_protocol);
    if (ListenSocket == INVALID_SOCKET)
    {
        freeaddrinfo(Result);
        WSACleanup();
        return;
    }

    if (bind(ListenSocket, Result->ai_addr, static_cast<int>(Result->ai_addrlen)) == SOCKET_ERROR)
    {
        LOGF("Communication", "TCP bind failed: %d", WSAGetLastError());
        closesocket(ListenSocket);
        freeaddrinfo(Result);
        WSACleanup();
        return;
    }

    freeaddrinfo(Result);

    if (listen(ListenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        closesocket(ListenSocket);
        WSACleanup();
        return;
    }

    LOGF("Communication", "Listening on 127.0.0.1:6969");

    while (true)
    {
        SOCKET ClientSocket = accept(ListenSocket, nullptr, nullptr);
        if (ClientSocket == INVALID_SOCKET)
        {
            Sleep(100);
            continue;
        }
        std::thread(HandleClient, ClientSocket).detach();
    }

    closesocket(ListenSocket);
    WSACleanup();
}
}

void Communication::Initialize()
{
    std::thread(TcpServer).detach();
}

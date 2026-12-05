#include "core/features/remotes/remotes.hpp"
#include "core/features/result_channel.hpp"
#include "core/scheduler/scheduler.hpp"

#include <sstream>
#include <string>

namespace Remotes
{
std::string FireRemote(const std::string& Path, const std::string& ArgsLua)
{
    std::ostringstream Script;
    Script << R"(
local ok, err = pcall(function()
    local remote = game)" << (Path.empty() || Path[0] == ':' ? "" : ":FindFirstChild(\"" + Path + "\", true) or ") << "game." << Path << R"(
    if not remote then error("remote not found") end
    local args = {)" << ArgsLua << R"(}
    if remote:IsA("RemoteEvent") or remote:IsA("UnreliableRemoteEvent") then
        remote:FireServer(table.unpack(args))
    elseif remote:IsA("RemoteFunction") then
        remote:InvokeServer(table.unpack(args))
    else
        error("not a remote")
    end
end)
if ok then
    __orion_result('{"ok":true}')
else
    __orion_result('{"ok":false,"error":"' .. tostring(err) .. '"}')
end
)";

    task_scheduler::RequestExecution(Script.str());
    auto Result = ResultChannel::Wait(5000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}

std::string FireRemoteAll(const std::string& ClassName, const std::string& ArgsLua)
{
    std::ostringstream Script;
    Script << R"(
local fired = 0
for _, obj in ipairs(game:GetDescendants()) do
    if obj:IsA(")" << ClassName << R"(") then
        pcall(function()
            local args = {)" << ArgsLua << R"(}
            if obj:IsA("RemoteEvent") or obj:IsA("UnreliableRemoteEvent") then
                obj:FireServer(table.unpack(args))
            elseif obj:IsA("RemoteFunction") then
                obj:InvokeServer(table.unpack(args))
            end
            fired = fired + 1
        end)
    end
end
__orion_result('{"ok":true,"fired":' .. tostring(fired) .. '}')
)";

    task_scheduler::RequestExecution(Script.str());
    auto Result = ResultChannel::Wait(8000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}
}

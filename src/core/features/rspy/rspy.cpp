#include "core/features/rspy/rspy.hpp"
#include "core/features/result_channel.hpp"
#include "core/scheduler/scheduler.hpp"

#include <string>

namespace RSpy
{
std::string Start()
{
    const std::string Script = R"(
_G.__orion_rspy_buffer = {}
_G.__orion_rspy_active = true

local function serialize(...)
    local args = {...}
    local parts = {}
    for i, v in ipairs(args) do
        parts[i] = tostring(v)
    end
    return table.concat(parts, ", ")
end

local function escape(s)
    return s:gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n')
end

for _, obj in ipairs(game:GetDescendants()) do
    if obj:IsA("RemoteEvent") or obj:IsA("RemoteFunction") or obj:IsA("UnreliableRemoteEvent") then
        local remoteName = obj:GetFullName()
        local remoteClass = obj.ClassName
        pcall(function()
            hookfunction(obj.FireServer, function(self, ...)
                if _G.__orion_rspy_active then
                    table.insert(_G.__orion_rspy_buffer, {
                        remote = remoteName,
                        class  = remoteClass,
                        dir    = "out",
                        args   = escape(serialize(...)),
                        t      = tick()
                    })
                end
                return hookfunction.original(self, ...)
            end)
        end)
        pcall(function()
            hookfunction(obj.OnClientEvent, function(self, ...)
                if _G.__orion_rspy_active then
                    table.insert(_G.__orion_rspy_buffer, {
                        remote = remoteName,
                        class  = remoteClass,
                        dir    = "in",
                        args   = escape(serialize(...)),
                        t      = tick()
                    })
                end
                return hookfunction.original(self, ...)
            end)
        end)
    end
end

__orion_result('{"ok":true}')
)";

    task_scheduler::RequestExecution(Script);
    auto Result = ResultChannel::Wait(8000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}

std::string Stop()
{
    const std::string Script = R"(
_G.__orion_rspy_active = false
__orion_result('{"ok":true}')
)";

    task_scheduler::RequestExecution(Script);
    auto Result = ResultChannel::Wait(3000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}

std::string Flush()
{
    const std::string Script = R"(
local buf = _G.__orion_rspy_buffer or {}
local entries = {}
for _, e in ipairs(buf) do
    table.insert(entries, string.format(
        '{"remote":"%s","class":"%s","dir":"%s","args":"%s","t":%.3f}',
        e.remote, e.class, e.dir, e.args, e.t
    ))
end
_G.__orion_rspy_buffer = {}
__orion_result('{"ok":true,"events":[' .. table.concat(entries, ",") .. ']}')
)";

    task_scheduler::RequestExecution(Script);
    auto Result = ResultChannel::Wait(5000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}
}

#include "core/features/hooks/hooks.hpp"
#include "core/features/result_channel.hpp"
#include "core/scheduler/scheduler.hpp"

#include <sstream>
#include <string>

namespace Hooks
{
std::string HookClosure(const std::string& Target, const std::string& HookSource)
{
    std::ostringstream Script;
    Script << R"(
local function __resolve(path)
    local obj = getfenv and getfenv(0) or _G
    for part in path:gmatch("[^%.]+") do
        obj = obj[part]
        if obj == nil then return nil end
    end
    return obj
end
if not _G.__orion_hooks then _G.__orion_hooks = {} end
local orig = __resolve(")" << Target << R"(")
if type(orig) ~= "function" then
    __orion_result('{"ok":false,"error":"target not a function"}')
    return
end
local hookFn = (function(original)
)" << HookSource << R"(
end)(orig)
hookfunction(orig, hookFn)
_G.__orion_hooks[")" << Target << R"("] = true
__orion_result('{"ok":true}')
)";

    task_scheduler::RequestExecution(Script.str());
    auto Result = ResultChannel::Wait(5000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}

std::string UnhookClosure(const std::string& Target)
{
    std::ostringstream Script;
    Script << R"(
if _G.__orion_hooks and _G.__orion_hooks[")" << Target << R"("] then
    _G.__orion_hooks[")" << Target << R"("] = nil
end
__orion_result('{"ok":true}')
)";

    task_scheduler::RequestExecution(Script.str());
    auto Result = ResultChannel::Wait(5000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}

std::string ListHooks()
{
    const std::string Script = R"(
local hooks = _G.__orion_hooks or {}
local parts = {}
for k, _ in pairs(hooks) do
    table.insert(parts, '"' .. k .. '"')
end
__orion_result('{"ok":true,"hooks":[' .. table.concat(parts, ",") .. ']}')
)";

    task_scheduler::RequestExecution(Script);
    auto Result = ResultChannel::Wait(5000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}
}

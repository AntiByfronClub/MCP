#include "core/features/workspace/workspace_reader.hpp"
#include "core/features/result_channel.hpp"
#include "core/scheduler/scheduler.hpp"

#include <sstream>
#include <string>

namespace WorkspaceReader
{
std::string ReadWorkspace(const std::string& Path, int Depth)
{
    std::ostringstream Script;
    Script << R"(
local function escape(s)
    return tostring(s):gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n')
end
local function walk(inst, depth)
    if depth < 0 then return "null" end
    local children = {}
    for _, child in ipairs(inst:GetChildren()) do
        table.insert(children, walk(child, depth - 1))
    end
    return string.format(
        '{"name":"%s","class":"%s","children":[%s]}',
        escape(inst.Name), escape(inst.ClassName), table.concat(children, ",")
    )
end
local root = game.)" << Path << R"(
__orion_result('{"ok":true,"tree":' .. walk(root, )" << Depth << R"() .. '}')
)";

    task_scheduler::RequestExecution(Script.str());
    auto Result = ResultChannel::Wait(8000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}

std::string ReadInstance(const std::string& Path)
{
    std::ostringstream Script;
    Script << R"(
local function escape(s)
    return tostring(s):gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n')
end
local ok, inst = pcall(function() return game.)" << Path << R"( end)
if not ok or not inst then
    __orion_result('{"ok":false,"error":"instance not found"}')
    return
end
local props = {}
local propNames = {"Name","ClassName","Parent","Archivable"}
for _, p in ipairs(propNames) do
    pcall(function()
        props[#props+1] = '"' .. p .. '":"' .. escape(tostring(inst[p])) .. '"'
    end)
end
local children = {}
for _, c in ipairs(inst:GetChildren()) do
    children[#children+1] = '"' .. escape(c.Name) .. ':' .. escape(c.ClassName) .. '"'
end
__orion_result(string.format(
    '{"ok":true,"name":"%s","class":"%s","props":{%s},"children":[%s]}',
    escape(inst.Name), escape(inst.ClassName),
    table.concat(props, ","), table.concat(children, ",")
))
)";

    task_scheduler::RequestExecution(Script.str());
    auto Result = ResultChannel::Wait(5000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}

std::string ReadScripts()
{
    const std::string Script = R"(
local function escape(s)
    return tostring(s):gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n')
end
local scripts = {}
for _, obj in ipairs(game:GetDescendants()) do
    if obj:IsA("LocalScript") or obj:IsA("ModuleScript") or obj:IsA("Script") then
        local src = ""
        pcall(function() src = decompile and decompile(obj) or obj.Source end)
        table.insert(scripts, string.format(
            '{"path":"%s","class":"%s","source":"%s"}',
            escape(obj:GetFullName()), escape(obj.ClassName), escape(src)
        ))
    end
end
__orion_result('{"ok":true,"scripts":[' .. table.concat(scripts, ",") .. ']}')
)";

    task_scheduler::RequestExecution(Script);
    auto Result = ResultChannel::Wait(10000);
    return Result.value_or(R"({"ok":false,"error":"timeout"})");
}
}

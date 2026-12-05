#pragma once

#include <string>

namespace Hooks
{
std::string HookClosure(const std::string& Target, const std::string& HookSource);
std::string UnhookClosure(const std::string& Target);
std::string ListHooks();
}

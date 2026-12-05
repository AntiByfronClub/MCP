#pragma once

#include <string>

namespace Remotes
{
std::string FireRemote(const std::string& Path, const std::string& ArgsLua);
std::string FireRemoteAll(const std::string& ClassName, const std::string& ArgsLua);
}

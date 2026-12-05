#pragma once

#include <string>

namespace WorkspaceReader
{
std::string ReadWorkspace(const std::string& Path, int Depth);
std::string ReadInstance(const std::string& Path);
std::string ReadScripts();
}

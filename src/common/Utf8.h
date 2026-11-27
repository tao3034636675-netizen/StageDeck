#pragma once

#include <string>

namespace stagedeck {

std::string wideToUtf8(const std::wstring& w);
std::wstring utf8ToWide(const std::string& s);

} // namespace stagedeck

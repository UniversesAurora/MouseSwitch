#pragma once
#include "platform.hpp"
bool EditRules(HINSTANCE instance, HWND owner, HWND& window, Config& config, const std::vector<Mouse>& mice, const std::vector<MouseSource>& sources);
std::vector<std::wstring> MouseLabels(const std::vector<Mouse>& mice);

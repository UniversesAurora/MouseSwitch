#pragma once

#include "platform.hpp"

void InitializeSourcePicker(HWND dialog, LinkScope scope);
std::vector<size_t> FillSourcePicker(HWND dialog, const std::vector<MouseSource>& sources,
    const Mouse* target, const std::vector<SourceRef>& checked);
std::vector<SourceRef> CheckedSourcePicker(HWND dialog, const std::vector<MouseSource>& sources,
    const std::vector<size_t>& visible);
bool EditConditionRule(HINSTANCE instance, HWND owner, Rule& draft,
    const std::vector<Mouse>& mice, const std::vector<MouseSource>& sources);

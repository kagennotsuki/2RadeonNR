// CameraFilters - global user preset store.
//
// Built-in looks live in presets.h. This module adds named user presets in a
// shared file under %LOCALAPPDATA%\CameraFilters\presets.ini, so the same
// library is available to every game. The active preset name can be remembered
// per game in CameraFilters.ini [Games].
#pragma once

#include <string>

#include "presets.h"

namespace cfx {
namespace preset_store {

struct Entry {
    std::string name;
    Preset values;
};

// Re-reads the global file (safe to call repeatedly; UI thread only).
void LoadAll();
int Count();
const Entry* Get(int index);
int Find(const char* name); // case-insensitive; -1 when missing
bool Save(const char* name, const Preset& values); // add or replace by name
bool Delete(int index);
const char* PathUtf8();

} // namespace preset_store
} // namespace cfx

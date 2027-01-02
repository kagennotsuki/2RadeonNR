#pragma once
#include <atomic>
#include <cstdint>
namespace cfx::hdrstats {
inline std::atomic<unsigned> submitted{}, lastExtras{};
inline std::atomic<uint64_t> bytes{}, links{}, edge{}, completed{}, rejected{};
}

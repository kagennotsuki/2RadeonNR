#pragma once
#include <atomic>
namespace R3Core {
using Sink = void (*)(const char*, unsigned long long, int, const char*, void*, void*, void*);
inline std::atomic<Sink> sink{nullptr};
inline void emit(const char* event, unsigned long long feature, int value, const char* reason,
                 void* list=nullptr, void* closeFn=nullptr, void* resetFn=nullptr) {
    if (auto fn=sink.load()) fn(event,feature,value,reason,list,closeFn,resetFn);
}
}

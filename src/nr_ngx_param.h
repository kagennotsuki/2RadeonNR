#pragma once
#include <d3d12.h>
struct ID3D11Resource;
struct NgxParam {
    virtual void Set(const char* n, unsigned long long v) = 0;
    virtual void Set(const char* n, float v) = 0;
    virtual void Set(const char* n, double v) = 0;
    virtual void Set(const char* n, unsigned int v) = 0;
    virtual void Set(const char* n, int v) = 0;
    virtual void Set(const char* n, ID3D11Resource* v) = 0;
    virtual void Set(const char* n, ID3D12Resource* v) = 0;
    virtual void Set(const char* n, void* v) = 0;
    virtual int  Get(const char* n, unsigned long long* o) const = 0;
    virtual int  Get(const char* n, float* o) const = 0;
    virtual int  Get(const char* n, double* o) const = 0;
    virtual int  Get(const char* n, unsigned int* o) const = 0;
    virtual int  Get(const char* n, int* o) const = 0;
    virtual int  Get(const char* n, ID3D11Resource** o) const = 0;
    virtual int  Get(const char* n, ID3D12Resource** o) const = 0;
    virtual int  Get(const char* n, void** o) const = 0;
    virtual void Reset() = 0;
};


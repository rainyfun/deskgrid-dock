#pragma once

#include <string>

namespace dg {

class SingleInstance {
public:
    explicit SingleInstance(const wchar_t* mutexName = L"Local\\DeskGridDockNativeV2_SingleInstance");
    ~SingleInstance();

    SingleInstance(const SingleInstance&) = delete;
    SingleInstance& operator=(const SingleInstance&) = delete;

    bool IsPrimary() const { return isPrimary_; }

private:
    void* handle_ = nullptr;
    bool isPrimary_ = false;
};

} // namespace dg

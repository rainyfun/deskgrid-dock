#include "app/single_instance.h"

#include <Windows.h>

namespace dg {

SingleInstance::SingleInstance(const wchar_t* mutexName) {
    HANDLE h = CreateMutexW(nullptr, TRUE, mutexName);
    if (h != nullptr) {
        handle_ = h;
        isPrimary_ = (GetLastError() != ERROR_ALREADY_EXISTS);
    }
}

SingleInstance::~SingleInstance() {
    if (handle_ != nullptr) {
        HANDLE h = static_cast<HANDLE>(handle_);
        if (isPrimary_) {
            ReleaseMutex(h);
        }
        CloseHandle(h);
        handle_ = nullptr;
    }
}

} // namespace dg

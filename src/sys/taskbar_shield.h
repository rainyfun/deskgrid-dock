#pragma once

#include <Windows.h>

#include <string>
#include <unordered_map>

namespace dg {

class TaskbarShield {
public:
    static TaskbarShield& Instance();

    void RecoverOrphanBackupOnBoot();
    void ForceRestoreIfCloaked();
    bool Hide();
    bool Restore();
    bool SetHidden(bool hidden);
    bool IsHidden() const { return hidden_; }
    void GuardTick();

    static std::wstring BackupFilePath();

private:
    TaskbarShield() = default;
    ~TaskbarShield();

    TaskbarShield(const TaskbarShield&) = delete;
    TaskbarShield& operator=(const TaskbarShield&) = delete;

    void SaveBackup();
    void DeleteBackup();
    bool LoadBackup();
    void CloakHwnd(HWND hwnd);
    void UncloakHwnd(HWND hwnd);

    bool hidden_ = false;
    bool hasBackup_ = false;
    UINT origAbmState_ = 0;
    RECT origWorkArea_{};
    RECT monitorRect_{};
    LONG origPrimaryExStyle_ = 0;
    bool hasOrigPrimaryExStyle_ = false;
    std::unordered_map<uintptr_t, LONG> origExStyles_;
};

} // namespace dg

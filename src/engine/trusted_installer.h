#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>

namespace sc {

// Checks if current process has elevated Administrator privileges.
bool is_process_elevated();

// Enables SeBackupPrivilege, SeRestorePrivilege, SeTakeOwnershipPrivilege,
// SeSecurityPrivilege, SeDebugPrivilege, SeImpersonatePrivilege on a token (or current process).
bool enable_backup_restore_privileges(HANDLE hToken = nullptr);

// Takes ownership of a protected file/dir and grants Administrators Full Control (for ERROR_ACCESS_DENIED recovery).
bool take_ownership_and_grant_admin(const std::wstring& path_long);

// Holds a duplicated NT SERVICE\TrustedInstaller impersonation token that any I/O worker
// thread can impersonate safely (and cleanly revert on scope exit).
class TrustedInstallerContext {
public:
    TrustedInstallerContext() = default;
    ~TrustedInstallerContext();

    TrustedInstallerContext(const TrustedInstallerContext&) = delete;
    TrustedInstallerContext& operator=(const TrustedInstallerContext&) = delete;

    // Attempts to acquire NT SERVICE\TrustedInstaller token (starts service if stopped & enabled).
    // Falls back gracefully to SeBackupPrivilege/SeRestorePrivilege on Admin if TI service is disabled/XP.
    bool acquire(std::wstring& status_msg);
    void release();

    bool has_trusted_installer() const { return ti_token_ != nullptr; }
    bool has_backup_privs() const { return backup_privs_ok_; }
    HANDLE token() const { return ti_token_; }

    // RAII per-thread impersonator so worker threads run CreateFileW under TrustedInstaller!
    class ThreadGuard {
    public:
        explicit ThreadGuard(const TrustedInstallerContext* ctx);
        ~ThreadGuard();
    private:
        bool impersonating_{false};
    };

private:
    HANDLE ti_token_{nullptr};
    bool backup_privs_ok_{false};
};

} // namespace sc

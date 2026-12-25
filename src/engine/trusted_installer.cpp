#include "trusted_installer.h"
#include <aclapi.h>
#include <tlhelp32.h>
#include <cwctype>

namespace sc {

namespace {

bool enable_single_privilege(HANDLE hToken, const wchar_t* priv_name) {
    LUID luid{};
    if (!LookupPrivilegeValueW(nullptr, priv_name, &luid)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    return GetLastError() == ERROR_SUCCESS;
}

DWORD find_process_pid_by_name(const wchar_t* target_exe) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, target_exe) == 0) {
                found = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool start_trusted_installer_service(DWORD& out_pid, std::wstring& err_msg) {
    out_pid = 0;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        err_msg = L"OpenSCManager failed (err=" + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    SC_HANDLE svc = OpenServiceW(scm, L"TrustedInstaller", SERVICE_QUERY_STATUS | SERVICE_START);
    if (!svc) {
        DWORD e = GetLastError();
        CloseServiceHandle(scm);
        err_msg = (e == ERROR_SERVICE_DOES_NOT_EXIST)
            ? L"TrustedInstaller service not present (XP/2003)"
            : (L"OpenService(TrustedInstaller) failed (err=" + std::to_wstring(e) + L")");
        return false;
    }

    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
        if (ssp.dwCurrentState == SERVICE_STOPPED) {
            if (!StartServiceW(svc, 0, nullptr)) {
                DWORD e = GetLastError();
                if (e != ERROR_SERVICE_ALREADY_RUNNING) {
                    err_msg = (e == ERROR_SERVICE_DISABLED)
                        ? L"TrustedInstaller service is disabled"
                        : (L"StartService(TrustedInstaller) failed (err=" + std::to_wstring(e) + L")");
                    CloseServiceHandle(svc);
                    CloseServiceHandle(scm);
                    return false;
                }
            }
        }
        // Wait up to 3 seconds for TrustedInstaller to reach SERVICE_RUNNING with a valid PID
        for (int i = 0; i < 30; ++i) {
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) &&
                ssp.dwCurrentState == SERVICE_RUNNING && ssp.dwProcessId != 0) {
                out_pid = ssp.dwProcessId;
                break;
            }
            Sleep(100);
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (out_pid == 0) {
        out_pid = find_process_pid_by_name(L"TrustedInstaller.exe");
    }
    if (out_pid == 0) {
        err_msg = L"TrustedInstaller.exe PID not running";
        return false;
    }
    return true;
}

} // namespace

bool is_process_elevated() {
    BOOL is_admin = FALSE;
    SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
    PSID admin_group = nullptr;
    if (AllocateAndInitializeSid(&nt_auth, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                 0, 0, 0, 0, 0, 0, &admin_group)) {
        CheckTokenMembership(nullptr, admin_group, &is_admin);
        FreeSid(admin_group);
    }
    return is_admin != FALSE;
}

bool enable_backup_restore_privileges(HANDLE hToken) {
    HANDLE tok = hToken;
    bool close_tok = false;
    if (!tok) {
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
            return false;
        }
        close_tok = true;
    }

    bool ok_b = enable_single_privilege(tok, SE_BACKUP_NAME);
    bool ok_r = enable_single_privilege(tok, SE_RESTORE_NAME);
    enable_single_privilege(tok, SE_TAKE_OWNERSHIP_NAME);
    enable_single_privilege(tok, SE_SECURITY_NAME);
    enable_single_privilege(tok, SE_DEBUG_NAME);
    enable_single_privilege(tok, SE_IMPERSONATE_NAME);

    if (close_tok) CloseHandle(tok);
    return ok_b || ok_r;
}

bool take_ownership_and_grant_admin(const std::wstring& path_long) {
    enable_backup_restore_privileges();
    SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
    PSID admin_sid = nullptr;
    if (!AllocateAndInitializeSid(&nt_auth, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                  0, 0, 0, 0, 0, 0, &admin_sid)) {
        return false;
    }

    // 1. Take ownership
    SetNamedSecurityInfoW(const_cast<LPWSTR>(path_long.c_str()), SE_FILE_OBJECT,
                          OWNER_SECURITY_INFORMATION, admin_sid, nullptr, nullptr, nullptr);

    // 2. Grant Administrators Full Control on the DACL
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = FILE_ALL_ACCESS;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(admin_sid);

    PACL old_dacl = nullptr, new_dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    GetNamedSecurityInfoW(path_long.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                          nullptr, nullptr, &old_dacl, nullptr, &sd);
    DWORD rc = SetEntriesInAclW(1, &ea, old_dacl, &new_dacl);
    bool ok = false;
    if (rc == ERROR_SUCCESS && new_dacl) {
        ok = (SetNamedSecurityInfoW(const_cast<LPWSTR>(path_long.c_str()), SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl, nullptr) == ERROR_SUCCESS);
        LocalFree(new_dacl);
    }
    if (sd) LocalFree(sd);
    FreeSid(admin_sid);
    return ok;
}

TrustedInstallerContext::~TrustedInstallerContext() {
    release();
}

void TrustedInstallerContext::release() {
    if (ti_token_) {
        CloseHandle(ti_token_);
        ti_token_ = nullptr;
    }
    backup_privs_ok_ = false;
}

bool TrustedInstallerContext::acquire(std::wstring& status_msg) {
    release();
    if (!is_process_elevated()) {
        status_msg = L"Not running as Administrator (run elevated for TrustedInstaller)";
        return false;
    }

    backup_privs_ok_ = enable_backup_restore_privileges();

    // 1. Ensure TrustedInstaller service is running
    DWORD ti_pid = 0;
    std::wstring svc_err;
    if (!start_trusted_installer_service(ti_pid, svc_err)) {
        status_msg = svc_err + (backup_privs_ok_ ? L" - fallback: Admin SeBackup/SeRestore active" : L"");
        return false;
    }

    // 2. Temporarily impersonate SYSTEM via winlogon.exe so OpenProcessToken on TrustedInstaller succeeds
    DWORD sys_pid = find_process_pid_by_name(L"winlogon.exe");
    if (sys_pid == 0) sys_pid = find_process_pid_by_name(L"services.exe");
    HANDLE hSysImp = nullptr;
    if (sys_pid != 0) {
        HANDLE hSysProc = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, sys_pid);
        if (hSysProc) {
            HANDLE hSysTok = nullptr;
            if (OpenProcessToken(hSysProc, TOKEN_DUPLICATE | TOKEN_QUERY, &hSysTok)) {
                DuplicateTokenEx(hSysTok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenImpersonation, &hSysImp);
                CloseHandle(hSysTok);
            }
            CloseHandle(hSysProc);
        }
    }

    bool impersonated_sys = false;
    if (hSysImp) {
        impersonated_sys = (SetThreadToken(nullptr, hSysImp) != FALSE);
    }

    // 3. Open TrustedInstaller.exe token and duplicate as reusable Impersonation token
    HANDLE hTiProc = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, ti_pid);
    if (hTiProc) {
        HANDLE hTiRaw = nullptr;
        if (OpenProcessToken(hTiProc, TOKEN_DUPLICATE | TOKEN_QUERY, &hTiRaw)) {
            if (DuplicateTokenEx(hTiRaw, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenImpersonation, &ti_token_)) {
                enable_backup_restore_privileges(ti_token_);
            }
            CloseHandle(hTiRaw);
        }
        CloseHandle(hTiProc);
    }

    if (impersonated_sys) RevertToSelf();
    if (hSysImp) CloseHandle(hSysImp);

    if (ti_token_) {
        status_msg = L"Acquired NT SERVICE\\TrustedInstaller token (PID " + std::to_wstring(ti_pid) + L")";
        return true;
    }

    status_msg = L"Could not duplicate TrustedInstaller token (err=" + std::to_wstring(GetLastError()) +
                 (backup_privs_ok_ ? L") - fallback: Admin SeBackup/SeRestore active" : L")");
    return false;
}

TrustedInstallerContext::ThreadGuard::ThreadGuard(const TrustedInstallerContext* ctx) {
    if (ctx && ctx->token()) {
        impersonating_ = (SetThreadToken(nullptr, ctx->token()) != FALSE);
    }
}

TrustedInstallerContext::ThreadGuard::~ThreadGuard() {
    if (impersonating_) {
        RevertToSelf();
    }
}

} // namespace sc

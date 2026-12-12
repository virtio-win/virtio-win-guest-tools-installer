/*
 * Copyright (C) 2026 Red Hat, Inc.
 *
 * The PS1-driven network-configuration capture/restore launcher.
 *
 * Written By: Alexander Lougovski
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
#include "stdafx.h"
#include "ConfigHookResourceIds.h"
#include <aclapi.h>
#include <bcrypt.h>

// A thin launcher: this custom action never inspects the network
// configuration - it extracts the embedded capture/restore script (or takes
// the customer-provided override), runs powershell.exe against it with the
// canonical backup file as -Path, enforces a wall clock, and mirrors the
// script transcript into the MSI log.  All configuration logic lives in
// the scripts:
//   src/Scripts/Export-NetConfig.ps1  (RCDATA id
//        CONFIG_HOOK_EXPORT_RESOURCE_ID, ConfigHook.rc)
//   src/Scripts/Restore-NetConfig.ps1 (RCDATA id
//        CONFIG_HOOK_RESTORE_RESOURCE_ID)
// The scripts are the same files the MSI installs readable at
// [INSTALLERDIR]Scripts\ (netconfigScripts.wxs); the RCDATA copy exists
// because a deferred, rollback or uninstall-context custom action cannot
// rely on files being present in the (half-removed) product directory.

// The wall clock every hooked script runs against.  The shipped pair
// completes in seconds on any supported machine; a customer-provided hook
// script cannot be trusted to return, and a hung script must never hang
// the installer.  At the wall the whole process tree is killed and the
// run is treated as a script failure.  (v1 constant, not a property.)
static const DWORD CONFIG_HOOK_SCRIPT_TIMEOUT_MS = 300 * 1000;

// Re-emitted tail of a script transcript, in characters.  Failure blocks
// and summaries live at the END of a script's output, so the tail is the
// part that belongs in the MSI log; the full transcript stays in the
// .capture.log / .restore.log file next to the backup JSON for post-mortem.
static const size_t CONFIG_HOOK_TRANSCRIPT_TAIL_CHARS = 4096;
static const DWORD CONFIG_HOOK_TRANSCRIPT_MAX_BYTES = 256 * 1024;

// The per-pass transcript rotation bound.  When the requested transcript
// name is still held by another process (a surviving background worker of
// an earlier pass - the launcher hands the spawned script an inheritable
// write handle and deliberately lets a background child outlive a
// successful hook), the colliding pass rotates to '<primary>.<n>' names
// instead of failing before its script runs.  A whole upgrade playback
// can trigger at most three restore-side invocations (the deferred
// restore and the two rollback twins); eight names are more than any
// real playback can consume and keep exceptional debris finite.
static const DWORD CONFIG_HOOK_TRANSCRIPT_ROTATION_ATTEMPTS = 8;

// The embedded-script resource ids live in ConfigHookResourceIds.h, shared
// with ConfigHook.rc so the .rc and the FindResourceW lookup can never
// drift apart (and numeric ids sidestep rc.exe's non-uniform handling of
// quoted string resource names - see that header).

// The canonical backup file, relative to CommonAppDataFolder.  This is the
// scripts' own default path, so a manual pre-upgrade export and the
// MSI-driven capture land in the same place, and a manual restore can
// re-apply an MSI-written backup (and vice versa) - the manual workflow
// and the installer converge on one file.  This C++ token and the literal
// in the CA_SetVioConfigHookArms rows (properties.wxs) must stay in sync:
// the deferred actions receive their path pre-expanded through
// CustomActionData, the immediate one reads the folder property itself -
// one resolver spelled in the two places a deferred CustomActionData
// forces onto the design.
static const wchar_t CONFIG_HOOK_BACKUP_RELPATH[] = L"Virtio-Win\\netconfig-backup.json";

// powershell.exe and taskkill.exe by absolute path: no PATH search, no
// WoW64 surprises (the x86 package refuses x64 Windows by launch
// condition, and on an x86 OS System32 is the real System32).
static const wchar_t CONFIG_HOOK_POWERSHELL[] = L"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
static const wchar_t CONFIG_HOOK_TASKKILL[] = L"%SystemRoot%\\System32\\taskkill.exe";

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

static BOOL ConfigHookFileExists(LPCWSTR pszPath)
{
    DWORD attrs = GetFileAttributesW(pszPath);
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

// ---------------------------------------------------------------------------
// the backup directory's security policy
// ---------------------------------------------------------------------------

// Every write-bit the verify path refuses to see in a trustee that is
// neither SYSTEM nor Administrators.  Reads and executes are tolerable in
// a pre-existing directory (reading the backup never applies it); any of
// these bits is not.
static const DWORD CONFIG_HOOK_FOREIGN_WRITE_MASK =
    GENERIC_ALL | GENERIC_WRITE | DELETE | WRITE_DAC | WRITE_OWNER |
    FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_ADD_SUBDIRECTORY |
    FILE_DELETE_CHILD | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;

static HRESULT BuildHookPrincipalSids(PSID* ppSystemSid, PSID* ppAdminsSid)
{
    // The two principals the hook's whole security policy trusts: the
    // LocalSystem account and the BUILTIN\Administrators group.  Built
    // programmatically (rather than parsed from an SDDL string) so the
    // SID authorities come from the SDK constants, and so the very same
    // SIDs serve every DACL build and every owner check.
    HRESULT hr = S_OK;
    PSID pSystemSid = NULL;
    PSID pAdminsSid = NULL;

    static const SID_IDENTIFIER_AUTHORITY s_ntAuthority = SECURITY_NT_AUTHORITY;

    if (!AllocateAndInitializeSid((PSID_IDENTIFIER_AUTHORITY)&s_ntAuthority, 1,
            SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &pSystemSid))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to build the SYSTEM SID");
    }
    if (!AllocateAndInitializeSid((PSID_IDENTIFIER_AUTHORITY)&s_ntAuthority, 2,
            SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
            0, 0, 0, 0, 0, 0, &pAdminsSid))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to build the Administrators SID");
    }

    *ppSystemSid = pSystemSid;
    *ppAdminsSid = pAdminsSid;
    pSystemSid = NULL;
    pAdminsSid = NULL;

LExit:
    if (FAILED(hr))
    {
        if (pSystemSid != NULL)
        {
            FreeSid(pSystemSid);
        }
        if (pAdminsSid != NULL)
        {
            FreeSid(pAdminsSid);
        }
    }
    return hr;
}

static HRESULT BuildHookDirectorySecurity(PSID* ppSystemSid, PSID* ppAdminsSid, PACL* ppDacl)
{
    // The one canonical descriptor set the backup directory is created
    // with, repaired to, and verified against: full control for SYSTEM
    // and the Administrators group, inheritable by the backup files, no
    // other principal - the same SIDs then serve the owner check at
    // verify time.
    HRESULT hr = S_OK;
    PSID pSystemSid = NULL;
    PSID pAdminsSid = NULL;
    PACL pDacl = NULL;
    EXPLICIT_ACCESSW ea[2] = {};

    hr = BuildHookPrincipalSids(&pSystemSid, &pAdminsSid);
    ExitOnFailure(hr, "failed to build the hook's trusted principals");

    ea[0].grfAccessPermissions = GENERIC_ALL;
    ea[0].grfAccessMode = SET_ACCESS;
    ea[0].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[0].Trustee.ptstrName = (LPWSTR)pSystemSid;
    ea[1].grfAccessPermissions = GENERIC_ALL;
    ea[1].grfAccessMode = SET_ACCESS;
    ea[1].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea[1].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[1].Trustee.ptstrName = (LPWSTR)pAdminsSid;

    {
        DWORD er = SetEntriesInAclW(ARRAYSIZE(ea), ea, NULL, &pDacl);
        if (er != ERROR_SUCCESS)
        {
            hr = HRESULT_FROM_WIN32(er);
            ExitOnFailure(hr, "failed to build the backup directory DACL");
        }
    }

    *ppSystemSid = pSystemSid;
    *ppAdminsSid = pAdminsSid;
    *ppDacl = pDacl;

LExit:
    if (FAILED(hr))
    {
        if (pDacl != NULL)
        {
            LocalFree(pDacl);
        }
        if (pSystemSid != NULL)
        {
            FreeSid(pSystemSid);
        }
        if (pAdminsSid != NULL)
        {
            FreeSid(pAdminsSid);
        }
    }
    return hr;
}

static HRESULT BuildHookFileDacl(PSID pSystemSid, PSID pAdminsSid, PACL* ppDacl)
{
    // The DACL of the extracted script file: full control for SYSTEM
    // and Administrators ONLY, no ACE that any other principal could
    // inherit or carry.  The same house pattern as
    // BuildHookDirectorySecurity, with NO_INHERITANCE ACEs - a file has
    // no children - because the file that is about to run as SYSTEM
    // must be invisible to every other principal even inside a temp
    // directory (C:\Windows\Temp) whose own DACL grants standard users
    // file-creation rights.
    HRESULT hr = S_OK;
    PACL pDacl = NULL;
    EXPLICIT_ACCESSW ea[2] = {};

    ea[0].grfAccessPermissions = GENERIC_ALL;
    ea[0].grfAccessMode = SET_ACCESS;
    ea[0].grfInheritance = NO_INHERITANCE;
    ea[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[0].Trustee.ptstrName = (LPWSTR)pSystemSid;
    ea[1].grfAccessPermissions = GENERIC_ALL;
    ea[1].grfAccessMode = SET_ACCESS;
    ea[1].grfInheritance = NO_INHERITANCE;
    ea[1].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[1].Trustee.ptstrName = (LPWSTR)pAdminsSid;

    {
        DWORD er = SetEntriesInAclW(ARRAYSIZE(ea), ea, NULL, &pDacl);
        if (er != ERROR_SUCCESS)
        {
            hr = HRESULT_FROM_WIN32(er);
            ExitOnFailure(hr, "failed to build the script file DACL");
        }
    }

    *ppDacl = pDacl;

LExit:
    if (FAILED(hr) && pDacl != NULL)
    {
        LocalFree(pDacl);
    }
    return hr;
}

// ---------------------------------------------------------------------------
// SHA-256 over one memory block (CNG)
// ---------------------------------------------------------------------------

static HRESULT HashBytesSha256(LPCVOID pvData, DWORD cbData, BYTE rgbDigest[32])
{
    // A checked digest of one memory block, used by the extraction to
    // verify the bytes read back from the temp script file against the
    // embedded resource bytes they came from.  CNG (bcrypt) is the
    // supported hash API on every guest this package installs.  Every
    // call is checked: a verify step that cannot fail verifies nothing.
    HRESULT hr = S_OK;
    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL, 0);
    if (!BCRYPT_SUCCESS(st))
    {
        hr = E_FAIL;
        LogReport(hr, L"opening the SHA-256 algorithm provider failed (NTSTATUS 0x%08x)", (ULONG)st);
        ExitFunction();
    }
    st = BCryptCreateHash(hAlg, &hHash, NULL, 0, NULL, 0, 0);
    if (!BCRYPT_SUCCESS(st))
    {
        hr = E_FAIL;
        LogReport(hr, L"creating the SHA-256 hash object failed (NTSTATUS 0x%08x)", (ULONG)st);
        ExitFunction();
    }
    st = BCryptHashData(hHash, (PUCHAR)pvData, cbData, 0);
    if (!BCRYPT_SUCCESS(st))
    {
        hr = E_FAIL;
        LogReport(hr, L"hashing %u byte(s) failed (NTSTATUS 0x%08x)", cbData, (ULONG)st);
        ExitFunction();
    }
    st = BCryptFinishHash(hHash, rgbDigest, 32, 0);
    if (!BCRYPT_SUCCESS(st))
    {
        hr = E_FAIL;
        LogReport(hr, L"finishing the SHA-256 hash failed (NTSTATUS 0x%08x)", (ULONG)st);
        ExitFunction();
    }

LExit:
    if (hHash != NULL)
    {
        BCryptDestroyHash(hHash);
    }
    if (hAlg != NULL)
    {
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return hr;
}

static HRESULT VerifyHookDirectorySecurity(LPCWSTR pszDir, PSID pSystemSid, PSID pAdminsSid)
{
    // Whether an EXISTING directory may be trusted with the backup the
    // deferred restore applies as SYSTEM.  S_OK: trusted owner (SYSTEM
    // or Administrators) and no write access for any other principal.
    // S_FALSE: the policy is not satisfied - the CALLER decides between
    // repair (the capture, which is about to overwrite the backup with
    // its own fresh data) and refusal (the restore/rollback side, which
    // would be applying whatever already sits there).  An error HRESULT:
    // the security information itself could not be read - never trusted.
    //
    // The check is deliberately substance-first: an inherited,
    // non-protected DACL from %ProgramData% fails it exactly because
    // the inherited ACEs grant standard users directory-append rights,
    // so the foreign-write-ACE walk alone rejects every directory a
    // standard user could smuggle a backup into - an exotic clean-but-
    // inherited descriptor still passes only when no foreign write ACE
    // is actually present.
    HRESULT hr = S_OK;
    PSID pOwner = NULL;
    PACL pDacl = NULL;
    PSECURITY_DESCRIPTOR pSd = NULL;
    BOOL bTrustedOwner = FALSE;
    BOOL bAclOk = FALSE;

    {
        DWORD er = GetNamedSecurityInfoW((LPWSTR)pszDir, SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
            &pOwner, NULL, &pDacl, NULL, &pSd);
        if (er != ERROR_SUCCESS)
        {
            hr = HRESULT_FROM_WIN32(er);
            LogReport(hr, L"the security information of the backup directory '%s' could not be read (error %u) - it is not trusted", pszDir, er);
            ExitFunction();
        }
    }

    bTrustedOwner = (pOwner != NULL)
        && (EqualSid(pOwner, pSystemSid) || EqualSid(pOwner, pAdminsSid));
    if (!bTrustedOwner)
    {
        LogReport(E_FAIL, L"the backup directory '%s' fails the security policy: its owner is neither SYSTEM nor the Administrators group", pszDir);
    }

    bAclOk = TRUE;
    if (pDacl == NULL)
    {
        LogReport(E_FAIL, L"the backup directory '%s' fails the security policy: it carries no DACL (no restriction at all)", pszDir);
        bAclOk = FALSE;
    }
    else
    {
        ACL_SIZE_INFORMATION asi = {};
        if (!GetAclInformation(pDacl, &asi, sizeof(asi), AclSizeInformation))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            LogReport(hr, L"the DACL of the backup directory '%s' could not be read (error %u) - it is not trusted", pszDir, GetLastError());
            ExitFunction();
        }
        for (DWORD i = 0; i < asi.AceCount; ++i)
        {
            LPVOID pAce = NULL;
            if (!GetAce(pDacl, i, &pAce))
            {
                hr = HRESULT_FROM_WIN32(GetLastError());
                LogReport(hr, L"the DACL of the backup directory '%s' could not be read (error %u) - it is not trusted", pszDir, GetLastError());
                ExitFunction();
            }
            ACE_HEADER* pHeader = (ACE_HEADER*)pAce;
            if (pHeader->AceType == ACCESS_ALLOWED_ACE_TYPE)
            {
                ACCESS_ALLOWED_ACE* pAllowed = (ACCESS_ALLOWED_ACE*)pAce;
                PSID pTrustee = (PSID)(&pAllowed->SidStart);
                if (EqualSid(pTrustee, pSystemSid) || EqualSid(pTrustee, pAdminsSid))
                {
                    continue;
                }
                if (pAllowed->Mask & CONFIG_HOOK_FOREIGN_WRITE_MASK)
                {
                    LogReport(E_FAIL, L"the backup directory '%s' fails the security policy: an access entry grants write access (mask 0x%08x) to a principal that is neither SYSTEM nor Administrators", pszDir, pAllowed->Mask);
                    bAclOk = FALSE;
                }
                // A foreign read/execute-only ACE is tolerated: reading
                // the backup never applies it.
            }
            else if (pHeader->AceType == ACCESS_DENIED_ACE_TYPE)
            {
                // A deny entry only restricts further; one aimed at
                // SYSTEM or Administrators would make this code's own
                // writes fail loudly on their own.
                continue;
            }
            else
            {
                // Object-inherited / compound / callback ACEs: not a
                // descriptor this code authored, and not one whose
                // semantics the walk above can judge - refuse.
                LogReport(E_FAIL, L"the backup directory '%s' fails the security policy: its DACL carries an access entry of unexpected type %u", pszDir, (DWORD)pHeader->AceType);
                bAclOk = FALSE;
            }
        }
    }

    hr = (bTrustedOwner && bAclOk) ? S_OK : S_FALSE;

LExit:
    if (pSd != NULL)
    {
        // GetNamedSecurityInfoW allocated the owner, the DACL and the
        // descriptor from one buffer.
        LocalFree(pSd);
    }
    return hr;
}

static HRESULT ApplyHookDirectorySecurity(LPCWSTR pszDir, PSID pAdminsSid, PACL pDacl)
{
    // Writes the canonical descriptor onto an EXISTING directory: the
    // protected DACL replaces whatever the directory carried (the
    // PROTECTED flag stops the inheritance), and the owner moves to the
    // Administrators group.  The owner change needs the take-ownership
    // privilege when the caller is not the owner - SetNamedSecurityInfoW
    // enables it for elevated callers, which is exactly who every caller
    // of this function runs as (the impersonated installing
    // administrator on the capture side, SYSTEM on any other).
    DWORD er = SetNamedSecurityInfoW((LPWSTR)pszDir, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        pAdminsSid, NULL, pDacl, NULL);
    if (er != ERROR_SUCCESS)
    {
        return HRESULT_FROM_WIN32(er);
    }
    return S_OK;
}

static HRESULT EnsureSecureBackupDirectory(LPCWSTR pszPath, BOOL bAllowRepair)
{
    // Derives the backup DIRECTORY from the backup file path, creates
    // it with the canonical hardened descriptor when missing, and
    // verifies (and - capture side only - repairs) it when present.
    // An existing FILE of the directory's name is as unusable as a
    // missing directory and fails loudly; the parent of the path is
    // assumed to exist (C:\ProgramData does).
    //
    // This is the security boundary of the hook: the deferred restore
    // applies whatever JSON sits in this directory as SYSTEM, so a
    // directory a standard user could write into is one the user can
    // pre-load with attacker-chosen per-adapter settings.  A standard
    // user CAN create directories under %ProgramData% (the inherited
    // ACL grants append rights), which is why this policy exists.
    // The CAPTURE may repair a failing pre-existing directory (it
    // runs impersonated as the installing admin and overwrites the
    // backup wholesale with this hop's own fresh capture, so after a
    // successful repair only this session's bytes can be consumed -
    // together with the armed-flag discipline the stale-content
    // window is closed); the repair path also keeps machines that
    // carry a %ProgramData%\Virtio-Win from the legacy viocfg.cfg era
    // (default inherited ACLs) upgradeable instead of failing them.
    // The RESTORE side never repairs: it is the side that APPLIES
    // the directory's content, and repairing a directory does not
    // legitimize the content that is already in it - a pre-existing
    // directory it cannot verify is failed visibly and never applied.
    HRESULT hr = S_OK;
    wchar_t wzDir[MAX_PATH + 1] = {};
    PSID pSystemSid = NULL;
    PSID pAdminsSid = NULL;
    PACL pDacl = NULL;
    PSECURITY_DESCRIPTOR pSd = NULL;
    SECURITY_ATTRIBUTES sa = {};
    DWORD attrs = 0;
    LPCWSTR pszSlash = wcsrchr(pszPath, L'\\');
    size_t cchDir = pszSlash ? (size_t)(pszSlash - pszPath) : 0;

    if (cchDir == 0 || cchDir >= ARRAYSIZE(wzDir))
    {
        return E_INVALIDARG;
    }
    StringCchCopyNW(wzDir, ARRAYSIZE(wzDir), pszPath, cchDir);

    hr = BuildHookDirectorySecurity(&pSystemSid, &pAdminsSid, &pDacl);
    ExitOnFailure(hr, "failed to compose the backup directory security descriptor");

    attrs = GetFileAttributesW(wzDir);
    if (attrs == INVALID_FILE_ATTRIBUTES)
    {
        // Create the directory already carrying the protected DACL -
        // there is no window in which it exists with the inherited,
        // standard-user-appendable ProgramData ACL.
        pSd = (PSECURITY_DESCRIPTOR)LocalAlloc(LPTR, SECURITY_DESCRIPTOR_MIN_LENGTH);
        ExitOnNull(pSd, hr, E_OUTOFMEMORY, "failed to allocate the backup directory security descriptor");
        if (!InitializeSecurityDescriptor(pSd, SECURITY_DESCRIPTOR_REVISION))
        {
            ExitOnWin32Error(GetLastError(), hr, "failed to initialize the backup directory security descriptor");
        }
        if (!SetSecurityDescriptorDacl(pSd, TRUE, pDacl, FALSE))
        {
            ExitOnWin32Error(GetLastError(), hr, "failed to set the backup directory DACL");
        }
        if (!SetSecurityDescriptorControl(pSd, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
        {
            ExitOnWin32Error(GetLastError(), hr, "failed to protect the backup directory DACL against inheritance");
        }
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = pSd;
        if (!CreateDirectoryW(wzDir, &sa))
        {
            ExitOnWin32Error(GetLastError(), hr, "failed to create the backup directory");
        }
        LogReport(S_OK, L"the backup directory '%s' was created with an explicit SYSTEM/Administrators-only security descriptor (no inheritance)", wzDir);
    }
    else if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        LogReport(E_FAIL, L"'%s' exists but is a file - the backup directory cannot be created", wzDir);
        ExitFunction1(hr = E_FAIL);
    }
    else
    {
        hr = VerifyHookDirectorySecurity(wzDir, pSystemSid, pAdminsSid);
        ExitOnFailure(hr, "reading the backup directory's security information failed");
        if (hr == S_OK)
        {
            LogReport(S_OK, L"the existing backup directory '%s' satisfies the security policy (SYSTEM/Administrators owner, no other write access)", wzDir);
        }
        else if (bAllowRepair)
        {
            LogReport(S_OK, L"the existing backup directory '%s' does not satisfy the security policy - repairing it before the backup is written (the capture replaces the backup wholesale, so only this session's capture can be consumed)", wzDir);
            hr = ApplyHookDirectorySecurity(wzDir, pAdminsSid, pDacl);
            ExitOnFailure(hr, "failed to apply the security policy to the existing backup directory");
            hr = VerifyHookDirectorySecurity(wzDir, pSystemSid, pAdminsSid);
            ExitOnFailure(hr, "reading the repaired backup directory's security information failed");
            if (hr != S_OK)
            {
                LogReport(E_FAIL, L"the backup directory '%s' still does not satisfy the security policy after the repair - it is refused", wzDir);
                ExitFunction1(hr = E_FAIL);
            }
        }
        else
        {
            LogReport(E_FAIL, L"the backup directory '%s' does not satisfy the security policy (owner and/or write access) - it is not trusted, the backup file inside it is NOT applied (a pre-existing backup can be applied explicitly via VIO_CONFIG_HOOK_CONSUME only from a directory that satisfies the policy)", wzDir);
            ExitFunction1(hr = E_FAIL);
        }
    }
    hr = S_OK;

LExit:
    if (pSd != NULL)
    {
        LocalFree(pSd);
    }
    if (pDacl != NULL)
    {
        LocalFree(pDacl);
    }
    if (pSystemSid != NULL)
    {
        FreeSid(pSystemSid);
    }
    if (pAdminsSid != NULL)
    {
        FreeSid(pAdminsSid);
    }
    return hr;
}

static HRESULT ExtractResourceToTemp(WORD wResourceId, LPWSTR* ppszTempPath, HANDLE* phScriptFile)
{
    // Extracts one RCDATA script resource (ConfigHook.rc) into a uniquely
    // named temp file owned by this action's execution context
    // (the impersonated user for the immediate capture, SYSTEM for the
    // deferred restore) and carrying the .ps1 extension PowerShell's
    // -File switch demands (see below).
    //
    // The file's whole lifecycle is hardened, because the temp directory
    // it must live in is not trusted: the supported interactive-elevated
    // flow extracts to the installing administrator's profile temp
    // (hermetic - no BUILTIN\Users ACE), but a pure-service launch with
    // no user TEMP environment falls back to C:\Windows\Temp, where a
    // standard user CAN create files.  Therefore:
    //   - EXCLUSIVE creation (CREATE_NEW): a path that already exists is
    //     never opened - a pre-created file at the derived name is a
    //     loud launch failure, never executed content.  (A pre-creator
    //     can block one launch this way, but no principal can ever have
    //     its own bytes run as SYSTEM through this window.)
    //   - an explicit SYSTEM/Administrators-only DACL, protected against
    //     inheritance, at creation (the backup directory's house policy,
    //     BuildHookFileDacl) - even in a standard-user-creatable
    //     directory, no other principal can read, write or delete the
    //     file.
    //   - the bytes are flushed, then SHA-256-verified against the
    //     in-memory resource bytes; any divergence is a loud abort.
    //   - the write/verify handle is closed and the file is REOPENED
    //     READ-ONLY; that read pin is returned OPEN and is held by the
    //     caller across the entire execution window (the spawn, the
    //     wall-clock wait, the cleanup): while pinned with
    //     FILE_SHARE_READ only, no process - including another elevated
    //     one - can open the file for writing, deleting or renaming,
    //     and the spawned PowerShell can read it (a handle still
    //     holding GENERIC_WRITE would block PowerShell's own open -
    //     sharing is checked in both directions).  The caller closes
    //     the pin immediately before the delete-after-run cleanup.
    HRESULT hr = S_OK;
    HMODULE hModule = NULL;
    HRSRC hResource = NULL;
    HGLOBAL hResourceData = NULL;
    LPVOID pvData = NULL;
    DWORD cbData = 0;
    DWORD cbWritten = 0;
    wchar_t wzTempDir[MAX_PATH + 1] = {};
    wchar_t wzTempBase[MAX_PATH + 20] = {};
    wchar_t wzTempFile[MAX_PATH + 20] = {};
    HANDLE hFile = INVALID_HANDLE_VALUE;
    PSID pSystemSid = NULL;
    PSID pAdminsSid = NULL;
    PACL pDacl = NULL;
    PSECURITY_DESCRIPTOR pSd = NULL;
    SECURITY_ATTRIBUTES sa = {};
    LPBYTE pbReadback = NULL;
    BYTE rgbExpected[32] = {};
    BYTE rgbActual[32] = {};
    // OWNERSHIP of the derived .ps1 path: set TRUE only after the
    // exclusive CREATE_NEW below actually created the file.  A failing
    // extraction must delete only what this invocation created - the
    // collision branch aborts precisely because SOMETHING ELSE lives
    // at that path, and deleting a file this launcher did not acquire
    // would destroy another principal's content in the name of
    // cleanup.  The .tmp placeholder below is different: it is our
    // OWN reservation from GetTempFileNameW in every path, and its
    // cleanup stays unconditional.
    bool bAcquiredScriptFile = false;

    // The module handle from an address inside THIS DLL: the Binary table
    // streams custom-action DLLs to a service-owned temp file with an
    // arbitrary name, so GetModuleHandle by filename would be wrong here.
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)&ExtractResourceToTemp,
            &hModule))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to get this DLL's module handle");
    }

    hResource = FindResourceW(hModule, MAKEINTRESOURCEW(wResourceId), RT_RCDATA);
    ExitOnNullWithLastError(hResource, hr, "failed to find the embedded script resource");
    hResourceData = LoadResource(hModule, hResource);
    ExitOnNullWithLastError(hResourceData, hr, "failed to load the embedded script resource");
    cbData = SizeofResource(hModule, hResource);
    if (cbData == 0)
    {
        hr = E_FAIL;
        ExitOnFailure(hr, "the embedded script resource is empty");
    }
    pvData = LockResource(hResourceData);
    ExitOnNullWithLastError(pvData, hr, "failed to lock the embedded script resource");

    if (!GetTempPathW(ARRAYSIZE(wzTempDir), wzTempDir) || wzTempDir[0] == L'\0')
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to resolve the temp directory");
    }
    if (!GetTempFileNameW(wzTempDir, L"VIO", 0, wzTempBase))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to create a unique temp file name");
    }

    // Windows PowerShell's -File switch refuses to run a script whose
    // path does not end in .ps1 (verified live in the builder smoke:
    // PS 5.1 - the shell every supported guest ships - fails the
    // invocation with exit 0xFFFF8000, which under the default check
    // policy aborts the whole upgrade). GetTempFileNameW only ever
    // produces <dir>\VIOxxxx.tmp, so the unique base it reserved is
    // reused with the .ps1 extension PowerShell accepts. If the returned
    // name unexpectedly lacks the .tmp tail, the .ps1 is appended to it
    // instead - still a path -File runs.
    {
        size_t cchTempBase = lstrlenW(wzTempBase);
        if (cchTempBase > 4 && wcscmp(wzTempBase + cchTempBase - 4, L".tmp") == 0)
        {
            StringCchCopyNW(wzTempFile, ARRAYSIZE(wzTempFile), wzTempBase, cchTempBase - 4);
        }
        else
        {
            StringCchCopyW(wzTempFile, ARRAYSIZE(wzTempFile), wzTempBase);
        }
        StringCchCatW(wzTempFile, ARRAYSIZE(wzTempFile), L".ps1");
    }

    // The creation-time security descriptor: the SYSTEM/Administrators
    // DACL, protected against inheritance - the file never carries, not
    // even transiently, whatever the temp directory would propagate.
    hr = BuildHookPrincipalSids(&pSystemSid, &pAdminsSid);
    ExitOnFailure(hr, "failed to build the hook's trusted principals");
    hr = BuildHookFileDacl(pSystemSid, pAdminsSid, &pDacl);
    ExitOnFailure(hr, "failed to build the script file DACL");
    pSd = (PSECURITY_DESCRIPTOR)LocalAlloc(LPTR, SECURITY_DESCRIPTOR_MIN_LENGTH);
    ExitOnNull(pSd, hr, E_OUTOFMEMORY, "failed to allocate the script file security descriptor");
    if (!InitializeSecurityDescriptor(pSd, SECURITY_DESCRIPTOR_REVISION))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to initialize the script file security descriptor");
    }
    if (!SetSecurityDescriptorDacl(pSd, TRUE, pDacl, FALSE))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to set the script file DACL");
    }
    if (!SetSecurityDescriptorControl(pSd, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to protect the script file DACL against inheritance");
    }
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = pSd;

    // CREATE_NEW: an existing path is never opened.  The unique base was
    // reserved microseconds ago, so a real collision means another
    // principal created the .ps1 name between the GetTempFileNameW call
    // and this line - precisely the pre-publication that must abort the
    // launch instead of executing whatever the other principal put
    // there.  The share mode FILE_SHARE_READ during the write phase
    // already refuses concurrent writers; the pin the caller receives
    // is the READ-ONLY reopen below (a write-access handle cannot be
    // held across the spawn - see the reopen comment).
    hFile = CreateFileW(wzTempFile, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, &sa,
        CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        DWORD er = GetLastError();
        if (er == ERROR_FILE_EXISTS)
        {
            hr = HRESULT_FROM_WIN32(er);
            LogReport(hr, L"a file already exists at the extracted script path '%s' - its name was reserved just now, so another principal created it there; executing anything found at a path this launcher did not exclusively create is forbidden and the launch is aborted", wzTempFile);
            ExitFunction();
        }
        ExitOnWin32Error(er, hr, "failed to create the temp script file exclusively");
    }
    // The script file is OURS from this point on: created by this
    // invocation, exclusively, milliseconds after its name was
    // reserved.  Every later failure path may delete it.
    bAcquiredScriptFile = true;
    // The real script file exists now - GetTempFileNameW's zero-byte
    // .tmp placeholder is redundant and is removed while the unique base
    // is still claimed by the open handle (belt and braces against a
    // concurrent GetTempFileNameW reusing the base).
    DeleteFileW(wzTempBase);

    if (!WriteFile(hFile, pvData, cbData, &cbWritten, NULL))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to write the temp script file");
    }
    if (cbWritten != cbData)
    {
        hr = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        ExitOnFailure(hr, "failed to write the entire temp script file (short write)");
    }

    // The bytes that will run as SYSTEM must be THE embedded bytes.  The
    // flush commits the write, then the read-back is hashed and compared
    // against a hash of the in-memory resource: a disk-level alteration
    // (filter-driver mangling, a short write hidden by caching, a torn
    // sector) is caught here, before the spawn, instead of being
    // executed.
    if (!FlushFileBuffers(hFile))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to flush the temp script file to disk");
    }
    hr = HashBytesSha256(pvData, cbData, rgbExpected);
    ExitOnFailure(hr, "failed to hash the embedded script resource bytes");
    {
        LARGE_INTEGER liZero = {};
        DWORD cbReadBack = 0;
        if (!SetFilePointerEx(hFile, liZero, NULL, FILE_BEGIN))
        {
            ExitOnWin32Error(GetLastError(), hr, "failed to rewind the temp script file for the integrity read-back");
        }
        pbReadback = (LPBYTE)LocalAlloc(LPTR, cbData);
        ExitOnNull(pbReadback, hr, E_OUTOFMEMORY, "failed to allocate the script read-back buffer");
        if (!ReadFile(hFile, pbReadback, cbData, &cbReadBack, NULL))
        {
            ExitOnWin32Error(GetLastError(), hr, "failed to read the temp script file back for verification");
        }
        if (cbReadBack != cbData)
        {
            hr = HRESULT_FROM_WIN32(ERROR_READ_FAULT);
            LogReport(hr, L"the temp script file '%s' read back as %u byte(s) where %u were written - it is not the extracted script", wzTempFile, cbReadBack, cbData);
            ExitFunction();
        }
        hr = HashBytesSha256(pbReadback, cbReadBack, rgbActual);
        ExitOnFailure(hr, "failed to hash the bytes read back from the temp script file");
        if (memcmp(rgbExpected, rgbActual, sizeof(rgbExpected)) != 0)
        {
            hr = HRESULT_FROM_WIN32(ERROR_DATA_CHECKSUM_ERROR);
            LogReport(hr, L"the temp script file '%s' does not SHA-256-match the embedded script resource (id %u) - the bytes on disk are not the bytes that were extracted, and they are not executed", wzTempFile, (DWORD)wResourceId);
            ExitFunction();
        }
    }

    // The pin transitions to READ-ONLY before the script can be
    // spawned.  Windows sharing is checked in BOTH directions: a new
    // open succeeds only when the existing handle's SHARE MODE permits
    // the newcomer's requested access AND the newcomer's share mode
    // permits the existing handle's GRANTED ACCESS - and PowerShell's
    // -File reader opens the script WITHOUT FILE_SHARE_WRITE, so a pin
    // still holding GENERIC_WRITE blocks the spawn itself (proven live
    // in the r32 build round: ERROR_SHARING_VIOLATION, CommandNotFound,
    // capture exit 1, upgrade 1603 on every built-in launch).  Closing
    // the write/verify handle and reopening READ-ONLY keeps the
    // security property whole - while held with FILE_SHARE_READ only,
    // no process can open the executed copy for writing, deletion or
    // renaming - and lets the spawned PowerShell read it.  The
    // microsecond transition window is closed by the EXCLUSIVE creation
    // above: an impostor file cannot pre-exist, and reopening fails
    // loudly on any holder that appeared in it.
    CloseHandle(hFile);
    hFile = INVALID_HANDLE_VALUE;
    hFile = CreateFileW(wzTempFile, GENERIC_READ, FILE_SHARE_READ, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to reopen the temp script file as the read-only pin");
    }

    hr = StrAllocString(ppszTempPath, wzTempFile, 0);
    ExitOnFailure(hr, "failed to copy the temp script path");

    // The READ-ONLY pin transfers to the caller OPEN: RunConfigScript
    // keeps it until the script has exited and closes it immediately
    // before the delete-after-run cleanup.
    *phScriptFile = hFile;
    hFile = INVALID_HANDLE_VALUE;

    LogReport(S_OK, L"the built-in script resource (id %u) was extracted to '%s' (%u byte(s))",
        (DWORD)wResourceId, wzTempFile, cbData);
    LogReport(S_OK, L"the extracted script was created exclusively with a SYSTEM/Administrators-only DACL, flushed and SHA-256-verified against the embedded resource bytes; the executed copy stays pinned read-only (no writes, deletes or renames) until the script run has completed");

LExit:
    if (hFile != INVALID_HANDLE_VALUE)
    {
        // Only the failure paths reach here with an open handle (success
        // transferred it to the caller above).
        CloseHandle(hFile);
    }
    if (pbReadback != NULL)
    {
        LocalFree(pbReadback);
    }
    if (pSd != NULL)
    {
        LocalFree(pSd);
    }
    if (pDacl != NULL)
    {
        LocalFree(pDacl);
    }
    if (pSystemSid != NULL)
    {
        FreeSid(pSystemSid);
    }
    if (pAdminsSid != NULL)
    {
        FreeSid(pAdminsSid);
    }
    // GetTempFileNameW has created the zero-byte placeholder on disk (and
    // the derived .ps1 file once writing started); a failed extraction
    // must not litter the temp directory. On success the .ps1 file
    // belongs to the caller (RunConfigScript closes the pin and deletes
    // the file after the invoked script exits) and the placeholder is
    // already gone. Re-deleting an already-removed file is a harmless
    // no-op.  The .ps1 deletion is gated on OWNERSHIP: a failed
    // extraction that never created the .ps1 - the collision abort
    // above, an access-denied create, a failure before the create even
    // ran - must not delete whatever ANOTHER principal left at the
    // derived path; the .tmp placeholder was this invocation's own
    // reservation in every path and is always cleaned.
    if (FAILED(hr))
    {
        if (bAcquiredScriptFile && wzTempFile[0] != L'\0')
        {
            DeleteFileW(wzTempFile);
        }
        if (wzTempBase[0] != L'\0')
        {
            DeleteFileW(wzTempBase);
        }
    }
    return hr;
}

static HRESULT SplitConfigHookData(
    LPCWSTR pszData,
    LPWSTR* ppszJsonPath,
    LPWSTR* ppszOverride,
    LPWSTR* ppszArmed,
    LPWSTR* ppszConsume)
{
    // The deferred CustomActionData, composed by the Type-51 arm rows
    // (properties.wxs):
    //   "<jsonPath>|<overrideScriptOrEmpty>|<armedFlagOrEmpty>|<consumeFlagOrEmpty>"
    // The '|' separator is this installer's established deferred-data
    // convention - Windows file paths cannot contain it, and neither
    // flag property is documented to carry free text (any non-empty
    // value counts as set, the same spelling-tolerant rule
    // VIO_CONFIG_HOOK_DISABLE uses).
    //
    // The ARMED flag is set (non-empty) by THIS session's capture when
    // its run verifiably produced the backup file - it rides the
    // VIO_CONFIG_HOOK_ARMED session property into the arm rows.  The
    // CONSUME flag mirrors VIO_CONFIG_HOOK_CONSUME, the command-line
    // opt-in that applies a backup on a fresh install (or against the
    // arming verdict on an upgrade) by explicit operator request.
    //
    // Missing trailing fields (a shorter writer than this package's own
    // arm rows - never the case within one package) parse as empty: an
    // empty override selects the built-in script, an empty armed field
    // means "not armed", an empty consume field means "no consume
    // request" - all the safe defaults.  More fields than four is
    // undatable data and fails loudly: no field the writer emits can
    // contain the separator.
    HRESULT hr = S_OK;
    LPCWSTR pszCursor = pszData;

    // Walk the four fields.  First field: the backup path, required.
    LPCWSTR pszSeparator = wcschr(pszCursor, L'|');
    size_t cchJson = pszSeparator ? (size_t)(pszSeparator - pszCursor) : wcslen(pszCursor);
    if (cchJson == 0)
    {
        LogReport(E_FAIL, L"the custom action data '%s' carries no backup file path - the script cannot be run", pszData);
        return E_INVALIDARG;
    }
    hr = StrAllocString(ppszJsonPath, pszCursor, 0);
    ExitOnFailure(hr, "failed to allocate the backup path");
    (*ppszJsonPath)[cchJson] = L'\0';

    // Remaining fields: override, armed, consume - each up to the next
    // separator or the end of the data.
    for (int iField = 0; iField < 3; ++iField)
    {
        LPWSTR* ppszTarget = (iField == 0) ? ppszOverride : (iField == 1) ? ppszArmed : ppszConsume;
        if (pszSeparator == NULL)
        {
            hr = StrAllocString(ppszTarget, L"", 0);
            ExitOnFailure(hr, "failed to allocate an empty custom action data field");
            continue;
        }
        pszCursor = pszSeparator + 1;
        pszSeparator = wcschr(pszCursor, L'|');
        size_t cchField = pszSeparator ? (size_t)(pszSeparator - pszCursor) : wcslen(pszCursor);
        hr = StrAllocString(ppszTarget, pszCursor, 0);
        ExitOnFailure(hr, "failed to allocate a custom action data field");
        (*ppszTarget)[cchField] = L'\0';
    }
    if (pszSeparator != NULL)
    {
        LogReport(E_FAIL, L"the custom action data '%s' carries more fields than the '<backup path>|<override>|<armed>|<consume>' shape - the data is not valid", pszData);
        ExitFunction1(hr = E_INVALIDARG);
    }

LExit:
    return hr;
}

static void ReadScriptTranscript(LPCWSTR pszLogPath, std::wstring& wsOutput)
{
    // Reads the transcript the child's stdout/stderr were redirected to
    // and keeps its tail.  Windows PowerShell 5.1 writes redirected
    // output in the OEM code page of the host, so that is the decoding
    // used here (the shipped scripts are pure ASCII; only echoed adapter
    // names can be localized).
    //
    // This never fails the action and never changes the script's exit
    // verdict - but it is also HONEST about its own failure modes:
    // "the script produced no output" is reported only after the
    // transcript's emptiness is CONFIRMED (the size query succeeded and
    // read zero bytes).  A transcript that cannot be opened, sized,
    // read or decoded says exactly that instead - never a "no output"
    // verdict that hides the very diagnostic which would have explained
    // the script's exit code.
    wsOutput.clear();
    HANDLE hFile = CreateFileW(pszLogPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        wsOutput = L"(the transcript could not be read back)";
        return;
    }

    LARGE_INTEGER liSize = {};
    if (!GetFileSizeEx(hFile, &liSize))
    {
        CloseHandle(hFile);
        wsOutput = L"(the transcript size could not be queried - its content was not read)";
        return;
    }
    if (liSize.QuadPart <= 0)
    {
        CloseHandle(hFile);
        wsOutput = L"(the script produced no output)";
        return;
    }

    {
        DWORD cbToRead = (liSize.QuadPart > (LONGLONG)CONFIG_HOOK_TRANSCRIPT_MAX_BYTES)
                       ? CONFIG_HOOK_TRANSCRIPT_MAX_BYTES
                       : (DWORD)liSize.QuadPart;
        // Keep the TAIL: failure blocks and summaries live at the end of
        // a script's output. A failed seek downgrades to a plain
        // head-read WITHOUT the truncation note - the re-emit must never
        // claim a tail it did not actually capture.
        BOOL bTailOnly = FALSE;
        if (liSize.QuadPart > (LONGLONG)cbToRead)
        {
            LARGE_INTEGER liOffset = {};
            liOffset.QuadPart = liSize.QuadPart - (LONGLONG)cbToRead;
            bTailOnly = SetFilePointerEx(hFile, liOffset, NULL, FILE_BEGIN);
        }
        if (bTailOnly)
        {
            wsOutput = L"...(the beginning of the transcript is truncated - the full transcript is in the file)\n";
        }
        std::string szBuffer(cbToRead, '\0');
        DWORD cbRead = 0;
        if (!ReadFile(hFile, &szBuffer[0], cbToRead, &cbRead, NULL))
        {
            CloseHandle(hFile);
            wsOutput = L"(the transcript's content could not be read back)";
            return;
        }
        if (cbRead == 0)
        {
            // The file sized itself nonzero yet read as empty (shrunk by
            // another holder between the two calls): its content is
            // UNREADABLE, not absent - never reported as "no output".
            CloseHandle(hFile);
            wsOutput = L"(the transcript was empty when its content was read, although its size claimed otherwise)";
            return;
        }
        int cchNeeded = MultiByteToWideChar(CP_OEMCP, 0, szBuffer.data(), cbRead, NULL, 0);
        if (cchNeeded <= 0)
        {
            CloseHandle(hFile);
            wsOutput = L"(the transcript's content could not be decoded from the OEM code page)";
            return;
        }
        std::wstring wsDecoded(cchNeeded, L'\0');
        if (MultiByteToWideChar(CP_OEMCP, 0, szBuffer.data(), cbRead, &wsDecoded[0], cchNeeded) <= 0)
        {
            CloseHandle(hFile);
            wsOutput = L"(the transcript's content could not be decoded from the OEM code page)";
            return;
        }
        wsOutput += wsDecoded;
    }
    CloseHandle(hFile);

    if (wsOutput.size() > CONFIG_HOOK_TRANSCRIPT_TAIL_CHARS)
    {
        wsOutput = L"...(the output is truncated - the full transcript is in the file)\n"
                 + wsOutput.substr(wsOutput.size() - CONFIG_HOOK_TRANSCRIPT_TAIL_CHARS);
    }
}

static void TerminateScriptProcessTree(HANDLE hJob, HANDLE hProcess, DWORD dwProcessId)
{
    // Enforces the wall clock on a run that hit it.  The primary kill
    // is the JOB TERMINATE: the script process was assigned to the job
    // (RunConfigScript) suspended, BEFORE it could spawn a single
    // child, so every descendant lives in the job and terminating the
    // job kills the entire tree atomically - no child can outlive the
    // report of termination.
    //
    // The taskkill /T /F path below runs only when the job assignment
    // failed at launch and was logged there (an exotic nested-job
    // parent): it is the documented tree kill, best effort.  In every
    // mode the launcher finally waits on its own process handle and
    // falls back to terminating it - belt and braces that also reaps
    // the process when a tree kill cannot run, so this function never
    // leaves the launcher waiting on a zombie.
    //
    // Cleanup failures are reported SEPARATELY from the run's outcome
    // (the caller has already failed the run for the timeout): an
    // incomplete cleanup must be visible in the log as its own line,
    // never swallowed into the exit code or replayed as a script
    // verdict.
    HRESULT hr = S_OK;
    wchar_t wzTaskKill[MAX_PATH + 2] = {};
    LPWSTR pszCmdLine = NULL;
    STARTUPINFOW si = {};
    PROCESS_INFORMATION pi = {};

    si.cb = sizeof(si);

    if (hJob != NULL)
    {
        if (!TerminateJobObject(hJob, ERROR_INSTALL_FAILURE))
        {
            LogReport(HRESULT_FROM_WIN32(GetLastError()),
                L"terminating the script job object failed (error %u) - process tree cleanup is incomplete, a surviving child must be cleaned up manually",
                GetLastError());
        }
    }
    else if (ExpandEnvironmentStringsW(CONFIG_HOOK_TASKKILL, wzTaskKill, ARRAYSIZE(wzTaskKill)) > 0 &&
        wzTaskKill[0] != L'\0')
    {
        hr = StrAllocFormatted(&pszCmdLine, L"\"%s\" /T /F /PID %u", wzTaskKill, dwProcessId);
        if (SUCCEEDED(hr) &&
            CreateProcessW(NULL, pszCmdLine, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        {
            CloseHandle(pi.hThread);
            pi.hThread = NULL;
            WaitForSingleObject(pi.hProcess, 30000);
            CloseHandle(pi.hProcess);
        }
        else
        {
            LogReport(E_FAIL, L"the taskkill tree-kill fallback could not be launched - process tree cleanup is incomplete");
        }
        ReleaseStr(pszCmdLine);
    }

    if (WaitForSingleObject(hProcess, 15000) != WAIT_OBJECT_0)
    {
        TerminateProcess(hProcess, ERROR_INSTALL_FAILURE);
        if (WaitForSingleObject(hProcess, 5000) != WAIT_OBJECT_0)
        {
            LogReport(E_FAIL, L"the timed-out script process %u did not exit after termination - process tree cleanup is incomplete", dwProcessId);
        }
    }
}

// ---------------------------------------------------------------------------
// the launcher shared by all three entry points
// ---------------------------------------------------------------------------

static HRESULT RunConfigScript(
    LPCWSTR pszJsonPath,
    LPCWSTR pszOverrideScript,
    WORD wResourceId,
    BOOL bTolerateMissingJson,
    BOOL bAppendAllowEmpty,
    BOOL bAllowDirRepair,
    LPCWSTR pszLogSuffix
    )
{
    // pszJsonPath is the -Path argument and the location of the transcript
    // (<json><suffix>); pszOverrideScript names the customer's replacement
    // script when set, otherwise the RCDATA-embedded built-in script runs
    // from a temp file exclusively created, DACL-hardened, byte-verified
    // and pinned by an OPEN READ-ONLY handle (hScriptFile) for the whole
    // execution window - see ExtractResourceToTemp.  bAllowDirRepair carries the backup-directory
    // security policy to the directory step: TRUE on the capture side
    // (create-hardened / verify / repair), FALSE everywhere the script
    // APPLIES a backup (verify only, never repair-and-apply - see
    // EnsureSecureBackupDirectory).  Returns S_OK when the script exited 0
    // (or a benign skip applied), an error HRESULT otherwise - the CALLER
    // owns the consequence: the capture is a checked action (its failure
    // must stop the upgrade before anything is removed), the restore is
    // best-effort (the churn is already sunk cost).
    HRESULT hr = S_OK;
    LPWSTR pszScriptPath = NULL;
    LPWSTR pszLogPath = NULL;
    LPWSTR pszCmdLine = NULL;
    BOOL bDeleteScript = FALSE;
    HANDLE hScriptFile = NULL;
    HANDLE hTranscript = INVALID_HANDLE_VALUE;
    HANDLE hJob = NULL;
    PROCESS_INFORMATION pi = {};
    // Declared and zeroed with the other locals, ahead of every goto LExit:
    // mid-function initializations after an Exit* jump earn C4533 warnings
    // under the EWDK build (the old qcautil goto-cleanup pattern is fine,
    // an uncluttered log is better).
    SECURITY_ATTRIBUTES sa = {};
    STARTUPINFOW si = {};
    std::wstring wsOutput;
    DWORD dwExitCode = ERROR_SUCCESS;
    BOOL bTimedOut = FALSE;
    // The transcript-create error codes, captured fresh after each
    // CreateFileW attempt (the primary name's own error and the latest
    // attempt's), and the last rotated path an attempt was made
    // against (declared with the locals: a mid-function initialization
    // after an Exit* jump earns C4533).
    DWORD erTranscriptCreate = ERROR_SUCCESS;
    DWORD erPrimaryTranscriptCreate = ERROR_SUCCESS;
    LPWSTR pszLastTranscriptAttempt = NULL;

    if (pszJsonPath == NULL || *pszJsonPath == 0)
    {
        LogReport(E_FAIL, L"the backup file path is empty - the configuration script cannot run");
        return E_INVALIDARG;
    }

    // The benign branch owned by the CA: a missing backup is "nothing to
    // restore", not an error.  The armed path reaches here when the
    // backup was armed by the capture but deleted before the restore
    // ran; the consume path pre-checks presence itself with its own
    // "consume requested" miss line (RunRestorePolicy).  Fresh installs
    // no longer reach this action at all unless an explicit
    // VIO_CONFIG_HOOK_CONSUME request scheduled it (installSequence.wxs).
    if (bTolerateMissingJson && !ConfigHookFileExists(pszJsonPath))
    {
        LogReport(S_OK, L"no configuration backup at '%s' - nothing to restore, the restore script is not run", pszJsonPath);
        return S_OK;
    }

    if (pszOverrideScript && *pszOverrideScript != 0)
    {
        // The customer's replacement must honor the documented contract:
        // named -Path parameter, exit code 0 on success, nonzero on
        // failure.  Extra switches (like -AllowEmpty) are NOT passed:
        // an unexpected switch makes PowerShell itself fail a script
        // that never declared it.
        hr = StrAllocString(&pszScriptPath, pszOverrideScript, 0);
        ExitOnFailure(hr, "failed to copy the override script path");
        if (!ConfigHookFileExists(pszScriptPath))
        {
            LogReport(E_FAIL, L"the configured override script '%s' does not exist - it cannot run", pszScriptPath);
            ExitFunction1(hr = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
        }
    }
    else
    {
        hr = ExtractResourceToTemp(wResourceId, &pszScriptPath, &hScriptFile);
        ExitOnFailure(hr, "failed to extract the built-in configuration script");
        bDeleteScript = TRUE;
    }

    // The transcript lives next to the backup (the backup directory is
    // created on demand - the first capture on a machine has to make it)
    // and is overwritten per run: a post-mortem record that stays on the
    // machine, unlike the MSI log.  The directory step also enforces the
    // backup-directory security policy (Create-hardened / verify, with
    // the repair right owned by the capture).
    // Each invocation owns a transcript path of its own: the primary
    // '<backup><suffix>' name first, and when that name is still held
    // open for writing by a surviving background worker of an earlier
    // pass (the inheritable write handle handed to the child makes that
    // possible; a rollback that reaches both twins, or the restore plus
    // a twin, can collide) a rotated '<primary>.<n>' name instead.
    // Before this rotation a holder would fail the colliding pass
    // BEFORE its script ran: the late rollback pass - the one that
    // exists to re-apply the configuration after the deeper rollback
    // work - could have been silenced for a whole playback by a handle
    // left behind by an earlier pass.  A clean run keeps the primary
    // name for every pass sequentially; a rotated '<primary>.N' file on
    // disk is the visible evidence that a worker outlived an earlier
    // pass, and each pass's own path is named in its log lines above.
    hr = EnsureSecureBackupDirectory(pszJsonPath, bAllowDirRepair);
    ExitOnFailure(hr, "the backup directory could not be created or does not satisfy the security policy");
    hr = StrAllocFormatted(&pszLogPath, L"%s%s", pszJsonPath, pszLogSuffix);
    ExitOnFailure(hr, "failed to compose the transcript path");

    {
        wchar_t wzPowerShell[MAX_PATH + 2] = {};
        DWORD cchNeeded = ExpandEnvironmentStringsW(CONFIG_HOOK_POWERSHELL, wzPowerShell, ARRAYSIZE(wzPowerShell));
        if (cchNeeded == 0 || cchNeeded > ARRAYSIZE(wzPowerShell))
        {
            ExitFunction1(hr = E_FAIL);
        }

        // -NoProfile -NonInteractive: a scripted, no-prompt invocation;
        // an execution policy cannot be pre-configured per-machine by an
        // MSI, so Bypass applies to THIS process only.  Every path is
        // quoted - INSTALLERDIR-style spaces and the custom backup path
        // must survive intact.
        hr = StrAllocFormatted(&pszCmdLine,
            L"\"%s\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"%s\" -Path \"%s\"%s",
            wzPowerShell, pszScriptPath, pszJsonPath,
            bAppendAllowEmpty ? L" -AllowEmpty" : L"");
        ExitOnFailure(hr, "failed to compose the powershell command line");

        LogReport(S_OK, L"executing the configuration script: %s (output goes to '%s', wall clock %u second(s))",
            pszCmdLine, pszLogPath, CONFIG_HOOK_SCRIPT_TIMEOUT_MS / 1000);
    }

    // The job owns the script's whole process tree: the process is
    // created SUSPENDED and assigned to the job before its first
    // instruction, so every child it later spawns is born inside the
    // job and the wall clock can terminate the entire tree atomically
    // (TerminateScriptProcessTree).  No KILL_ON_JOB_CLOSE limit: a
    // customer hook that deliberately leaves a background child behind
    // sees today's survive-on-success semantics; the job is only the
    // timeout instrument.
    hJob = CreateJobObjectW(NULL, NULL);
    ExitOnNullWithLastError(hJob, hr, "failed to create the script job object");

    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;
    hTranscript = CreateFileW(pszLogPath, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    erTranscriptCreate = GetLastError();
    erPrimaryTranscriptCreate = erTranscriptCreate;
    if (hTranscript == INVALID_HANDLE_VALUE && erTranscriptCreate == ERROR_SHARING_VIOLATION)
    {
        // The primary transcript name is pinned by another holder (see
        // the comment at the transcript-path composition).  Try the
        // rotated names in order; only sharing violations keep the
        // rotation going - any other failure on a rotated name is a
        // genuine creation error and takes the failure path below with
        // its own captured error code (never a GetLastError() read
        // after intervening cleanup calls).  Each attempted rotated
        // name is recorded so the failure report can name exactly
        // which paths were tried and under which errors.
        for (DWORD iRotation = 1;
             iRotation <= CONFIG_HOOK_TRANSCRIPT_ROTATION_ATTEMPTS && hTranscript == INVALID_HANDLE_VALUE;
             ++iRotation)
        {
            LPWSTR pszRotatedPath = NULL;
            hr = StrAllocFormatted(&pszRotatedPath, L"%s.%u", pszLogPath, iRotation);
            if (FAILED(hr))
            {
                ExitOnFailure(hr, "failed to compose the rotated transcript path");
            }
            hTranscript = CreateFileW(pszRotatedPath, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            erTranscriptCreate = GetLastError();
            if (hTranscript != INVALID_HANDLE_VALUE)
            {
                LogReport(S_OK, L"the transcript file '%s' is still held open by another process (a surviving worker of an earlier pass) - this pass writes its transcript to '%s' instead", pszLogPath, pszRotatedPath);
                ReleaseStr(pszLogPath);
                pszLogPath = pszRotatedPath;
                pszRotatedPath = NULL;
                break;
            }
            // Ownership of the failed attempt's path string moves to
            // the last-attempt record (released once at LExit); the
            // loop-local pointer is retired to NULL so no double
            // release is possible and no allocation happens here.
            ReleaseStr(pszLastTranscriptAttempt);
            pszLastTranscriptAttempt = pszRotatedPath;
            pszRotatedPath = NULL;
            if (erTranscriptCreate != ERROR_SHARING_VIOLATION)
            {
                break;
            }
        }
    }
    if (hTranscript == INVALID_HANDLE_VALUE)
    {
        hr = HRESULT_FROM_WIN32(erTranscriptCreate);
        if (pszLastTranscriptAttempt != NULL)
        {
            LogReport(hr, L"failed to create the transcript file: '%s' (error %u) could not be opened and the rotated names through '%s' failed as well (last error %u) - the script's output cannot be captured, the run is not started", pszLogPath, erPrimaryTranscriptCreate, pszLastTranscriptAttempt, erTranscriptCreate);
        }
        else
        {
            LogReport(hr, L"failed to create the transcript file '%s' (error %u) - the script's output cannot be captured, the run is not started", pszLogPath, erTranscriptCreate);
        }
        ExitFunction();
    }

    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hTranscript;
    si.hStdError = hTranscript;
    si.hStdInput = NULL;

    // CREATE_NO_WINDOW: the capture runs impersonated on the installing
    // user's desktop - no console window may flash there; the deferred
    // restore runs in session 0 where the flag is inert.  The inheritable
    // transcript handle carries both stdout and stderr.  CREATE_SUSPENDED
    // exists only for the job assignment below, before the first
    // instruction can spawn anything.
    if (!CreateProcessW(NULL, pszCmdLine, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to launch powershell.exe");
    }
    CloseHandle(hTranscript);
    hTranscript = INVALID_HANDLE_VALUE;

    if (!AssignProcessToJobObject(hJob, pi.hProcess))
    {
        // Nested-job inheritance from an exotic parent can make the
        // assignment fail; the script runs on regardless and the tree
        // kill degrades to its taskkill fallback, which this line
        // makes visible in the log.
        LogReport(HRESULT_FROM_WIN32(GetLastError()),
            L"the script process could not be assigned to its job object (error %u) - the wall clock will use the taskkill tree-kill fallback instead of a job termination",
            GetLastError());
        CloseHandle(hJob);
        hJob = NULL;
    }

    {
        DWORD dwResumed = ResumeThread(pi.hThread);
        if (dwResumed == (DWORD)-1)
        {
            // The child stays SUSPENDED without the resume - kill it
            // right here instead of leaving the wall clock to time out
            // an opaque, transcript-less process - and report the kill's
            // own outcome: an incomplete cleanup gets its own log line,
            // never a silent gap (the wall-clock discipline in
            // TerminateScriptProcessTree).
            hr = HRESULT_FROM_WIN32(GetLastError());
            LogReport(hr, L"resuming the suspended script process %u failed (error %u) - the script cannot run, terminating the never-started process",
                pi.dwProcessId, GetLastError());
            if (!TerminateProcess(pi.hProcess, ERROR_INSTALL_FAILURE))
            {
                LogReport(HRESULT_FROM_WIN32(GetLastError()),
                    L"terminating the never-started script process %u failed (error %u) - the suspended process may be left behind; cleanup is incomplete",
                    pi.dwProcessId, GetLastError());
            }
            CloseHandle(pi.hThread);
            pi.hThread = NULL;
            ExitFunction();
        }
    }
    CloseHandle(pi.hThread);
    pi.hThread = NULL;

    if (WaitForSingleObject(pi.hProcess, CONFIG_HOOK_SCRIPT_TIMEOUT_MS) != WAIT_OBJECT_0)
    {
        bTimedOut = TRUE;
        LogReport(E_FAIL, L"the configuration script did not complete within the %u second wall and is being terminated (the partial transcript is at '%s')",
            CONFIG_HOOK_SCRIPT_TIMEOUT_MS / 1000, pszLogPath);
        TerminateScriptProcessTree(hJob, pi.hProcess, pi.dwProcessId);
    }
    if (!GetExitCodeProcess(pi.hProcess, &dwExitCode))
    {
        dwExitCode = ERROR_INSTALL_FAILURE;
    }

    ReadScriptTranscript(pszLogPath, wsOutput);

    // The single report of the run's outcome, carrying the script's own
    // output block: the summaries and failure blocks the scripts print
    // are the human-readable evidence the MSI log must contain.
    if (bTimedOut)
    {
        LogReport(E_FAIL, L"the configuration script TIMED OUT and was terminated; transcript '%s'; tail of the partial output:\n%s",
            pszLogPath, wsOutput.c_str());
        hr = E_FAIL;
    }
    else if (dwExitCode == 0)
    {
        LogReport(S_OK, L"the configuration script completed with exit code 0; transcript '%s'; output:\n%s",
            pszLogPath, wsOutput.c_str());
        hr = S_OK;
    }
    else
    {
        LogReport(E_FAIL, L"the configuration script FAILED with exit code %u; transcript '%s'; output:\n%s",
            dwExitCode, pszLogPath, wsOutput.c_str());
        hr = E_FAIL;
    }

LExit:
    if (pi.hThread != NULL)
    {
        CloseHandle(pi.hThread);
    }
    if (pi.hProcess != NULL)
    {
        CloseHandle(pi.hProcess);
    }
    if (hJob != NULL)
    {
        CloseHandle(hJob);
    }
    if (hTranscript != INVALID_HANDLE_VALUE)
    {
        CloseHandle(hTranscript);
    }
    if (hScriptFile != NULL)
    {
        // The read-only pin of the extracted script closes IMMEDIATELY
        // before the delete-after-run cleanup, in this order and no
        // other: for the whole execution window - the spawn, the
        // wall-clock wait, the post-run transcript read - no other
        // process could open the executed copy for writing, deleting
        // or renaming while it was live; from this line on, the normal
        // delete below is the file's only remaining fate.
        CloseHandle(hScriptFile);
        hScriptFile = NULL;
    }
    if (bDeleteScript && pszScriptPath != NULL)
    {
        // The executed copy existed only for this invocation - the
        // readable, supported copies live in the product directory, and
        // the canonical source is the resource stream.
        DeleteFileW(pszScriptPath);
    }
    ReleaseStr(pszScriptPath);
    ReleaseStr(pszLogPath);
    ReleaseStr(pszLastTranscriptAttempt);
    ReleaseStr(pszCmdLine);
    return hr;
}

// ---------------------------------------------------------------------------
// the custom actions
// ---------------------------------------------------------------------------

static HRESULT RunRestorePolicy(
    LPCWSTR pszJsonPath,
    LPCWSTR pszOverride,
    LPCWSTR pszArmed,
    LPCWSTR pszConsume,
    WORD wResourceId)
{
    // The consumption policy shared by the deferred restore and its
    // rollback twins, in priority order:
    //
    //   1. VIO_CONFIG_HOOK_CONSUME (an explicit, command-line-driven
    //      request): the armed-flag guard is deliberately bypassed -
    //      explicit intent beats the leftover-guard - and the backup is
    //      presence-checked: a missing file is the benign miss, logged
    //      loudly ("consume requested, no backup found") and swallowed
    //      with success; a present file is applied.
    //
    //   2. Not armed by this session's capture (no capture ran - a
    //      fresh install; or the capture failed under the ignore
    //      policy; or it ended without producing the backup file):
    //      nothing is consumed.  The pre-existing - possibly stale, and
    //      on the consume-less paths possibly hostile - backup file is
    //      never touched by an upgrade or rollback session, and the
    //      disposition is logged for the operator.
    //
    //   3. Armed: the backup this session's capture verifiably wrote is
    //      applied (a file deleted after the capture is the benign
    //      missing-backup skip inside RunConfigScript).
    //
    // Graduate the choice to the caller via the HRESULT; the restore
    // and its twins only differ in messages and best-effort wording.
    if (pszConsume != NULL && *pszConsume != L'\0')
    {
        if (!ConfigHookFileExists(pszJsonPath))
        {
            LogReport(S_OK, L"consume requested, but no backup file was found at '%s' - there is nothing to apply, continuing", pszJsonPath);
            return S_OK;
        }
        LogReport(S_OK, L"consume requested: the backup at '%s' is applied even though this session's capture did not arm it (an explicit VIO_CONFIG_HOOK_CONSUME request overrides the arming verdict by design)", pszJsonPath);
        return RunConfigScript(pszJsonPath, pszOverride, wResourceId, FALSE, FALSE, FALSE, L".restore.log");
    }
    if (pszArmed == NULL || *pszArmed == L'\0')
    {
        LogReport(S_OK, L"the backup location '%s' is NOT armed by this session's capture (no capture ran, or it failed, or it produced no backup) - any file that already sits there is not consumed: it would be stale or untrusted. It can be applied only by an explicit VIO_CONFIG_HOOK_CONSUME request", pszJsonPath);
        return S_OK;
    }
    return RunConfigScript(pszJsonPath, pszOverride, wResourceId, TRUE, FALSE, FALSE, L".restore.log");
}

UINT __stdcall ConfigHookCapture(
    MSIHANDLE hInstall
    )
{
    // The immediate, pre-RemoveExistingProducts capture: the NEW product's
    // session exports the live configuration of every netkvm adapter
    // before the old product's uninstall churns the devices (only this
    // session can - the old product's code predates the mechanism).  The
    // authoring runs it impersonated, right before RemoveExistingProducts,
    // gated to the upgrade-driven field hop; an immediate action there
    // generates no script and cannot trip MSI error 2613.
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszDisable = NULL;
    LPWSTR pszProgramData = NULL;
    LPWSTR pszJsonPath = NULL;
    LPWSTR pszOverride = NULL;
    // Declared with the locals (a mid-function initialization after an
    // Exit* jump earns C4533): whether this run drives an override
    // export script, and - on that path - where any pre-existing
    // backup was moved aside TO, so the run-identity proof below can
    // name the recovery copy in its own narration.
    BOOL bOverrideExport = FALSE;
    LPWSTR pszPreviousBackup = NULL;

    hr = WcaInitialize(hInstall, "ConfigHookCapture");
    ExitOnFailure(hr, "Failed to initialize ConfigHookCapture");

    WcaLog(LOGMSG_STANDARD, "ConfigHookCapture Initialized.");

    // The sequence condition (installSequence.wxs) is the primary gate;
    // re-checking the runtime escape hatch here is belt and braces: the
    // documented way to silence the hook must not depend on authoring
    // alone.  Any non-empty value disables (the property is documented as
    // VIO_CONFIG_HOOK_DISABLE=1).
    hr = WcaGetProperty(L"VIO_CONFIG_HOOK_DISABLE", &pszDisable);
    ExitOnFailure(hr, "failed to read the VIO_CONFIG_HOOK_DISABLE property");
    if (pszDisable != NULL && *pszDisable != L'\0')
    {
        LogReport(S_OK, L"the configuration hook is disabled by the VIO_CONFIG_HOOK_DISABLE property - nothing is captured");
        ExitFunction();
    }

    // CommonAppDataFolder is resolved by the costing phase, far ahead of
    // this action's slot; the backup path it composes is the exact file
    // the deferred restore is armed with (CA_SetVioConfigHookArms).
    hr = WcaGetProperty(L"CommonAppDataFolder", &pszProgramData);
    ExitOnFailure(hr, "failed to read the CommonAppDataFolder property");
    if (pszProgramData == NULL || *pszProgramData == L'\0')
    {
        LogReport(E_FAIL, L"the CommonAppDataFolder property is not set - the backup path cannot be resolved");
        ExitFunction1(hr = E_FAIL);
    }
    hr = StrAllocFormatted(&pszJsonPath, L"%s%s", pszProgramData, CONFIG_HOOK_BACKUP_RELPATH);
    ExitOnFailure(hr, "failed to compose the backup file path");

    hr = WcaGetProperty(L"VIO_CONFIG_HOOK_EXPORT", &pszOverride);
    ExitOnFailure(hr, "failed to read the VIO_CONFIG_HOOK_EXPORT property");
    WcaLog(LOGMSG_STANDARD, "VIO_CONFIG_HOOK_EXPORT = '%ws'.", pszOverride);

    LogReport(S_OK, L"capturing the network configuration into '%s' before the old product is removed", pszJsonPath);

    // The moment the capture child is about to be spawned.  (The
    // -AllowEmpty input: the switch rides along ONLY with the built-in
    // export - a NIC-less machine is a clean empty capture, never a
    // failed one - and the capture writes the file, so a missing backup
    // is NOT tolerated on this side.)
    bOverrideExport = (pszOverride != NULL && *pszOverride != L'\0');
    if (bOverrideExport)
    {
        // THE RUN-IDENTITY PREPARATION (an override capture only): a
        // backup left at the canonical path by an earlier session must
        // never be able to pose as THIS run's product - that is the
        // stale-arming this guard exists to prevent.  The old gate
        // compared wall-clock write times, and a clock correction
        // (domain sync, manual set) makes wall-clock proof fold both
        // ways at once: a backward step can drop a stale file's
        // timestamp inside the window - arming a pre-existing backup
        // as if this run produced it - while a legitimate this-run
        // write can read as predating the capture - failing a capture
        // that did its job.  The identification here is by
        // CONSTRUCTION and clock-free: any pre-existing backup is MOVED
        // ASIDE (kept, not deleted - the immediately-previous capture
        // stays available for manual recovery), so the canonical path
        // holds nothing when the override starts, and whatever sits
        // there after an exit 0 can only be this run's product.  A
        // move that cannot be made fails the capture LOUDLY before
        // anything else runs: no proof, no arming - the same
        // consequence the stale file itself would earn.
        WIN32_FILE_ATTRIBUTE_DATA fadExisting = {};
        if (GetFileAttributesExW(pszJsonPath, GetFileExInfoStandard, &fadExisting))
        {
            hr = StrAllocFormatted(&pszPreviousBackup, L"%s.previous", pszJsonPath);
            ExitOnFailure(hr, "failed to compose the moved-aside backup path");
            if (!MoveFileExW(pszJsonPath, pszPreviousBackup, MOVEFILE_REPLACE_EXISTING))
            {
                DWORD wErr = GetLastError();
                LogReport(E_FAIL, L"the pre-existing backup at '%s' could not be moved aside to '%s' (error %u: %s) - an override capture cannot prove what it finds at the canonical path, so the restore is NOT armed and the capture is failed", pszJsonPath, pszPreviousBackup, wErr, GetErrorString(wErr));
                ExitFunction1(hr = E_FAIL);
            }
            LogReport(S_OK, L"the pre-existing backup at '%s' was moved aside to '%s' (kept for manual recovery) so this override run can prove the backup it arms is its own product", pszJsonPath, pszPreviousBackup);
        }
        else
        {
            DWORD wErr = GetLastError();
            if (wErr != ERROR_FILE_NOT_FOUND)
            {
                LogReport(E_FAIL, L"the canonical backup path '%s' could not be inspected (error %u: %s) - an override capture cannot prove what it finds there, so the restore is NOT armed and the capture is failed", pszJsonPath, wErr, GetErrorString(wErr));
                ExitFunction1(hr = E_FAIL);
            }
            // The path holds no backup - the ordinary fresh case: the
            // override starts from a provably empty canonical path.
            LogReport(S_OK, L"the canonical backup path '%s' holds no backup - an override run from an empty path can prove whatever it arms is its own product", pszJsonPath);
        }
    }

    hr = RunConfigScript(pszJsonPath, pszOverride, CONFIG_HOOK_EXPORT_RESOURCE_ID,
        FALSE,
        !bOverrideExport,
        TRUE,
        L".capture.log");
    // A capture failure is returned to the engine; the authored Return
    // policy (the build-time ConfigHookPolicy knob) decides between
    // aborting the upgrade before anything is removed ("check" - the
    // default) and continuing without a backup ("ignore").
    ExitOnFailure(hr, "the configuration capture failed");

    // Arm this hop's consumption: only a capture that verifiably
    // produced the backup file may mark it eligible for the deferred
    // restore and the rollback twins of THIS session (the armed flag
    // rides the VIO_CONFIG_HOOK_ARMED session property into the Type-51
    // arm rows - see RunRestorePolicy for what consumes what).  A
    // capture that failed never reaches this point, so under the
    // ignore policy the pre-existing - possibly stale - backup is
    // never consumed by the upgrade path.
    //
    // "Verifiably produced" has TWO parts, and each is enforced where it
    // can actually fire:
    //   - The built-in export either writes the canonical -Path file or
    //     exits nonzero - its OWN write is the evidence, and the
    //     existence check below is the whole gate it needs.
    //   - An OVERRIDE script that exits 0 without writing -Path - a
    //     contract violation the built-in cannot produce - would arm
    //     a stale pre-existing backup exclusively by existing.  The
    //     run-identity preparation above took the stale file OUT of
    //     the canonical path before the override ran, so the
    //     existence check below is proof by construction: an existing
    //     backup after an exit 0 can only be this run's product.  The
    //     no-file case - which is exactly what a write-nothing
    //     override produces - fails the capture so the check policy
    //     can stop the removal; under the ignore policy the upgrade
    //     continues with the restore unarmed and the moved-aside file
    //     left alone (explicit VIO_CONFIG_HOOK_CONSUME remains the
    //     operator's own path; the interaction that guideline has
    //     with the moved-aside recovery copy - and the one capture
    //     failure that moves nothing - is documented with the
    //     property in properties.wxs).
    if (ConfigHookFileExists(pszJsonPath))
    {
        if (bOverrideExport)
        {
            // pszPreviousBackup is NULL only in the world where the
            // preparation found no pre-existing backup to move - the
            // fresh-path line covers that case's narration.
            LogReport(S_OK, L"the backup at '%s' was written by this capture run (the canonical path held no backup when the override started%s) and is eligible to arm the restore", pszJsonPath,
                (pszPreviousBackup != NULL) ? L" - the earlier one was moved aside" : L"");
        }
        hr = WcaSetProperty(L"VIO_CONFIG_HOOK_ARMED", L"1");
        ExitOnFailure(hr, "failed to set the VIO_CONFIG_HOOK_ARMED property");
        LogReport(S_OK, L"the captured backup at '%s' arms this hop's configuration restore", pszJsonPath);
    }
    else
    {
        // The export exited 0 without producing the backup: a failed
        // capture, not a benign variant.  The authored Return policy
        // decides the consequence (the check default stops the upgrade
        // before anything is removed; ignore continues with the restore
        // unarmed), and a valid empty 'Adapters' document - the
        // -AllowEmpty capture of a NIC-less machine - stays a success:
        // it exists at -Path and arms the restore like any other
        // capture product.
        LogReport(E_FAIL, L"the capture script exited 0 but no backup file exists at '%s' - this session's restore is NOT armed, nothing from this location can be consumed", pszJsonPath);
        ExitFunction1(hr = E_FAIL);
    }

LExit:
    ReleaseStr(pszDisable);
    ReleaseStr(pszProgramData);
    ReleaseStr(pszJsonPath);
    ReleaseStr(pszOverride);
    ReleaseStr(pszPreviousBackup);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall ConfigHookRestore(
    MSIHANDLE hInstall
    )
{
    // The deferred, SYSTEM-elevated restore: runs after the new drivers
    // are installed and the devices re-enumerated (its slot sits before
    // InstallFinalize, after InstallDriverPackages), so the new adapters
    // exist and the MAC-keyed script re-applies the captured settings
    // onto them.  The action is SCHEDULED on genuine upgrade sessions
    // and - only on an explicit VIO_CONFIG_HOOK_CONSUME request - on
    // fresh installs; a default fresh install never runs it (the
    // sequence condition, installSequence.wxs), so a stale or planted
    // pre-existing backup cannot be applied there.  What it consumes is
    // decided by the armed/consume policy in the data (RunRestorePolicy):
    // the backup this session's capture armed, or the CONSUME-named one.
    // A missing backup is a benign success; a script failure is loud but
    // never fails the install - the churn is already sunk cost, the
    // backup file is kept, and the idempotent script is the documented
    // recovery.
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszCustomActionData = NULL;
    LPWSTR pszJsonPath = NULL;
    LPWSTR pszOverride = NULL;
    LPWSTR pszArmed = NULL;
    LPWSTR pszConsume = NULL;

    hr = WcaInitialize(hInstall, "ConfigHookRestore");
    ExitOnFailure(hr, "Failed to initialize ConfigHookRestore");

    WcaLog(LOGMSG_STANDARD, "ConfigHookRestore Initialized.");

    hr = WcaGetProperty(L"CustomActionData", &pszCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pszCustomActionData);

    hr = SplitConfigHookData(pszCustomActionData, &pszJsonPath, &pszOverride, &pszArmed, &pszConsume);
    ExitOnFailure(hr, "failed to parse the custom action data");

    // The consumption policy (RunRestorePolicy): armed-by-this-hop
    // backup, or an explicit VIO_CONFIG_HOOK_CONSUME request - never a
    // silently-inherited leftover.  A backup the capture failed to
    // produce is not consumed even under the ignore policy; a fresh
    // install only reaches this action at all when CONSUME explicitly
    // scheduled it (installSequence.wxs).
    hr = RunRestorePolicy(pszJsonPath, pszOverride, pszArmed, pszConsume, CONFIG_HOOK_RESTORE_RESOURCE_ID);

    if (FAILED(hr))
    {
        // Best effort by design: the failure block is already logged
        // above; aborting here could not undo the device churn and would
        // strand the machine mid-upgrade for a condition a re-run of the
        // kept backup fixes.
        WcaLog(LOGMSG_STANDARD, "The configuration restore did not succeed - the failure is logged above, continuing (best effort by design).");
        hr = S_OK;
    }

LExit:
    ReleaseStr(pszCustomActionData);
    ReleaseStr(pszJsonPath);
    ReleaseStr(pszOverride);
    ReleaseStr(pszArmed);
    ReleaseStr(pszConsume);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall ConfigHookRollbackRestore(
    MSIHANDLE hInstall
    )
{
    // The rollback twin of ConfigHookRestore: when a field-hop install
    // rolls back, the machine is left with re-created devices (the
    // driver rollbacks unwind the new staging while the old product's
    // own rollback machinery re-binds the old driver over the
    // still-present devnodes) - the JSON captured before
    // RemoveExistingProducts is still on disk (an immediate action's
    // file writes persist outside the transaction), and re-applying it
    // here restores the full configuration the old product's own
    // rollback cannot (pre-hook vintages restore IPs only, at best).
    // The re-apply is MAC-keyed and idempotent, so it is correct against
    // whichever adapter state exists at its moment in the rollback
    // playback.  Same scheduling and policy contract as the restore:
    // upgrade sessions and explicit CONSUME installs, armed-or-consume
    // consumption, best-effort failure handling.  The LATE twin
    // (installSequence.wxs, sequenced right after RemoveExistingProducts
    // so it runs late in the rollback playback, after everything this
    // package scripted above that point has unwound) re-applies once
    // more; second passes are harmless to the check-then-set script, and
    // the interrupted-install validation's log readout is the evidence
    // of what the deeper playback reaches.
    // The .restore.log transcript name is shared by the restore and the
    // twin passes, but each invocation writes its own file: a pass that
    // finds the primary name still held by a surviving earlier-pass
    // worker rotates to a '<primary>.N' name instead of failing - see
    // RunConfigScript for the rotation.
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszCustomActionData = NULL;
    LPWSTR pszJsonPath = NULL;
    LPWSTR pszOverride = NULL;
    LPWSTR pszArmed = NULL;
    LPWSTR pszConsume = NULL;

    hr = WcaInitialize(hInstall, "ConfigHookRollbackRestore");
    ExitOnFailure(hr, "Failed to initialize ConfigHookRollbackRestore");

    WcaLog(LOGMSG_STANDARD, "ConfigHookRollbackRestore Initialized.");

    hr = WcaGetProperty(L"CustomActionData", &pszCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pszCustomActionData);

    hr = SplitConfigHookData(pszCustomActionData, &pszJsonPath, &pszOverride, &pszArmed, &pszConsume);
    ExitOnFailure(hr, "failed to parse the custom action data");

    // The same consumption policy as the restore (RunRestorePolicy):
    // the twin re-applies only what this hop's capture armed, or what
    // an explicit VIO_CONFIG_HOOK_CONSUME request names.  Unarmed
    // (a capture that failed under the ignore policy, or a rolled-back
    // fresh install with a leftover file) stays silent as a benign
    // success.
    hr = RunRestorePolicy(pszJsonPath, pszOverride, pszArmed, pszConsume, CONFIG_HOOK_RESTORE_RESOURCE_ID);

    if (FAILED(hr))
    {
        // A rollback cannot be aborted for a configuration problem: the
        // engine continues undoing the install either way, so the loud
        // log entries above are the actionable output.
        WcaLog(LOGMSG_STANDARD, "The rollback configuration restore did not succeed - the failure is logged above, continuing the rollback (best effort by design).");
        hr = S_OK;
    }

LExit:
    ReleaseStr(pszCustomActionData);
    ReleaseStr(pszJsonPath);
    ReleaseStr(pszOverride);
    ReleaseStr(pszArmed);
    ReleaseStr(pszConsume);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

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

static HRESULT EnsureParentDirectory(LPCWSTR pszPath)
{
    // Creates the parent directory of pszPath when it does not exist yet
    // (the first capture on a machine creates %ProgramData%\Virtio-Win).
    // An existing FILE of that name is as unusable as a missing directory
    // and fails loudly; the parent of the path is assumed to exist
    // (C:\ProgramData does).
    wchar_t wzDir[MAX_PATH + 1] = {};
    LPCWSTR pszSlash = wcsrchr(pszPath, L'\\');
    size_t cchDir = pszSlash ? (size_t)(pszSlash - pszPath) : 0;
    if (cchDir == 0 || cchDir >= ARRAYSIZE(wzDir))
    {
        return E_INVALIDARG;
    }
    StringCchCopyNW(wzDir, ARRAYSIZE(wzDir), pszPath, cchDir);
    if (!CreateDirectoryW(wzDir, NULL))
    {
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS)
        {
            return HRESULT_FROM_WIN32(err);
        }
    }
    DWORD attrs = GetFileAttributesW(wzDir);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        return E_FAIL;
    }
    return S_OK;
}

static HRESULT ExtractResourceToTemp(WORD wResourceId, LPWSTR* ppszTempPath)
{
    // Extracts one RCDATA script resource (ConfigHook.rc) into a uniquely
    // named temp file owned by this action's execution context
    // (the impersonated user for the immediate capture, SYSTEM for the
    // deferred restore) and carrying the .ps1 extension PowerShell's
    // -File switch demands (see below).  The caller deletes the file
    // after the invoked script has exited - the executed copy must never
    // be a lingering product file.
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

    hFile = CreateFileW(wzTempFile, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to open the temp script file for writing");
    }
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
    hr = StrAllocString(ppszTempPath, wzTempFile, 0);
    ExitOnFailure(hr, "failed to copy the temp script path");

    LogReport(S_OK, L"the built-in script resource (id %u) was extracted to '%s' (%u byte(s))",
        (DWORD)wResourceId, wzTempFile, cbData);

LExit:
    if (hFile != INVALID_HANDLE_VALUE)
    {
        CloseHandle(hFile);
    }
    // GetTempFileNameW has created the zero-byte placeholder on disk (and
    // the derived .ps1 file once writing started); a failed extraction
    // must not litter the temp directory. On success the .ps1 file
    // belongs to the caller (RunConfigScript deletes it after the invoked
    // script exits) and the placeholder is already gone. Re-deleting an
    // already-removed file is a harmless no-op.
    if (FAILED(hr))
    {
        if (wzTempFile[0] != L'\0')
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

static HRESULT SplitConfigHookData(LPCWSTR pszData, LPWSTR* ppszJsonPath, LPWSTR* ppszOverride)
{
    // The deferred CustomActionData: "<jsonPath>|<overrideScriptOrEmpty>".
    // The '|' separator is this installer's established deferred-data
    // convention - Windows file paths cannot contain it.  An empty
    // override (or no separator at all) selects the built-in script.
    HRESULT hr = S_OK;
    LPCWSTR pszSeparator = wcschr(pszData, L'|');
    size_t cchJson = pszSeparator ? (size_t)(pszSeparator - pszData) : wcslen(pszData);
    if (cchJson == 0)
    {
        LogReport(E_FAIL, L"the custom action data '%s' carries no backup file path - the script cannot be run", pszData);
        return E_INVALIDARG;
    }
    hr = StrAllocString(ppszJsonPath, pszData, 0);
    ExitOnFailure(hr, "failed to allocate the backup path");
    (*ppszJsonPath)[cchJson] = L'\0';

    hr = StrAllocString(ppszOverride, pszSeparator ? pszSeparator + 1 : L"", 0);
    ExitOnFailure(hr, "failed to allocate the override script path");

LExit:
    return hr;
}

static void ReadScriptTranscript(LPCWSTR pszLogPath, std::wstring& wsOutput)
{
    // Reads the transcript the child's stdout/stderr were redirected to
    // and keeps its tail.  Windows PowerShell 5.1 writes redirected
    // output in the OEM code page of the host, so that is the decoding
    // used here (the shipped scripts are pure ASCII; only echoed adapter
    // names can be localized).  This never fails the action: when the
    // transcript cannot be read back, the placeholder says so and the
    // outcome itself is carried by the exit code.
    wsOutput.clear();
    HANDLE hFile = CreateFileW(pszLogPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        wsOutput = L"(the transcript could not be read back)";
        return;
    }

    LARGE_INTEGER liSize = {};
    if (GetFileSizeEx(hFile, &liSize) && liSize.QuadPart > 0)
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
        if (ReadFile(hFile, &szBuffer[0], cbToRead, &cbRead, NULL) && cbRead > 0)
        {
            int cchNeeded = MultiByteToWideChar(CP_OEMCP, 0, szBuffer.data(), cbRead, NULL, 0);
            if (cchNeeded > 0)
            {
                std::wstring wsDecoded(cchNeeded, L'\0');
                if (MultiByteToWideChar(CP_OEMCP, 0, szBuffer.data(), cbRead, &wsDecoded[0], cchNeeded) > 0)
                {
                    wsOutput += wsDecoded;
                }
            }
        }
    }
    CloseHandle(hFile);

    if (wsOutput.empty())
    {
        wsOutput = L"(the script produced no output)";
    }
    else if (wsOutput.size() > CONFIG_HOOK_TRANSCRIPT_TAIL_CHARS)
    {
        wsOutput = L"...(the output is truncated - the full transcript is in the file)\n"
                 + wsOutput.substr(wsOutput.size() - CONFIG_HOOK_TRANSCRIPT_TAIL_CHARS);
    }
}

static void TerminateScriptProcessTree(HANDLE hProcess, DWORD dwProcessId)
{
    // Kills a script run that hit the wall.  Windows PowerShell runs its
    // script in-process, but a script may have spawned children of its
    // own, so the documented tree kill (taskkill /T /F) is used first;
    // terminating our own process handle afterwards is belt and braces
    // that also reaps the process when taskkill itself cannot run, so
    // this function never leaves the launcher waiting on a zombie.
    HRESULT hr = S_OK;
    wchar_t wzTaskKill[MAX_PATH + 2] = {};
    LPWSTR pszCmdLine = NULL;
    STARTUPINFOW si = {};
    PROCESS_INFORMATION pi = {};

    si.cb = sizeof(si);

    if (ExpandEnvironmentStringsW(CONFIG_HOOK_TASKKILL, wzTaskKill, ARRAYSIZE(wzTaskKill)) > 0 &&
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
        ReleaseStr(pszCmdLine);
    }

    if (WaitForSingleObject(hProcess, 15000) != WAIT_OBJECT_0)
    {
        TerminateProcess(hProcess, ERROR_INSTALL_FAILURE);
        WaitForSingleObject(hProcess, 5000);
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
    LPCWSTR pszLogSuffix
    )
{
    // pszJsonPath is the -Path argument and the location of the transcript
    // (<json><suffix>); pszOverrideScript names the customer's replacement
    // script when set, otherwise the RCDATA-embedded built-in script runs
    // from a temp file.  Returns S_OK when the script exited 0 (or a
    // benign skip applied), an error HRESULT otherwise - the CALLER owns
    // the consequence: the capture is a checked action (its failure must
    // stop the upgrade before anything is removed), the restore is
    // best-effort (the churn is already sunk cost).
    HRESULT hr = S_OK;
    LPWSTR pszScriptPath = NULL;
    LPWSTR pszLogPath = NULL;
    LPWSTR pszCmdLine = NULL;
    BOOL bDeleteScript = FALSE;
    HANDLE hTranscript = INVALID_HANDLE_VALUE;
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

    if (pszJsonPath == NULL || *pszJsonPath == 0)
    {
        LogReport(E_FAIL, L"the backup file path is empty - the configuration script cannot run");
        return E_INVALIDARG;
    }

    // The benign branch owned by the CA: a missing backup is "nothing to
    // restore", not an error.  Fresh installs and disabled-hook runs reach
    // the restore here and must see a clean success, exit script untainted.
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
        hr = ExtractResourceToTemp(wResourceId, &pszScriptPath);
        ExitOnFailure(hr, "failed to extract the built-in configuration script");
        bDeleteScript = TRUE;
    }

    // The transcript lives next to the backup (the backup directory is
    // created on demand - the first capture on a machine has to make it)
    // and is overwritten per run: a post-mortem record that stays on the
    // machine, unlike the MSI log.
    hr = EnsureParentDirectory(pszJsonPath);
    ExitOnFailure(hr, "failed to create the backup directory");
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

    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;
    hTranscript = CreateFileW(pszLogPath, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hTranscript == INVALID_HANDLE_VALUE)
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to create the transcript file");
    }

    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hTranscript;
    si.hStdError = hTranscript;
    si.hStdInput = NULL;

    // CREATE_NO_WINDOW: the capture runs impersonated on the installing
    // user's desktop - no console window may flash there; the deferred
    // restore runs in session 0 where the flag is inert.  The inheritable
    // transcript handle carries both stdout and stderr.
    if (!CreateProcessW(NULL, pszCmdLine, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
    {
        ExitOnWin32Error(GetLastError(), hr, "failed to launch powershell.exe");
    }
    CloseHandle(hTranscript);
    hTranscript = INVALID_HANDLE_VALUE;
    CloseHandle(pi.hThread);
    pi.hThread = NULL;

    if (WaitForSingleObject(pi.hProcess, CONFIG_HOOK_SCRIPT_TIMEOUT_MS) != WAIT_OBJECT_0)
    {
        bTimedOut = TRUE;
        LogReport(E_FAIL, L"the configuration script did not complete within the %u second wall and is being terminated (the partial transcript is at '%s')",
            CONFIG_HOOK_SCRIPT_TIMEOUT_MS / 1000, pszLogPath);
        TerminateScriptProcessTree(pi.hProcess, pi.dwProcessId);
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
    if (hTranscript != INVALID_HANDLE_VALUE)
    {
        CloseHandle(hTranscript);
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
    ReleaseStr(pszCmdLine);
    return hr;
}

// ---------------------------------------------------------------------------
// the custom actions
// ---------------------------------------------------------------------------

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

    // -AllowEmpty rides along ONLY with the built-in export: a
    // NIC-less machine (a tools-only install) is a clean empty capture,
    // never a failed one.  The capture writes the file, so a missing
    // backup is NOT tolerated on this side.
    hr = RunConfigScript(pszJsonPath, pszOverride, CONFIG_HOOK_EXPORT_RESOURCE_ID,
        FALSE,
        (pszOverride == NULL || *pszOverride == L'\0'),
        L".capture.log");
    // A capture failure is returned to the engine; the authored Return
    // policy (the build-time ConfigHookPolicy knob) decides between
    // aborting the upgrade before anything is removed ("check" - the
    // default) and continuing without a backup ("ignore").
    ExitOnFailure(hr, "the configuration capture failed");

LExit:
    ReleaseStr(pszDisable);
    ReleaseStr(pszProgramData);
    ReleaseStr(pszJsonPath);
    ReleaseStr(pszOverride);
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
    // onto them.  A missing backup is a benign success; a script failure
    // is loud but never fails the install - the churn is already sunk
    // cost, the backup file is kept, and the idempotent script is the
    // documented recovery.
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszCustomActionData = NULL;
    LPWSTR pszJsonPath = NULL;
    LPWSTR pszOverride = NULL;

    hr = WcaInitialize(hInstall, "ConfigHookRestore");
    ExitOnFailure(hr, "Failed to initialize ConfigHookRestore");

    WcaLog(LOGMSG_STANDARD, "ConfigHookRestore Initialized.");

    hr = WcaGetProperty(L"CustomActionData", &pszCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pszCustomActionData);

    hr = SplitConfigHookData(pszCustomActionData, &pszJsonPath, &pszOverride);
    ExitOnFailure(hr, "failed to parse the custom action data");

    hr = RunConfigScript(pszJsonPath, pszOverride, CONFIG_HOOK_RESTORE_RESOURCE_ID,
        TRUE,
        FALSE,
        L".restore.log");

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
    // playback.  Same contract as the restore: a missing backup is a
    // benign success (kept silent on fresh installs and in-place hops
    // by the authoring), a script failure is loud but never fails the
    // rollback.
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszCustomActionData = NULL;
    LPWSTR pszJsonPath = NULL;
    LPWSTR pszOverride = NULL;

    hr = WcaInitialize(hInstall, "ConfigHookRollbackRestore");
    ExitOnFailure(hr, "Failed to initialize ConfigHookRollbackRestore");

    WcaLog(LOGMSG_STANDARD, "ConfigHookRollbackRestore Initialized.");

    hr = WcaGetProperty(L"CustomActionData", &pszCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pszCustomActionData);

    hr = SplitConfigHookData(pszCustomActionData, &pszJsonPath, &pszOverride);
    ExitOnFailure(hr, "failed to parse the custom action data");

    hr = RunConfigScript(pszJsonPath, pszOverride, CONFIG_HOOK_RESTORE_RESOURCE_ID,
        TRUE,
        FALSE,
        L".restore.log");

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
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

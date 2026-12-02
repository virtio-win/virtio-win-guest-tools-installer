/*
 * Copyright (C) 2024 Red Hat, Inc.
 *
 * Written By: Vadim Rozenfeld <vrozenfe@redhat.com>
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
#include "ConfigClass.h"
#include "DevProps.h"


LPCWSTR vcsInstallDriverQuery =
L"SELECT `DriverInstallTable`.`Component`, `DriverInstallTable`.`FileName`, `DriverInstallTable`.`Directory`, `DriverInstallTable`.`Flags`, `DriverInstallTable`.`Sequence` FROM `DriverInstallTable` ORDER BY `Sequence`";
enum eInstallDriverQuery { feqComponent = 1, feqFileName, feqDirectory, feqFlags, feqSequence };
const UINT COST_DRIVER_EXCEPTION = 200000;

// The pre-upgrade capture is retried a bounded number of times: it is
// the only backup available when upgrading from a build whose save
// side cannot preserve routes yet, so a single transient WMI failure
// during the capture would otherwise lose the routes for this upgrade
static const int CAPTURE_ATTEMPTS = 3;
static const DWORD CAPTURE_RETRY_DELAY_MS = 1000;
// The ladder above multiplies the bounded waits inside a single
// capture attempt (the route collection retries its enumeration,
// and every Next() is bounded): without a total budget, a hung WMI
// server turns three attempts into more than ten minutes inside
// BackupConfig - an immediate action that blocks the execute-script
// generation - and equally inside the deferred uninstall save.  The
// budget only gates the delay between attempts, so a started
// attempt is never interrupted: the worst case is one full attempt
// plus the budget, and transient failures, whose attempts take
// milliseconds, always get all of their retries.
static const DWORD CAPTURE_RETRY_BUDGET_MS = 60000;


static HRESULT Save(const PCWSTR caData, bool bestEffort);
static HRESULT Restore(const PCWSTR filename);
static HRESULT Install(const PCWSTR filename, bool* bReboorNeeded);
static HRESULT Uninstall(const PCWSTR filename, bool* bReboorNeeded);

UINT __stdcall SaveSettings(
    MSIHANDLE hInstall
)
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszCustomActionData = NULL;

    hr = WcaInitialize(hInstall, "SaveSettings");
    ExitOnFailure(hr, "Failed to initialize");

    WcaLog(LOGMSG_STANDARD, "SaveSettings Initialized.");

    hr = WcaGetProperty(L"CustomActionData", &pszCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pszCustomActionData);

    // Not best effort: this is the deferred save of the uninstall
    // path, whose file is the only carrier of the settings across
    // the product removal, so a persistent failure must reach MSI
    hr = Save(pszCustomActionData, false);
    ExitOnFailure(hr, "Custom action failed");

LExit:
    ReleaseStr(pszCustomActionData);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall RestoreSettings(
    MSIHANDLE hInstall
)
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszCustomActionData = NULL;

    hr = WcaInitialize(hInstall, "RestoreSettings");
    ExitOnFailure(hr, "Failed to initialize");

    WcaLog(LOGMSG_STANDARD, "RestoreSettings Initialized.");

    hr = WcaGetProperty(L"CustomActionData", &pszCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pszCustomActionData);

    hr = Restore(pszCustomActionData);
    ExitOnFailure(hr, "Custom action failed");

LExit:
    ReleaseStr(pszCustomActionData);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall GenerateUpgradeId(
    MSIHANDLE hInstall
    )
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;

    hr = WcaInitialize(hInstall, "GenerateUpgradeId");
    ExitOnFailure(hr, "Failed to initialize");

    WcaLog(LOGMSG_STANDARD, "GenerateUpgradeId Initialized.");

    GUID guid;
    // Deliberately must-succeed (the action table's Return="check"
    // is the policy, not an accident): this action runs before any
    // state change - before RemoveExistingProducts - so aborting
    // here is lossless and retryable, while continuing without a
    // usable upgrade id would weaken the provenance of the
    // pre-upgrade backup and of the rollback validation for the
    // rest of the run.  The triggers (CoCreateGuid or
    // MsiSetPropertyW failing) are astronomically rare.
    hr = ::CoCreateGuid(&guid);
    ExitOnFailure(hr, "Failed to generate an upgrade id");

    wchar_t buf[64] = { '\0' };
    swprintf_s(buf, 64,
        L"{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
        guid.Data1, guid.Data2, guid.Data3,
        guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
        guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);

    er = ::MsiSetPropertyW(hInstall, L"VIO_UPGRADE_ID", buf);
    if (er != ERROR_SUCCESS)
    {
        hr = HRESULT_FROM_WIN32(er);
        ExitOnFailure1(hr, "Failed to set VIO_UPGRADE_ID, error %u", er);
    }
    WcaLog(LOGMSG_STANDARD, "Upgrade id = '%ls'.", buf);

LExit:
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall BackupConfig(
    MSIHANDLE hInstall
    )
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pszUpgradeId = NULL;
    LPWSTR pszInstallDir = NULL;
    LPWSTR pszFileName = NULL;

    hr = WcaInitialize(hInstall, "BackupConfig");
    ExitOnFailure(hr, "Failed to initialize");

    WcaLog(LOGMSG_STANDARD, "BackupConfig Initialized.");

    // This action runs IMMEDIATELY (during execute script generation),
    // before RemoveExistingProducts removes the old product's devices.
    // CustomActionData is only delivered to deferred executions, so
    // read the parameters from the properties directly. The backup
    // itself is best effort and must not fail the installation.
    hr = WcaGetProperty(L"VIO_UPGRADE_ID", &pszUpgradeId);
    if (FAILED(hr))
    {
        // A property read failure must not stop the upgrade (the CA
        // row sets no continue-processing option, so an
        // ExitOnFailure here would abort it before
        // RemoveExistingProducts): log it, skip the backup and let
        // the restore fall back to the legacy candidate
        WcaLog(LOGMSG_STANDARD, "Failed to get VIO_UPGRADE_ID, skipping "
            "the backup (error 0x%x)", hr);
        hr = S_OK;
        ExitFunction();
    }

    hr = WcaGetProperty(L"INSTALLERDIR", &pszInstallDir);
    if (FAILED(hr))
    {
        WcaLog(LOGMSG_STANDARD, "Failed to get INSTALLERDIR, skipping "
            "the backup (error 0x%x)", hr);
        hr = S_OK;
        ExitFunction();
    }

    hr = WcaGetProperty(L"VIOPRECONFFILENAME", &pszFileName);
    if (FAILED(hr))
    {
        WcaLog(LOGMSG_STANDARD, "Failed to get VIOPRECONFFILENAME, skipping "
            "the backup (error 0x%x)", hr);
        hr = S_OK;
        ExitFunction();
    }

    if (pszInstallDir && *pszInstallDir && pszFileName && *pszFileName)
    {
        std::wstring caData = (pszUpgradeId ? pszUpgradeId : L"");
        caData += L'|';
        caData += pszInstallDir;
        caData += pszFileName;

        hr = Save(caData.c_str(), true);
        if (FAILED(hr))
        {
            // Defensive only: a best-effort save reports success even
            // when it fails (the failure is logged inside).  If that
            // contract ever changes, the backup still must not fail
            // the installation - the old ExitOnFailure here was dead
            // code that contradicted the policy comment above.
            WcaLog(LOGMSG_STANDARD, "Backup failed (error 0x%x), "
                "continuing", hr);
            hr = S_OK;
        }
    }
    else
    {
        WcaLog(LOGMSG_STANDARD, "Empty backup path, skipping the backup.");
    }

LExit:
    ReleaseStr(pszUpgradeId);
    ReleaseStr(pszInstallDir);
    ReleaseStr(pszFileName);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall ProcessPackages(
    MSIHANDLE hInstall
    )
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    PMSIHANDLE hView = NULL;
    PMSIHANDLE hRec = NULL;
    LPWSTR pwzInstallCustomActionData = NULL;
    LPWSTR pwzUnInstallCustomActionData = NULL;
    LPWSTR pwzComponent = NULL;
    LPWSTR pwzFileName = NULL;
    LPWSTR pwzDirectory = NULL;
    LPWSTR pwzShortcutPath = NULL;
    int iFlags = 0;
    int iSequence = 0;
    int cInstallDrivers = 0;
    int cUnInstallDrivers = 0;
    INSTALLSTATE isInstalled;
    INSTALLSTATE isAction;

    hr = WcaInitialize(hInstall, "ProcessPackages");
    ExitOnFailure(hr, "Failed to initialize ProcessPackages");

    WcaLog(LOGMSG_STANDARD, "ProcessPackages Initialized.");

    if (S_OK != WcaTableExists(L"DriverInstallTable"))
    {
        WcaLog(LOGMSG_STANDARD, "DriverInstallTable table doesn't exist, so there are no Driver exceptions to configure.");
        ExitFunction();
    }

    hr = WcaOpenExecuteView(vcsInstallDriverQuery, &hView);
    ExitOnFailure(hr, "failed to open view on DriverInstallTable table");

    while (S_OK == (hr = WcaFetchRecord(hView, &hRec)))
    {
        hr = WcaGetRecordFormattedString(hRec, feqComponent, &pwzComponent);
        ExitOnFailure(hr, "failed to get Install Driver Component");
        er = ::MsiGetComponentStateW(hInstall, pwzComponent, &isInstalled, &isAction);
        ExitOnWin32Error1(er, hr, "failed to get install state for Component: %ws", pwzComponent);

        hr = WcaGetRecordFormattedString(hRec, feqFileName, &pwzFileName);
        ExitOnFailure(hr, "failed to get Install Driver file name");

        hr = WcaGetRecordFormattedString(hRec, feqDirectory, &pwzDirectory);
        ExitOnFailure(hr, "failed to get Install Driver Directory");

        hr = WcaGetRecordInteger(hRec, feqFlags, &iFlags);
        ExitOnFailure(hr, "failed to get Install Driver Flag");

        hr = WcaGetRecordInteger(hRec, feqSequence, &iSequence);
        ExitOnFailure(hr, "failed to get Install Driver Sequence");

        hr = WcaGetTargetPath(pwzDirectory, &pwzShortcutPath);
        ExitOnFailure(hr, "failed to allocate string for shortcut directory");

        hr = StrAllocConcat(&pwzShortcutPath, pwzFileName, 0);
        ExitOnFailure(hr, "failed to allocate string for shortcut filename");

        if (WcaIsInstalling(isInstalled, isAction) ||
            WcaIsReInstalling(isInstalled, isAction))
        {
//            WcaLog(LOGMSG_STANDARD, "cInstallDriver = '%d'.", cInstallDrivers);
//            WcaLog(LOGMSG_STANDARD, "FileName '%ws'", pwzFileName);
            WcaLog(LOGMSG_STANDARD, "Flag = '%d'.", iFlags);
//            WcaLog(LOGMSG_STANDARD, "Sequence = '%d'.", iSequence);
//            WcaLog(LOGMSG_STANDARD, "Directory '%ws'", pwzDirectory);
            WcaLog(LOGMSG_STANDARD, "Shortcut Directory '%ws'", pwzShortcutPath);

            hr = WcaWriteStringToCaData(pwzShortcutPath, &pwzInstallCustomActionData);
            ExitOnFailure(hr, "failed to write shortcut path to custom install action data");


            hr = WcaWriteIntegerToCaData(iFlags, &pwzInstallCustomActionData);
            ExitOnFailure(hr, "failed to write flags to custom install action data.");

            ++cInstallDrivers;
        }
        else if (WcaIsUninstalling(isInstalled, isAction))
        {
//            WcaLog(LOGMSG_STANDARD, "cUninstallDriver = '%d'.", cUnInstallDrivers);
//            WcaLog(LOGMSG_STANDARD, "FileName '%ws'", pwzFileName);
            WcaLog(LOGMSG_STANDARD, "Flag = '%d'.", iFlags);
//            WcaLog(LOGMSG_STANDARD, "Sequence = '%d'.", iSequence);
//            WcaLog(LOGMSG_STANDARD, "Directory '%ws'", pwzDirectory);
            WcaLog(LOGMSG_STANDARD, "Shortcut Directory '%ws'", pwzShortcutPath);

            hr = WcaWriteStringToCaData(pwzShortcutPath, &pwzUnInstallCustomActionData);
            ExitOnFailure(hr, "failed to write shortcut path to custom uninstall action data");

            hr = WcaWriteIntegerToCaData(iFlags, &pwzUnInstallCustomActionData);
            ExitOnFailure(hr, "failed to write flags to custom uninstall action data.");

            ++cUnInstallDrivers;
        }
    }

    if (E_NOMOREITEMS == hr)
    {
        hr = S_OK;
    }
    ExitOnFailure(hr, "Failure occured while processing WixInternetShortcut table");

    if (pwzInstallCustomActionData && *pwzInstallCustomActionData)
    {
        hr = WcaDoDeferredAction(L"RollbackInstall", pwzInstallCustomActionData, cInstallDrivers * COST_DRIVER_EXCEPTION);
        ExitOnFailure(hr, "failed to schedule RollbackInstall action");
        hr = WcaDoDeferredAction(L"InstallDriverPackages", pwzInstallCustomActionData, cInstallDrivers * COST_DRIVER_EXCEPTION);
        ExitOnFailure(hr, "failed to schedule InstallDriverPackages action");
    }

    if (pwzUnInstallCustomActionData && *pwzUnInstallCustomActionData)
    {
        hr = WcaDoDeferredAction(L"RollbackUninstall", pwzUnInstallCustomActionData, cUnInstallDrivers * COST_DRIVER_EXCEPTION);
        ExitOnFailure(hr, "failed to schedule RollbackUninstall action");
        hr = WcaDoDeferredAction(L"UninstallDriverPackages", pwzUnInstallCustomActionData, cUnInstallDrivers * COST_DRIVER_EXCEPTION);
        ExitOnFailure(hr, "failed to schedule UninstallDriverPackages action");
    }

LExit:
    ReleaseStr(pwzInstallCustomActionData);
    ReleaseStr(pwzUnInstallCustomActionData);
    ReleaseStr(pwzComponent);
    ReleaseStr(pwzFileName);
    ReleaseStr(pwzDirectory);
    ReleaseStr(pwzShortcutPath);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall InstallPackages(
    MSIHANDLE hInstall
)
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pwzCustomActionData = NULL;
    LPWSTR pwzData = NULL;
    LPWSTR pwz = NULL;
    int iFlags = 0;
    bool bRebootNeeded = false;

    hr = WcaInitialize(hInstall, "InstallPackages");
    ExitOnFailure(hr, "Failed to initialize InstallPackages");

    WcaLog(LOGMSG_STANDARD, "Initialized.");


    hr = WcaGetProperty(L"CustomActionData", &pwzCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pwzCustomActionData);

    pwz = pwzCustomActionData;

    while (pwz && *pwz)
    {
        hr = WcaReadStringFromCaData(&pwz, &pwzData);
        ExitOnFailure(hr, "failed to read package name from install custom action data");
        hr = WcaReadIntegerFromCaData(&pwz, &iFlags);
        ExitOnFailure(hr, "Failed to read package flags from install custom action data");
        WcaLog(LOGMSG_STANDARD, "Install of '%ws' flag %d.", pwzData, iFlags);
        hr = Install(pwzData, &bRebootNeeded);
        WcaLog(LOGMSG_STANDARD, "Completed with status 0x%x.", hr);
        if (FAILED(hr))
        {
            LogReport(S_OK, L"failed to execute Install command (with error 0x%x): %ws, continuing anyway", hr, pwzData);
            hr = S_OK;
        }
        if (iFlags & REBOOT_AFTER_INSTALL)
        {
            bRebootNeeded = true;
        }
        hr = WcaProgressMessage(COST_DRIVER_EXCEPTION, FALSE);
        ExitOnFailure1(hr, "failed to tick progress bar for driver: %ws", pwzData);
    }
    if (bRebootNeeded )
    {
        WcaDeferredActionRequiresReboot();
    }
    DevDriver::ScanForHardwareChanges();

LExit:
    ReleaseStr(pwz);
    ReleaseStr(pwzData);
    ReleaseStr(pwzCustomActionData);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

UINT __stdcall UninstallPackages(
    MSIHANDLE hInstall
)
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pwzCustomActionData = NULL;
    LPWSTR pwzData = NULL;
    LPWSTR pwz = NULL;
    int iFlags = 0;
    bool bRebootNeeded = false;

    hr = WcaInitialize(hInstall, "UninstallPackages");
    ExitOnFailure(hr, "Failed to initialize UninstallPackages");

    WcaLog(LOGMSG_STANDARD, "Initialized.");

    hr = WcaGetProperty(L"CustomActionData", &pwzCustomActionData);
    ExitOnFailure(hr, "Failed to get Custom Action Data.");
    WcaLog(LOGMSG_STANDARD, "Custom Action Data = '%ws'.", pwzCustomActionData);

    pwz = pwzCustomActionData;

    while (pwz && *pwz)
    {
        hr = WcaReadStringFromCaData(&pwz, &pwzData);
        ExitOnFailure(hr, "failed to read command line from custom action data");
        hr = WcaReadIntegerFromCaData(&pwz, &iFlags);
        ExitOnFailure(hr, "Failed to read package flags from install custom action data");

        hr = Uninstall(pwzData, &bRebootNeeded);
        if (FAILED(hr))
        {
            WcaLog(LOGMSG_STANDARD, "failed to execute Uninstall command (with error 0x%x): %ws, continuing anyway", hr, pwzData);
            hr = S_OK;
        }
        if (iFlags & REBOOT_AFTER_UNINSTALL)
        {
            bRebootNeeded = true;
        }
    }
    if (bRebootNeeded)
    {
        WcaDeferredActionRequiresReboot();
    }

    DevDriver::ScanForHardwareChanges();

LExit:
    ReleaseStr(pwzCustomActionData);
    ReleaseStr(pwzData);
    ReleaseStr(pwz);
    er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
    return WcaFinalize(er);
}

extern "C" BOOL WINAPI DllMain(
    __in HINSTANCE hInst,
    __in ULONG ulReason,
    __in LPVOID
    )
{
    switch(ulReason)
    {
    case DLL_PROCESS_ATTACH:
        WcaGlobalInitialize(hInst);
        break;

    case DLL_PROCESS_DETACH:
        WcaGlobalFinalize();
        break;
    }

    return TRUE;
}

HRESULT Save(const PCWSTR caData, bool bestEffort)
{
    // The custom action data format is "GUID|path", where GUID is the
    // identifier of the current upgrade run, recorded in the file
    // header (empty for the legacy save during product removal)
    std::wstring data(caData ? caData : L"");
    size_t sep = data.find(L'|');
    std::wstring guid = (sep == std::wstring::npos) ?
        std::wstring() : data.substr(0, sep);
    std::wstring path = (sep == std::wstring::npos) ?
        data : data.substr(sep + 1);

    LogReport(S_OK, L"%ws path = %ws upgrade id = %ws",
             WFUNCTION, path.c_str(), guid.c_str());

    if (path.empty())
    {
        LogReport(S_OK, L"%ws empty configuration path", WFUNCTION);
        // The properties are authored non-empty, so this is
        // practically unreachable - but the must-succeed caller (the
        // deferred uninstall save) must not get a success for an
        // empty path: that is the same inversion the best-effort
        // split fixed for capture failures
        return bestEffort ? S_OK : E_FAIL;
    }

    // Every attempt is staged: the capture is written to a temporary
    // file next to the target and replaces it only after a fully
    // verified run, so a failed save can never truncate the previous
    // backup - the legacy viocfg.cfg carries no completion marker,
    // and a partially overwritten one would be applied as if it were
    // complete.  A failed attempt still leaves the temporary file
    // without the Complete marker, so the target itself is only ever
    // replaced by a capture that flushed cleanly
    std::wstring tmp = path + L".tmp";
    const DWORD started = GetTickCount();

    for (int attempt = 1; attempt <= CAPTURE_ATTEMPTS; attempt++)
    {
        ConfigWrite* cfg = new ConfigWrite(tmp.c_str(),
            guid.empty() ? nullptr : guid.c_str());
        if (!cfg->Init(false)) {
            delete cfg;
            LogReport(S_OK, L"cfg Init failed (attempt %d of %d)",
                     attempt, CAPTURE_ATTEMPTS);
        }
        else if (cfg->Run())
        {
            delete cfg;
            if (MoveFileExW(tmp.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING) != 0)
            {
                return S_OK;
            }
            LogReport(S_OK, L"MoveFileExW failed with error %d moving %ws "
                     L"to %ws (attempt %d of %d)", GetLastError(),
                     tmp.c_str(), path.c_str(), attempt, CAPTURE_ATTEMPTS);
        }
        else
        {
            delete cfg;
            LogReport(S_OK, L"%ws configuration capture failed (attempt %d of %d)",
                     WFUNCTION, attempt, CAPTURE_ATTEMPTS);
        }

        if (attempt < CAPTURE_ATTEMPTS)
        {
            if (GetTickCount() - started > CAPTURE_RETRY_BUDGET_MS)
            {
                LogReport(S_OK, L"%ws capture retry budget of %lu ms "
                         L"exhausted after attempt %d of %d", WFUNCTION,
                         CAPTURE_RETRY_BUDGET_MS, attempt, CAPTURE_ATTEMPTS);
                break;
            }
            Sleep(CAPTURE_RETRY_DELAY_MS);
        }
    }

    // No attempt produced a verified capture: remove the staged file
    // so it cannot be mistaken for a backup, and leave the previous
    // target intact for the restore's fallback chain
    DeleteFileW(tmp.c_str());

    if (bestEffort)
    {
        LogReport(S_OK, L"%ws configuration capture failed after %d attempts, "
                 L"continuing without a backup", WFUNCTION, CAPTURE_ATTEMPTS);
        // Best effort: a failed backup must not fail the installation
        return S_OK;
    }

    // The deferred save runs while the old product is being removed,
    // and its file is the only carrier of the settings across the
    // removal: report the failure to MSI, exactly like the legacy
    // save did before the capture paths were unified
    LogReport(S_OK, L"%ws configuration capture failed after %d attempts",
             WFUNCTION, CAPTURE_ATTEMPTS);
    return E_FAIL;
}

HRESULT Restore(const PCWSTR caData)
{
    // The custom action data format is "GUID|path[|path...]": the
    // first field is the upgrade-run identifier, the rest lists the
    // candidate configuration files in order of preference. The list
    // separator is '|' - a character Windows file names cannot
    // contain, unlike ';'. A file that carries an UpgradeId header
    // is only used when the header matches GUID and the capture
    // completed; files without a header are used as-is.
    //
    // Known limitation: the legacy candidate is looked up under the
    // NEW product's INSTALLERDIR, but the old product's deferred
    // uninstall writes its viocfg.cfg into the OLD product's
    // directory - so an upgrade with a custom INSTALLERDIR cannot
    // reach the legacy fallback unless the two directories happen to
    // coincide.  Resolving the old location from the detected
    // related product would close that gap; it is accepted because
    // the pre-upgrade backup is the primary candidate on every
    // upgrade and is written to the new directory, which the save
    // path now creates itself.
    std::wstring data(caData ? caData : L"");
    size_t sep = data.find(L'|');
    std::wstring guid = (sep == std::wstring::npos) ?
        std::wstring() : data.substr(0, sep);
    std::wstring paths = (sep == std::wstring::npos) ?
        data : data.substr(sep + 1);

    size_t start = 0;
    bool present_but_unusable = false;
    while (start <= paths.size())
    {
        size_t end = paths.find(L'|', start);
        std::wstring path = paths.substr(start,
            (end == std::wstring::npos) ? std::wstring::npos : end - start);

        if (!path.empty())
        {
            ConfigRead* cfg = new ConfigRead(path.c_str(),
                guid.empty() ? nullptr : guid.c_str());
            bool used = false;
            if (cfg->Init(true))
            {
                used = cfg->Run();
                if (used)
                {
                    if (cfg->AdapterCount() == 0)
                    {
                        // The equalities below are vacuous when the file
                        // holds no adapters (an empty capture, e.g. a
                        // machine whose netkvm adapters are all
                        // DHCP-enabled): there is nothing to restore, and
                        // that must not be reported as a completed
                        // restoration
                        LogReport(S_OK, L"%ws found nothing to restore from %ws",
                                 WFUNCTION, path.c_str());
                    }
                    else if (cfg->RestoredCount() == cfg->AdapterCount() &&
                        cfg->RoutesRestoredCount() == cfg->RoutesTotalCount() &&
                        !cfg->IpConfigFailed())
                    {
                        LogReport(S_OK, L"%ws restored the settings from %ws "
                                 L"(%d of %d adapter(s) matched)", WFUNCTION, path.c_str(),
                                 (int)cfg->RestoredCount(), (int)cfg->AdapterCount());
                    }
                    else
                    {
                        // The tail names what did not make it back: the missing
                        // routes and the IP settings that failed to reapply -
                        // unlike the counts, which only count matched adapters
                        std::wstring failed;
                        if (cfg->RoutesRestoredCount() < cfg->RoutesTotalCount())
                        {
                            failed = L", routes not restored: " + cfg->FailedRoutes();
                        }
                        if (cfg->IpConfigFailed())
                        {
                            failed += L", the IP configuration failed on one or more adapter(s)";
                        }
                        LogReport(S_OK, L"%ws partially restored the settings from %ws "
                                 L"(%d of %d adapter(s) matched, %d of %d route(s)%ws)",
                                 WFUNCTION, path.c_str(),
                                 (int)cfg->RestoredCount(), (int)cfg->AdapterCount(),
                                 (int)cfg->RoutesRestoredCount(), (int)cfg->RoutesTotalCount(),
                                 failed.c_str());
                    }
                }
                else
                {
                    LogReport(S_OK, L"%ws skipped %ws", WFUNCTION, path.c_str());
                }
            }
            else
            {
                LogReport(S_OK, L"%ws cannot open %ws", WFUNCTION, path.c_str());
                // An absent file is a legitimate outcome - there is
                // nothing to restore.  A file that exists but cannot
                // be opened is damage: the settings are there and
                // could not be read back, which must not end the
                // restore as a success.  The presence probe below
                // must itself discriminate: only ERROR_FILE_NOT_FOUND
                // and ERROR_PATH_NOT_FOUND establish that no candidate
                // exists at this path; any other failure of the probe
                // (access denied, a sharing violation, a corrupt
                // directory) means a file is there that could not even
                // be queried - present but unusable, exactly like the
                // open failure above it.  Treating those as absence
                // let an unreadable backup end the restore with a
                // success that restored nothing.
                const DWORD attrs = GetFileAttributesW(path.c_str());
                // Captured immediately after the probe, before any
                // other call can clobber it
                const DWORD probe_err = GetLastError();
                if ((attrs != INVALID_FILE_ATTRIBUTES) ||
                    ((probe_err != ERROR_FILE_NOT_FOUND) &&
                     (probe_err != ERROR_PATH_NOT_FOUND)))
                {
                    present_but_unusable = true;
                }
            }
            delete cfg;
            if (used)
            {
                return S_OK;
            }
        }

        if (end == std::wstring::npos)
        {
            break;
        }
        start = end + 1;
    }

    if (present_but_unusable)
    {
        // A candidate exists but could not be opened, and nothing
        // was restored from any candidate: keep the failure status
        // so the upgrade does not complete green without the
        // settings, with only a log line to show for it (this is
        // the pre-upgrade-backup policy the unopenable-file path
        // had before the candidate chain was introduced)
        LogReport(S_OK, L"%ws a configuration file exists but cannot be "
                 L"opened, and nothing was restored", WFUNCTION);
        return E_FAIL;
    }

    LogReport(S_OK, L"%ws found no usable configuration file, "
             L"nothing to restore", WFUNCTION);
    return S_OK;
}

HRESULT Install(const PCWSTR filename, bool* bReboorNeeded)
{
    DevDriver* dp = new DevDriver(filename);
    if (dp)
    {
        if (dp->Init())
        {
            dp->Install();
            if (bReboorNeeded != NULL)
            {
                *bReboorNeeded = dp->IsRebootNeeded();
            }
        }
        delete dp;
        return S_OK;
    }
    LogReport(S_OK, L"%ws filename = %ws FAILED", WFUNCTION, filename);
    return E_OUTOFMEMORY;
}

HRESULT Uninstall(const PCWSTR filename, bool* bReboorNeeded)
{
    DevDriver* dp = new DevDriver(filename);
    if (dp)
    {
        if (dp->Init(false))
        {
            dp->UnInstall();
            if (bReboorNeeded != NULL)
            {
                *bReboorNeeded = dp->IsRebootNeeded();
            }
        }
        delete dp;
        return S_OK;
    }
    return E_OUTOFMEMORY;
}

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


static HRESULT Save(const PCWSTR filename);
static HRESULT Restore(const PCWSTR filename);
static HRESULT Install(const PCWSTR filename, bool* bReboorNeeded);
static HRESULT Uninstall(const PCWSTR filename, bool* bReboorNeeded, bool bKeepDevices);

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

    hr = Save(pszCustomActionData);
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

/* RHEL-317640: derive the in-place hop verdict for THIS install.
 *
 * Sequenced right after AppSearch (installSequence.wxs), long before
 * RemoveExistingProducts: at this point FindRelatedProducts has set
 * WIX_UPGRADE_DETECTED to the semicolon-delimited list of ProductCodes
 * slated for removal (Windows Installer caps the list at 32 codes),
 * AppSearch has resolved the InPlaceCapable capability marker the
 * related product left behind into VIO_INPLACE_CAPABLE, and every
 * related product is still fully installed - so its feature states
 * are still queryable.
 *
 * The verdict needs all three inputs:
 *   - the marker proves the product being removed KNOWS how to keep
 *     the devices (capability is a product-level property: the marker
 *     component rides the always-installed root feature, so it was
 *     written whatever feature selection built that product);
 *   - WIX_UPGRADE_DETECTED proves a removal is happening at all;
 *   - MsiQueryFeatureState(ProductCode, "FE_network_driver") proving
 *     LOCAL or SOURCE for at least one related product establishes
 *     that the removed product actually INSTALLED the network stack -
 *     the half the old feature-scoped marker used to answer. Only
 *     such a product ever managed the netkvm devices on the way out,
 *     so only such a product's removal may be classified as a hop.
 *
 * Fail-closed by design: any input that cannot be PROVEN - an
 * unreadable property, an MsiQueryFeatureState error (UNKNOWN/
 * INVALIDARG), or simply no related product with the feature
 * installed - leaves VIO_INPLACE_HOP unset, which every consumer
 * evaluates as the field verdict. That is deliberately NOT fatal:
 * unlike ProcessPackages below, whose unreadable inputs force a
 * choice between destroying and keeping devices (it must refuse to
 * guess), this action HAS a safe default - "field" is the long-
 * standing classification of every product to date, gate for gate,
 * and the worst case of an unproven verdict is the restore running
 * as it always did. Every degraded branch below logs which input was
 * missing and why, so an unproven verdict is diagnosable from the
 * upgrade log. The custom action still returns success in those
 * branches: a classification that fails to prove itself must not
 * abort an upgrade that would otherwise classify as a field hop.
 *
 * A feature that reports ADVERTISED or ABSENT is a legitimate
 * answer, not an error: the related product is installed but did not
 * install that feature locally, so it did not manage the network
 * stack and cannot be a hop. Only UNKNOWN (the product is not
 * installed - impossible while FindRelatedProducts just found it,
 * but treated as an error anyway) and INVALIDARG count as failed
 * queries.
 */
UINT __stdcall DeriveInPlaceHop(
    MSIHANDLE hInstall
)
{
    HRESULT hr = S_OK;
    UINT er = ERROR_SUCCESS;
    LPWSTR pwzVioInPlaceCapable = NULL;
    LPWSTR pwzUpgradeDetected = NULL;
    bool bNetworkFeatureInstalled = false;
    bool bQueryFailed = false;

    hr = WcaInitialize(hInstall, "DeriveInPlaceHop");
    ExitOnFailure(hr, "Failed to initialize");

    WcaLog(LOGMSG_STANDARD, "DeriveInPlaceHop Initialized.");

    // Best-effort reads, per the fail-closed contract above: an
    // unreadable property means "cannot prove", never an install
    // failure.
    hr = WcaGetProperty(L"VIO_INPLACE_CAPABLE", &pwzVioInPlaceCapable);
    if (FAILED(hr))
    {
        // Record the error code, then swallow the failure deliberately:
        // an unreadable property means "cannot prove", and the fail-closed
        // contract turns that into the field verdict, never an install
        // failure (WcaInitialize is the one failure that stays fatal -
        // see the LExit epilogue).
        WcaLog(LOGMSG_STANDARD, "Failed to read the VIO_INPLACE_CAPABLE property (0x%x) - cannot prove an in-place hop.", hr);
        hr = S_OK;
        goto LExit;
    }
    hr = WcaGetProperty(L"WIX_UPGRADE_DETECTED", &pwzUpgradeDetected);
    if (FAILED(hr))
    {
        WcaLog(LOGMSG_STANDARD, "Failed to read the WIX_UPGRADE_DETECTED property (0x%x) - cannot prove an in-place hop.", hr);
        hr = S_OK;
        goto LExit;
    }

    if (pwzVioInPlaceCapable == NULL || *pwzVioInPlaceCapable == L'\0')
    {
        WcaLog(LOGMSG_STANDARD, "The removed product left no in-place capability marker - not an in-place hop.");
        goto LExit;
    }
    if (pwzUpgradeDetected == NULL || *pwzUpgradeDetected == L'\0')
    {
        WcaLog(LOGMSG_STANDARD, "No related product is being removed - nothing to derive.");
        goto LExit;
    }

    // WIX_UPGRADE_DETECTED is a semicolon-delimited list of ProductCode
    // GUIDs (FindRelatedProducts caps it at 32 entries; FindRelated-
    // Products composed it, so there is no whitespace to trim). The
    // buffer is owned and writable, so each GUID is isolated in place
    // by replacing its ';' separator with a null terminator, then
    // restored; the loop then continues after the separator.
    for (wchar_t* pwzProduct = pwzUpgradeDetected; *pwzProduct != L'\0'; )
    {
        wchar_t* pwzSeparator = pwzProduct;
        while (*pwzSeparator != L'\0' && *pwzSeparator != L';')
        {
            ++pwzSeparator;
        }
        wchar_t wchSaved = *pwzSeparator;
        *pwzSeparator = L'\0';

        INSTALLSTATE FeatureState = ::MsiQueryFeatureStateW(pwzProduct, L"FE_network_driver");
        WcaLog(LOGMSG_STANDARD, "MsiQueryFeatureState('%ws', 'FE_network_driver') = %d.", pwzProduct, static_cast<int>(FeatureState));

        if (FeatureState == INSTALLSTATE_LOCAL || FeatureState == INSTALLSTATE_SOURCE)
        {
            bNetworkFeatureInstalled = true;
        }
        else if (FeatureState == INSTALLSTATE_UNKNOWN || FeatureState == INSTALLSTATE_INVALIDARG)
        {
            bQueryFailed = true;
        }
        *pwzSeparator = wchSaved;
        pwzProduct = (wchSaved == L'\0') ? pwzSeparator : pwzSeparator + 1;
    }

    if (bQueryFailed)
    {
        WcaLog(LOGMSG_STANDARD, "A feature-state query failed - cannot prove the removed product installed the network driver feature - not an in-place hop.");
        goto LExit;
    }
    if (!bNetworkFeatureInstalled)
    {
        WcaLog(LOGMSG_STANDARD, "No related product installed the network driver feature - not an in-place hop.");
        goto LExit;
    }

    // Every input proven: fold them into the hop verdict, the one
    // property the sequence conditions and ProcessPackages read.
    hr = WcaSetProperty(L"VIO_INPLACE_HOP", L"1");
    if (FAILED(hr))
    {
        // The verdict could not be recorded - the property stays unset,
        // which evaluates as the field verdict downstream.
        WcaLog(LOGMSG_STANDARD, "Failed to set the VIO_INPLACE_HOP property (0x%x) - leaving it unset (field classification).", hr);
        hr = S_OK;
        goto LExit;
    }
    WcaLog(LOGMSG_STANDARD, "The removed product is in-place-capable and installed the network driver feature - classifying as an in-place hop (VIO_INPLACE_HOP = 1).");

LExit:
    // hr is deliberately NOT reset here: the only path arriving with a
    // failed hr is a failed WcaInitialize (via ExitOnFailure), which
    // aborts this action exactly like every other CA in this file -
    // there is no session to log through and no safe default to fall
    // back on. Every degraded branch above converted its own failure
    // to a success before jumping, so the fail-closed contract (hop
    // left unset = the field verdict) and the epilogue agree.
    ReleaseStr(pwzVioInPlaceCapable);
    ReleaseStr(pwzUpgradeDetected);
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
    LPWSTR pwzUpgradingProductCode = NULL;
    LPWSTR pwzVioInPlaceHop = NULL;
    int iFlags = 0;
    int iSequence = 0;
    int cInstallDrivers = 0;
    int cUnInstallDrivers = 0;
    bool bKeepDevices = false;
    bool bInPlaceHop = false;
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

    // Windows Installer sets UPGRADINGPRODUCTCODE in this product's
    // uninstall session when the removal is performed by
    // RemoveExistingProducts on behalf of a major upgrade; the property is
    // absent on a true uninstall (Add/Remove Programs, msiexec /x). During
    // an upgrade this session is the OLD product's - the new session's
    // WIX_UPGRADE_DETECTED is not visible here - and the deferred
    // UninstallDriverPackages cannot read session properties at execution
    // time, so the upgrade-vs-true-uninstall decision has to be captured
    // now, into the CustomActionData the deferred CA will consume. This is
    // a plain session property: on a successful read an empty value means
    // "not being upgraded" (exactly how a WiX condition evaluates it), but
    // a FAILED read is not an empty one - with the decision unreadable this
    // must-succeed action refuses to choose between destroying and keeping
    // the devices instead of guessing.
    hr = WcaGetProperty(L"UPGRADINGPRODUCTCODE", &pwzUpgradingProductCode);
    ExitOnFailure(hr, "failed to read the UPGRADINGPRODUCTCODE property");
    bKeepDevices = (pwzUpgradingProductCode && *pwzUpgradingProductCode != L'\0');
    WcaLog(LOGMSG_STANDARD, "UPGRADINGPRODUCTCODE = '%ws'.", pwzUpgradingProductCode);
    WcaLog(LOGMSG_STANDARD, "Keep devices on uninstall = '%ws'.", bKeepDevices ? L"yes" : L"no");

    // VIO_INPLACE_HOP is set in THIS session by the immediate
    // DeriveInPlaceHop custom action below, sequenced right after
    // AppSearch: AppSearch reads the in-place capability marker (the
    // InPlaceCapable registry value a capable build writes through its
    // always-installed root feature) into VIO_INPLACE_CAPABLE while the
    // related product is still fully installed, and the CA folds that
    // answer together with WIX_UPGRADE_DETECTED (set by FindRelated-
    // Products) AND the related product's own FE_network_driver feature
    // state (MsiQueryFeatureState against every detected ProductCode)
    // into the hop verdict. A set verdict means the product being
    // removed is itself in-place-capable and actually managed the
    // network stack: its uninstall keeps the devices, so if
    // THIS install rolls back, the rollback must keep them as well
    // instead of deleting the devnodes mid-failure (the old product's
    // RollbackUninstall then re-binds the old driver over the
    // still-present devices). The decision has to be captured here,
    // into the install CustomActionData that the deferred actions and
    // their rollback twins consume - a deferred or rollback CA cannot
    // read session properties at execution time. During
    // RemoveExistingProducts this session is the OLD product's, where
    // WIX_UPGRADE_DETECTED stays empty (its upgrade detection cannot
    // see the newer product as removable), so the CA leaves the
    // property empty - harmless, because the old session only builds
    // uninstall data, which this property never gates. As above, a
    // failed read is not an empty one: with the decision unreadable
    // this must-succeed action refuses to arm a rollback path that
    // could destroy exactly the devices it exists to protect.
    hr = WcaGetProperty(L"VIO_INPLACE_HOP", &pwzVioInPlaceHop);
    ExitOnFailure(hr, "failed to read the VIO_INPLACE_HOP property");
    bInPlaceHop = (pwzVioInPlaceHop && *pwzVioInPlaceHop != L'\0');
    WcaLog(LOGMSG_STANDARD, "VIO_INPLACE_HOP = '%ws'.", pwzVioInPlaceHop);
    WcaLog(LOGMSG_STANDARD, "Keep devices on install rollback = '%ws'.", bInPlaceHop ? L"yes" : L"no");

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


            // The install data carries KEEP_DEVICES_ON_UPGRADE only for
            // the rollback twin: RollbackInstall runs UninstallPackages
            // with this data when the install rolls back, and an upgrade
            // from an in-place-capable product must not delete the
            // devices mid-failure - the old product's RollbackUninstall
            // re-binds the old driver over the still-present devnodes,
            // leaving the machine on the old version with every
            // per-connection setting intact. InstallDriverPackages shares
            // this data but ignores the bit: the install path re-binds
            // present devices in place, and there is nothing to keep.
            // Fresh installs and upgrades from old, device-churning
            // products keep today's rollback behavior (VIO_INPLACE_HOP
            // empty, the bit clear).
            int iInstallFlags = iFlags;
            if (bInPlaceHop)
            {
                iInstallFlags |= KEEP_DEVICES_ON_UPGRADE;
            }

            hr = WcaWriteIntegerToCaData(iInstallFlags, &pwzInstallCustomActionData);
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

            // An upgrade-driven removal keeps the devices and the driver
            // store package (DevDriver::UnInstall when the source INF is
            // still present, the CA-level keep line in Uninstall below
            // when it is already gone - the ordinary REP ordering); the
            // decision rides the same per-package flags as
            // REBOOT_AFTER_UNINSTALL. Clear on a
            // true uninstall, so today's removal behavior is unchanged.
            int iUninstallFlags = iFlags;
            if (bKeepDevices)
            {
                iUninstallFlags |= KEEP_DEVICES_ON_UPGRADE;
            }

            hr = WcaWriteIntegerToCaData(iUninstallFlags, &pwzUnInstallCustomActionData);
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
    ReleaseStr(pwzUpgradingProductCode);
    ReleaseStr(pwzVioInPlaceHop);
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

        // KEEP_DEVICES_ON_UPGRADE is set by ProcessPackages for an
        // upgrade-driven removal (the uninstall data, from
        // UPGRADINGPRODUCTCODE) and, when the removed product is itself
        // in-place-capable AND installed its network driver feature
        // (VIO_INPLACE_HOP, the DeriveInPlaceHop verdict), in the
        // install data that RollbackInstall
        // consumes on a rolled-back install (from VIO_INPLACE_HOP); it
        // is clear on a true uninstall, on a rolled-back fresh install
        // and on a rolled-back upgrade from an old, churning product.
        bool bKeepDevices = (iFlags & KEEP_DEVICES_ON_UPGRADE) != 0;
        WcaLog(LOGMSG_STANDARD, "Uninstall of '%ws' flag %d.", pwzData, iFlags);

        hr = Uninstall(pwzData, &bRebootNeeded, bKeepDevices);
        if (FAILED(hr))
        {
            WcaLog(LOGMSG_STANDARD, "failed to execute Uninstall command (with error 0x%x): %ws, continuing anyway", hr, pwzData);
            hr = S_OK;
        }
        if ((iFlags & REBOOT_AFTER_UNINSTALL) && !bKeepDevices)
        {
            // REBOOT_AFTER_UNINSTALL is authored for the in-use storage and
            // RNG drivers whose removal needs a reboot to complete; an
            // upgrade-driven removal removes nothing, so the bit's
            // rationale vanishes and honoring it would ask for a reboot -
            // and misattribute a later one - for work that was skipped.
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

HRESULT Save(const PCWSTR filename)
{
    LogReport(S_OK, L"%ws filename = %ws", WFUNCTION, filename);
    ConfigWrite* cfg = new ConfigWrite(filename);
    if (!cfg->Init(false)) {
        delete cfg;
        LogReport(S_OK, L"cfg Init failed");
        return E_FAIL;
    }
    if (!cfg->Run())
    {
        LogReport(S_OK, L"%ws configuration capture failed", WFUNCTION);
    }
    delete cfg;
    return S_OK;
}

HRESULT Restore(const PCWSTR filename)
{
    ConfigRead* cfg = new ConfigRead(filename);
    if (!cfg->Init(true)) {
        delete cfg;
        return S_OK;  // best effort — missing file is not an error
    }
    if (cfg->Run())
    {
        if (cfg->RestoredCount() == cfg->AdapterCount() &&
            cfg->RoutesRestoredCount() == cfg->RoutesTotalCount() &&
            !cfg->IpConfigFailed())
        {
            LogReport(S_OK, L"%ws restored the settings from %ws "
                     L"(%d of %d adapter(s) matched)", WFUNCTION, filename,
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
                     WFUNCTION, filename,
                     (int)cfg->RestoredCount(), (int)cfg->AdapterCount(),
                     (int)cfg->RoutesRestoredCount(), (int)cfg->RoutesTotalCount(),
                     failed.c_str());
        }
    }
    else
    {
        LogReport(S_OK, L"%ws cannot use %ws", WFUNCTION, filename);
    }
    delete cfg;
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
                // OR-accumulate: InstallPackages runs this helper once
                // per package, and the reboot requirement belongs to the
                // whole pass - a later reboot-free package must not
                // clear a request an earlier one raised (the per-model
                // loop inside UpdateDriver accumulates the same way,
                // per the newdev.h Remarks about several updates).
                *bReboorNeeded |= dp->IsRebootNeeded();
            }
        }
        delete dp;
        return S_OK;
    }
    LogReport(S_OK, L"%ws filename = %ws FAILED", WFUNCTION, filename);
    return E_OUTOFMEMORY;
}

HRESULT Uninstall(const PCWSTR filename, bool* bReboorNeeded, bool bKeepDevices)
{
    DevDriver* dp = new DevDriver(filename);
    if (dp)
    {
        // A keep operation removes nothing, so it must not consume the
        // component registry record either: DevProps::Init(false)'s
        // fallback - which runs when the source INF is gone - seeds the
        // object from that record and DELETES it, and a retained
        // package whose record was consumed is unreachable to a later
        // uninstall without the source INF. bConsumeRecord = false
        // limits the keep path to the live INF.
        //
        // The ORDINARY keep arrives with the INF gone: during
        // RemoveExistingProducts this session's RemoveFiles has already
        // deleted the product's own INF files before the deferred
        // uninstall CA runs, so the pre-fix code reached DevDriver's
        // keep branch only through the record-consuming fallback (the
        // r27 logs show the retention line printed with the DriverStore
        // path the record seeded). With the fallback disabled, Init
        // fails, this package is left exactly as it was, and the record
        // survives for the later uninstall that needs it - and the
        // keep-decision line below carries the decision out loud, in
        // the same words DevDriver::UnInstall uses, so the
        // field-observable evidence of the keep never depended on
        // which path reached the decision. DevDriver's branch stays for
        // the INF-present orderings (a re-sequenced RemoveFiles in this
        // session's own table, or a keep driven by a route that leaves
        // the files in place - the RESCHEDULING OF REP ITSELF does not
        // matter, because this session's authored table always runs
        // RemoveFiles at 3500 before the deferred CA).
        if (dp->Init(false, !bKeepDevices))
        {
            dp->UnInstall(bKeepDevices);
            if (bReboorNeeded != NULL)
            {
                // OR-accumulate across the per-package loop, like the
                // install side: a later reboot-free package (or a keep
                // package, whose uninstall removed nothing and whose
                // IsRebootNeeded stays false) must not clear a request
                // an earlier one raised.
                *bReboorNeeded |= dp->IsRebootNeeded();
            }
        }
        else if (bKeepDevices)
        {
            LogReport(S_OK, L"%ws upgrade-driven removal: keeping the devices and the driver store package for %ws (the source INF is already gone - nothing to look up, nothing to remove) and the component record that locates it survives for the later uninstall", WFUNCTION, filename);
        }
        delete dp;
        return S_OK;
    }
    return E_OUTOFMEMORY;
}

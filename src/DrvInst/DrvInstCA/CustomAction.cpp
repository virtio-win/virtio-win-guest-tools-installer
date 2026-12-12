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
#include "DevProps.h"


LPCWSTR vcsInstallDriverQuery =
L"SELECT `DriverInstallTable`.`Component`, `DriverInstallTable`.`FileName`, `DriverInstallTable`.`Directory`, `DriverInstallTable`.`Flags`, `DriverInstallTable`.`Sequence` FROM `DriverInstallTable` ORDER BY `Sequence`";
enum eInstallDriverQuery { feqComponent = 1, feqFileName, feqDirectory, feqFlags, feqSequence };

// The same driver rows ProcessPackages schedules, joined with the
// standard FeatureComponents table to ask one question per row: which
// FEATURE carries this component's driver.  The derivation custom
// action turns the answer into per-feature ownership proofs against
// the removed product(s) (see DeriveInPlaceHop); ProcessPackages turns
// the proven features back into per-component keep decisions through
// the same join.  MSI SQL resolves the underscore names of the
// FeatureComponents columns (Feature_, Component_) exactly as the
// table defines them.
LPCWSTR vcsDriverFeatureOwnershipQuery =
L"SELECT `DriverInstallTable`.`Component`, `FeatureComponents`.`Feature_` FROM `DriverInstallTable`, `FeatureComponents` WHERE `DriverInstallTable`.`Component` = `FeatureComponents`.`Component_`";
enum eDriverFeatureOwnershipQuery { feqOwnerComponent = 1, feqOwnerFeature };

const UINT COST_DRIVER_EXCEPTION = 200000;

// The one feature the hop verdict is nested on (DeriveInPlaceHop):
// the network driver feature that managed the devices the hook pair
// exists to protect.  Hardcoded like the derivation's other two
// inputs - it is cross-referenced against the built feature table by
// the test-suite guards on every packaging.
const wchar_t* FEATURE_NETWORK_DRIVER = L"FE_network_driver";

// One feature's ownership verdict, accumulated across every ProductCode
// in WIX_UPGRADE_DETECTED: bInstalled means at least one related
// product answered LOCAL or SOURCE (it verifiably carried the feature
// locally); bQueryFailed means at least one query on this feature
// answered UNKNOWN or INVALIDARG (the state is unprovable).  ADVERTISED
// and ABSENT fold into neither - a related product that does not carry
// the feature locally is a legitimate 'no', never an error.
struct FeatureOwnership
{
    bool bInstalled;
    bool bQueryFailed;
    FeatureOwnership() : bInstalled(false), bQueryFailed(false) {}
};

// One MsiQueryFeatureState call for one (related product, feature)
// pair, logged, and folded into the feature's accumulated ownership
// verdict.  Idempotent per pair: the network feature is probed
// unconditionally per product AND appears in the driver-join pairs
// once per network driver component, so the pair set guards against
// re-querying and re-logging the same pair (the '|' key separator is
// inside the GUID/identifier worlds - ProductCode GUIDs and feature
// identifiers cannot contain it).
static void QueryFeatureOwnership(
    const wchar_t* pwzProduct,
    const wchar_t* pwzFeature,
    std::map<std::wstring, FeatureOwnership>& featureVerdicts,
    std::set<std::wstring>& queriedPairs)
{
    std::wstring pairKey(pwzProduct);
    pairKey += L'|';
    pairKey += pwzFeature;
    if (queriedPairs.count(pairKey) != 0)
    {
        return;
    }
    queriedPairs.insert(pairKey);

    INSTALLSTATE FeatureState = ::MsiQueryFeatureStateW(pwzProduct, pwzFeature);
    WcaLog(LOGMSG_STANDARD, "MsiQueryFeatureState('%ws', '%ws') = %d.", pwzProduct, pwzFeature, static_cast<int>(FeatureState));

    FeatureOwnership& verdict = featureVerdicts[pwzFeature];
    if (FeatureState == INSTALLSTATE_LOCAL || FeatureState == INSTALLSTATE_SOURCE)
    {
        verdict.bInstalled = true;
    }
    else if (FeatureState == INSTALLSTATE_UNKNOWN || FeatureState == INSTALLSTATE_INVALIDARG)
    {
        verdict.bQueryFailed = true;
    }
}


static HRESULT Install(const PCWSTR filename, bool* bReboorNeeded);
static HRESULT Uninstall(const PCWSTR filename, bool* bReboorNeeded, bool bKeepDevices);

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
 *
 * PER-FEATURE ownership (the same derivation, extended): the network
 * verdict above classifies the HOP as a whole, but the rollback keep
 * that rides the hop is PER COMPONENT - applying one product-global
 * keep bit to every driver row would keep, on a rolled-back upgrade,
 * the packages of features the removed product never installed (a
 * product installed with Storage deselected churns nothing for
 * viostor; keeping the new product's staged viostor on rollback
 * would orphan a package nobody owns), while the old product's own
 * rollback re-binds only what it owned anyway.  So this action also
 * walks the DRIVER rows the new product installs
 * (vcsDriverFeatureOwnershipQuery: DriverInstallTable joined with
 * FeatureComponents) and asks, for every FEATURE that carries a
 * driver, the same MsiQueryFeatureState question it asks for the
 * network feature.  The proofs fold feature-wise across the related
 * products exactly like the network probe (>=1 LOCAL/SOURCE proves
 * ownership; any UNKNOWN/INVALIDARG on that feature makes it
 * unprovable - fail-closed PER FEATURE: one feature's unprovability
 * never condemns another's), and the proven set is published as
 * VIO_INPLACE_KEEP_FEATURES (semicolon-separated feature names -
 * MSI identifiers cannot contain ';' - and unwritten when nothing
 * proved).  ProcessPackages reads it and applies the keep bit per
 * driver row: a row is kept on install rollback iff the hop gate is
 * set AND one of the row's features was proven owned.  The hop
 * signal and every consumer it had before are unchanged; this only
 * refines the per-row data the gate feeds.
 *
 * The publication ORDER carries a refusal: VIO_INPLACE_KEEP_FEATURES
 * is written BEFORE VIO_INPLACE_HOP, and a failed keep-property
 * write refuses the hop outright.  Publishing a hop whose rollback
 * twin would find no keep data would suppress the save/restore pair
 * while arming nothing on the rollback - the worst degraded corner;
 * this order degrades to the safe one instead (keep data published
 * with the hop unset only means the field machinery runs over kept
 * devices - a harmless overlap: the capture snapshots settings that
 * are still live, and the idempotent restore re-applies them onto
 * the devices that never left).  A failed join walk is refused the
 * same way: a verdict its own data cannot support is not published
 * - the branch logs and leaves both properties unset, the field
 * classification, exactly like every other unprovable input.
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
    // Every object with live state for the per-feature half of the
    // derivation lives at the top of the function: the many degraded
    // branches below jump to LExit, and no jump may cross a live
    // initialization of a variable still in scope at the label.
    std::vector<std::pair<std::wstring, std::wstring>> driverFeaturePairs;
    std::map<std::wstring, FeatureOwnership> featureVerdicts;
    std::set<std::wstring> queriedPairs;
    std::wstring keepFeatures;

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
    //
    // Per related product, TWO probes run through the same folding
    // helper: the network feature's OWN probe first (unconditional -
    // the hop verdict is nested on it even in a product that carries
    // no driver rows), then every feature that carries one of the
    // driver components this product installs (the pairs collected
    // below).  The helper logs each unique (product, feature) query
    // once - including the network probe, in the exact line shape
    // the log has always carried - so the upgrade log names every
    // input the verdict was built from.
    // The driver-row/feature pairs this package installs, collected
    // once from the database and then probed per related product.  A
    // failed walk below refuses the whole verdict (the degraded exits
    // jump to LExit with the failure converted per the contract).
    if (S_OK == WcaTableExists(L"DriverInstallTable"))
    {
        PMSIHANDLE hOwnershipView = NULL;
        PMSIHANDLE hOwnershipRec = NULL;
        hr = WcaOpenExecuteView(vcsDriverFeatureOwnershipQuery, &hOwnershipView);
        if (FAILED(hr))
        {
            // The per-feature half of the verdict is unprovable
            // wholesale: the pairs that feed it cannot be enumerated.
            // Refused like every other unprovable input - logged, the
            // branch converts its failure, and the field classification
            // stands (neither property is ever written).
            WcaLog(LOGMSG_STANDARD, "Failed to enumerate the driver feature rows (0x%x) - cannot prove per-feature ownership for the rollback keep - not an in-place hop.", hr);
            hr = S_OK;
            goto LExit;
        }
        while (S_OK == (hr = WcaFetchRecord(hOwnershipView, &hOwnershipRec)))
        {
            LPWSTR pwzOwnerComponent = NULL;
            LPWSTR pwzOwnerFeature = NULL;
            hr = WcaGetRecordFormattedString(hOwnershipRec, feqOwnerComponent, &pwzOwnerComponent);
            if (FAILED(hr))
            {
                WcaLog(LOGMSG_STANDARD, "Failed to read a driver feature row's component (0x%x) - cannot prove per-feature ownership for the rollback keep - not an in-place hop.", hr);
                ReleaseStr(pwzOwnerComponent);
                hr = S_OK;
                goto LExit;
            }
            hr = WcaGetRecordFormattedString(hOwnershipRec, feqOwnerFeature, &pwzOwnerFeature);
            if (FAILED(hr))
            {
                WcaLog(LOGMSG_STANDARD, "Failed to read a driver feature row's feature (0x%x) - cannot prove per-feature ownership for the rollback keep - not an in-place hop.", hr);
                ReleaseStr(pwzOwnerComponent);
                ReleaseStr(pwzOwnerFeature);
                hr = S_OK;
                goto LExit;
            }
            driverFeaturePairs.push_back(std::make_pair(std::wstring(pwzOwnerComponent), std::wstring(pwzOwnerFeature)));
            ReleaseStr(pwzOwnerComponent);
            ReleaseStr(pwzOwnerFeature);
        }
        if (E_NOMOREITEMS != hr)
        {
            WcaLog(LOGMSG_STANDARD, "The driver feature row walk ended in an error (0x%x) - cannot prove per-feature ownership for the rollback keep - not an in-place hop.", hr);
            hr = S_OK;
            goto LExit;
        }
        hr = S_OK;
    }

    for (wchar_t* pwzProduct = pwzUpgradeDetected; *pwzProduct != L'\0'; )
    {
        wchar_t* pwzSeparator = pwzProduct;
        while (*pwzSeparator != L'\0' && *pwzSeparator != L';')
        {
            ++pwzSeparator;
        }
        wchar_t wchSaved = *pwzSeparator;
        *pwzSeparator = L'\0';

        QueryFeatureOwnership(pwzProduct, FEATURE_NETWORK_DRIVER, featureVerdicts, queriedPairs);
        for (const auto& driverFeaturePair : driverFeaturePairs)
        {
            QueryFeatureOwnership(pwzProduct, driverFeaturePair.second.c_str(), featureVerdicts, queriedPairs);
        }

        *pwzSeparator = wchSaved;
        pwzProduct = (wchSaved == L'\0') ? pwzSeparator : pwzSeparator + 1;
    }

    // Fold the network feature's accumulated answers into the verdict
    // locals the hop gates below read - the same inputs, the same
    // classification the derivation always had.  (The network feature
    // was probed unconditionally per product, so the entry exists.)
    bNetworkFeatureInstalled = featureVerdicts[FEATURE_NETWORK_DRIVER].bInstalled;
    bQueryFailed = featureVerdicts[FEATURE_NETWORK_DRIVER].bQueryFailed;

    // Name each non-network feature's verdict for the log: the
    // per-component rollback data must be as diagnosable as the hop
    // itself, and one line per feature carries every fold (the
    // network feature is deliberately skipped - its story is told by
    // the hop lines above and below, and its probes already printed).
    for (const auto& featureVerdict : featureVerdicts)
    {
        if (featureVerdict.first == FEATURE_NETWORK_DRIVER)
        {
            continue;
        }
        if (featureVerdict.second.bQueryFailed)
        {
            WcaLog(LOGMSG_STANDARD, "A feature-state query failed for feature '%ws' - cannot prove the removed product(s) installed it - its driver components are NOT kept on an install rollback (fail-closed).", featureVerdict.first.c_str());
        }
        else if (featureVerdict.second.bInstalled)
        {
            WcaLog(LOGMSG_STANDARD, "A related product installed feature '%ws' - its driver components stay kept on an install rollback.", featureVerdict.first.c_str());
        }
        else
        {
            WcaLog(LOGMSG_STANDARD, "No related product installed feature '%ws' - its driver components are not kept on an install rollback (field rollback).", featureVerdict.first.c_str());
        }
    }

    // Publish the proven-ownership set BEFORE the hop, per the
    // publication-order refusal in the header comment: the keep data
    // is the hop's own premise on the rollback path, so it is written
    // first and a failed write refuses the hop outright.
    for (const auto& featureVerdict : featureVerdicts)
    {
        if (featureVerdict.second.bInstalled && !featureVerdict.second.bQueryFailed)
        {
            if (!keepFeatures.empty())
            {
                keepFeatures += L';';
            }
            keepFeatures += featureVerdict.first;
        }
    }
    if (!keepFeatures.empty())
    {
        WcaLog(LOGMSG_STANDARD, "Install-rollback keep features = '%ws'.", keepFeatures.c_str());
        hr = WcaSetProperty(L"VIO_INPLACE_KEEP_FEATURES", keepFeatures.c_str());
        if (FAILED(hr))
        {
            WcaLog(LOGMSG_STANDARD, "Failed to set the VIO_INPLACE_KEEP_FEATURES property (0x%x) - the per-component keep data cannot be published, so the hop verdict is refused (field classification).", hr);
            hr = S_OK;
            goto LExit;
        }
    }
    else
    {
        // Nothing proved anywhere.  The invariant worth stating: the
        // network feature is itself a member of this set whenever its
        // own verdict is proven, so an empty set here implies the
        // network verdict failed its gate too - the hop gates below
        // refuse, and the world settles as the pure field
        // classification with neither property written.
        WcaLog(LOGMSG_STANDARD, "Install-rollback keep features = none.");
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
    LPWSTR pwzKeepFeatures = NULL;
    int iFlags = 0;
    int iSequence = 0;
    int cInstallDrivers = 0;
    int cUnInstallDrivers = 0;
    bool bKeepDevices = false;
    bool bInPlaceHop = false;
    INSTALLSTATE isInstalled;
    INSTALLSTATE isAction;
    // The per-component rollback-keep state, declared at the top for
    // the same reason as DeriveInPlaceHop's locals: the early exits
    // above and below jump to LExit across this function's whole span.
    std::set<std::wstring> keepFeatureSet;
    std::set<std::wstring> keptComponents;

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
    // still-present devices). The GATE must be captured here, into the
    // install CustomActionData that the deferred actions and their
    // rollback twins consume - a deferred or rollback CA cannot read
    // session properties at execution time. During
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
    WcaLog(LOGMSG_STANDARD, "Keep devices on install rollback (the hop gate) = '%ws'.", bInPlaceHop ? L"yes" : L"no");

    // The PER-COMPONENT refinement of that gate: DeriveInPlaceHop
    // publishes VIO_INPLACE_KEEP_FEATURES - the features whose local
    // install by a related product MsiQueryFeatureState could PROVE -
    // alongside the hop it derives (and refuses the hop when the keep
    // data cannot be published, so this pair is read here as a unit:
    // gate set, list proven-aligned; gate empty, list empty).  The
    // product-global keep the hop bit used to carry alone would keep,
    // on a rolled-back upgrade, the driver packages of features the
    // removed product never installed - orphaning store packages
    // nobody owns while the old product's rollback re-binds only what
    // it owned.  Here, the proven features are mapped back onto the
    // DRIVER rows through the same DriverInstallTable/FeatureComponents
    // join the derivation walked: a driver row is kept on install
    // rollback only when its component rides a feature the old
    // product verifiably carried.  Unprovable in either direction is
    // fail-closed: the refusal to guess is this action's standing
    // posture (same as the gate read above, and for the same reason -
    // an unreadable keep map must not quietly degrade every row into
    // the field removal it exists to prevent).  In the OLD product's
    // RemoveExistingProducts session the derivation never runs (empty
    // list) and the mapping is skipped wholesale, exactly as the gate
    // read leaves nothing to gate.
    hr = WcaGetProperty(L"VIO_INPLACE_KEEP_FEATURES", &pwzKeepFeatures);
    ExitOnFailure(hr, "failed to read the VIO_INPLACE_KEEP_FEATURES property");
    WcaLog(LOGMSG_STANDARD, "VIO_INPLACE_KEEP_FEATURES = '%ws'.", pwzKeepFeatures);

    if (pwzKeepFeatures && *pwzKeepFeatures != L'\0')
    {
        // Semicolon-delimited MSI feature identifiers - the characters
        // cannot appear inside an identifier, so the split is
        // unambiguous by construction.
        const wchar_t* pwzCursor = pwzKeepFeatures;
        while (*pwzCursor != L'\0')
        {
            const wchar_t* pwzSeparator = pwzCursor;
            while (*pwzSeparator != L'\0' && *pwzSeparator != L';')
            {
                ++pwzSeparator;
            }
            keepFeatureSet.insert(std::wstring(pwzCursor, pwzSeparator - pwzCursor));
            pwzCursor = (*pwzSeparator == L'\0') ? pwzSeparator : pwzSeparator + 1;
        }
    }

    if (!keepFeatureSet.empty())
    {
        PMSIHANDLE hOwnershipView = NULL;
        PMSIHANDLE hOwnershipRec = NULL;
        hr = WcaOpenExecuteView(vcsDriverFeatureOwnershipQuery, &hOwnershipView);
        ExitOnFailure(hr, "failed to open the driver feature ownership view");
        while (S_OK == (hr = WcaFetchRecord(hOwnershipView, &hOwnershipRec)))
        {
            LPWSTR pwzOwnerComponent = NULL;
            LPWSTR pwzOwnerFeature = NULL;
            hr = WcaGetRecordFormattedString(hOwnershipRec, feqOwnerComponent, &pwzOwnerComponent);
            if (FAILED(hr))
            {
                ExitOnFailure(hr, "failed to read the driver feature row's component");
            }
            hr = WcaGetRecordFormattedString(hOwnershipRec, feqOwnerFeature, &pwzOwnerFeature);
            if (FAILED(hr))
            {
                ReleaseStr(pwzOwnerComponent);
                ExitOnFailure(hr, "failed to read the driver feature row's feature");
            }
            if (keepFeatureSet.count(std::wstring(pwzOwnerFeature)) != 0)
            {
                keptComponents.insert(std::wstring(pwzOwnerComponent));
            }
            ReleaseStr(pwzOwnerComponent);
            ReleaseStr(pwzOwnerFeature);
        }
        if (E_NOMOREITEMS != hr)
        {
            ExitOnFailure(hr, "failed while walking the driver feature ownership rows");
        }
        hr = S_OK;
    }
    WcaLog(LOGMSG_STANDARD, "Mapped %d driver component(s) onto the proven rollback-keep feature set.", (int)keptComponents.size());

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
            // per-connection setting intact.  The bit is PER COMPONENT:
            // it is set only when the hop gate is armed AND this row's
            // component rides a feature the derivation PROVED the old
            // product carried (the keptComponents map built above) - a
            // row the old product's own rollback would never re-bind is
            // rolled back the field way instead, so its staged package
            // and devices do not survive as un-owned leftovers.
            // InstallDriverPackages shares this data but ignores the
            // bit: the install path re-binds present devices in place,
            // and there is nothing to keep. Fresh installs and upgrades
            // from old, device-churning products keep today's rollback
            // behavior (gate empty, every bit clear).
            bool bRollbackKeepComponent = bInPlaceHop &&
                (keptComponents.count(std::wstring(pwzComponent)) != 0);
            int iInstallFlags = iFlags;
            if (bRollbackKeepComponent)
            {
                iInstallFlags |= KEEP_DEVICES_ON_UPGRADE;
            }
            WcaLog(LOGMSG_STANDARD, "Keep devices on install rollback for '%ws' = '%ws'.", pwzComponent, bRollbackKeepComponent ? L"yes" : L"no");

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
    ReleaseStr(pwzKeepFeatures);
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

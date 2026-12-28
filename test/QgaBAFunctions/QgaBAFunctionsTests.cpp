#include <windows.h>
#include <msi.h>
#include <unknwn.h>
#include <BootstrapperApplicationTypes.h>
#include <BAFunctions.h>
#include <cstdio>
#include <cstring>

HRESULT WINAPI QgaBAFunctionsProc(BA_FUNCTIONS_MESSAGE, const LPVOID, LPVOID, LPVOID);

int main()
{
    const LPCWSTR packages[] = {L"qemu_ga_x64.msi", L"qemu_ga_x86.msi",
        L"virtio_win_gt_x64.msi", L"spice_vdagent_x64.msi", L"qemu-ga-x64.msi", nullptr};
    const BOOTSTRAPPER_ACTION_STATE actions[] = {BOOTSTRAPPER_ACTION_STATE_INSTALL,
        BOOTSTRAPPER_ACTION_STATE_MINOR_UPGRADE, BOOTSTRAPPER_ACTION_STATE_REPAIR,
        BOOTSTRAPPER_ACTION_STATE_MODIFY, BOOTSTRAPPER_ACTION_STATE_UNINSTALL,
        BOOTSTRAPPER_ACTION_STATE_NONE};
    const BOOL flags[] = {FALSE, TRUE};
    unsigned cases = 0;
    for (unsigned package = 0; package < ARRAYSIZE(packages); ++package)
    for (const auto action : actions)
    for (const BOOL execute : flags)
    for (const BOOL cancel : flags)
    {
        BA_ONPLANMSIPACKAGE_ARGS args = {};
        args.wzPackageId = packages[package];
        args.fExecute = execute;
        args.action = action;
        BA_ONPLANMSIPACKAGE_RESULTS results = {};
        results.fCancel = cancel;
        results.fileVersioning = BOOTSTRAPPER_MSI_FILE_VERSIONING_MISSING_OR_OLDER;
        results.actionMsiProperty = BURN_MSI_PROPERTY_INSTALL;
        results.uiLevel = INSTALLUILEVEL_FULL;
        results.fDisableExternalUiHandler = TRUE;
        auto expected = results;
        if (package < 2 && execute && !cancel && action == BOOTSTRAPPER_ACTION_STATE_INSTALL)
        {
            expected.fileVersioning = BOOTSTRAPPER_MSI_FILE_VERSIONING_ALL;
        }
        if (S_OK != QgaBAFunctionsProc(BA_FUNCTIONS_MESSAGE_ONPLANMSIPACKAGE,
            &args, &results, nullptr) || 0 != std::memcmp(&results, &expected, sizeof(results)))
        {
            std::fprintf(stderr, "FAIL package=%u action=%u execute=%d cancel=%d\n",
                package, static_cast<unsigned>(action), execute, cancel);
            return 1;
        }
        ++cases;
    }
    BA_FUNCTIONS_ONTHEMELOADED_ARGS themeArgs = {};
    themeArgs.cbSize = sizeof(themeArgs);
    BA_FUNCTIONS_ONTHEMELOADED_RESULTS themeResults = {};
    themeResults.cbSize = sizeof(themeResults);
    const auto expectedThemeResults = themeResults;
    if (S_OK != QgaBAFunctionsProc(BA_FUNCTIONS_MESSAGE_ONTHEMELOADED,
        &themeArgs, &themeResults, nullptr) ||
        0 != std::memcmp(&themeResults, &expectedThemeResults, sizeof(themeResults)))
    {
        std::fprintf(stderr, "FAIL theme-loaded notification must succeed without changing results\n");
        return 1;
    }
    BA_ONPLANMSIPACKAGE_ARGS args = {};
    BA_ONPLANMSIPACKAGE_RESULTS results = {};
    if (E_INVALIDARG != QgaBAFunctionsProc(BA_FUNCTIONS_MESSAGE_ONPLANMSIPACKAGE,
        nullptr, &results, nullptr) ||
        E_INVALIDARG != QgaBAFunctionsProc(BA_FUNCTIONS_MESSAGE_ONPLANMSIPACKAGE,
        &args, nullptr, nullptr) ||
        S_OK != QgaBAFunctionsProc(BA_FUNCTIONS_MESSAGE_ONPLANBEGIN,
        nullptr, nullptr, nullptr))
    {
        std::fprintf(stderr, "FAIL invalid/unhandled message contract\n");
        return 1;
    }
    std::printf("PASS: %u package/action/rollback/cancellation cases and 4 message-contract checks\n", cases);
    return 0;
}

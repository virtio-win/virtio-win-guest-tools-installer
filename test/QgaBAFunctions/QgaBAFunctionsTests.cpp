#include <windows.h>
#include <msi.h>
#include <unknwn.h>
#include <BootstrapperApplicationTypes.h>
#include <BAFunctions.h>
#include <cstdio>
#include <cstring>

HRESULT WINAPI QgaBAFunctionsProc(BA_FUNCTIONS_MESSAGE, const LPVOID, LPVOID, LPVOID);
extern "C" HRESULT WINAPI BAFunctionsCreate(
    const BA_FUNCTIONS_CREATE_ARGS*, BA_FUNCTIONS_CREATE_RESULTS*);
extern "C" void WINAPI BAFunctionsDestroy(
    const BA_FUNCTIONS_DESTROY_ARGS*, BA_FUNCTIONS_DESTROY_RESULTS*);

static bool TestCreationContext()
{
    // Opaque identities only: creation must pass these through without calling
    // engine methods. The notifications below do not use the engine either.
    int engineTokens[2] = {};
    IBootstrapperEngine* engines[] = {
        reinterpret_cast<IBootstrapperEngine*>(&engineTokens[0]),
        reinterpret_cast<IBootstrapperEngine*>(&engineTokens[0]),
        reinterpret_cast<IBootstrapperEngine*>(&engineTokens[1])};
    BA_FUNCTIONS_CREATE_ARGS args = {};
    args.cbSize = sizeof(args);
    BA_FUNCTIONS_CREATE_RESULTS created[ARRAYSIZE(engines)] = {};
    for (unsigned i = 0; i < ARRAYSIZE(engines); ++i)
    {
        args.pEngine = engines[i];
        created[i].cbSize = sizeof(created[i]);
        if (S_OK != BAFunctionsCreate(&args, &created[i]) ||
            created[i].pfnBAFunctionsProc != QgaBAFunctionsProc ||
            created[i].pvBAFunctionsProcContext != engines[i])
        {
            std::fprintf(stderr, "FAIL creation %u must return its own engine context\n", i);
            return false;
        }
    }

    BA_FUNCTIONS_DESTROY_ARGS destroyArgs = {};
    destroyArgs.cbSize = sizeof(destroyArgs);
    BA_FUNCTIONS_DESTROY_RESULTS destroyResults = {};
    destroyResults.cbSize = sizeof(destroyResults);
    const auto expectedDestroyResults = destroyResults;
    BAFunctionsDestroy(&destroyArgs, &destroyResults);
    BAFunctionsDestroy(&destroyArgs, &destroyResults);
    if (0 != std::memcmp(&destroyResults, &expectedDestroyResults, sizeof(destroyResults)))
    {
        std::fprintf(stderr, "FAIL destruction must not change host decisions\n");
        return false;
    }
    for (unsigned i = 0; i < ARRAYSIZE(engines); ++i)
    {
        if (created[i].pvBAFunctionsProcContext != engines[i] ||
            S_OK != created[i].pfnBAFunctionsProc(BA_FUNCTIONS_MESSAGE_ONPLANBEGIN,
                nullptr, nullptr, created[i].pvBAFunctionsProcContext))
        {
            std::fprintf(stderr, "FAIL returned callback/context pair %u\n", i);
            return false;
        }
    }
    BA_FUNCTIONS_CREATE_RESULTS recreated = {};
    recreated.cbSize = sizeof(recreated);
    if (S_OK != BAFunctionsCreate(&args, &recreated) ||
        recreated.pfnBAFunctionsProc != QgaBAFunctionsProc ||
        recreated.pvBAFunctionsProcContext != args.pEngine)
    {
        std::fprintf(stderr, "FAIL creation after destruction\n");
        return false;
    }
    return true;
}

static bool TestInvalidCreationArguments()
{
    int engineToken = 0;
    BA_FUNCTIONS_CREATE_ARGS args = {};
    args.cbSize = sizeof(args);
    args.pEngine = reinterpret_cast<IBootstrapperEngine*>(&engineToken);
    for (unsigned invalid = 0; invalid < 5; ++invalid)
    {
        auto invalidArgs = args;
        BA_FUNCTIONS_CREATE_RESULTS results = {};
        results.cbSize = sizeof(results);
        if (invalid == 2) { invalidArgs.cbSize = sizeof(invalidArgs) - 1; }
        if (invalid == 3) { results.cbSize = sizeof(results) - 1; }
        if (invalid == 4) { invalidArgs.pEngine = nullptr; }
        const auto expected = results;
        if (E_INVALIDARG != BAFunctionsCreate(invalid == 0 ? nullptr : &invalidArgs,
                invalid == 1 ? nullptr : &results) ||
            0 != std::memcmp(&results, &expected, sizeof(results)))
        {
            std::fprintf(stderr, "FAIL invalid creation argument case %u\n", invalid);
            return false;
        }
    }
    return true;
}

int main()
{
    if (!TestInvalidCreationArguments() || !TestCreationContext())
    {
        return 1;
    }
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
    std::printf("PASS: creation context, repeated creation/destruction and 5 invalid-creation cases\n");
    return 0;
}

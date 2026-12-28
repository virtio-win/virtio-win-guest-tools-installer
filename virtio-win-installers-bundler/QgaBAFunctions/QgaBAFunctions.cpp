#include <windows.h>
#include <msi.h>
#include <unknwn.h>
#include <strsafe.h>
#include <BootstrapperApplicationTypes.h>
#include <BAFunctions.h>

// All other messages and package actions retain WixStdBA's decisions.
HRESULT WINAPI QgaBAFunctionsProc(
    BA_FUNCTIONS_MESSAGE message, const LPVOID args,
    LPVOID results, LPVOID context)
{
    if (message != BA_FUNCTIONS_MESSAGE_ONPLANMSIPACKAGE)
    {
        // Notifications outside this policy must not report errors to WixStdBA.
        return S_OK;
    }
    if (!args || !results)
    {
        return E_INVALIDARG;
    }

    const auto* plan = static_cast<const BA_ONPLANMSIPACKAGE_ARGS*>(args);
    auto* decision = static_cast<BA_ONPLANMSIPACKAGE_RESULTS*>(results);
    const bool isQga = plan->wzPackageId &&
        (0 == lstrcmpW(plan->wzPackageId, L"qemu_ga_x64.msi") ||
         0 == lstrcmpW(plan->wzPackageId, L"qemu_ga_x86.msi"));

    // Major upgrades of QGA are planned as INSTALL. Never force files during
    // rollback, repair, modify, uninstall, or a cancelled plan.
    if (isQga && plan->fExecute && !decision->fCancel &&
        plan->action == BOOTSTRAPPER_ACTION_STATE_INSTALL)
    {
        decision->fileVersioning = BOOTSTRAPPER_MSI_FILE_VERSIONING_ALL;
        auto* logger = static_cast<IBootstrapperEngine*>(context);
        if (logger)
        {
            WCHAR messageText[256];
            if (SUCCEEDED(StringCchPrintfW(messageText, ARRAYSIZE(messageText),
                L"QgaBAFunctions: %ls forward install uses file versioning ALL (REINSTALLMODE=musa).",
                plan->wzPackageId)))
            {
                // Diagnostic logging must not determine installation success.
                logger->Log(BOOTSTRAPPER_LOG_LEVEL_STANDARD, messageText);
            }
        }
    }
    return S_OK;
}

extern "C" HRESULT WINAPI BAFunctionsCreate(
    const BA_FUNCTIONS_CREATE_ARGS* args, BA_FUNCTIONS_CREATE_RESULTS* results)
{
    if (!args || !results || args->cbSize < sizeof(*args) ||
        results->cbSize < sizeof(*results) || !args->pEngine)
    {
        return E_INVALIDARG;
    }
    results->pfnBAFunctionsProc = QgaBAFunctionsProc;
    // Borrow the engine from WixStdBA, which owns it throughout these callbacks.
    results->pvBAFunctionsProcContext = args->pEngine;
    return S_OK;
}

extern "C" void WINAPI BAFunctionsDestroy(
    const BA_FUNCTIONS_DESTROY_ARGS*, BA_FUNCTIONS_DESTROY_RESULTS*)
{
    // No owned resources: the engine context belongs to WixStdBA.
}

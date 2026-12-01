/*
 * Copyright (C) 2023 Red Hat, Inc.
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
#include "ManagementClass.h"

// A single-object Next() must not be able to block the custom action
// forever: 60 seconds is far above a healthy enumeration step, and
// only a hung WMI server ever hits it.
//
// Scope of this bound: it covers the enumerations only.  The
// synchronous IWbemServices::ExecMethod calls (the IP configuration
// and route creation methods) have no timeout parameter of their
// own, so a hung WMI server can still block them; moving them to
// semi-sync execution (IWbemCallResult with a timeout) is a larger
// redesign than this change set.  Next() is the call that runs once
// per enumerated object, which is where an unbounded wait multiplies
// worst case the most; the accepted ExecMethod residual is recorded
// here so that the invariant's scope stays explicit.
static const DWORD ENUM_NEXT_TIMEOUT_MS = 60000;

bool ManagementClass::m_bSecurity = false;

ManagementClass::ManagementClass(std::wstring const& adr,
    std::wstring const& ns)
{
    m_wmiClass = adr;
    m_wmiNamespace = ns;
    m_pLoc = nullptr;
    m_pEnumerator = nullptr;
    m_pclsObj = nullptr;
    m_bEnumFailed = false;
}

ManagementClass::~ManagementClass()
{

}

bool ManagementClass::Connect()
{
    HRESULT hr;

    m_pclsObj.Release();
    m_pEnumerator.Release();
    m_pSvc.Release();
    m_pLoc.Release();
    m_pCtx.Release();
    m_bEnumFailed = false;

    if (m_bSecurity == false)
    {
        hr = CoInitializeSecurity(
            NULL,
            -1,
            NULL,
            NULL,
            RPC_C_AUTHN_LEVEL_PKT_PRIVACY, //RPC_C_AUTHN_LEVEL_CONNECT, //RPC_C_AUTHN_LEVEL_NONE, //
            RPC_C_IMP_LEVEL_IMPERSONATE,
            NULL,
            EOAC_NONE,
            NULL
        );

        if (FAILED(hr) && (hr != RPC_E_TOO_LATE))
        {
            LogReport(hr, L"CoInitializeSecurity failed");
            return false;
        }

        m_bSecurity = true;
    }

    hr = CoCreateInstance(
        CLSID_WbemLocator,
        0,
        CLSCTX_INPROC_SERVER,
        IID_IWbemLocator, (LPVOID*)&m_pLoc);

    if (FAILED(hr))
    {
        LogReport(hr, L"CoCreateInstance failed");
        return false;
    }

    hr = m_pLoc->ConnectServer(
        _bstr_t(m_wmiNamespace.c_str()),
        NULL,
        NULL,
        NULL,
        WBEM_FLAG_CONNECT_USE_MAX_WAIT,
        NULL,
        NULL,
        &m_pSvc
    );

    if (FAILED(hr))
    {
        LogReport(hr, L"ConnectServer failed");
        return false;
    }

    hr = CoSetProxyBlanket(
        m_pSvc,
        RPC_C_AUTHN_WINNT,
        RPC_C_AUTHZ_NONE,
        NULL,
        RPC_C_AUTHN_LEVEL_CALL,
        RPC_C_IMP_LEVEL_IMPERSONATE,
        NULL,
        EOAC_NONE
    );

    if (FAILED(hr))
    {
        LogReport(hr, L"CoSetProxyBlanket failed");
        return false;
    }

    return true;
}

bool ManagementClass::GetInstances(const PCWSTR policyStore)
{
    HRESULT hr;

    if (!Connect())
    {
        return false;
    }

    // The WMI operation context is the only way to scope the NetTCPIP
    // store views: the provider ignores a 'WHERE Store =' filter (every
    // instance of the default, active view reports the active store),
    // but honors a PolicyStore value in the context.  The registry is
    // not an alternative cross-check - the classic PersistentRoutes
    // keys stay empty on current Windows, the persistent routes live
    // in the provider's own store.
    if (policyStore != nullptr)
    {
        hr = CoCreateInstance(CLSID_WbemContext, NULL, CLSCTX_INPROC_SERVER,
            IID_IWbemContext, (LPVOID*)&m_pCtx);
        if (FAILED(hr))
        {
            LogReport(hr, L"Cannot create the WMI operation context");
            return false;
        }

        CComVariant varStore(policyStore);
        hr = m_pCtx->SetValue(L"PolicyStore", 0, &varStore);
        if (FAILED(hr))
        {
            LogReport(hr, L"Cannot set the PolicyStore context value");
            m_pCtx.Release();
            return false;
        }
    }

    std::wstring m_wmiAdr;
    m_wmiAdr = bstr_t("SELECT * From ") + m_wmiClass.c_str();

    hr = m_pSvc->ExecQuery(
        bstr_t("WQL"),
        bstr_t(m_wmiAdr.c_str()),
        WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
        m_pCtx,
        &m_pEnumerator);

    if (m_pEnumerator == NULL)
    {
        LogReport(hr, L"ExecQuery failed");
        return false;
    }

    if (FAILED(hr))
    {
        LogReport(hr, L"%ws failed", WFUNCTION);
        return false;
    }

    LogReport(hr, L"CoInitializeSecurity succeedded");
    return true;
}

bool ManagementClass::MoveNext()
{
    if (m_pEnumerator)
    {
        CComPtr<IWbemClassObject> pclsObj = nullptr;
        ULONG uReturn = 0;
        // WBEM_S_TIMEDOUT is a SUCCESS code with no object returned,
        // so it needs an explicit check of its own: without one it
        // would fall through to the uReturn == 0 branch below and be
        // misread as the normal end of the enumeration
        HRESULT hr = m_pEnumerator->Next(ENUM_NEXT_TIMEOUT_MS, 1, &pclsObj, &uReturn);
        if (FAILED(hr) || (hr == WBEM_S_TIMEDOUT))
        {
            // A failure or timeout from Next must be distinguishable
            // from the normal end of the enumeration (WBEM_S_FALSE
            // with no objects returned): a partial enumeration must
            // not be mistaken for a completed one by the callers
            m_bEnumFailed = true;
            LogReport(hr, L"Next failed or timed out");
            return false;
        }
        if (uReturn <= 0)
        {
            return false;
        }
        m_pclsObj = pclsObj;
        return true;
    }
    LogReport(S_OK, L"%ws m_pEnumerator = NULL", WFUNCTION);
    return false;
}

bool ManagementClass::IsEnumFailed()
{
    return m_bEnumFailed;
}

std::wstring ManagementClass::GetStringProperty(std::wstring const& propName)
{
    std::wstring data;
    // Cleared per call so the flag always reflects the most recent
    // read: the callers check it immediately after the Get* call
    m_bReadFailed = false;
    if (m_pclsObj != NULL)
    {
        CComVariant var_val;
        HRESULT hr;

        hr = m_pclsObj->Get(propName.c_str(), 0, &var_val, 0, 0);
        if (FAILED(hr))
        {
            m_bReadFailed = true;
            // Name the property and the real error source, so that a
            // failed read can be told apart from a legitimately empty
            // string when triaging a lost setting
            LogReport(hr, L"%ws failed to read %ws",
                     WFUNCTION, propName.c_str());
        }
        else if (var_val.vt == VT_BSTR)
        {
            data = var_val.bstrVal;
        }
        else
        {
            m_bReadFailed = true;
            // Same treatment as the HRESULT branch above: without
            // this line the wrong-type failure is completely silent
            LogReport(S_OK, L"%ws %ws is not a VT_BSTR value (vt %d)",
                     WFUNCTION, propName.c_str(), var_val.vt);
        }
    }
    else
    {
        m_bReadFailed = true;
        LogReport(S_OK, L"%ws m_pclsObj = NULL", WFUNCTION);
    }
    return data;
}

std::wstring ManagementClass::GetSafeArrayProperty(std::wstring const& propName)
{
    std::wstring data;
    // Cleared per call so the flag always reflects the most recent
    // read: the callers check it immediately after the Get* call
    m_bReadFailed = false;
    if (m_pclsObj != NULL)
    {
        CComVariant var_val;
        HRESULT hr = m_pclsObj->Get(propName.c_str(), 0, &var_val, 0, 0);
        if (FAILED(hr))
        {
            m_bReadFailed = true;
            // Name the property: the callers serialize several array
            // properties, and the returned empty string must be
            // attributable when a setting goes missing
            LogReport(hr, L"%ws failed to read %ws",
                     WFUNCTION, propName.c_str());
        }
        else if (var_val.vt == (VT_ARRAY | VT_BSTR))
        {
            BSTR* pVals;
            HRESULT hr = SafeArrayAccessData(var_val.parray, (void**)&pVals);
            if (SUCCEEDED(hr))
            {
                long loBnd, upBnd;
                // Both bound queries must succeed: a failed one
                // leaves its output uninitialized, and looping
                // between garbage bounds would read past the array
                // (or skip it) while looking like a normal read
                if (FAILED(SafeArrayGetLBound(var_val.parray, 1, &loBnd)) ||
                    FAILED(SafeArrayGetUBound(var_val.parray, 1, &upBnd)))
                {
                    m_bReadFailed = true;
                    LogReport(S_OK, L"%ws cannot read the bounds of %ws",
                             WFUNCTION, propName.c_str());
                }
                else
                {
                    long cnt = upBnd - loBnd;
                    for (int i = 0; i <= cnt; ++i)
                    {
                        BSTR lVal = (BSTR)pVals[i];
                        data += (lVal);
                        if (i != cnt) {
                            data += L",";
                        }
                    }
                }
                SafeArrayUnaccessData(var_val.parray);
            }
            else
            {
                m_bReadFailed = true;
                LogReport(hr, L"%ws cannot access the array of %ws",
                         WFUNCTION, propName.c_str());
            }
        }
        else if ((var_val.vt != VT_NULL) && (var_val.vt != VT_EMPTY))
        {
            // A null or empty variant is a legitimately unset
            // setting (e.g. no default gateway), not a failure;
            // any other type cannot be read as a string array
            m_bReadFailed = true;
            LogReport(S_OK, L"%ws %ws is not a string array (vt %d)",
                     WFUNCTION, propName.c_str(), var_val.vt);
        }
    }
    else
    {
        m_bReadFailed = true;
        LogReport(S_OK, L"%ws m_pclsObj = NULL", WFUNCTION);
    }
    return data;
}

bool ManagementClass::GetBoolProperty(std::wstring const& propName)
{
    // Cleared per call so the flag always reflects the most recent
    // read: the callers check it immediately after the Get* call
    m_bReadFailed = false;
    if (m_pclsObj != NULL)
    {
        CComVariant var_val;
        HRESULT hr;

        hr = m_pclsObj->Get(propName.c_str(), 0, &var_val, 0, 0);
        if (SUCCEEDED(hr) && (var_val.vt == VT_BOOL))
        {
            return (var_val.boolVal == VARIANT_TRUE);
        }

        // The read failed or returned a type other than VT_BOOL:
        // the returned false is a default, not a real value, and a
        // caller that feeds it into a filter decision would read a
        // failed read as "disabled"
        m_bReadFailed = true;
        // Log the actual cause: this branch is a read failure, not a
        // null-object problem, and the generic message below would
        // point whoever reads the log at the wrong thing
        if (FAILED(hr))
        {
            LogReport(hr, L"%ws failed to read %ws",
                     WFUNCTION, propName.c_str());
        }
        else
        {
            LogReport(S_OK, L"%ws %ws is not a VT_BOOL value (vt %d)",
                     WFUNCTION, propName.c_str(), var_val.vt);
        }
        return false;
    }

    m_bReadFailed = true;
    LogReport(S_OK, L"%ws m_pclsObj = NULL", WFUNCTION);
    return false;
}

int ManagementClass::GetIntProperty(std::wstring const& propName)
{
    // Cleared per call so the flag always reflects the most recent
    // read: the callers check it immediately after the Get* call
    m_bReadFailed = false;
    if (m_pclsObj != NULL)
    {
        CComVariant var_val;
        HRESULT hr;

        hr = m_pclsObj->Get(propName.c_str(), 0, &var_val, 0, 0);
        if (SUCCEEDED(hr) && (var_val.vt == VT_I4))
        {
            return var_val.lVal;
        }
        // The read failed or returned a type other than VT_I4:
        // the returned 0 is a default, not a real value
        m_bReadFailed = true;
        // Log the actual cause: this branch is a read failure, not a
        // null-object problem, and the generic message below would
        // point whoever reads the log at the wrong thing
        if (FAILED(hr))
        {
            LogReport(hr, L"%ws failed to read %ws",
                     WFUNCTION, propName.c_str());
        }
        else
        {
            LogReport(S_OK, L"%ws %ws is not a VT_I4 value (vt %d)",
                     WFUNCTION, propName.c_str(), var_val.vt);
        }
        return 0;
    }

    m_bReadFailed = true;
    LogReport(S_OK, L"%ws m_pclsObj = NULL", WFUNCTION);
    return 0;
}

int ManagementClass::GetUint8Property(std::wstring const& propName)
{
    // Cleared per call so the flag always reflects the most recent
    // read: the callers check it immediately after the Get* call
    m_bReadFailed = false;
    if (m_pclsObj != NULL)
    {
        CComVariant var_val;
        HRESULT hr;

        hr = m_pclsObj->Get(propName.c_str(), 0, &var_val, 0, 0);
        if (SUCCEEDED(hr) && (var_val.vt == VT_UI1))
        {
            return (int)var_val.bVal;
        }
        // The read failed or returned a type other than VT_UI1:
        // the returned 0 is a default, not a real value, and a caller
        // that feeds it into a filter or a record would read a failed
        // read as data (see GetIntProperty for the same contract)
        m_bReadFailed = true;
        // Log the actual cause: this branch is a read failure, not a
        // null-object problem, and the generic message below would
        // point whoever reads the log at the wrong thing
        if (FAILED(hr))
        {
            LogReport(hr, L"%ws failed to read %ws",
                     WFUNCTION, propName.c_str());
        }
        else
        {
            LogReport(S_OK, L"%ws %ws is not a VT_UI1 value (vt %d)",
                     WFUNCTION, propName.c_str(), var_val.vt);
        }
        return 0;
    }

    m_bReadFailed = true;
    LogReport(S_OK, L"%ws m_pclsObj = NULL for %ws",
             WFUNCTION, propName.c_str());
    return 0;
}

long ManagementClass::GetLongProperty(std::wstring const& propName)
{
    // Cleared per call so the flag always reflects the most recent
    // read: the callers check it immediately after the Get* call
    m_bReadFailed = false;
    if (m_pclsObj != NULL)
    {
        CComVariant var_val;
        HRESULT hr;

        hr = m_pclsObj->Get(propName.c_str(), 0, &var_val, 0, 0);
        if (SUCCEEDED(hr) && (var_val.vt == VT_I8))
        {
            return var_val.llVal;
        }
        // The read failed or returned a type other than VT_I8:
        // the returned 0 is a default, not a real value
        m_bReadFailed = true;
        // Log the actual cause: this branch is a read failure, not a
        // null-object problem, and the generic message below would
        // point whoever reads the log at the wrong thing
        if (FAILED(hr))
        {
            LogReport(hr, L"%ws failed to read %ws",
                     WFUNCTION, propName.c_str());
        }
        else
        {
            LogReport(S_OK, L"%ws %ws is not a VT_I8 value (vt %d)",
                     WFUNCTION, propName.c_str(), var_val.vt);
        }
        return 0;
    }

    m_bReadFailed = true;
    LogReport(S_OK, L"%ws m_pclsObj = NULL", WFUNCTION);
    return 0;
}

bool ManagementClass::GetMethod(std::wstring const& methodName, CComPtr<IWbemClassObject>& ptr)
{
    CComPtr<IWbemClassObject> pInClass = nullptr;
    CComPtr<IWbemClassObject> pInInstClass = nullptr;
    CComPtr<IWbemClassObject> pClass = nullptr;
    HRESULT hr;

    if (m_pSvc != NULL)
    {
        hr = m_pSvc->GetObject(bstr_t(m_wmiClass.c_str()), 0, NULL, &pClass, NULL);
        if (FAILED(hr))
        {
            LogReport(hr, L"GetObject failed");
            return false;
        }

        hr = pClass->GetMethod(methodName.c_str(), 0, &pInClass, NULL);
        if (FAILED(hr))
        {
            LogReport(hr, L"GetMethod failed");
            return false;
        }

        hr = pInClass->SpawnInstance(0, &pInInstClass);
        if (FAILED(hr))
        {
            LogReport(hr, L"SpawnInstance failed");
            return false;
        }

        ptr = pInInstClass;
        return true;
    }
    return false;
}

bool ManagementClass::Put(CComPtr<IWbemClassObject> pInInstClass, std::wstring const& propName, CComVariant* var)
{
    if (pInInstClass != NULL)
    {
        HRESULT hr;
        hr = pInInstClass->Put(propName.c_str(), 0,
            var, 0);

        if (FAILED(hr))
        {
            LogReport(hr, L"Put failed");
            return false;
        }
        return true;
    }
    return false;
}

bool ManagementClass::ExecMethod(CComPtr<IWbemClassObject> pInInstClass, std::wstring const& methodName, int* ret, bool adapter)
{
    if (m_pSvc == NULL)
    {
        LogReport(S_OK, L"%ws m_pSvc = NULL", WFUNCTION);
        return false;
    }

    if (adapter && (m_pclsObj == NULL))
    {
        LogReport(S_OK, L"%ws m_pclsObj = NULL", WFUNCTION);
        return false;
    }

    {
        HRESULT hr;
        CComPtr<IWbemClassObject> pOutParams = nullptr;

        if (adapter)
        {
            CComVariant var_path;
            hr = m_pclsObj->Get(L"__PATH", 0, &var_path, NULL, NULL);
            if (FAILED(hr))
            {
                LogReport(hr, L"Get failed");
                return false;
            }
            hr = m_pSvc->ExecMethod(var_path.bstrVal, bstr_t(methodName.c_str()), 0,
                NULL, pInInstClass, &pOutParams, NULL);
        }
        else
        {
            hr = m_pSvc->ExecMethod(bstr_t(m_wmiClass.c_str()), bstr_t(methodName.c_str()), 0,
                NULL, pInInstClass, &pOutParams, NULL);
        }

        if (FAILED(hr))
        {
            LogReport(hr, L"ExecMethod failed");
            return false;
        }

        CComVariant ret_val;
        hr = pOutParams->Get(_bstr_t(RETVAL), 0,
            &ret_val, NULL, 0);
        if (FAILED(hr) ||
            (ret_val.vt != VT_I4 && ret_val.vt != VT_NULL && ret_val.vt != VT_EMPTY))
        {
            // A failed or ill-typed read leaves the variant empty,
            // and its intVal (0) would be handed to the caller as a
            // successful method execution
            LogReport(hr, L"%ws failed to read %ws (vt %d)",
                     WFUNCTION, RETVAL, ret_val.vt);
            return false;
        }
        if (ret_val.vt == VT_I4)
        {
            *ret = ret_val.intVal;
        }
        else
        {
            // A null or empty ReturnValue means the method reported
            // no return code, not a failure: MSFT_NetRoute::Create,
            // used by the route restoration, returns a null variant
            // for a route it just created, while its failures surface
            // as ExecMethod errors. Treat the missing code as 0 -
            // the outcome the callers already associate with success
            *ret = 0;
        }
        return true;
    }
    return false;
}


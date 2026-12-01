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
#pragma once
#include "stdafx.h"

const PCWSTR RETVAL = _TEXT("ReturnValue");

class ManagementClass
{
public:
    ManagementClass(std::wstring const& adr,
        std::wstring const& ns = std::wstring(L"ROOT\\CIMV2"));
    ~ManagementClass();

    bool Connect();
    // The optional policy store scopes the NetTCPIP store views: the
    // provider serves the active store unless the WMI operation
    // context carries a PolicyStore value (the mechanism behind
    // 'Get-NetRoute -PolicyStore')
    bool GetInstances(const PCWSTR policyStore = nullptr);
    bool MoveNext();
    bool IsEnumFailed();
    std::wstring GetStringProperty(std::wstring const& propName);
    bool GetBoolProperty(std::wstring const& propName);
    int GetIntProperty(std::wstring const& propName);
    // A CIM uint8 property: WMI marshals every UNSIGNED integer width
    // up to 32 bits into VT_I4 (verified on the live NetTCPIP
    // provider: MSFT_NetRoute.RouteMetric and
    // MSFT_NetIPAddress.PrefixOrigin, both uint16 in the MOF, arrive
    // as VT_I4) EXCEPT uint8, which arrives as VT_UI1 - the one
    // unsigned integer width GetIntProperty's VT_I4 test rejects.
    // The first uint8 property the CA reads is
    // MSFT_NetIPAddress.PrefixLength (verified on a Server 2025
    // guest: VT_UI1, value 64), so it gets its own reader with the
    // same read-failure contract as the other getters
    int GetUint8Property(std::wstring const& propName);
    long GetLongProperty(std::wstring const& propName);
    std::wstring GetSafeArrayProperty(std::wstring const& propName);

    bool GetMethod(std::wstring const& methodName, CComPtr<IWbemClassObject>& pInInstClass);
    bool Put(CComPtr<IWbemClassObject> pInInstClass, std::wstring const& propName, CComVariant* var);
    bool ExecMethod(CComPtr<IWbemClassObject> pInInstClass, std::wstring const& methodName, int* ret, bool adapter = true);

    bool IsReadFailed() const { return m_bReadFailed; }

protected:
    std::wstring m_wmiClass;
    std::wstring m_wmiNamespace;
    CComPtr<IWbemLocator> m_pLoc;
    CComPtr<IEnumWbemClassObject> m_pEnumerator;
    CComPtr<IWbemServices> m_pSvc;
    CComPtr<IWbemClassObject> m_pclsObj;
    // Held for the lifetime of the enumerator, not only for the
    // ExecQuery call: the query is half-synchronous, so the provider
    // may still be reading the context after the call returns
    CComPtr<IWbemContext> m_pCtx;
    bool m_bEnumFailed;
    bool m_bReadFailed = false;
    static bool m_bSecurity;
};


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

DevProps::DevProps(const PCWSTR inf_name) : m_InfName(inf_name)
{
    m_ClassGUID = GUID_NULL;
    ZeroMemory(&m_DriverVersion, sizeof(m_DriverVersion));
};

bool DevProps::Init(bool bInstall, bool bConsumeRecord)
{
    // The fallback below is the record-CONSUMING lookup: when the
    // source INF is gone it seeds this object from the component
    // registry key and then DELETES the key, so the record survives
    // exactly one pass. That is right for a true uninstall - the
    // record exists to make the package removable, the package is
    // being removed, the record goes away with it - and wrong for a
    // keep operation: keeping the package while consuming the only
    // record tying it to this component leaves the retained package
    // unreachable to a later uninstall without the source INF. Keep
    // operations therefore pass bConsumeRecord = false: with the
    // source INF present nothing changes (the fallback never runs), and
    // with the INF gone the fallback is skipped so Init fails without
    // touching the record - which keeps for the consumer that needs it.
    if (!bInstall && bConsumeRecord && !FileExists())
    {
        GetComponentRegKey();
    }

    if (GetLongPathname())
    {
        ObtainClassGUIDandName();
        GetVersion();
        GetCatalog();
        GetProvider();
        GetSrcFiles();
        ObtainDevHWIDs();
        return true;
    }
    return false;
}

bool DevProps::FileExists()
{
    if (!m_InfName.empty())
    {
        DWORD attr = GetFileAttributes(m_InfName.c_str());
        if ((attr == INVALID_FILE_ATTRIBUTES) ||
            (attr & FILE_ATTRIBUTE_DIRECTORY))
        {
            DWORD Err = GetLastError();
            LogReport(HRESULT_FROM_WIN32(Err), L"GetFileAttributes failed err = 0x%x: %ws", Err, GetErrorString(Err));
            return false;
        }
        return true;
    }
    LogReport(S_OK, L"%ws FAILED", WFUNCTION);
    return false;
}

bool DevProps::GetLongPathname()
{
    if (FileExists())
    {
        wchar_t      buf[MAX_PATH] = { '\0' };
        DWORD        len = 0;
        if (!PathIsURL(m_InfName.c_str()) && PathIsRelative(m_InfName.c_str()))
        {
            len = GetFullPathName(m_InfName.c_str(), 0, nullptr, nullptr);
            if (len)
            {
                if ((len = GetFullPathName(m_InfName.c_str(), len, buf, nullptr)) != 0)
                {
                    m_FullPath = std::wstring(buf, len);
                }
            }
        }
        else
        {
            m_FullPath = m_InfName;
        }
    }
    return (!m_FullPath.empty());
}

std::wstring DevProps::GetInfVersion(const PCWSTR pKey)
{
    std::wstring val;
    if (!m_FullPath.empty())
    {
        DWORD size = 0;
        if (SetupGetInfInformation(GetFullPath(), INFINFO_INF_NAME_IS_ABSOLUTE, NULL, 0, &size) && size > 0)
        {
            std::unique_ptr< wchar_t[] > buf(new wchar_t[size_t(size) + 1]);
            PSP_INF_INFORMATION inf = (PSP_INF_INFORMATION)buf.get();
            if (SetupGetInfInformation(GetFullPath(), INFINFO_INF_NAME_IS_ABSOLUTE, inf, size, &size))
            {
                size = 0;
                if (SetupQueryInfVersionInformation(inf, 0, pKey, NULL, 0, &size))
                {
                    std::unique_ptr< wchar_t[] > val_buf(new wchar_t[size_t(size) + 1]);
                    val.resize(size_t(size) + 1);
                    if (SetupQueryInfVersionInformation(inf, 0, pKey, val_buf.get(), size, &size) && size > 0)
                    {
                        val = val_buf.get();
                        val.resize(size);
                        return val;
                    }
                }
            }
        }
    }
    DWORD Err = GetLastError();
    LogReport(S_OK, L"GetInfVersion failed err = 0x%x: %ws", Err, GetErrorString(Err));
    return val;
}

void DevProps::ObtainClassGUIDandName()
{
    DWORD size = MAX_CLASS_NAME_LEN;
    if (!m_FullPath.empty())
    {
        std::unique_ptr< wchar_t[] > buf(new wchar_t[size_t(size) + 1]);
        if (SetupDiGetINFClass(GetFullPath(), &m_ClassGUID, buf.get(), size, &size) && size > 0)
        {
            m_ClassName = std::wstring(buf.get(), size);
        }
    }
}

void DevProps::GetClass()
{
    m_ClassName = GetInfVersion(CLASS_TYPE);
}

void DevProps::GetCatalog()
{
    m_CatalogFile = GetInfVersion(CATALOG_FILE);
}

void DevProps::GetProvider()
{
    m_Provider = GetInfVersion(PROVIDER);
}

void DevProps::GetVersion()
{
    UCHAR dd, mm;
    UINT yy, osver, rhelver, magic, build;
    std::wstring ver = ObtainDevVersion();
    if (!ver.empty() &&
        (swscanf_s(ver.c_str(), DRIVER_VERSION_FORMAT, &mm, &dd, &yy, &osver, &rhelver, &magic, &build) == 7))
    {
        m_DriverVersion.mm = mm;
        m_DriverVersion.dd = dd;
        m_DriverVersion.yy = yy;
        m_DriverVersion.osver = osver;
        m_DriverVersion.rhelver = rhelver;
        m_DriverVersion.magic = magic;
        m_DriverVersion.build = build / 100;
    }
}

std::wstring DevProps::ObtainDevVersion()
{
    HINF hInf = nullptr;
    INFCONTEXT InfContext = { 0 };
    std::wstring version;

    hInf = SetupOpenInfFile(GetFullPath(),
        NULL,
        INF_STYLE_WIN4,
        NULL
    );

    if (hInf == INVALID_HANDLE_VALUE)
    {
        return version;
    }

    DWORD size = 0;
    if (SetupFindFirstLine(hInf,
        VERSION,
        DRIVERVER,
        &InfContext))
    {
        SetupGetMultiSzField(&InfContext,
            1,
            NULL,
            0,
            &size);
        std::unique_ptr< wchar_t[] > ver_buf(new wchar_t[size_t(size) + 1]);
        SetupGetMultiSzField(&InfContext,
            1,
            ver_buf.get(),
            size,
            &size);
        {
            std::vector<std::wstring> ver;
            ver = MultiSzToVector(ver_buf.get());
            assert(ver.size() == 2);
            version = ver[0] + L':' + ver[1];
        }
    }
    SetupCloseInfFile(hInf);
    return version.c_str();
}

void DevProps::GetSrcFiles()
{
    HINF hInf;
    INFCONTEXT InfContext;
    m_SrcFiles.clear();
    DWORD size = 0;
    hInf = SetupOpenInfFile(GetFullPath(),
        NULL,
        INF_STYLE_WIN4,
        NULL
    );

    if (hInf == INVALID_HANDLE_VALUE)
    {
        return;
    }

    if (SetupFindFirstLine(hInf,
        SOURCEDISKSFILES,
        NULL,
        &InfContext))
    {
        do
        {
            SetupGetStringField(
                &InfContext,
                0,
                NULL,
                NULL,
                &size);
            std::unique_ptr< wchar_t[] > sourc_buf(new wchar_t[size_t(size) + 1]);
            SetupGetStringField(
                &InfContext,
                0,
                sourc_buf.get(),
                size,
                &size);
            {
                std::wstring source_file(sourc_buf.get(), size_t(size) + 1);
                source_file.resize(size);
                m_SrcFiles.push_back(source_file);
            }
        } while (SetupFindNextLine(&InfContext, &InfContext));
    }

    SetupCloseInfFile(hInf);
}

std::vector<std::wstring> DevProps::MultiSzToVector(const wchar_t* buf)
{
    std::vector<std::wstring> rdata;

    if (buf)
    {
        while (*buf != '\0')
        {
            rdata.push_back(buf);
            buf += ((int)_tcslen(buf) + 1);
        }
    }
    return rdata;
}

std::vector<std::wstring> DevProps::FindCommon(std::vector<std::wstring> lval, std::vector<std::wstring> rval)
{
    std::vector<std::wstring> res(10);
    if (!lval.empty())
    {
        std::sort(lval.begin(), lval.end());
        if (!rval.empty())
        {
            std::sort(rval.begin(), rval.end());
            auto it = std::set_intersection(lval.begin(), lval.end(), rval.begin(), rval.end(), res.begin());
            res.erase(it, res.end());
        }
    }
    return res;
}

void DevProps::ObtainDevHWIDs()
{
    HINF hInf = nullptr;
    INFCONTEXT InfContext = {0};
    m_HWID.clear();

    hInf = SetupOpenInfFile(GetFullPath(),
        NULL,
        INF_STYLE_WIN4,
        NULL
    );

    if (hInf == INVALID_HANDLE_VALUE)
    {
        return;
    }

    DWORD size = 0;
    if (SetupFindFirstLine(hInf,
        MANUFACTURER,
        NULL,
        &InfContext))
    {
        SetupGetMultiSzField(&InfContext,
            1,
            NULL,
            0,
            &size);
        std::unique_ptr< wchar_t[] > man_buf(new wchar_t[size_t(size) + 1]);
        std::wstring manufact;
        SetupGetMultiSzField(&InfContext,
            1,
            man_buf.get(),
            size,
            &size);
        {
            std::vector<std::wstring> manuf;
            manuf = MultiSzToVector(man_buf.get());
            manufact = manuf[0] + L'.' + manuf[1];
        }

        if (SetupFindFirstLine(hInf,
            manufact.c_str(),
            NULL,
            &InfContext))
        {
            do
            {
                SetupGetMultiSzField(&InfContext,
                    2,
                    NULL,
                    0,
                    &size);
                std::unique_ptr< wchar_t[] > hwid_buf(new wchar_t[size]);
                std::vector<std::wstring> hwids;
                SetupGetMultiSzField(&InfContext,
                    2,
                    hwid_buf.get(),
                    size,
                    &size);
                {
                    hwids = MultiSzToVector(hwid_buf.get());
                    m_HWID.insert(m_HWID.end(), hwids.begin(), hwids.end());
                }

            } while (SetupFindNextLine(&InfContext, &InfContext));
        }
    }
    SetupCloseInfFile(hInf);
}

const wchar_t* GetErrorString(DWORD Error)
{
    static thread_local wchar_t buf[ERR_BUF_SIZE];

    LPWSTR msgbuf = nullptr;
    DWORD len = FormatMessage(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        Error,
        0,
        (LPWSTR)&msgbuf,
        0,
        nullptr);
    if (len > 0 && msgbuf != nullptr)
    {
        wcsncpy_s(buf, ERR_BUF_SIZE, msgbuf, _TRUNCATE);
        LocalFree(msgbuf);
    }
    else
    {
        if (msgbuf != nullptr)
            LocalFree(msgbuf);
        wcscpy_s(buf, ERR_BUF_SIZE, L"Unknown error");
    }

    return buf;
}

const wchar_t* DevProps::GetFullPath()
{
    if (!m_FullPath.empty())
    {
        return m_FullPath.c_str();
    }
    return m_FullPath.c_str();
}

LPCGUID DevProps::GetClassGUID()
{
    return &m_ClassGUID;
}

std::vector<std::wstring> DevProps::GetHWIDs()
{
    return m_HWID;
}

const wchar_t* DevProps::GetClassName()
{
    if (!m_ClassName.empty())
    {
        return m_ClassName.c_str();
    }
    return m_ClassName.c_str();
}

const wchar_t* DevProps::GetOemName()
{
    if (!m_OemName.empty())
    {
        return m_OemName.c_str();
    }
    return m_OemName.c_str();
}

bool DevProps::SetOemName(const wchar_t* name, size_t size)
{
    if (m_OemName.empty())
    {
        std::wstring oem_name(name, size);
        std::size_t pos = oem_name.find_last_of(L"\\");
        ++pos;
        m_OemName = oem_name.substr(pos);;
        m_OemName.resize(size);
    }
    return (!m_OemName.empty());
}

const wchar_t* DevProps::GetStrongName()
{
    if (!m_StrongName.empty())
    {
        return m_StrongName.c_str();
    }
    return m_StrongName.c_str();
}

bool DevProps::SetStrongName(const wchar_t* name, size_t size)
{
    if (m_StrongName.empty() && (name != NULL))
    {
        m_StrongName = name;
        if (size > 0)
        {
            m_StrongName.resize(size);
        }
    }
    return (!m_StrongName.empty());
}

PDRV_VERSION DevProps::GetDriverVersion()
{
    return &m_DriverVersion;
}

std::wstring DevProps::GetComponentName()
{
    std::wstring component_name = m_InfName;
    if (!component_name.empty())
    {
        std::size_t pos = component_name.find_last_of(L"\\") + 1;
        component_name = component_name.substr(pos);
        pos = component_name.find_last_of(L".");
        component_name = component_name.substr(0, pos);
    }
    return component_name;
}

const wchar_t* DevProps::GetProviderName()
{
    if (!m_Provider.empty())
    {
        return m_Provider.c_str();
    }
    return m_Provider.c_str();
}

const wchar_t* DevProps::GetCatalogFile()
{
    if (!m_CatalogFile.empty())
    {
        return m_CatalogFile.c_str();
    }
    return m_CatalogFile.c_str();
}

bool DevProps::FindStrongName()
{
    DWORD size = 0;
    DWORD Err = ERROR_SUCCESS;
    BOOL bRes = FALSE;
 
    std::wstring inffile = GetOemName();

    if (inffile.empty())
    {
        if (!FindOemFile())
        {
            return false;
        }
        inffile = GetOemName();
    }
    if (!inffile.empty())
    {
        std::vector<wchar_t> name_buf(MAX_PATH, '\0');

        bRes = SetupGetInfDriverStoreLocation(inffile.c_str(),
            NULL,
            NULL,
            name_buf.data(),
            (DWORD)name_buf.size(),
            &size);
        if (bRes == FALSE)
        {
            Err = GetLastError();
            if (Err == ERROR_INSUFFICIENT_BUFFER)
            {
                name_buf.resize(size);
                bRes = SetupGetInfDriverStoreLocation(inffile.c_str(),
                    NULL,
                    NULL,
                    name_buf.data(),
                    (DWORD)name_buf.size(),
                    &size);
            }
        }
        if (bRes == TRUE)
        {
            SetStrongName(name_buf.data(), size);
            return true;
        }
    }
    LogReport(HRESULT_FROM_WIN32(Err), L"Failed to get the strong name for %ws %ws  failed err = 0x%x: %ws", inffile.c_str(), inffile.c_str(), Err, GetErrorString(Err));
    return false;
}

bool DevProps::FindOemFile()
{
    WIN32_FIND_DATA FindFileData;
    HANDLE hFind;
    UINT size = MAX_PATH;
    std::unique_ptr< wchar_t[] > sys_buf(new wchar_t[size]);
    std::wstring sys_path;
    DWORD Err = ERROR_SUCCESS;
    bool bfound = false;

    size = GetSystemWindowsDirectory(sys_buf.get(), size);
    sys_path.resize(size + 1);
    if (size == 0)
    {
        Err = GetLastError();
        sys_path = L"C:\\Windows\\INF\\";
    }
    else
    {
        sys_path = sys_buf.get();
        sys_path.resize(size);
        sys_path += L"\\INF\\";
    }

    std::wstring oem_temp = sys_path + L"oem*.inf";

    hFind = FindFirstFile(oem_temp.c_str(), &FindFileData);
    if (hFind == INVALID_HANDLE_VALUE)
    {
        Err = GetLastError();
        LogReport(HRESULT_FROM_WIN32(Err), L"FindFirstFile  failed err = 0x%x: %ws", Err, GetErrorString(Err));
        return false;
    }

    do
    {
        std::wstring oem_file = sys_path;
        std::wstring file = FindFileData.cFileName;
        oem_file += file;

        DevProps* tmp_dp = new DevProps(oem_file.c_str());
        tmp_dp->Init();

        if (IsEqualGUID(*tmp_dp->GetClassGUID(), *GetClassGUID()) &&
            (wcscmp(tmp_dp->GetProviderName(), GetProviderName()) == 0) &&
            (wcscmp(tmp_dp->GetCatalogFile(), GetCatalogFile()) == 0) &&
            tmp_dp->GetDriverVersion()->build == GetDriverVersion()->build)
        {
            SetOemName(oem_file.c_str(), oem_file.length());
            bfound = true;
            break;
        }
        delete tmp_dp;

    } while (FindNextFile(hFind, &FindFileData));

    FindClose(hFind);

    return bfound;
}

// One existing registry value, read back byte-for-byte so a replacement
// that fails can restore the previous record verbatim. Returns
// ERROR_SUCCESS (present - data and type carried out), ERROR_FILE_NOT_FOUND
// (no such value), or the failing RegQueryValueEx code (the value exists
// but cannot be read; neither present nor absent can be claimed).
static LONG ReadRegValueForRestore(
    HKEY hRootKey,
    const wchar_t* valueName,
    std::vector<BYTE>& data,
    DWORD& valueType)
{
    data.clear();
    valueType = REG_SZ;
    DWORD size = 0;
    LONG nError = RegQueryValueExW(hRootKey, valueName, NULL, &valueType, NULL, &size);
    if (nError == ERROR_FILE_NOT_FOUND)
    {
        return ERROR_FILE_NOT_FOUND;
    }
    if (nError != ERROR_SUCCESS)
    {
        return nError;
    }
    // A value may grow between the size probe and the data read; the
    // ERROR_MORE_DATA retry is bounded like every wait in this codebase.
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        data.resize(size == 0 ? 1 : size);
        DWORD localType = valueType;
        nError = RegQueryValueExW(hRootKey, valueName, NULL, &localType, data.data(), &size);
        valueType = localType;
        if (nError == ERROR_MORE_DATA)
        {
            continue;
        }
        if (nError != ERROR_SUCCESS)
        {
            data.clear();
            return nError;
        }
        data.resize(size);
        return ERROR_SUCCESS;
    }
    data.clear();
    return ERROR_MORE_DATA;
}

ComponentRecordStatus DevProps::SetComponentRegKey()
{
    HKEY hRootKey;
    std::wstring rootkey = TEXT("SOFTWARE\\RedHat\\Virtio-Win\\Components\\");
    std::wstring dirkey = GetComponentName();
    rootkey += dirkey;
    LONG nError = ERROR_SUCCESS;

    nError = RegOpenKeyEx(HKEY_LOCAL_MACHINE, rootkey.c_str(), 0, KEY_ALL_ACCESS, &hRootKey);

    if (nError == ERROR_FILE_NOT_FOUND)
    {
        nError = RegCreateKeyEx(HKEY_LOCAL_MACHINE, rootkey.c_str(), NULL, NULL, REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &hRootKey, NULL);
    }

    if (nError != ERROR_SUCCESS)
    {
        LogReport(HRESULT_FROM_WIN32(nError), L"Error opening or creating a key err = 0x%x: %ws", nError, GetErrorString(nError));
        return ComponentRecordOpenFailed;
    }

    // THE REPLACEMENT-SAFETY CONTRACT. This key may already hold the
    // PREVIOUS package's record (a keep hop retained it, or an earlier
    // product installed from this same component name): the two values
    // below are consumed as a PAIR (DevProps::Init(false) -> GetComponent-
    // RegKey seeds m_InfName from 'strongname' and the removal path from
    // 'oem'), so a replacement that fails halfway through must never
    // settle as a chimera - the new 'oem' naming this pass's package on
    // top of the previous package's 'strongname' would send a later
    // uninstall looking for one package with the other's handles.
    // The registry has no cross-value atomic write, so the replacement
    // is staged for restore instead:
    //   1. capture both previous values byte-for-byte before touching
    //      anything - a state that cannot be captured cannot be
    //      promised intact, so a failed capture aborts the write with
    //      the key untouched (CaptureFailed);
    //   2. write the new pair, 'strongname' FIRST and 'oem' second -
    //      with this order no write path can produce the one chimera
    //      the contract forbids: an 'oem' from the new package is only
    //      ever written after 'strongname' already carries the new
    //      package's location, so a failed write aborts before 'oem'
    //      is touched (the previous 'oem' + a failed 'strongname'
    //      overwrite keeps the previous pair readable); a power cut
    //      between the two writes can at worst settle the pair
    //      { strongname: new, oem: previous } - a narrower transient
    //      than the pre-fix code, which could settle any mix;
    //   3. if any new-value write fails, restore the captured previous
    //      values verbatim (rewriting the ones that existed, deleting
    //      the ones this attempt had just created) - a restore that
    //      fails loudly returns WriteIndeterminate, never a claim that
    //      the record is anything in particular.
    // A note on what is NOT promised: the capture-and-restore grain is
    // the value pair, because the write that must survive an MSI
    // rollback is the CA's own error path, not a process kill mid-
    // RegSetValueEx - a single registry value is atomic on its own,
    // and the pairing guarantee above is what the step that cannot be
    // done atomically gets instead: ordered writes plus fail-to-
    // previous. Foreign third values under this key ride along
    // untouched exactly as before (the consumer enumerates but only
    // ever reacts to the two names).
    struct PreviousValue
    {
        std::vector<BYTE> data;
        DWORD type;
        bool present;
    };
    PreviousValue prevOem, prevStrong;
    nError = ReadRegValueForRestore(hRootKey, L"oem", prevOem.data, prevOem.type);
    if (nError == ERROR_FILE_NOT_FOUND)
    {
        prevOem.present = false;
    }
    else if (nError == ERROR_SUCCESS)
    {
        prevOem.present = true;
    }
    else
    {
        LogReport(HRESULT_FROM_WIN32(nError), L"RegQueryValueEx for the previous oem value failed err = 0x%x: %ws - the previous record cannot be captured, so it cannot be safely replaced and is left exactly as it was", nError, GetErrorString(nError));
        nError = RegCloseKey(hRootKey);
        if (nError != ERROR_SUCCESS)
        {
            LogReport(HRESULT_FROM_WIN32(nError), L"RegCloseKey failed err = 0x%x: %ws", nError, GetErrorString(nError));
        }
        return ComponentRecordCaptureFailed;
    }
    nError = ReadRegValueForRestore(hRootKey, L"strongname", prevStrong.data, prevStrong.type);
    if (nError == ERROR_FILE_NOT_FOUND)
    {
        prevStrong.present = false;
    }
    else if (nError == ERROR_SUCCESS)
    {
        prevStrong.present = true;
    }
    else
    {
        LogReport(HRESULT_FROM_WIN32(nError), L"RegQueryValueEx for the previous strongname value failed err = 0x%x: %ws - the previous record cannot be captured, so it cannot be safely replaced and is left exactly as it was", nError, GetErrorString(nError));
        nError = RegCloseKey(hRootKey);
        if (nError != ERROR_SUCCESS)
        {
            LogReport(HRESULT_FROM_WIN32(nError), L"RegCloseKey failed err = 0x%x: %ws", nError, GetErrorString(nError));
        }
        return ComponentRecordCaptureFailed;
    }

    bool bWriteFailed = false;

    std::wstring strong_name = GetStrongName();
    if (!strong_name.empty())
    {
        std::wstring  value = TEXT("strongname\0");
        nError = RegSetValueEx(hRootKey, value.c_str(), 0, REG_SZ, (LPBYTE)strong_name.c_str(), (DWORD)((strong_name.length() + 1) * sizeof(wchar_t)));

        if (nError != ERROR_SUCCESS)
        {
            LogReport(HRESULT_FROM_WIN32(nError), L"RegSetValueEx for strongname value failed err = 0x%x: %ws", nError, GetErrorString(nError));
            bWriteFailed = true;
        }
    }

    if (!bWriteFailed)
    {
        std::wstring oem_name = GetOemName();
        if (!oem_name.empty())
        {
            std::wstring  value = TEXT("oem\0");
            nError = RegSetValueEx(hRootKey, value.c_str(), 0, REG_SZ, (LPBYTE)oem_name.c_str(), (DWORD)((oem_name.length() + 1) * sizeof(wchar_t)));

            if (nError != ERROR_SUCCESS)
            {
                LogReport(HRESULT_FROM_WIN32(nError), L"RegSetValueEx for oem value failed err = 0x%x: %ws", nError, GetErrorString(nError));
                bWriteFailed = true;
            }
        }
    }

    if (bWriteFailed)
    {
        // Restore the captured previous pair verbatim: rewrite the
        // values that existed (even the one this attempt never touched,
        // repairing any pathological half-written state), and delete
        // the ones this attempt had created where nothing existed
        // before. The restore's own outcome names itself: all-well is
        // the previous record intact (WriteRestored); any failure is
        // an indeterminate key state (WriteIndeterminate), never
        // partially claimed.
        bool bRestoreFailed = false;
        nError = ERROR_SUCCESS;
        if (prevStrong.present)
        {
            nError = RegSetValueEx(hRootKey, L"strongname", 0, prevStrong.type,
                prevStrong.data.data(), (DWORD)prevStrong.data.size());
            if (nError != ERROR_SUCCESS)
            {
                LogReport(HRESULT_FROM_WIN32(nError), L"restoring the previous strongname value failed err = 0x%x: %ws", nError, GetErrorString(nError));
                bRestoreFailed = true;
            }
        }
        else
        {
            nError = RegDeleteValueW(hRootKey, L"strongname");
            if (nError != ERROR_SUCCESS && nError != ERROR_FILE_NOT_FOUND)
            {
                LogReport(HRESULT_FROM_WIN32(nError), L"deleting the strongname value this attempt created failed err = 0x%x: %ws", nError, GetErrorString(nError));
                bRestoreFailed = true;
            }
        }
        if (prevOem.present)
        {
            nError = RegSetValueEx(hRootKey, L"oem", 0, prevOem.type,
                prevOem.data.data(), (DWORD)prevOem.data.size());
            if (nError != ERROR_SUCCESS)
            {
                LogReport(HRESULT_FROM_WIN32(nError), L"restoring the previous oem value failed err = 0x%x: %ws", nError, GetErrorString(nError));
                bRestoreFailed = true;
            }
        }
        else
        {
            nError = RegDeleteValueW(hRootKey, L"oem");
            if (nError != ERROR_SUCCESS && nError != ERROR_FILE_NOT_FOUND)
            {
                LogReport(HRESULT_FROM_WIN32(nError), L"deleting the oem value this attempt created failed err = 0x%x: %ws", nError, GetErrorString(nError));
                bRestoreFailed = true;
            }
        }

        nError = RegCloseKey(hRootKey);

        if (nError != ERROR_SUCCESS)
        {
            LogReport(HRESULT_FROM_WIN32(nError), L"RegCloseKey failed err = 0x%x: %ws", nError, GetErrorString(nError));
        }
        if (bRestoreFailed)
        {
            return ComponentRecordWriteIndeterminate;
        }
        return ComponentRecordWriteRestored;
    }

    nError = RegCloseKey(hRootKey);

    if (nError != ERROR_SUCCESS)
    {
        LogReport(HRESULT_FROM_WIN32(nError), L"RegCloseKey failed err = 0x%x: %ws", nError, GetErrorString(nError));
        return ComponentRecordCloseFailed;
    }
    return ComponentRecordWritten;
}

bool DevProps::RecordComponentRegKey(const PCWSTR because)
{
    // The component key is the only record tying the driver store
    // package to this component for consumers that run without the
    // source INF (DevProps::Init(false) -> GetComponentRegKey). Such a
    // record is honest only when it names a real package: the driver
    // store location must be resolved first (FindStrongName), and the
    // write must complete. A record cannot be fabricated for either
    // failure, so the consequence is logged HERE, at the point of
    // loss, with the verdict context that led to the attempt - and
    // NAMED BY THE STEP THAT FAILED, because the step decides the
    // consequence: nothing written strands THIS pass's package; a
    // failed replacement restores the previous record and leaves the
    // previous package locatable while this pass's package strands;
    // an indeterminate key strands BOTH until it is inspected; and a
    // close-only failure strands nothing (the record stands and the
    // line must not claim otherwise).
    // The pass verdicts that reached this point are unchanged either
    // way: the driver update and the package staging report what they
    // achieved, the record reports itself.
    // Naming discipline: every RECORD-STATUS consequence line carries
    // the staged package's own names (oem file, store location) so
    // cleanup can still discover it from the log alone; the one
    // refusal ahead of them - the unresolved driver store location -
    // has no store location to name, and reports through its own
    // error line above instead.
    if (!FindStrongName())
    {
        LogReport(S_OK, L"%ws: the component record for %ws was NOT written (%s): no driver store location could be resolved - a later uninstall that runs without the source INF will not find the package", WFUNCTION, GetComponentName().c_str(), because);
        return false;
    }
    switch (SetComponentRegKey())
    {
    case ComponentRecordWritten:
        return true;
    case ComponentRecordCloseFailed:
        LogReport(S_OK, L"%ws: the component record for %ws was written, but closing its key failed (%s; see the error line above) - the record stands", WFUNCTION, GetComponentName().c_str(), because);
        return true;
    case ComponentRecordOpenFailed:
        LogReport(S_OK, L"%ws: the component record for %ws was NOT written (%s): no component key could be opened or created - a later uninstall that runs without the source INF will not find the package (oem '%ws', store '%ws')", WFUNCTION, GetComponentName().c_str(), because, GetOemName(), GetStrongName());
        return false;
    case ComponentRecordCaptureFailed:
        LogReport(S_OK, L"%ws: the component record for %ws was NOT replaced (%s): the previous record could not be read back to make the replacement safe, so nothing was written and the key was left exactly as it was - it still names whichever package it named before; the package staged by this pass (oem '%ws', store '%ws') is not recorded and is reachable only through the source INF", WFUNCTION, GetComponentName().c_str(), because, GetOemName(), GetStrongName());
        return false;
    case ComponentRecordWriteRestored:
        LogReport(S_OK, L"%ws: the component record for %ws was NOT replaced (%s): a registry value write failed and the PREVIOUS record was restored verbatim - it still names the package it named before this pass; the package staged by this pass (oem '%ws', store '%ws') is not recorded and is reachable only through the source INF", WFUNCTION, GetComponentName().c_str(), because, GetOemName(), GetStrongName());
        return false;
    case ComponentRecordWriteIndeterminate:
    default:
        LogReport(S_OK, L"%ws: the component record for %ws is INDETERMINATE (%s): a registry value write failed AND the previous record could not be restored - the key's contents must be inspected before any uninstall relies on them; neither the previous package nor the package staged by this pass (oem '%ws', store '%ws') can be trusted as locatable from it", WFUNCTION, GetComponentName().c_str(), because, GetOemName(), GetStrongName());
        return false;
    }
}

bool DevProps::GetComponentRegKey()
{
    HKEY hRootKey;
    std::wstring rootkey = TEXT("SOFTWARE\\RedHat\\Virtio-Win\\Components\\");
    std::wstring dirkey = GetComponentName();// TEXT("vioscsi\0");
    rootkey += dirkey;
    LONG nError = ERROR_SUCCESS;

    nError = RegOpenKeyEx(HKEY_LOCAL_MACHINE, rootkey.c_str(), 0, KEY_ALL_ACCESS, &hRootKey);

    if (nError != ERROR_SUCCESS)
    {
        LogReport(HRESULT_FROM_WIN32(nError), L"RegOpenKeyEx failed err = 0x%x: %ws key %ws", nError, GetErrorString(nError), rootkey.c_str());
        return false;
    }

    DWORD SubKeysCount = 0;
    DWORD ValuesCount = 0;
    nError = RegQueryInfoKey(hRootKey, NULL, NULL, NULL, &SubKeysCount, NULL, NULL, &ValuesCount, NULL, NULL, NULL, NULL);
    if (nError == ERROR_SUCCESS)
    {
        std::wstring  strongname = TEXT("strongname");
        std::wstring  oemname = TEXT("oem");
        for (DWORD i = 0; i < ValuesCount; i++)
        {
            DWORD buffSize = 1024;
            wchar_t valueBuff[1024];
            DWORD subKeyCount = 0;
            HKEY hSubKey = hRootKey;
            RegEnumValue(hRootKey, i, valueBuff, &buffSize, NULL, NULL, NULL, NULL);

            std::wstring valueName = valueBuff;
            DWORD dwType = REG_SZ;
            wchar_t value[1024];
            DWORD value_length = 1024;
            nError = RegQueryValueEx(hRootKey, valueName.c_str(), NULL, &dwType, (LPBYTE)&value, &value_length);
            if (nError == ERROR_SUCCESS)
            {
                if ((wcscmp(valueName.c_str(), strongname.c_str()) == 0))
                {
                    m_InfName = value;
                    GetLongPathname();
                }
                else if (wcscmp(valueName.c_str(), oemname.c_str()) == 0)
                {
                    SetOemName(value, _tcslen(value));
                    FindStrongName();
                }
            }
            else
            {
                LogReport(HRESULT_FROM_WIN32(nError), L"RegQueryValueEx failed err = 0x%x: %ws", nError, GetErrorString(nError));
            }
        }
    }

    nError = RegDeleteKey(HKEY_LOCAL_MACHINE, rootkey.c_str());
    if (nError != ERROR_SUCCESS)
    {
        LogReport(HRESULT_FROM_WIN32(nError), L"RegDeleteKey failed err = 0x%x: %ws key = %ws", nError, GetErrorString(nError), rootkey.c_str());
    }

    nError = RegCloseKey(hRootKey);

    if (nError != ERROR_SUCCESS) {
        LogReport(HRESULT_FROM_WIN32(nError), L"RegCloseKey failed err = 0x%x: %ws", nError, GetErrorString(nError));
        return false;
    }

    return true;
}

DevDriver::DevDriver(const PCWSTR inf_name) : DevProps(inf_name), m_bRebootNeeded(false), m_pDiUninstallDriver(NULL)
{
    FindFunctions();
}

bool DevDriver::UnInstall(bool bKeepDevices)
{
    if (bKeepDevices)
    {
        // This uninstall runs in the OLD product's session while Windows
        // Installer executes RemoveExistingProducts on behalf of a major
        // upgrade. The deferred CA cannot read UPGRADINGPRODUCTCODE itself,
        // so the immediate ProcessPackages captured it into the
        // CustomActionData flags that led here.
        //
        // The ORDINARY REP-driven keep does not reach this branch: the
        // session's RemoveFiles has already deleted the product's own INF
        // files by the time the deferred CA runs, and with the
        // record-consuming fallback disabled the caller's Init(false) fails
        // first - Uninstall in CustomAction.cpp logs the keep-decision line
        // in that case (the same 'upgrade-driven removal: keeping the
        // devices' wording). This branch runs for the INF-present keeps (a
        // re-sequenced RemoveFiles in this session's own table, or a
        // future keep route that leaves the files - wherever REP itself
        // sits, this authored table runs RemoveFiles first).
        //
        // Keep the devices: the new product's Install() re-binds the present
        // devices in place via UpdateDriverForPlugAndPlayDevices with
        // INSTALLFLAG_FORCE, which preserves the connection GUID and every
        // per-connection setting attached to it - the connection name, the
        // binding enable/disable state, the static routes, the manual IPv6
        // addresses and the DNS-registration flag (verified empirically on
        // Server 2025 and Server 2016). Calling RemoveDevices() here would
        // delete the devnodes and orphan the NetCfg connections, forcing
        // the save/restore machinery to re-apply
        // - with known residual gaps - state that this upgrade never needed
        // to lose.
        //
        // Keep the driver store package as well: the devices keep running
        // from the driver store copy of this INF across the upgrade window,
        // and the new product's Install() stages its own package and
        // force-binds it on top. UnInstallOEMInf() here would delete a
        // package the devices may still be loading from - at best redundant
        // (the new install stages its own copy) and at worst a delayed
        // delete that asks for a reboot mid-upgrade.
        //
        // The component record survives too. The caller's Init ran with
        // the record-consuming fallback disabled (Uninstall in
        // CustomAction.cpp, bConsumeRecord = false), so a keep operation
        // that reaches here without the source INF no longer consumes the
        // registry key that ties the retained package to this component -
        // the one consumer that can still locate the package for a later
        // uninstall keeps its record.
        //
        // The rollback twins thread the same decision: when the related
        // product being removed is itself in-place-capable AND actually
        // installed its network driver feature (VIO_INPLACE_HOP, the
        // DeriveInPlaceHop verdict), ProcessPackages also ORs this bit into the
        // install CustomActionData, so RollbackInstall - which runs
        // UninstallPackages on a rolled-back install - keeps the devices
        // here as well, and the old product's RollbackUninstall re-binds
        // the old driver over the still-present devnodes (its
        // InstallPackages entry ignores the bit and always re-installs,
        // which is the correct rollback of an uninstall). A failed
        // upgrade therefore flips the driver back instead of removing
        // the devices mid-failure.
        LogReport(S_OK, L"%ws upgrade-driven removal: keeping the devices "
                 L"and the driver store package for %ws",
                 WFUNCTION, GetFullPath());
        return true;
    }
    RemoveDevices();
    UnInstallOEMInf();
    return true;
}

bool DevDriver::Install()
{
    bool bAnyUpdatedInPlace = false;
    DWORD Err = UpdateDriver(bAnyUpdatedInPlace);
    // True exactly when a SetupCopyOEMInf staging SUCCEEDED during this
    // pass: the package is then in the driver store for devices that
    // appear later, and the reinstall marking below belongs with that
    // fact - not with the update verdict, which keeps recording the
    // update pass alone. A staging that failed - like a pass that never
    // staged - leaves it false, and nothing is marked for a package
    // that did not land.
    bool bStagedForLater = false;

    if (Err == ERROR_NO_SUCH_DEVINST)
    {
        Err = InstallOEMInf();
        bStagedForLater = (Err == NO_ERROR);
    }
    else if ((Err != NO_ERROR) && !bAnyUpdatedInPlace)
    {
        // Staging on the failed pass, when nothing updated in place:
        // every attempted model was absent or failed, so the package
        // would otherwise never reach the driver store, and devices
        // that appear later would find no driver - the pre-multimodel
        // pass staged exactly in this case (its loop only escaped
        // through a successful update or the
        // ERROR_NO_SUCH_DEVINST fallthrough), and the per-model
        // rewrite accidentally dropped it. The retained error stays
        // the verdict: staging is bookkeeping for the package, not an
        // update of any present device. A successful staging is
        // recorded like the soft fallthrough above, so the staged
        // package stays reachable to a later uninstall without the
        // source INF. When at least one model DID update in place the
        // package is already in the store and this branch stays away -
        // the retained-failure path below owns the record there.
        if (InstallOEMInf() == NO_ERROR)
        {
            bStagedForLater = true;
            RecordComponentRegKey(L"the pass retained a failure and staged the package for devices that appear later");
        }
        else
        {
            LogReport(S_OK, L"%ws: staging after the failed pass did not complete; devices that appear later will find no package for %ws", WFUNCTION, GetFullPath());
        }
    }

    if ((Err == NO_ERROR) || (Err == ERROR_NO_SUCH_DEVINST))
    {
        // The success verdict: the package landed (a full update pass
        // or a staging whose result became the verdict), so the
        // non-present devices of this class are marked for reinstall
        // against it.
        MarkNonPresentDevicesForReinstall();
        RecordComponentRegKey(L"the install pass succeeded");
        return true;
    }

    // A retained-failure verdict with a SUCCESSFUL staging: the package
    // is in the driver store for devices that appear later, exactly as
    // in the soft fallthrough above, so those devices get the same
    // reinstall marking the success verdict gives them - INDEPENDENT
    // of the update verdict, which stays a failure and keeps reporting
    // itself as one below. Staging outlives the pass that produced it;
    // the marking exists to make the staged package meet the devices
    // that return, and withholding it here would leave exactly the
    // staged-for-later devices unmarked. The inverse is equally
    // binding: a staging that failed marks nothing (bStagedForLater
    // false - there is no package to mark against), and a pass that
    // never staged (bAnyUpdatedInPlace carried the package in through
    // the update call instead) marks nothing either.
    if (bStagedForLater)
    {
        MarkNonPresentDevicesForReinstall();
    }

    if (bAnyUpdatedInPlace)
    {
        // Failed verdict, but not a failed pass: at least one model was
        // re-bound to this INF, so the driver store holds the package
        // and the updated model's devices are running it. Record the
        // package names through the same bookkeeping the success path
        // uses (minus the reinstall marking of non-present devices: no
        // staging ran in this shape - the update call itself imported
        // the package - so there is no staging-success event to mark
        // on, and the marking stays tied to a package that landed FOR
        // LATER DEVICES, not to the update verdict alone): the
        // component key is the only record tying the store package to
        // this component, and a package-locating consumer that runs
        // without the INF file on disk (DevProps::Init(false) falls
        // back to GetComponentRegKey exactly then - a relocated or
        // removed INSTALLERDIR, or a later pass after the files are
        // gone) would find no entry and leave the partially installed
        // package unreachable in the driver store. No staging here:
        // the successful update call already imported the package, and
        // SetupCopyOEMInf would only re-find the same store copy.
        RecordComponentRegKey(L"the pass retained a failure but updated at least one model in place");
    }

    LogReport(HRESULT_FROM_WIN32(Err), L"Install failed err = 0x%x: %ws", Err, GetErrorString(Err));

    return false;
}

bool DevDriver::ScanForHardwareChanges(void)
{
    DEVINST     devInst;
    CONFIGRET   status = CR_SUCCESS;
    DWORD Err = S_OK;
    status = CM_Locate_DevNode(&devInst, NULL, CM_LOCATE_DEVNODE_NORMAL);

    if (status != CR_SUCCESS)
    {
        Err = CM_MapCrToWin32Err(status, ERROR_UNIDENTIFIED_ERROR);
        LogReport(HRESULT_FROM_WIN32(Err), L"CM_Locate_DevNode failed err = 0x%x: %ws", Err, GetErrorString(Err));
        return false;
    }

    status = CM_Reenumerate_DevNode(devInst, 0);

    if (status != CR_SUCCESS)
    {
        Err = CM_MapCrToWin32Err(status, ERROR_UNIDENTIFIED_ERROR);
        LogReport(HRESULT_FROM_WIN32(Err), L"CM_Reenumerate_DevNode failed wit err = 0x%x: %ws", Err, GetErrorString(Err));
        return false;
    }

    return true;
}

bool DevDriver::RemoveDevices(void)
{
    HDEVINFO DeviceInfoSet = INVALID_HANDLE_VALUE;
    DWORD i = 0;
    DWORD Err = S_OK;

    SP_DEVINFO_DATA DeviceInfoData;
    DWORD RegDataType;
    bool bRet = false;

    DeviceInfoSet = SetupDiGetClassDevs(GetClassGUID(),
        NULL,
        NULL,
        DIGCF_ALLCLASSES
    );

    if (DeviceInfoSet == INVALID_HANDLE_VALUE)
    {
        Err = GetLastError();
        LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiGetClassDevs failed err = 0x%x: %ws", Err, GetErrorString(Err));
        return false;
    }

    DeviceInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

    DWORD size = 0;

    while (SetupDiEnumDeviceInfo(DeviceInfoSet, i++, &DeviceInfoData))
    {
        if (!SetupDiGetDeviceRegistryProperty(DeviceInfoSet,
            &DeviceInfoData,
            SPDRP_HARDWAREID,
            &RegDataType,
            NULL,
            0,
            &size))
        {
            Err = GetLastError();
            if (Err == ERROR_INSUFFICIENT_BUFFER && size > 0)
            {
                std::unique_ptr< wchar_t[] > hwid_buf(new wchar_t[size]);
                if (SetupDiGetDeviceRegistryProperty(DeviceInfoSet,
                    &DeviceInfoData,
                    SPDRP_HARDWAREID,
                    &RegDataType,
                    (PBYTE)hwid_buf.get(),
                    size,
                    &size))
                {
                    if ((RegDataType == REG_MULTI_SZ) || size > 0)
                    {
                        std::vector<std::wstring> hwids;
                        std::vector<std::wstring> res;
                        hwids = MultiSzToVector(hwid_buf.get());
                        res = FindCommon(GetHWIDs(), hwids);
                        if (!res.empty())
                        {
                            for (auto it = begin(res); it != end(res); ++it)
                            {
                                bRet = true;
                                SP_REMOVEDEVICE_PARAMS removeParameters{0};
                                SP_DRVINFO_DATA DriverInfoData{0};
                                HKEY hKey = NULL;
                                DWORD RegDataLength;
                                DWORD RegDataType;
                                DWORD RegErr;

                                removeParameters.ClassInstallHeader.cbSize =
                                    sizeof(removeParameters.ClassInstallHeader);
                                removeParameters.ClassInstallHeader.InstallFunction =
                                    DIF_REMOVE;
                                removeParameters.Scope = DI_REMOVEDEVICE_GLOBAL;
                                removeParameters.HwProfile = 0;

                                SP_DEVINSTALL_PARAMS deviceInstallParams;
                                deviceInstallParams.cbSize = sizeof(SP_DEVINSTALL_PARAMS);

                                if (!SetupDiGetDeviceInstallParams(DeviceInfoSet, &DeviceInfoData, &deviceInstallParams))
                                {
                                    Err = GetLastError();
                                    LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiGetDeviceInstallParams failed err = 0x%x: %ws", Err, GetErrorString(Err));
                                    return false;
                                }
                                deviceInstallParams.FlagsEx |= (DI_FLAGSEX_INSTALLEDDRIVER | DI_FLAGSEX_ALLOWEXCLUDEDDRVS);

                                if (SetupDiSetDeviceInstallParams(DeviceInfoSet, &DeviceInfoData, &deviceInstallParams))
                                {
                                    if (!SetupDiBuildDriverInfoList(DeviceInfoSet, &DeviceInfoData, SPDIT_CLASSDRIVER))
                                    {
                                        Err = GetLastError();
                                        LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiBuildDriverInfoList failed err = 0x%x: %ws", Err, GetErrorString(Err));
                                        return FALSE;
                                    }
                                    DriverInfoData.cbSize = sizeof(DriverInfoData);
                                    if (!SetupDiEnumDriverInfo(DeviceInfoSet, &DeviceInfoData, SPDIT_CLASSDRIVER,
                                        0, &DriverInfoData)) 
                                    {
                                        Err = GetLastError();
                                        LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiEnumDriverInfo failed err = 0x%x: %ws", Err, GetErrorString(Err));
                                        return false;
                                    }
                                }
                                deviceInstallParams.FlagsEx &= ~(DI_FLAGSEX_INSTALLEDDRIVER | DI_FLAGSEX_ALLOWEXCLUDEDDRVS);
                                hKey = SetupDiOpenDevRegKey(DeviceInfoSet,
                                    &DeviceInfoData,
                                    DICS_FLAG_GLOBAL,
                                    0,
                                    DIREG_DRV,
                                    KEY_READ
                                );

                                if (hKey == INVALID_HANDLE_VALUE) {
                                    Err = GetLastError();
                                    LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiOpenDevRegKey failed err = 0x%x: %ws", Err, GetErrorString(Err));
                                    RegCloseKey(hKey);
                                    return false;
                                }

                                RegDataLength = sizeof(deviceInstallParams.DriverPath);
                                RegErr = RegQueryValueEx(hKey,
                                    REGSTR_VAL_INFPATH,
                                    NULL,
                                    &RegDataType,
                                    (PBYTE)deviceInstallParams.DriverPath,
                                    &RegDataLength
                                );

                                if ((RegErr != ERROR_SUCCESS) || (RegDataType != REG_SZ))
                                {
                                    Err = GetLastError();
                                    LogReport(HRESULT_FROM_WIN32(Err), L"RegQueryValueEx failed err = 0x%x: %ws", RegErr, GetErrorString(RegErr));
                                    RegCloseKey(hKey);
                                    return false;
                                }

                                SetOemName(deviceInstallParams.DriverPath, RegDataLength);

                                SetupDiSetClassInstallParams(DeviceInfoSet, &DeviceInfoData,
                                    &removeParameters.ClassInstallHeader,
                                    sizeof(removeParameters));

                                if (!SetupDiCallClassInstaller(DIF_REMOVE, DeviceInfoSet, &DeviceInfoData))
                                {
                                    Err = GetLastError();
                                    LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiCallClassInstaller failed err = 0x%x: %ws", Err, GetErrorString(Err));
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    SetupDiDestroyDeviceInfoList(DeviceInfoSet);

    return bRet;
}


HDEVINFO DevDriver::FindNonPresentDevices()
{
    HDEVINFO DeviceInfoSet = INVALID_HANDLE_VALUE;
    HDEVINFO ExistingNonPresentDevices = INVALID_HANDLE_VALUE;
    DWORD i, Err;
    SP_DEVINFO_DATA DeviceInfoData;
    DWORD RegDataType;
    BOOL bRet;
    ULONG Status, Problem;
    TCHAR DeviceInstanceId[MAX_DEVNODE_ID_LEN];

    DeviceInfoSet = SetupDiGetClassDevs(GetClassGUID(),
        NULL,
        NULL,
        DIGCF_ALLCLASSES
    );

    if (DeviceInfoSet == INVALID_HANDLE_VALUE)
    {
        Err = GetLastError();
        LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiGetClassDevs failed err = 0x%x: %ws", Err, GetErrorString(Err));
        return INVALID_HANDLE_VALUE;
    }

    DeviceInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

    Err = NO_ERROR;
    bRet = FALSE;

    i = 0;

    DWORD size = 0;
    while (SetupDiEnumDeviceInfo(DeviceInfoSet, i++, &DeviceInfoData))
    {

        if (!SetupDiGetDeviceRegistryProperty(DeviceInfoSet,
            &DeviceInfoData,
            SPDRP_HARDWAREID,
            &RegDataType,
            NULL,
            0,
            &size))
        {
            Err = GetLastError();
            if (Err == ERROR_INSUFFICIENT_BUFFER && size > 0)
            {
                std::unique_ptr< wchar_t[] > hwid_buf(new wchar_t[size]);
                if (SetupDiGetDeviceRegistryProperty(DeviceInfoSet,
                    &DeviceInfoData,
                    SPDRP_HARDWAREID,
                    &RegDataType,
                    (PBYTE)hwid_buf.get(),
                    size,
                    &size)) 
                {
                    if ((RegDataType == REG_MULTI_SZ) || size > 0) 
                    {
                        std::vector<std::wstring> hwids;
                        std::vector<std::wstring> res;
                        hwids = MultiSzToVector(hwid_buf.get());
                        res = FindCommon(GetHWIDs(), hwids);
                        if (!res.empty())
                        {
                            for (auto it = begin(res); it != end(res); ++it)
                            {
                                bRet = TRUE;

                                if (CR_SUCCESS != CM_Get_DevNode_Status(&Status,
                                    &Problem,
                                    (DEVNODE)DeviceInfoData.DevInst,
                                    0))
                                {
                                    if (ExistingNonPresentDevices == INVALID_HANDLE_VALUE)
                                    {
                                        ExistingNonPresentDevices =
                                            SetupDiCreateDeviceInfoList(NULL, NULL);

                                        if (ExistingNonPresentDevices == INVALID_HANDLE_VALUE)
                                        {
                                            Err = GetLastError();
                                            LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiCreateDeviceInfoList failed err = 0x%x: %ws", Err, GetErrorString(Err));

                                            bRet = FALSE;
                                            break;
                                        }
                                    }
                                    std::unique_ptr< wchar_t[] > dev_id(new wchar_t[MAX_DEVNODE_ID_LEN]);

                                    if (!SetupDiGetDeviceInstanceId(DeviceInfoSet,
                                        &DeviceInfoData,
                                        DeviceInstanceId,
                                        sizeof(DeviceInstanceId) / sizeof(TCHAR),
                                        NULL))
                                    {
                                        Err = GetLastError();
                                        LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiGetDeviceInstanceId failed err = 0x%x: %ws", Err, GetErrorString(Err));
                                        bRet = FALSE;
                                        break;
                                    }

                                    if (!SetupDiOpenDeviceInfo(ExistingNonPresentDevices,
                                        DeviceInstanceId,
                                        NULL,
                                        0,
                                        NULL))
                                    {
                                        Err = GetLastError();
                                        LogReport(HRESULT_FROM_WIN32(Err), L"SetupDiOpenDeviceInfo failed err = 0x%x: %ws", Err, GetErrorString(Err));
                                        bRet = FALSE;
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    SetupDiDestroyDeviceInfoList(DeviceInfoSet);

    if ((Err != NO_ERROR) &&
        (ExistingNonPresentDevices != INVALID_HANDLE_VALUE))
    {
        SetupDiDestroyDeviceInfoList(ExistingNonPresentDevices);
        ExistingNonPresentDevices = INVALID_HANDLE_VALUE;
    }

    return ExistingNonPresentDevices;
}

VOID DevDriver::MarkDevicesAsNeedReinstall(
    _In_ HDEVINFO DeviceInfoSet
)
{
    SP_DEVINFO_DATA DeviceInfoData{0};

    DeviceInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

    for (DWORD i = 0;
        SetupDiEnumDeviceInfo(DeviceInfoSet, i, &DeviceInfoData);
        i++)
    {
        DWORD ConfigFlags, RegDataType;

        if (SetupDiGetDeviceRegistryProperty(DeviceInfoSet,
            &DeviceInfoData,
            SPDRP_CONFIGFLAGS,
            &RegDataType,
            (PBYTE)&ConfigFlags,
            sizeof(ConfigFlags),
            NULL)
            && (RegDataType == REG_DWORD))
        {
            ConfigFlags |= CONFIGFLAG_REINSTALL;
            SetupDiSetDeviceRegistryProperty(DeviceInfoSet,
                &DeviceInfoData,
                SPDRP_CONFIGFLAGS,
                (PBYTE)&ConfigFlags,
                sizeof(ConfigFlags)
            );
        }
    }
}

void DevDriver::MarkNonPresentDevicesForReinstall()
{
    HDEVINFO NonPresentDevs = INVALID_HANDLE_VALUE;
    NonPresentDevs = FindNonPresentDevices();
    if (NonPresentDevs != INVALID_HANDLE_VALUE)
    {
        MarkDevicesAsNeedReinstall(NonPresentDevs);
        SetupDiDestroyDeviceInfoList(NonPresentDevs);
    }
}

DWORD DevDriver::UpdateDriver(bool& bAnyUpdatedInPlace)
{
    bAnyUpdatedInPlace = false;
    const wchar_t* pInf = GetFullPath();

    if (!pInf)
    {
        return ERROR_NO_SUCH_DEVINST;
    }

    // UpdateDriverForPlugAndPlayDevices only touches the devices that
    // match the single HardwareId it is given ("installs updated
    // drivers for devices that match the hardware ID", newdev.h) - it
    // does not force the INF's other models onto their devices - so
    // every model hardware ID gets its own call, and the pass ends
    // only when all of them ran. Stopping at the first success leaves
    // a mixed fleet (a transitional DEV_1000 adapter next to a modern
    // DEV_1041 one) half-updated while the pass reports success. The
    // rollback rebind (RollbackUninstall -> InstallPackages ->
    // Install -> here) must flip every model back for the same reason
    // and runs this same code, so it inherits the same behavior.
    const std::vector<std::wstring> hwids = GetHWIDs();
    size_t updated = 0;
    size_t absent = 0;
    size_t attempted = 0;
    DWORD FailErr = NO_ERROR;
    std::vector<std::wstring> failed;

    for (const auto& hwid : hwids)
    {
        if (hwid.empty())
        {
            continue;
        }
        ++attempted;

        // The reboot requirement belongs to the whole pass, not to the
        // last call: per the newdev.h Remarks, a caller that runs
        // several updates should "save any TRUE restart status value
        // received and then prompt for a restart after the final call
        // has returned". Each call gets a fresh flag that is OR-ed
        // into m_bRebootNeeded, so a later reboot-free call cannot
        // clear an earlier requirement.
        BOOL bRebootRequired = FALSE;
        BOOL bUpdated = UpdateDriverForPlugAndPlayDevices(NULL,
            hwid.data(), pInf, INSTALLFLAG_FORCE, &bRebootRequired);

        m_bRebootNeeded |= bRebootRequired;

        if (bUpdated)
        {
            // TRUE means "a device was upgraded to the specified
            // driver".
            ++updated;
            bAnyUpdatedInPlace = true;
            continue;
        }

        DWORD Err = GetLastError();

        if (Err == ERROR_NO_SUCH_DEVINST)
        {
            // ERROR_NO_SUCH_DEVINST: "The value specified for HardwareId
            // does not match any device on the system. That is, the
            // device is not plugged in." A model with no present device
            // is a benign skip, not a failure - and never a reason to
            // stop: later models may still be present.
            ++absent;
            continue;
        }

        if (Err == NO_ERROR)
        {
            // FALSE promised a retrievable error; a FALSE without one
            // is not a success. Retain it as a failure of an unknown
            // cause instead of letting it read as NO_ERROR.
            Err = ERROR_UNIDENTIFIED_ERROR;
        }

        // Every other error is retained: the model failed to update.
        // ERROR_NO_SUCH_DEVINST above is the only documented "absent"
        // outcome, so any other error leaves this model without an
        // update verdict - its devices, if any, keep the old driver.
        // The notable documented neighbor, ERROR_NO_MORE_ITEMS, is no
        // skip either: the documentation ties it to a match that was
        // "not a better match than the current driver and the caller
        // did not specify the INSTALLFLAG_FORCE flag", and this pass
        // always passes INSTALLFLAG_FORCE - if it still appears, a
        // present device stayed on the old driver. Each failed model
        // is collected and the loop keeps going, so one model's
        // failure cannot hide another's outcome.
        failed.push_back(hwid);
        if (failed.size() == 1)
        {
            FailErr = Err;
        }
        LogReport(HRESULT_FROM_WIN32(Err), L"UpdateDriverForPlugAndPlayDevices for %ws failed err = 0x%x: %ws", hwid.data(), Err, GetErrorString(Err));
    }

    if (!failed.empty())
    {
        std::wstring failedIds;
        for (const auto& failedId : failed)
        {
            if (!failedIds.empty())
            {
                failedIds += L", ";
            }
            failedIds += failedId;
        }
        LogReport(HRESULT_FROM_WIN32(FailErr), L"%ws: updated %d model(s) of %ws in place, %d model(s) not present, %d model(s) FAILED to update: %ws (first err = 0x%x: %ws)",
            WFUNCTION, (int)updated, pInf, (int)absent, (int)failed.size(), failedIds.c_str(), FailErr, GetErrorString(FailErr));
        return FailErr;
    }

    if (bAnyUpdatedInPlace)
    {
        LogReport(S_OK, L"%ws updated %d model(s) of %ws in place, %d model(s) not present",
            WFUNCTION, (int)updated, pInf, (int)absent);
        return NO_ERROR;
    }

    // Nothing was updated in place: Install() stages the package
    // instead, for devices that appear later. Distinguish the two
    // shapes: the count below names the models actually attempted
    // (empty INF entries are never attempted), and zero attempted
    // calls means the INF exposed no usable model hardware ID at all,
    // so even a present device never had a matching call.
    if (attempted == 0)
    {
        LogReport(S_OK, L"%ws: %ws exposes no model hardware ID", WFUNCTION, pInf);
    }
    else
    {
        LogReport(S_OK, L"%ws: no present device matches any of the %d attempted model(s) of %ws", WFUNCTION, (int)attempted, pInf);
    }
    return ERROR_NO_SUCH_DEVINST;
}

DWORD DevDriver::InstallOEMInf()
{
    const wchar_t* pInf = GetFullPath();
    DWORD Err = ERROR_FILE_NOT_FOUND;
    if (pInf)
    {
        DWORD size = MAX_PATH;
        std::unique_ptr< wchar_t[] > val_buf(new wchar_t[size]);
        PWSTR oem_name = nullptr;
        if (!SetupCopyOEMInf(pInf, NULL, SPOST_PATH, 0, val_buf.get(), size, &size, &oem_name))
        {
            Err = GetLastError();
            LogReport(HRESULT_FROM_WIN32(Err), L"SetupCopyOEMInf failed err = 0x%x: %ws", Err, GetErrorString(Err));
        }
        else
        {
            SetOemName(oem_name, _tcslen(oem_name));
            return NO_ERROR;
        }
    }
    return Err;
}

DWORD DevDriver::UnInstallOEMInf()
{
    const wchar_t* pOem = nullptr;

    if (m_pDiUninstallDriver == NULL)
    {
        pOem = GetOemName();
        if (pOem && SetupUninstallOEMInf(pOem, 0, NULL))
        {
            return NO_ERROR;
        }
    }
    else
    {
        pOem = GetStrongName();
        if (pOem && m_pDiUninstallDriver(NULL, pOem, 0/*DIURFLAG_NO_REMOVE_INF*/, &m_bRebootNeeded))
        {
            return NO_ERROR;
        }
    }

    return ERROR_FILE_NOT_FOUND;
}

void DevDriver::FindFunctions()
{
    HINSTANCE hModDll = LoadLibrary(L"newdev.dll");

    if (hModDll != NULL)
    {
        m_pDiUninstallDriver = (DiUninstallDriverProto)GetProcAddress(hModDll, "DiUninstallDriverW");
        FreeLibrary(hModDll);
    }
}

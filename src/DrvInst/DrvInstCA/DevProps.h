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
#pragma once
#include "stdafx.h"

const PCWSTR CLASS_GUID = _TEXT("ClassGUID");
const PCWSTR CLASS_TYPE = _TEXT("Class");
const PCWSTR CATALOG_FILE = _TEXT("CatalogFile");
const PCWSTR DRIVER_VERSION = _TEXT("DriverVer");
const PCWSTR DRIVER_HWID = _TEXT("hardware-id");
const PCWSTR MANUFACTURER = _TEXT("Manufacturer");
const PCWSTR PROVIDER = _TEXT("Provider");
const PCWSTR VERSION = _TEXT("Version");
const PCWSTR DRIVERVER = _TEXT("DriverVer");
const PCWSTR SOURCEDISKSFILES = _TEXT("SourceDisksFiles");

const PCWSTR DRIVER_VERSION_FORMAT = _TEXT("%hhu/%hhu/%u:%u.%u.%u.%u"); //07/04/2023,100.94.104.24700

typedef struct _DRV_VERSION
{
    UCHAR mm;
    UCHAR dd;
    UINT yy;
    UINT osver;
    UINT rhelver;
    UINT magic;
    UINT build;
}DRV_VERSION, * PDRV_VERSION;

// The outcome of a component-key write, naming the step that decided
// it - the caller's consequence log is honest only if it knows WHICH
// step failed. OpenFailed: no key could be opened or created, nothing
// was written. CaptureFailed: the key opened but one of the previous
// record's two load-bearing values could not be read back, so a
// replacement could not be made safe - nothing was written and the key
// is left exactly as it was. WriteRestored: at least one NEW value
// write failed, and the previous record was restored verbatim - the
// key again names the package it named before the attempt. Write-
// Indeterminate: a new value write failed AND the previous record
// could not be restored - the key is in an unknown state and must be
// inspected; no consumer may trust either package's names from it.
// CloseFailed: every value write succeeded and only the final
// RegCloseKey failed - the record IS on the registry and locates the
// package, so it counts as written. Written: the record is complete.
// Declared BEFORE DevProps: SetComponentRegKey returns it from its
// member declaration.
enum ComponentRecordStatus {
    ComponentRecordOpenFailed,
    ComponentRecordCaptureFailed,
    ComponentRecordWriteRestored,
    ComponentRecordWriteIndeterminate,
    ComponentRecordCloseFailed,
    ComponentRecordWritten,
};

class DevProps
{
public:
    DevProps(const PCWSTR inf_name);
    // bConsumeRecord: whether Init(false) may fall back to the
    // record-CONSUMING registry lookup (GetComponentRegKey seeds this
    // object from the component key and deletes it) when the source
    // INF is gone. True for the uninstall that removes the package -
    // the record exists to make it removable and dies with it. False
    // for keep operations, which retain the package and must retain
    // the record that locates it for a later pass; with the INF gone
    // such an Init fails while leaving the record untouched.
    bool Init(bool bInstall = true, bool bConsumeRecord = true );
    ~DevProps() {};
    const wchar_t* GetFullPath();
    LPCGUID GetClassGUID();
    std::vector<std::wstring> GetHWIDs();
    const wchar_t* GetClassName();
    const wchar_t* GetOemName();
    bool SetOemName(const wchar_t* name, size_t size);
    const wchar_t* GetStrongName();
    bool SetStrongName(const wchar_t* name, size_t size);
    const wchar_t* GetProviderName();
    const wchar_t* GetCatalogFile();
    PDRV_VERSION GetDriverVersion();
    std::wstring GetComponentName();

    std::vector<std::wstring> MultiSzToVector(const wchar_t* buf);
    std::vector<std::wstring> FindCommon(std::vector<std::wstring> lval, std::vector<std::wstring> rval);
private:
    bool GetLongPathname();
    bool FileExists();
    std::wstring GetInfVersion(const PCWSTR pKey);
    void ObtainClassGUIDandName();
    std::wstring ObtainDevVersion();
    void GetClass();
    void GetVersion();
    void GetCatalog();
    void GetProvider();
    void ObtainDevHWIDs();
    void GetSrcFiles();
protected:
    ComponentRecordStatus SetComponentRegKey(void);
    bool GetComponentRegKey(void);
    // Resolve the package's driver store location and write the
    // component key that ties it to this component. Refuses to claim
    // completion when the record could not be written or completed:
    // the store location must be resolved first (FindStrongName), and
    // SetComponentRegKey reports WHICH step failed (OpenFailed, an
    // incomplete value write, or only the close) so the consequence
    // logged at the point of loss - with the caller-supplied verdict
    // context - names the truth for each case: a nothing-written record
    // strands the package for a later uninstall without the source INF;
    // an incomplete one may; a close-only failure stands as written.
    // The pass verdict is never changed by the record's outcome - the
    // driver update reports what it achieved.
    bool RecordComponentRegKey(const PCWSTR because);
    bool FindStrongName(void);
    bool FindOemFile();

private:
    std::wstring m_InfName;
    std::wstring m_OemName;
    std::wstring m_FullPath;
    std::wstring m_StrongName;
    GUID m_ClassGUID;
    std::wstring m_ClassName;
    std::wstring m_CatalogFile;
    std::wstring m_Provider;
    std::vector<std::wstring> m_HWID;
    std::vector<std::wstring> m_SrcFiles;
    DRV_VERSION m_DriverVersion;
};

typedef BOOL(WINAPI* DiUninstallDriverProto)(
    _In_opt_  HWND hwndParent,
    _In_      LPCWSTR InfPath,
    _In_      DWORD Flags,
    _Out_opt_ PBOOL NeedReboot);

class DevDriver : public DevProps
{
public:
    DevDriver(const PCWSTR inf_name);
    bool Install();
    // bKeepDevices: the removal is performed by RemoveExistingProducts on
    // behalf of a major upgrade - keep the devices (and the driver store
    // package) so the new product re-binds them in place. See the
    // implementation for the rationale.
    bool UnInstall(bool bKeepDevices);
    ~DevDriver() {};
    bool IsRebootNeeded(void) { return m_bRebootNeeded; }
    static bool ScanForHardwareChanges(void);
private:
    DWORD InstallOEMInf();
    DWORD UnInstallOEMInf();
    // One UpdateDriverForPlugAndPlayDevices call per model hardware ID -
    // the API only touches the devices matching the ID it is given, and
    // stopping at the first success leaves the other models on the old
    // driver. bAnyUpdatedInPlace reports whether at least one model was
    // re-bound in place (the package is then in the driver store even
    // when the verdict is a retained failure). NO_ERROR: every model
    // either updated or absent. ERROR_NO_SUCH_DEVINST: no present device
    // matched any model, or the INF exposed no usable model hardware
    // ID - the two shapes are logged distinctly; Install() stages the
    // package instead. Otherwise the first retained error: a present
    // model failed to update, and every failed model is named in the
    // MSI log - and Install() stages the package for devices that
    // appear later whenever NO model updated in place (every attempt
    // was absent or failed), keeping the retained error as its verdict.
    DWORD UpdateDriver(bool& bAnyUpdatedInPlace);
    HDEVINFO FindNonPresentDevices();
    VOID MarkDevicesAsNeedReinstall(
        _In_ HDEVINFO DeviceInfoSet
    );
    // The shared reinstall-marking pass: finds this class's non-present
    // devices and sets CONFIGFLAG_REINSTALL on each, so they re-evaluate
    // against the freshly landed package when they appear. One
    // implementation, two policy call sites (Install): the success
    // verdict's site and the successful-staging site - never a marking
    // when staging itself failed or was never attempted, so a device
    // is never flagged for a package that is not in the driver store.
    // Non-fatal by design and silent on an empty find, exactly as the
    // inline code it replaces was.
    void MarkNonPresentDevicesForReinstall();

    bool RemoveDevices(void);
    void FindFunctions(void);
private:
    BOOL m_bRebootNeeded;
    DiUninstallDriverProto m_pDiUninstallDriver;
};

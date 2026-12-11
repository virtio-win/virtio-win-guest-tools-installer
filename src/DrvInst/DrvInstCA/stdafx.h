#pragma once

#include <string>
#include <vector>

#include <windows.h>
#include <newdev.h>
#include <SetupAPI.h>
#include <cfgmgr32.h>
#include <RegStr.h>

#include <msiquery.h>


#include <Wbemidl.h>
#include <comdef.h>
#include <assert.h>
#include "Wbemidl.h"
#include <atlbase.h>
#include <atlsafe.h>
#include "comutil.h"
#include <errno.h>



#include <codecvt>
#include<algorithm>
#include <system_error>
#include <strsafe.h>


// WiX Header Files:
#include <wcautil.h>
#include <strutil.h>

const int ERR_BUF_SIZE = 1024;

const int REBOOT_AFTER_INSTALL = 1;
const int REBOOT_AFTER_UNINSTALL = 2;
// ProcessPackages ORs this bit into the *uninstall* CustomActionData flags
// when Windows Installer removes this product on behalf of a major upgrade:
// during RemoveExistingProducts the old product's uninstall session carries
// UPGRADINGPRODUCTCODE, and only the immediate CA that builds the CA data
// can read it (a deferred CA sees nothing but CustomActionData). It is also
// OR'd into the *install* CustomActionData flags when the related product
// being removed is itself in-place-capable (VIO_INPLACE_HOP, set by the
// immediate DeriveInPlaceHop custom action when AppSearch found the
// InPlaceCapable registry marker the related product left and
// MsiQueryFeatureState proved that product installed its
// FE_network_driver feature): that data
// is shared by InstallDriverPackages and its rollback twin RollbackInstall,
// and the latter must keep the devices when a rolled-back upgrade would
// otherwise delete them mid-failure. The bit is never authored in the
// DriverInstallTable Flags column - the table carries only the reboot bits
// above. The deferred UninstallPackages honors it by keeping the devices
// and the driver store package instead of removing them; the deferred
// InstallPackages ignores it (the install path re-binds present devices
// in place and has nothing to keep).
const int KEEP_DEVICES_ON_UPGRADE = 4;

void LogReport(
    __in HRESULT hr,
    __in_z __format_string PCWSTR fmt, ...
);


#define WIDE2(x) L##x
#define WIDE1(x) WIDE2(x)
#define WFUNCTION WIDE1(__FUNCTION__)

const wchar_t* GetErrorString(DWORD Err);

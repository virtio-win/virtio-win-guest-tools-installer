#pragma once

// ---------------------------------------------------------------------------
// Resource ids of the configuration-hook scripts embedded by ConfigHook.rc.
//
// NUMERIC ids, shared between the .rc and the C++ launcher through this one
// header: the rc compiler's handling of string resource names is not
// uniform across toolset versions (an rc.exe run in the EWDK 26100 build
// round emitted a QUOTED .rc name with the quote characters inside the
// emitted name, which FindResourceW then missed with
// ERROR_RESOURCE_NAME_NOT_FOUND and a 1603 capture failure).  A numeric id
// is unambiguous in every rc.exe: the preprocessor substitutes the macro
// and the resource is addressed by ordinal.
//
// Keep the numbering stable: the resource streams are versioned with the
// scripts, but an ordinal is part of the DLL's binary surface.
// ---------------------------------------------------------------------------

#define CONFIG_HOOK_EXPORT_RESOURCE_ID  101
#define CONFIG_HOOK_RESTORE_RESOURCE_ID 102

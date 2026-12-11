<#
.SYNOPSIS
    Exports the network configuration of every netkvm (virtio) network
    adapter to a JSON file, keyed by MAC address.

.DESCRIPTION
    Companion tool for the one-time virtio-win upgrade transition window
    (<= 1.9.6x -> N): that upgrade removes and re-creates the netkvm
    devices, and a re-created device starts from Windows' default
    configuration - the connection name, the NIC binding states, the
    static IP/gateway/DNS setup and the manually added routes of every
    netkvm adapter are lost.  This script captures all of that into one
    JSON file before the upgrade; Restore-NetConfig.ps1 applies it back
    afterwards, matching adapters by MAC address (names, ifIndex values
    and interface GUIDs all change across the churn, MACs do not).

    From version N onward the installer preserves the network
    configuration natively across upgrades and these scripts are not
    needed; they exist so proactive administrators lose nothing on the
    one remaining churned hop.

    What is captured, per netkvm adapter (keyed by MAC):
      - the connection name
      - the state of the hardening-relevant binding components
        (ms_lltdio, ms_rspndr, ms_pacer, ms_server, ms_lldp, ms_tcpip6)
      - static (manual-origin) IPv4 and IPv6 addresses with prefix
        lengths - automatic, DHCP and link-local addresses are never
        captured, the stack re-creates them itself
      - IPv4/IPv6 default gateway(s) with their route metrics and their
        store (manually configured gateways only - DHCP or
        router-advertisement learned default routes are never captured,
        the stack re-learns them), and the per-family interface metric
      - manually added routes (protocol NetMgmt) for IPv4 and IPv6 with
        their metrics and their store (persistent vs active-only)
      - the DNS server lists (IPv4 and IPv6) with their origin, read
        from the per-interface NameServer registry value: manually
        configured lists are restored by Restore-NetConfig.ps1,
        lease-provided lists are recorded as such and never applied
        (a new lease brings its own servers back), the DNS
        registration flag (RegisterThisConnectionsAddress) and the
        NetBIOS option

    Failure discipline: every read is checked.  A failed read is a
    visible error that aborts the export - it never becomes a
    silently-empty field in the output file.  The output file is only
    written after every read of every adapter succeeded (staged to a
    per-invocation temp file and moved into place), so a failed export
    can never truncate or degrade an existing backup either.  Fields that are
    legitimately empty (no static routes, no DNS servers, ...) are
    recorded as empty lists - the difference is that their reads
    succeeded.  The one emptiness that is policy, not data - no netkvm
    adapters at all - is fatal unless -AllowEmpty is set (above).

.PARAMETER Path
    Output file.  Default: C:\ProgramData\Virtio-Win\netconfig-backup.json
    (the same path Restore-NetConfig.ps1 reads by default, so both
    scripts run without arguments).

.PARAMETER Components
    Binding component IDs to capture, in output order.  Default: the six
    hardening-relevant components.  Override to capture a different set
    (an unknown component ID fails the export loudly - see the failure
    discipline above).  Comma-joined values are accepted and split
    ('-Components ms_lltdio,ms_rspndr' works through 'powershell -File',
    which does not split array parameters itself).

.PARAMETER AllowEmpty
    Without this switch, a machine with no netkvm adapters is a hard
    export failure - the interactive-administrator contract (the operator
    wants to KNOW that nothing was captured).  With the switch, the same
    machine yields a VALID EMPTY document (Adapters: []) and exit code 0:
    the installer's configuration hook drives this script on every
    qualifying upgrade flow, including on tools-only machines with no
    virtio network adapters, where "nothing to capture" is a success and
    must never fail an install.  Restore-NetConfig.ps1 treats an empty
    Adapters array as "nothing to restore" and exits 0 as well, so the
    empty document round-trips through the whole mechanism.

.EXAMPLE
    PS C:\> .\Export-NetConfig.ps1
    Captures every netkvm adapter into the default file.

.EXAMPLE
    PS C:\> .\Export-NetConfig.ps1 -Path E:\pre-upgrade\netconfig.json
    Captures into a custom location (copy the file off the machine, or
    at least off the system disk, for belt and braces).

.NOTES
    Requires an elevated PowerShell.  PowerShell 5.1 compatible (Windows
    Server 2016 through Windows Server 2025).  No dependencies beyond
    built-in cmdlets.  Exit codes: 0 = export written, 1 = failure (no
    output file written).
    Supported environments: English-locale Windows - the benign
    'no matching objects found' read outcome is recognized by its
    English message text (Invoke-CimRead); on a localized guest every
    benign absence hard-fails the export instead of being read as
    empty, which is visible and safe but not zero-exit.
#>

[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Path = (Join-Path $env:ProgramData 'Virtio-Win\netconfig-backup.json'),
    [string[]]$Components = @('ms_lltdio', 'ms_rspndr', 'ms_pacer', 'ms_server', 'ms_lldp', 'ms_tcpip6'),
    [switch]$AllowEmpty
)

$ErrorActionPreference = 'Stop'
$ScriptVersion = '1.0.0'

# ---------------------------------------------------------------------------
# Output helpers
# ---------------------------------------------------------------------------

function Write-Banner {
    param([string]$Text)
    Write-Host ''
    Write-Host $Text -ForegroundColor Cyan
}

function Fail-Export {
    # The single failure exit of the export: prints the context and the
    # reason, states explicitly that nothing was written, exits nonzero.
    param([string]$Context, [string]$Reason)
    Write-Host ''
    Write-Host '====================== EXPORT FAILED ======================' -ForegroundColor Red
    Write-Host "  $Context" -ForegroundColor Red
    Write-Host "  $Reason" -ForegroundColor Red
    Write-Host '  A failed read aborts the export: no output file has been'    -ForegroundColor Red
    Write-Host '  written, and any existing backup file is untouched.'        -ForegroundColor Red
    Write-Host '==========================================================' -ForegroundColor Red
    exit 1
}

# ---------------------------------------------------------------------------
# Small shared helpers
# ---------------------------------------------------------------------------

function ConvertTo-MacKey {
    # Canonical comparison form of a MAC address: uppercase hex, no
    # separators, so '52-54-00-12-34-57', '52:54:00:12:34:57' and
    # '525400123457' all compare equal.
    param([string]$MacAddress)
    if ([string]::IsNullOrWhiteSpace($MacAddress)) { return $null }
    return ($MacAddress.Trim().ToUpperInvariant() -replace '[:-]', '')
}

function ConvertTo-RouteKey {
    # Identity of a route for store classification: prefix + next hop,
    # lowercased, with the on-link next-hop spellings (empty, 0.0.0.0, ::)
    # collapsed to one token.  The active view and the persistent store
    # do not reliably spell an on-link route the same way, and a raw
    # string comparison would misclassify a persistent on-link route as
    # active-only.
    param([string]$Prefix, [string]$NextHop)
    $nh = "$NextHop".Trim().ToLowerInvariant()
    if ($nh -eq '' -or $nh -eq '0.0.0.0' -or $nh -eq '::') { $nh = 'on-link' }
    return ("$Prefix".Trim().ToLowerInvariant() + '|' + $nh)
}

function ConvertTo-Array {
    # Normalizes a possibly-$null read result to a true empty array:
    # @($null) would be a ONE-element array holding $null, which would
    # masquerade as a phantom record downstream - the exact
    # silently-wrong-data class this tool must never produce.  Every
    # collection-typed read result goes through here.  The comma
    # operator keeps the array intact through the output stream.
    param($Value)
    if ($null -eq $Value) { return ,@() }
    return ,@($Value)
}

function Invoke-CimRead {
    # Runs one read with -ErrorAction Stop semantics.  A CIM "no matching
    # objects found" outcome is returned as $null: for a filtered query
    # that simply means the query matched nothing, and every caller
    # decides for itself whether an empty result is a legitimate
    # "nothing configured" or a hard failure.  ANY other error is a hard
    # export failure - a failed read must never become a silently-empty
    # field in the output file.
    # (The scriptblock runs under dynamic scoping: it may reference
    # variables of its defining scope, which is by design here.  Keep
    # this function's own locals limited to $Context, $Query and
    # $message - a local sharing a name with a caller's variable would
    # shadow it for the query.)
    # The no-match outcome is recognized by its ENGLISH message text;
    # supported environments are English-locale Windows (see the NOTES)
    # - on a localized guest a benign absence hard-fails the export
    # instead of being read as empty, the safe direction.
    param([string]$Context, [scriptblock]$Query)
    try {
        return & $Query
    } catch {
        $message = "$($_.Exception.Message)"
        if ($message -like '*No matching*objects found*') { return $null }
        Fail-Export -Context $Context -Reason "the read failed: $message"
    }
}

function Get-SingleResult {
    # Enforces the singular-read contract: reads that must return exactly
    # one object (a binding state, an IP interface, a DNS client row, the
    # WMI adapter configuration) fail the export when they return zero
    # or more than one - an unexpected emptiness is a failed read, not
    # data.  A $null input (the read matched nothing) counts as zero.
    param([string]$Context, $Result, [string]$What)
    if ($null -eq $Result) {
        Fail-Export -Context $Context -Reason "no $What was returned where exactly one is required - this is a failed read, not an empty configuration."
    }
    $array = @($Result)
    if ($array.Count -gt 1) {
        Fail-Export -Context $Context -Reason "$($array.Count) $What were returned where exactly one is required."
    }
    return $array[0]
}

function Assert-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Write-Host 'EXPORT FAILED: this script must run in an elevated PowerShell (as administrator).' -ForegroundColor Red
        exit 1
    }
}

function Get-NetkvmAdapters {
    # The netkvm (virtio) adapters, identified without relying on the
    # connection name, the ifIndex or the interface GUID - all of those
    # change across the upgrade churn.  InterfaceDescription is the
    # stable identifier ('Red Hat VirtIO Ethernet Adapter'); ServiceName
    # and the PCI vendor ID are matched as well for environments where
    # the description differs.  The management NIC (e1000 or similar) is
    # never matched.
    # Returns an EMPTY array when no netkvm adapter exists - whether an
    # empty result is a hard failure or an -AllowEmpty success is the
    # caller's policy, decided in main (a NIC-less machine must be able
    # to fail OR to succeed with an empty document, and only main knows
    # which).
    $all = ConvertTo-Array -Value (Invoke-CimRead -Context 'adapter enumeration (Get-NetAdapter)' -Query {
        Get-NetAdapter -ErrorAction Stop
    })
    $netkvm = @($all | Where-Object {
        ($_.InterfaceDescription -like '*VirtIO*') -or
        ($_.ServiceName -eq 'netkvm') -or
        ($_.PnPInstanceID -like 'PCI\VEN_1AF4*')
    } | Sort-Object MacAddress)
    return $netkvm
}

function Get-PersistentRouteKeys {
    # The PERSISTENT-store view of the route table, needed to tell
    # persistent routes apart from active-only ones (the default
    # Get-NetRoute view is the active store).  The persistent store is
    # not the registry - it lives in the NetTCPIP provider and is
    # reachable through 'Get-NetRoute -PolicyStore PersistentStore'.
    # The identity of a persistent entry is scoped to the INTERFACE it
    # belongs to: the keys are InterfaceIndex + (DestinationPrefix,
    # NextHop).  A machine-wide (prefix, next hop) key would let NIC
    # A's persistent route to a prefix classify NIC B's active-only
    # route to the same prefix as 'Persistent' (cross-keying) - the
    # store of a route is a property of the adapter that carries it,
    # never of the machine.  On-link next hops stay normalized per
    # entry by ConvertTo-RouteKey.
    # A failure here fails the export: without the store view every
    # route's store class would be a guess.
    param([string]$Context)
    $persistent = ConvertTo-Array -Value (Invoke-CimRead -Context "$Context (persistent route store, Get-NetRoute -PolicyStore PersistentStore)" -Query {
        Get-NetRoute -PolicyStore PersistentStore -ErrorAction Stop
    })
    $keys = @{}
    foreach ($route in $persistent) {
        $prefix = "$($route.DestinationPrefix)"
        if ($prefix) {
            $keys[("$([int]$route.InterfaceIndex)|" +
                (ConvertTo-RouteKey -Prefix $prefix -NextHop "$($route.NextHop)"))] = $true
        }
    }
    return $keys
}

# ---------------------------------------------------------------------------
# Per-address-family capture
# ---------------------------------------------------------------------------

function Export-AddressFamily {
    # Captures the IPv4 or IPv6 configuration of one adapter.  Returns a
    # PSCustomObject for the JSON file.  'Present' is false only for an
    # IPv6 interface that does not exist (ms_tcpip6 unbound on the
    # adapter - an expected hardened state, recorded as such); a missing
    # IPv4 interface is a hard failure: the captured v4 configuration is
    # the point of the exercise and silently skipping it is exactly the
    # silently-empty field this tool must never write.
    # $SettingId is the interface GUID from
    # Win32_NetworkAdapterConfiguration - it names the per-interface
    # Tcpip/Tcpip6 registry keys the DNS origin is read from.
    param($Adapter, [string]$AddressFamily, [hashtable]$PersistentKeys, [string]$SettingId)

    $context = "adapter $($Adapter.MacAddress) ($($Adapter.Name)), $AddressFamily"
    $defaultPrefix = '0.0.0.0/0'
    if ($AddressFamily -eq 'IPv6') { $defaultPrefix = '::/0' }

    $interfaces = ConvertTo-Array -Value (Invoke-CimRead -Context "$context (Get-NetIPInterface)" -Query {
        Get-NetIPInterface -InterfaceIndex $Adapter.ifIndex -AddressFamily $AddressFamily -ErrorAction Stop
    })
    if ($interfaces.Count -eq 0) {
        if ($AddressFamily -eq 'IPv6') {
            # IPv6 is not present on this adapter (ms_tcpip6 unbound) -
            # a legitimate recorded absence, not a failed read.
            return [PSCustomObject]@{
                Present         = $false
                Dhcp            = $null
                InterfaceMetric = $null
                StaticAddresses = @()
                DefaultGateways = @()
                DnsServers      = @()
                DnsStatic       = $false
                StaticRoutes    = @()
            }
        }
        Fail-Export -Context $context -Reason 'no IPv4 IP interface exists on the adapter - the read cannot produce the IPv4 configuration.'
    }
    if ($interfaces.Count -gt 1) {
        Fail-Export -Context $context -Reason "$($interfaces.Count) IP interfaces were returned where exactly one is required."
    }
    $ipInterface = $interfaces[0]

    # Static addresses: manual origin only.  DHCP, SLAAC and link-local
    # (WellKnown) addresses are re-created by the stack itself and are
    # deliberately never captured, so the restore never turns an
    # automatic address into a manual one.
    $addresses = ConvertTo-Array -Value (Invoke-CimRead -Context "$context (Get-NetIPAddress)" -Query {
        Get-NetIPAddress -InterfaceIndex $Adapter.ifIndex -AddressFamily $AddressFamily -ErrorAction Stop
    })
    $staticAddresses = @($addresses |
        Where-Object { "$($_.PrefixOrigin)" -eq 'Manual' } |
        Sort-Object IPAddress |
        ForEach-Object {
            # Strip a link-local zone suffix (%N) if one is ever present.
            [PSCustomObject]@{
                IPAddress    = ("$($_.IPAddress)" -replace '%\d+$', '')
                PrefixLength = [int]$_.PrefixLength
            }
        })

    # Default gateway(s) with metrics and store: the MANUALLY CONFIGURED
    # default routes of this adapter - protocol NetMgmt, the marker of
    # 'route add' / netsh / New-NetRoute / a statically configured
    # gateway.  A default route learned from DHCP or a router
    # advertisement is NOT captured: it is re-learned on its own once
    # the interface re-connects, and pinning it as a static route would
    # survive reboots and stop tracking its source.  (The Protocol field
    # is recorded so the restore can defend against backups that carry a
    # learned route anyway.)  The STORE is recorded like a static
    # route's: an active-only manual default route (e.g. 'route add
    # 0.0.0.0 mask 0.0.0.0 <gw>', no -p) must restore active-only, not
    # be pinned into the persistent store where the next reboot would
    # keep what the source machine had thrown away.
    $defaultRoutes = ConvertTo-Array -Value (Invoke-CimRead -Context "$context (Get-NetRoute $defaultPrefix)" -Query {
        Get-NetRoute -InterfaceIndex $Adapter.ifIndex -DestinationPrefix $defaultPrefix -ErrorAction Stop
    })
    $gateways = @($defaultRoutes |
        Where-Object { "$($_.Protocol)" -eq 'NetMgmt' } |
        Sort-Object NextHop |
        ForEach-Object {
            $gwKey = ConvertTo-RouteKey -Prefix $defaultPrefix -NextHop "$($_.NextHop)"
            [PSCustomObject]@{
                NextHop     = "$($_.NextHop)"
                RouteMetric = [int]$_.RouteMetric
                Protocol    = "$($_.Protocol)"
                Store       = $(if ($PersistentKeys.ContainsKey("$([int]$Adapter.ifIndex)|$gwKey")) { 'Persistent' } else { 'Active' })
            }
        })

    # DNS servers of this family.  An empty list is legitimate (no DNS
    # servers configured statically); the read itself must succeed.
    $dnsRow = Get-SingleResult -Context "$context (Get-DnsClientServerAddress)" -Result (
        Invoke-CimRead -Context "$context (Get-DnsClientServerAddress)" -Query {
            Get-DnsClientServerAddress -InterfaceIndex $Adapter.ifIndex -AddressFamily $AddressFamily -ErrorAction Stop
        }) -What 'DNS client server-address row'
    # Null-safe list read: piping a $null ServerAddresses yields zero
    # iterations (a true empty list), unlike @($null) which would wrap
    # one phantom element.
    $dnsServers = @($dnsRow.ServerAddresses | ForEach-Object { "$_" })

    # DNS origin: manually configured DNS servers are written to the
    # per-interface NameServer registry value (by the GUI, netsh, or
    # Set-DnsClientServerAddress); lease-provided servers never touch
    # it.  Only the manual list is meant to survive the churn - a new
    # lease brings its own servers back, and pinning a lease-provided
    # list as static would stop it tracking the lease.  A missing
    # interface key means no manual DNS exists for this family (the
    # key appears with the first interface-level setting); an
    # UNREADABLE existing key is a hard failure.
    $serviceKey = 'Tcpip'
    if ($AddressFamily -eq 'IPv6') { $serviceKey = 'Tcpip6' }
    $dnsKeyPath = "HKLM:\SYSTEM\CurrentControlSet\Services\$serviceKey\Parameters\Interfaces\$SettingId"
    $dnsStatic = $false
    if (Test-Path -LiteralPath $dnsKeyPath) {
        try {
            $dnsKey = Get-ItemProperty -LiteralPath $dnsKeyPath -ErrorAction Stop
        } catch {
            Fail-Export -Context "$context (DNS origin key $dnsKeyPath)" -Reason "the read failed: $($_.Exception.Message)"
        }
        $nameServerValue = $dnsKey.PSObject.Properties['NameServer']
        if ($null -ne $nameServerValue -and -not [string]::IsNullOrWhiteSpace("$($nameServerValue.Value)")) {
            $dnsStatic = $true
        }
    }

    # Manually added routes (protocol NetMgmt), excluding the default
    # route (captured above as the gateway).  Connected, DHCP and
    # autoconfigured routes are never protocol NetMgmt and are never
    # captured - the TCP/IP stack re-creates them from the address
    # configuration itself.  Each route's store: persistent (present in
    # the persistent store for THIS interface, survives reboots -
    # 'route add -p') or active-only (present in the active store alone -
    # 'route add' without -p; gone after the next reboot by design).
    # The persistent-membership key is interface-scoped exactly like
    # the gateway classification above: another adapter's persistent
    # route to the same prefix must never classify this adapter's
    # active-only route as persistent.
    $routes = ConvertTo-Array -Value (Invoke-CimRead -Context "$context (Get-NetRoute -Protocol NetMgmt)" -Query {
        Get-NetRoute -InterfaceIndex $Adapter.ifIndex -AddressFamily $AddressFamily -Protocol NetMgmt -ErrorAction Stop
    })
    $staticRoutes = @($routes |
        Where-Object { "$($_.DestinationPrefix)" -ne $defaultPrefix } |
        Sort-Object DestinationPrefix |
        ForEach-Object {
            $key = ConvertTo-RouteKey -Prefix "$($_.DestinationPrefix)" -NextHop "$($_.NextHop)"
            [PSCustomObject]@{
                DestinationPrefix = "$($_.DestinationPrefix)"
                NextHop           = "$($_.NextHop)"
                RouteMetric       = [int]$_.RouteMetric
                Store             = $(if ($PersistentKeys.ContainsKey("$([int]$Adapter.ifIndex)|$key")) { 'Persistent' } else { 'Active' })
            }
        })

    return [PSCustomObject]@{
        Present         = $true
        Dhcp            = "$($ipInterface.Dhcp)"
        InterfaceMetric = [int]$ipInterface.InterfaceMetric
        StaticAddresses = $staticAddresses
        DefaultGateways = $gateways
        DnsServers      = $dnsServers
        DnsStatic       = $dnsStatic
        StaticRoutes    = $staticRoutes
    }
}

# ---------------------------------------------------------------------------
# Per-adapter capture
# ---------------------------------------------------------------------------

function Export-Adapter {
    param($Adapter, [hashtable]$PersistentKeys)

    $mac = "$($Adapter.MacAddress)"
    $context = "adapter $mac ($($Adapter.Name))"

    # --- bindings: exactly one state object per component -----------
    $bindings = @()
    foreach ($component in $Components) {
        $binding = Get-SingleResult -Context "$context, binding '$component'" -Result (
            Invoke-CimRead -Context "$context, binding '$component' (Get-NetAdapterBinding)" -Query {
                Get-NetAdapterBinding -Name $Adapter.Name -ComponentID $component -ErrorAction Stop
            }) -What "binding state object for component '$component'"
        $bindings += [PSCustomObject]@{
            ComponentID = $component
            Enabled     = [bool]$binding.Enabled
        }
    }

    # --- DNS registration flag (not family-specific) ----------------
    $dnsClient = Get-SingleResult -Context "$context (Get-DnsClient)" -Result (
        Invoke-CimRead -Context "$context (Get-DnsClient)" -Query {
            Get-DnsClient -InterfaceIndex $Adapter.ifIndex -ErrorAction Stop
        }) -What 'DNS client row'
    $registration = [bool]$dnsClient.RegisterThisConnectionsAddress

    # --- NetBIOS option, from the classic TCP/IP registry config ----
    # Win32_NetworkAdapterConfiguration is matched by MAC (colon form);
    # SettingID is the interface GUID that also names the NetBT key the
    # restore writes.  TcpipNetbiosOptions is $null when the option was
    # never set (Default), otherwise 0 (Default) / 1 (Enable) / 2
    # (Disable).
    $macColon = ($mac -replace '-', ':')
    $wmiConfig = Get-SingleResult -Context "$context (Win32_NetworkAdapterConfiguration)" -Result (
        Invoke-CimRead -Context "$context (Win32_NetworkAdapterConfiguration)" -Query {
            Get-CimInstance -ClassName Win32_NetworkAdapterConfiguration -Filter "MACAddress='$macColon'" -ErrorAction Stop
        }) -What 'WMI adapter-configuration object'
    $netBiosOption = $wmiConfig.TcpipNetbiosOptions
    if ($null -ne $netBiosOption) { $netBiosOption = [int]$netBiosOption }
    $settingId = "$($wmiConfig.SettingID)"

    $ipv4 = Export-AddressFamily -Adapter $Adapter -AddressFamily 'IPv4' -PersistentKeys $PersistentKeys -SettingId $settingId
    $ipv6 = Export-AddressFamily -Adapter $Adapter -AddressFamily 'IPv6' -PersistentKeys $PersistentKeys -SettingId $settingId

    return [PSCustomObject]@{
        MacAddress           = $mac
        ConnectionName       = "$($Adapter.Name)"
        InterfaceDescription = "$($Adapter.InterfaceDescription)"
        InterfaceGuid        = "$($Adapter.InterfaceGuid)"
        ifIndex              = [int]$Adapter.ifIndex
        Bindings             = $bindings
        IPv4                 = $ipv4
        IPv6                 = $ipv6
        DnsRegistration      = $registration
        NetBiosOption        = $netBiosOption
    }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

Assert-Administrator

if ([string]::IsNullOrWhiteSpace($Path)) {
    Write-Host 'EXPORT FAILED: -Path is empty.' -ForegroundColor Red
    exit 1
}
if ($null -eq $Components -or @($Components).Count -eq 0) {
    Write-Host 'EXPORT FAILED: -Components is empty - at least one binding component is required.' -ForegroundColor Red
    exit 1
}
# Comma-tolerant normalization: 'powershell -File' delivers a command
# line like '-Components ms_lltdio,ms_rspndr' as ONE string; split it so
# both command-line and interactive invocations mean the same thing.
# Component IDs never contain commas.
$Components = @($Components | ForEach-Object { "$_" -split ',' } |
    ForEach-Object { $_.Trim() } | Where-Object { $_ })
if (@($Components).Count -eq 0) {
    Write-Host 'EXPORT FAILED: -Components resolved to an empty list.' -ForegroundColor Red
    exit 1
}
try {
    $Path = [System.IO.Path]::GetFullPath($Path)
} catch {
    Write-Host "EXPORT FAILED: -Path '$Path' is not a valid file path: $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
# The backup destination must be a FILE path.  An existing DIRECTORY
# there is a hard, visible failure BEFORE anything is captured:
# Move-Item would otherwise MOVE the staging file INTO the directory
# and report success, leaving a "published" backup that no restore can
# ever read at the declared -Path (and an existing directory cannot be
# replaced by a file at all).
if (Test-Path -LiteralPath $Path -PathType Container) {
    Write-Host "EXPORT FAILED: -Path '$Path' is an existing directory - the backup must be a file path (a directory cannot house the backup file itself)." -ForegroundColor Red
    exit 1
}

Write-Banner 'Export-NetConfig: netkvm network configuration export'
Write-Host "  Output file : $Path"
Write-Host "  Bindings    : $($Components -join ', ')"
Write-Host "  Started     : $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') (local time)"
Write-Host ''

Write-Host "Enumerating netkvm adapters..."
$adapters = Get-NetkvmAdapters
if (@($adapters).Count -eq 0) {
    if (-not $AllowEmpty) {
        Fail-Export -Context 'adapter enumeration' -Reason 'no netkvm (virtio) network adapter was found on this machine. This tool captures the configuration of virtio adapters only; nothing to export.'
    }
    # -AllowEmpty: a machine with no netkvm adapters (a tools-only install
    # is the installer's canonical case) must never fail an automated
    # capture.  Write a VALID EMPTY document - the machine-readable marker
    # that the capture ran and found nothing; Restore-NetConfig.ps1 treats
    # an empty Adapters array as "nothing to restore" and exits 0, and the
    # per-adapter capture loop below is naturally inert on an empty set.
    Write-Host '  no netkvm (virtio) network adapter was found on this machine;'
    Write-Host '  -AllowEmpty is set: an EMPTY backup document will be written.'
}
foreach ($adapter in $adapters) {
    Write-Host ("  found: {0}  '{1}'  ({2})" -f $adapter.MacAddress, $adapter.Name, $adapter.InterfaceDescription)
}

# One persistent-store snapshot for the whole export (the store view is
# machine-global; taking it once also closes the classification window
# against routes added mid-capture).  Only taken when there is something
# to classify: on an -AllowEmpty empty capture the read is useless, and a
# machine whose NetTCPIP view is unhealthy must not fail the empty
# capture path it exists to protect.
if (@($adapters).Count -gt 0) {
    $persistentKeys = Get-PersistentRouteKeys -Context 'route store classification'
    Write-Host ("  persistent route store: {0} entr(y/ies)" -f $persistentKeys.Count)
}

$exported = @()
foreach ($adapter in $adapters) {
    Write-Host ''
    Write-Host ("Capturing adapter {0} ('{1}')..." -f $adapter.MacAddress, $adapter.Name)
    $exported += Export-Adapter -Adapter $adapter -PersistentKeys $persistentKeys
}

# --- write the file (only now that every read succeeded) ------------
$document = [PSCustomObject]@{
    SchemaVersion = 1
    ScriptVersion = $ScriptVersion
    ExportedAtUtc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    ComputerName  = $env:COMPUTERNAME
    Adapters      = $exported
}

$parent = Split-Path -Parent $Path
if ($parent -and -not (Test-Path -LiteralPath $parent)) {
    try {
        New-Item -ItemType Directory -Path $parent -Force -ErrorAction Stop | Out-Null
    } catch {
        Fail-Export -Context "output directory '$parent'" -Reason "cannot create it: $($_.Exception.Message)"
    }
}

# Staged write: the JSON is serialized into a per-invocation staging
# file next to the target and only a fully written, successfully
# re-parsed file is moved into place, so a failed write can never
# truncate an existing backup.
# The staging name carries a fresh GUID: the fixed '<target>.tmp' name
# let two concurrent exports - a manual run and the installer's
# capture, the canonical default path is shared deliberately - collide
# on one file: the first export could validate and publish what the
# second had just written, leaving the second with no staging file at
# all.  The GUID makes the name per-invocation, and the staging file
# is created EXCLUSIVELY (New-Item errors when the name already
# exists), so even a once-in-a-guid collision is a loud failure
# instead of a silent overwrite.  Only this invocation's staging file
# is cleaned up on failure.
$stagingParent = Split-Path -Parent $Path
if (-not $stagingParent) { $stagingParent = '.' }
$json = $document | ConvertTo-Json -Depth 8
$tmpPath = Join-Path $stagingParent ("{0}.{1}.tmp" -f [System.IO.Path]::GetFileName($Path), [guid]::NewGuid().ToString('N'))
try {
    $null = New-Item -ItemType File -Path $tmpPath -ErrorAction Stop
    Set-Content -LiteralPath $tmpPath -Value $json -Encoding UTF8 -ErrorAction Stop
    $null = Get-Content -LiteralPath $tmpPath -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
    # File-only replacement: -Force overwrites an existing backup
    # FILE; the destination-cannot-be-a-directory case was rejected up
    # front (a directory would silently swallow the staging file).
    Move-Item -LiteralPath $tmpPath -Destination $Path -Force -ErrorAction Stop
} catch {
    Remove-Item -LiteralPath $tmpPath -Force -ErrorAction SilentlyContinue
    Fail-Export -Context "output file '$Path'" -Reason "writing the export failed: $($_.Exception.Message)"
}

# --- human-readable summary -----------------------------------------
Write-Banner 'Export summary'
foreach ($adapter in $exported) {
    $disabled = @($adapter.Bindings | Where-Object { -not $_.Enabled })
    $disabledList = ($disabled | ForEach-Object { $_.ComponentID }) -join ', '
    if (-not $disabledList) { $disabledList = 'none' }

    $v4Routes = "persistent {0}, active-only {1}" -f `
        (@($adapter.IPv4.StaticRoutes | Where-Object { $_.Store -eq 'Persistent' })).Count, `
        (@($adapter.IPv4.StaticRoutes | Where-Object { $_.Store -eq 'Active' })).Count
    $v6Routes = "persistent {0}, active-only {1}" -f `
        (@($adapter.IPv6.StaticRoutes | Where-Object { $_.Store -eq 'Persistent' })).Count, `
        (@($adapter.IPv6.StaticRoutes | Where-Object { $_.Store -eq 'Active' })).Count

    Write-Host ("  [{0}]  '{1}'  ({2})" -f $adapter.MacAddress, $adapter.ConnectionName, $adapter.InterfaceDescription) -ForegroundColor White
    Write-Host ("      bindings             : {0} component(s), disabled: {1}" -f @($adapter.Bindings).Count, $disabledList)
    if ($adapter.IPv4.Present) {
        $v4Addr = (@($adapter.IPv4.StaticAddresses | ForEach-Object { "$($_.IPAddress)/$($_.PrefixLength)" }) -join ', ')
        if (-not $v4Addr) { $v4Addr = '(none - adapter uses DHCP)' }
        $v4Gw = (@($adapter.IPv4.DefaultGateways | ForEach-Object { "$($_.NextHop) metric $($_.RouteMetric)" }) -join ', ')
        if (-not $v4Gw) { $v4Gw = '(none)' }
        $v4Dns = (@($adapter.IPv4.DnsServers) -join ', ')
        if (-not $v4Dns) { $v4Dns = '(none)' }
        if ($v4Dns -ne '(none)' -and -not $adapter.IPv4.DnsStatic) { $v4Dns += ' (lease-provided - not restored)' }
        Write-Host ("      IPv4                 : static {0}; gateway {1}; if-metric {2}" -f $v4Addr, $v4Gw, $adapter.IPv4.InterfaceMetric)
        Write-Host ("      IPv4 DNS servers     : {0}" -f $v4Dns)
    } else {
        Write-Host '      IPv4                 : not present on this adapter'
    }
    Write-Host ("      IPv4 static routes   : {0}" -f $v4Routes)
    if ($adapter.IPv6.Present) {
        $v6Addr = (@($adapter.IPv6.StaticAddresses | ForEach-Object { "$($_.IPAddress)/$($_.PrefixLength)" }) -join ', ')
        if (-not $v6Addr) { $v6Addr = '(none)' }
        $v6Gw = (@($adapter.IPv6.DefaultGateways | ForEach-Object { "$($_.NextHop) metric $($_.RouteMetric)" }) -join ', ')
        if (-not $v6Gw) { $v6Gw = '(none)' }
        $v6Dns = (@($adapter.IPv6.DnsServers) -join ', ')
        if (-not $v6Dns) { $v6Dns = '(none)' }
        if ($v6Dns -ne '(none)' -and -not $adapter.IPv6.DnsStatic) { $v6Dns += ' (lease-provided - not restored)' }
        Write-Host ("      IPv6                 : static {0}; gateway {1}; if-metric {2}" -f $v6Addr, $v6Gw, $adapter.IPv6.InterfaceMetric)
        Write-Host ("      IPv6 DNS servers     : {0}" -f $v6Dns)
    } else {
        Write-Host '      IPv6                 : not present on this adapter (ms_tcpip6 unbound)'
    }
    Write-Host ("      IPv6 static routes   : {0}" -f $v6Routes)
    Write-Host ("      DNS registration     : {0}" -f $(if ($adapter.DnsRegistration) { 'enabled' } else { 'disabled' }))
    $netBiosText = 'default (not set)'
    if ($null -ne $adapter.NetBiosOption) {
        switch ($adapter.NetBiosOption) {
            0 { $netBiosText = 'default (0)' }
            1 { $netBiosText = 'enabled (1)' }
            2 { $netBiosText = 'disabled (2)' }
        }
    }
    Write-Host ("      NetBIOS option       : {0}" -f $netBiosText)
}

Write-Host ''
Write-Host 'All reads succeeded. Export written to:' -ForegroundColor Green
Write-Host "    $Path" -ForegroundColor Green
if (@($exported).Count -eq 0) {
    Write-Host '    (the document is EMPTY: no netkvm adapter was present at capture time)' -ForegroundColor Yellow
}
Write-Host 'Keep this file: it is the input of Restore-NetConfig.ps1 after the'
Write-Host 'upgrade. Copy it off the machine as well, for belt and braces.'
exit 0

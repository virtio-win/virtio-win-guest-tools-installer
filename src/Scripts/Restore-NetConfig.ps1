<#
.SYNOPSIS
    Restores the network configuration of the netkvm (virtio) network
    adapters from an Export-NetConfig.ps1 JSON backup.

.DESCRIPTION
    Companion tool for the one-time virtio-win upgrade transition window
    (<= 1.9.6x -> N): that upgrade removes and re-creates the netkvm
    devices, and a re-created device starts from Windows' default
    configuration.  This script reads the JSON file written by
    Export-NetConfig.ps1 (run it before the upgrade) and applies the
    saved configuration back onto the adapters, matching each saved
    record to an adapter by MAC address - names, ifIndex values and
    interface GUIDs all change across the churn, MACs do not.

    From version N onward the installer preserves the network
    configuration natively across upgrades and these scripts are not
    needed; they exist so proactive administrators lose nothing on the
    one remaining churned hop.

    Per adapter the restore applies, in this order:
      1. the connection name (Rename-NetAdapter)
      2. the NIC binding states (Set-NetAdapterBinding)
      3. the static IP addresses (check-then-set per address; the
         interface's IPv4 DHCP mode is reconciled independently of the
         address list - a backup that recorded DHCP disabled switches
         the interface to static, a backup that recorded DHCP enabled
         keeps DHCP - and after any address write the saved IPv4 mode
         is re-established and verified, because New-NetIPAddress
         itself silently disables DHCP.  The IPv6 family's Dhcp field
         is captured and validated but deliberately never enforced:
         IPv6 address configuration is SLAAC-managed on these adapters
         and the restore never switches the v6 mode)
      4. the default gateway(s) with metrics and store (an active-only
         gateway restores through -PolicyStore ActiveStore, a
         persistent one through the no-PolicyStore default), and the
         interface metric
      5. the manually configured DNS servers, the DNS registration
         flag (RegisterThisConnectionsAddress) and the NetBIOS option
      6. the manually added routes - each into the store it was
         captured from: persistent routes through New-NetRoute's
         no-PolicyStore default (the provider writes both the active
         and the persistent store, like 'route add -p'), active-only
         routes through -PolicyStore ActiveStore ('route add' without
         -p; they do not survive a reboot by design)

    Automatic (DHCP, SLAAC, link-local) addresses are never in the
    backup and never touched.  An adapter the backup knows nothing
    about is left untouched.  Unmatched MACs are reported loudly as
    failures: that configuration is NOT restored.

    The script is idempotent: every step is check-then-set, a second
    run reports every item as already correct and changes nothing.
    The one deliberate exception: active-only routes are gone after a
    reboot (that is their semantics), so a re-run after a reboot
    re-creates them.

    Failure semantics: no prompts (silent-deployment friendly); every
    item reports OK / ALREADY / FAIL; any FAIL leaves the remaining
    items attempted, is repeated in the final summary and makes the
    exit code nonzero.  Fatal setup problems (not administrator, file
    missing, unreadable JSON, wrong schema, no netkvm adapters) abort
    immediately with a nonzero exit code.  An EMPTY Adapters array is
    NOT fatal: it is the "-AllowEmpty" capture of a machine with no
    netkvm adapters - nothing to restore, exit code 0.

.PARAMETER Path
    Input file.  Default: C:\ProgramData\Virtio-Win\netconfig-backup.json
    (the same path Export-NetConfig.ps1 writes by default).

.EXAMPLE
    PS C:\> .\Restore-NetConfig.ps1
    Restores from the default location.

.EXAMPLE
    PS C:\> .\Restore-NetConfig.ps1 -Path E:\pre-upgrade\netconfig.json
    Restores from a custom location.

.NOTES
    Requires an elevated PowerShell.  PowerShell 5.1 compatible (Windows
    Server 2016 through Windows Server 2025).  No dependencies beyond
    built-in cmdlets.  Exit codes: 0 = everything restored or already
    correct, 1 = any failure.
    Supported environments: English-locale Windows - the benign
    'no matching objects found' read outcome is recognized by its
    English message text (Invoke-CimRead); on a localized guest every
    benign absence is reported as a loud failure instead of passing as
    an empty read, which is visible and safe but not zero-Fail.
#>

[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Path = (Join-Path $env:ProgramData 'Virtio-Win\netconfig-backup.json')
)

$ErrorActionPreference = 'Stop'
$ScriptVersion = '1.0.0'

# ---------------------------------------------------------------------------
# Output helpers and result tracking
# ---------------------------------------------------------------------------

function Write-Banner {
    param([string]$Text)
    Write-Host ''
    Write-Host $Text -ForegroundColor Cyan
}

function Fail-Restore {
    # The fatal-exit path for setup problems: nothing has been or will
    # be applied; the message states why and the exit code is nonzero.
    param([string]$Reason)
    Write-Host ''
    Write-Host '====================== RESTORE FAILED =====================' -ForegroundColor Red
    Write-Host "  $Reason" -ForegroundColor Red
    Write-Host '==========================================================' -ForegroundColor Red
    exit 1
}

$script:OkCount = 0
$script:AlreadyCount = 0
$script:FailCount = 0
$script:Failures = New-Object System.Collections.Generic.List[string]

function Add-Result {
    # One per-item outcome.  FAIL does not abort the run - the summary
    # and the exit code carry it.
    param([string]$Status, [string]$Scope, [string]$Detail)
    switch ($Status) {
        'OK' {
            $script:OkCount++
            Write-Host ("    [ok]      {0}: {1}" -f $Scope, $Detail) -ForegroundColor Green
        }
        'ALREADY' {
            $script:AlreadyCount++
            Write-Host ("    [already] {0}: {1}" -f $Scope, $Detail) -ForegroundColor DarkGray
        }
        'FAIL' {
            $script:FailCount++
            $script:Failures.Add("${Scope}: ${Detail}")
            Write-Host ("    [FAIL]    {0}: {1}" -f $Scope, $Detail) -ForegroundColor Red
        }
    }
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
    # collapsed to one token.
    param([string]$Prefix, [string]$NextHop)
    $nh = "$NextHop".Trim().ToLowerInvariant()
    if ($nh -eq '' -or $nh -eq '0.0.0.0' -or $nh -eq '::') { $nh = 'on-link' }
    return ("$Prefix".Trim().ToLowerInvariant() + '|' + $nh)
}

function ConvertTo-Array {
    # Normalizes a possibly-$null read result to a true empty array:
    # @($null) would be a ONE-element array holding $null, which would
    # masquerade as a phantom record downstream (a null NextHop, a zero
    # metric) - exactly the silently-wrong-data class this tool must
    # never apply.  Every collection-typed read result goes through
    # here.  The comma operator keeps the array intact through the
    # output stream, so the result must be ASSIGNED, never piped.
    param($Value)
    if ($null -eq $Value) { return ,@() }
    return ,@($Value)
}

function ConvertTo-List {
    # Null-safe list read of a saved (JSON) value: $null and [] both
    # yield a true empty array, anything else yields its elements -
    # across PowerShell 5.1 builds a JSON [] may surface as either.
    # Same contract as ConvertTo-Array: assign the result, never pipe
    # it.
    param($Value)
    if ($null -eq $Value) { return ,@() }
    return ,@($Value)
}

function Invoke-CimRead {
    # Runs one read with -ErrorAction Stop semantics.  A CIM "no matching
    # objects found" outcome is returned as $null (the filtered query
    # matched nothing); any other error is rethrown for the calling
    # step's try/catch to report as a FAIL - a failed read must never be
    # mistaken for "not configured".
    # The no-match outcome is recognized by its ENGLISH message text:
    # the CDXML layer's alternative discriminators (error ids, HResults)
    # were not stable across the PowerShell 5.1 builds this tool
    # supports, so supported environments are English-locale Windows
    # (as documented in the NOTES).  On a localized guest a benign
    # absence surfaces as a loud per-item FAIL instead of a silent
    # skip - the safe direction, and visible.
    # (The scriptblock runs under dynamic scoping: it may reference
    # variables of its defining scope, which is by design here.  Keep
    # this function's own locals limited to $Query and $message - a
    # local sharing a name with a caller's variable would shadow it for
    # the query.)
    param([scriptblock]$Query)
    try {
        return & $Query
    } catch {
        $message = "$($_.Exception.Message)"
        if ($message -like '*No matching*objects found*') { return $null }
        throw
    }
}

function Assert-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Fail-Restore 'This script must run in an elevated PowerShell (as administrator).'
    }
}

function Get-NetkvmAdapters {
    # The netkvm (virtio) adapters currently present, identified without
    # relying on the connection name, the ifIndex or the interface GUID
    # (all of those change across the upgrade churn).  See the comment
    # in Export-NetConfig.ps1 for the identification rule.
    try {
        $all = Get-NetAdapter -ErrorAction Stop
    } catch {
        Fail-Restore "Enumerating the network adapters failed: $($_.Exception.Message)"
    }
    return @($all | Where-Object {
        ($_.InterfaceDescription -like '*VirtIO*') -or
        ($_.ServiceName -eq 'netkvm') -or
        ($_.PnPInstanceID -like 'PCI\VEN_1AF4*')
    })
}

function Get-PersistentRouteKeys {
    # The persistent-store view of the route table, for verifying that a
    # saved persistent route really landed in - or already sits in - the
    # persistent store.  The keys are INTERFACE-SCOPED: InterfaceIndex +
    # (DestinationPrefix, NextHop).  A machine-wide (prefix, next hop)
    # key would let another adapter's persistent route to the same
    # prefix satisfy the persistence check for THIS adapter's active-only
    # copy - the ALREADY verdict would then leave the target's route out
    # of the persistent store it was captured from, and it would
    # silently vanish after the next reboot.  The store of a route is a
    # property of the adapter that carries it.  A failure here is fatal:
    # without the store view every store-fidelity check would be a guess.
    try {
        $persistent = Get-NetRoute -PolicyStore PersistentStore -ErrorAction Stop
    } catch {
        Fail-Restore "Querying the persistent route store failed (Get-NetRoute -PolicyStore PersistentStore): $($_.Exception.Message)"
    }
    $keys = @{}
    foreach ($route in @($persistent)) {
        $prefix = "$($route.DestinationPrefix)"
        if ($prefix) {
            $keys[("$([int]$route.InterfaceIndex)|" +
                (ConvertTo-RouteKey -Prefix $prefix -NextHop "$($route.NextHop)"))] = $true
        }
    }
    return $keys
}

function Get-AdapterByMac {
    param([string]$MacAddress, $Adapters)
    $key = ConvertTo-MacKey -MacAddress $MacAddress
    if (-not $key) { return $null }
    foreach ($adapter in @($Adapters)) {
        if ((ConvertTo-MacKey -MacAddress "$($adapter.MacAddress)") -eq $key) { return $adapter }
    }
    return $null
}

function Get-NetBiosText {
    param($Option)
    if ($null -eq $Option) { return 'default (not set)' }
    switch ([int]$Option) {
        0 { return 'default (0)' }
        1 { return 'enabled (1)' }
        2 { return 'disabled (2)' }
    }
    return "value $Option"
}

function Test-BackupValue {
    # Shape-and-type check of one saved scalar.  Returns a description of
    # the problem, or $null when the value is acceptable.  Types matter:
    # a hand-edited "false" STRING would cast to $true ([bool]'false' is
    # true - any non-empty string is), and a missing number would cast
    # to 0 - both are silently-wrong-data classes, caught here instead.
    param($Value, [string]$Kind)
    switch ($Kind) {
        'string' {
            if ($null -eq $Value -or -not ($Value -is [string]) -or [string]::IsNullOrWhiteSpace($Value)) {
                return 'a non-empty string'
            }
        }
        'next-hop' {
            # An on-link route's saved next hop may be the empty string
            # (or 0.0.0.0 / ::) - all three spell on-link.
            if ($null -eq $Value -or -not ($Value -is [string])) { return 'a string' }
        }
        'number' {
            if ($null -eq $Value -or -not ($Value -is [int] -or $Value -is [long])) { return 'a number' }
        }
        'number-or-null' {
            if ($null -ne $Value -and -not ($Value -is [int] -or $Value -is [long])) { return 'a number or null' }
        }
        'bool' {
            if ($null -eq $Value -or -not ($Value -is [bool])) { return 'a boolean' }
        }
        'dhcp' {
            # The writer emits 'Enabled' / 'Disabled', or null for an
            # IPv6-absent family.  Anything else is damage: the restore
            # treats every non-'Enabled' value as 'Disabled', so a
            # tampered token would silently switch an interface's mode.
            if ($null -ne $Value -and (-not ($Value -is [string]) -or (@('Enabled', 'Disabled') -notcontains $Value))) {
                return "exactly 'Enabled' or 'Disabled' (or null)"
            }
        }
        'store' {
            if ($null -eq $Value -or -not ($Value -is [string]) -or (@('Persistent', 'Active') -notcontains $Value)) {
                return "exactly 'Persistent' or 'Active'"
            }
        }
    }
    return $null
}

function Test-BackupShape {
    # Structural validation of the parsed backup: every field the restore
    # reads must exist AND carry the type the writer emitted.  A backup
    # that fails this check is not an Export-NetConfig.ps1 v1 file
    # (hand-edited, truncated by an external tool, from a different tool)
    # - restoring from it with silent defaults would be exactly the
    # silently-wrong-data class this tool must not apply, so it fails
    # loudly before anything is touched.
    param($Backup)

    $index = 0
    $adapterList = ConvertTo-List -Value $Backup.Adapters
    foreach ($adapter in $adapterList) {
        $index++
        $where = "backup adapter #$index"
        $mac = "$($adapter.MacAddress)"

        foreach ($field in @('MacAddress', 'ConnectionName', 'Bindings', 'IPv4', 'IPv6', 'DnsRegistration', 'NetBiosOption')) {
            if (-not (@($adapter.PSObject.Properties.Name) -contains $field)) {
                Fail-Restore "$where is missing the '$field' field - not a valid Export-NetConfig.ps1 v1 backup."
            }
        }
        foreach ($check in @(
                @('MacAddress', 'string'), @('ConnectionName', 'string'), @('DnsRegistration', 'bool'),
                @('NetBiosOption', 'number-or-null'))) {
            $problem = Test-BackupValue -Value $adapter.($check[0]) -Kind $check[1]
            if ($problem) { Fail-Restore "$where ($mac): field '$($check[0])' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
        }

        foreach ($family in @('IPv4', 'IPv6')) {
            $familyObject = $adapter.$family
            foreach ($field in @('Present', 'Dhcp', 'InterfaceMetric', 'StaticAddresses', 'DefaultGateways', 'DnsServers', 'DnsStatic', 'StaticRoutes')) {
                if (-not (@($familyObject.PSObject.Properties.Name) -contains $field)) {
                    Fail-Restore "$where ($mac) is missing the '$family.$field' field - not a valid Export-NetConfig.ps1 v1 backup."
                }
            }
            foreach ($check in @(@('Present', 'bool'), @('Dhcp', 'dhcp'), @('DnsStatic', 'bool'))) {
                $problem = Test-BackupValue -Value $familyObject.($check[0]) -Kind $check[1]
                if ($problem) { Fail-Restore "$where ($mac): '$family.$($check[0])' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
            }
            # A recorded-absent family must be EMPTY: the exporter's
            # absent-family template (an IPv6 interface that does not
            # exist) carries Present=false and four empty lists, so any
            # non-empty list under Present=false is damage or foreign -
            # and the restore would skip the family silently while the
            # summary still claimed completeness.  Symmetric check for
            # both families; the IPv4-specific case below remains, an
            # all-empty absent IPv4 is still a writer-impossible shape.
            if (-not [bool]$familyObject.Present) {
                foreach ($listName in @('StaticAddresses', 'DefaultGateways', 'DnsServers', 'StaticRoutes')) {
                    $absentList = ConvertTo-List -Value $familyObject.($listName)
                    if ($absentList.Count -gt 0) {
                        Fail-Restore "$where ($mac): '$family.$listName' is non-empty while '$family.Present' is false - the exporter never writes this shape; this is not a valid Export-NetConfig.ps1 v1 backup."
                    }
                }
            }
            # IPv4 is special-cased: the export NEVER writes a
            # Present=false IPv4 family (an absent IPv4 interface is a
            # hard EXPORT failure, not a recorded absence) - so a backup
            # carrying one is damaged or foreign, and accepting it would
            # silently skip the whole IPv4 family (addresses, gateway,
            # DNS, routes, metric) with a summary that still claims
            # "every item applied".  Rejected up front like any other
            # shape the writer cannot produce.
            if ($family -eq 'IPv4' -and -not [bool]$familyObject.Present) {
                Fail-Restore "$where ($mac): 'IPv4.Present' is false - the exporter never writes an absent IPv4 family (it fails the export instead); this is not a valid Export-NetConfig.ps1 v1 backup."
            }
            if ($familyObject.Present) {
                # InterfaceMetric is validated with a DIRECT call, not
                # through a single-pair loop: '@(@('InterfaceMetric',
                # 'number'))' is not a one-element list of pairs -
                # PowerShell flattens the lone nested array, the loop
                # then iterates the two STRINGS, and Test-BackupValue
                # receives -Kind 'n' and 'u' (the two strings' second
                # characters), kinds that validate nothing.  The
                # multi-pair loops above are correct precisely because
                # their arrays do NOT collapse; a lone pair must be
                # spelled out.
                $problem = Test-BackupValue -Value $familyObject.InterfaceMetric -Kind 'number'
                if ($problem) { Fail-Restore "$where ($mac): '$family.InterfaceMetric' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
            }

            $addressList = ConvertTo-List -Value $familyObject.StaticAddresses
            foreach ($address in $addressList) {
                foreach ($field in @('IPAddress', 'PrefixLength')) {
                    if (-not (@($address.PSObject.Properties.Name) -contains $field)) {
                        Fail-Restore "$where ($mac) carries a $family address record missing '$field' - not a valid Export-NetConfig.ps1 v1 backup."
                    }
                }
                foreach ($check in @(@('IPAddress', 'string'), @('PrefixLength', 'number'))) {
                    $problem = Test-BackupValue -Value $address.($check[0]) -Kind $check[1]
                    if ($problem) { Fail-Restore "$where ($mac) carries a $family address record whose '$($check[0])' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
                }
            }

            $gatewayList = ConvertTo-List -Value $familyObject.DefaultGateways
            foreach ($gateway in $gatewayList) {
                foreach ($field in @('NextHop', 'RouteMetric', 'Protocol')) {
                    if (-not (@($gateway.PSObject.Properties.Name) -contains $field)) {
                        Fail-Restore "$where ($mac) carries a $family gateway record missing '$field' - not a valid Export-NetConfig.ps1 v1 backup."
                    }
                }
                # Protocol deliberately stays a plain non-empty-string
                # check, unlike Store's exact tokens: the restore's rule
                # for it is total (NetMgmt restores, anything else is
                # skipped and reported), and pre-fix backups legitimately
                # carry learned-route tokens.
                foreach ($check in @(@('NextHop', 'next-hop'), @('RouteMetric', 'number'), @('Protocol', 'string'))) {
                    $problem = Test-BackupValue -Value $gateway.($check[0]) -Kind $check[1]
                    if ($problem) { Fail-Restore "$where ($mac) carries a $family gateway record whose '$($check[0])' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
                }
                # Store is OPTIONAL on a gateway record: backups written
                # before the per-store gateway fidelity carry no field,
                # and their restore keeps the pre-fix creation semantics
                # (the persistent, no-PolicyStore default).  A PRESENT
                # Store is validated exactly like a route record's.
                $gatewayStoreProperty = $gateway.PSObject.Properties['Store']
                if ($null -ne $gatewayStoreProperty) {
                    $problem = Test-BackupValue -Value $gatewayStoreProperty.Value -Kind 'store'
                    if ($problem) { Fail-Restore "$where ($mac) carries a $family gateway record whose 'Store' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
                }
            }

            $routeList = ConvertTo-List -Value $familyObject.StaticRoutes
            foreach ($route in $routeList) {
                foreach ($field in @('DestinationPrefix', 'NextHop', 'RouteMetric', 'Store')) {
                    if (-not (@($route.PSObject.Properties.Name) -contains $field)) {
                        Fail-Restore "$where ($mac) carries a $family route record missing '$field' - not a valid Export-NetConfig.ps1 v1 backup."
                    }
                }
                foreach ($check in @(@('DestinationPrefix', 'string'), @('NextHop', 'next-hop'), @('RouteMetric', 'number'), @('Store', 'store'))) {
                    $problem = Test-BackupValue -Value $route.($check[0]) -Kind $check[1]
                    if ($problem) { Fail-Restore "$where ($mac) carries a $family route record whose '$($check[0])' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
                }
            }
        }

        $bindingList = ConvertTo-List -Value $adapter.Bindings
        foreach ($binding in $bindingList) {
            foreach ($field in @('ComponentID', 'Enabled')) {
                if (-not (@($binding.PSObject.Properties.Name) -contains $field)) {
                    Fail-Restore "$where ($mac) carries a binding record missing '$field' - not a valid Export-NetConfig.ps1 v1 backup."
                }
            }
            foreach ($check in @(@('ComponentID', 'string'), @('Enabled', 'bool'))) {
                $problem = Test-BackupValue -Value $binding.($check[0]) -Kind $check[1]
                if ($problem) { Fail-Restore "$where ($mac) carries a binding record whose '$($check[0])' is not $problem - not a valid Export-NetConfig.ps1 v1 backup." }
            }
        }
    }
}

# ---------------------------------------------------------------------------
# Per-step restore operations (all check-then-set, all per-item)
# ---------------------------------------------------------------------------

function Restore-ConnectionName {
    param($Saved, $Current)
    $scope = "$($Saved.MacAddress) connection name"
    $savedName = "$($Saved.ConnectionName)"
    try {
        if ("$($Current.Name)" -eq $savedName) {
            Add-Result 'ALREADY' $scope "already '$savedName'"
        } else {
            $oldName = "$($Current.Name)"
            Rename-NetAdapter -Name $oldName -NewName $savedName -ErrorAction Stop
            Add-Result 'OK' $scope "renamed '$oldName' -> '$savedName'"
        }
    } catch {
        Add-Result 'FAIL' $scope "Rename-NetAdapter failed: $($_.Exception.Message)"
    }
}

function Restore-Bindings {
    param($Saved, $Current)
    # Uses the adapter's CURRENT name (re-resolved by MAC after the
    # rename step, so a failed rename does not break the bindings).
    $name = "$($Current.Name)"
    $savedBindings = ConvertTo-List -Value $Saved.Bindings
    foreach ($binding in $savedBindings) {
        $component = "$($binding.ComponentID)"
        $wanted = [bool]$binding.Enabled
        $scope = "$($Saved.MacAddress) binding $component"
        try {
            $state = Invoke-CimRead -Query {
                Get-NetAdapterBinding -Name $name -ComponentID $component -ErrorAction Stop
            }
            if ($null -eq $state) {
                Add-Result 'FAIL' $scope "the component is not offered on this adapter (Get-NetAdapterBinding returned nothing) - its state cannot be verified or applied"
                continue
            }
            $stateArray = ConvertTo-Array -Value $state
            if ($stateArray.Count -ne 1) {
                Add-Result 'FAIL' $scope "expected exactly one binding state object, got $($stateArray.Count) - the component state cannot be verified or applied"
                continue
            }
            if ([bool]$stateArray[0].Enabled -eq $wanted) {
                Add-Result 'ALREADY' $scope ("already {0}" -f $(if ($wanted) { 'enabled' } else { 'disabled' }))
            } else {
                Set-NetAdapterBinding -Name $name -ComponentID $component -Enabled $wanted -ErrorAction Stop
                Add-Result 'OK' $scope ("set {0}" -f $(if ($wanted) { 'enabled' } else { 'disabled' }))
            }
        } catch {
            Add-Result 'FAIL' $scope "reading or applying the binding failed: $($_.Exception.Message)"
        }
    }
}

function Restore-StaticAddresses {
    param($Saved, $Current, [string]$AddressFamily)
    $if = [int]$Current.ifIndex
    $scopeBase = "$($Saved.MacAddress) $AddressFamily"

    if (-not $Saved.$AddressFamily.Present) {
        return    # nothing was saved for this family (IPv6 absent)
    }

    # IPv4 only (the IPv6 family's mode is deliberately never enforced -
    # SLAAC owns v6 address state on these adapters and the exported
    # Dhcp token for v6 is a recorded observation, not a restore item):
    # the interface's IPv4 DHCP mode is reconciled FIRST and
    # INDEPENDENTLY of the manual-address list, from the flag the
    # backup recorded.  The list and the mode are separate facts: a
    # backup can legitimately record a present IPv4 interface with DHCP
    # disabled and NO manual address at all, and skipping the mode
    # reconciliation for that shape would leave a recreated NIC on DHCP
    # at exit 0 - the backed-up mode silently not restored.
    # A purely static interface is switched to static - disabling DHCP
    # also drops a DHCP-learned address, which would otherwise coexist
    # with the restored static one.  The unusual mixed case (DHCP
    # enabled ALONGSIDE manual addresses, constructible with
    # New-NetIPAddress) keeps DHCP, exactly as it was captured -
    # including re-enabling it on an interface that came up static.
    if ($AddressFamily -eq 'IPv4') {
        try {
            $ipInterfaceArray = ConvertTo-Array -Value (Invoke-CimRead -Query {
                Get-NetIPInterface -InterfaceIndex $if -AddressFamily 'IPv4' -ErrorAction Stop
            })
            $savedDhcp = "$($Saved.IPv4.Dhcp)"
            if ($ipInterfaceArray.Count -ne 1) {
                Add-Result 'FAIL' "$scopeBase mode" "expected one IPv4 IP interface, got $($ipInterfaceArray.Count)"
            } elseif ($savedDhcp -eq 'Enabled') {
                if ("$($ipInterfaceArray[0].Dhcp)" -eq 'Enabled') {
                    Add-Result 'ALREADY' "$scopeBase mode" 'DHCP enabled, as in the backup'
                } else {
                    Set-NetIPInterface -InterfaceIndex $if -AddressFamily 'IPv4' -Dhcp Enabled -ErrorAction Stop
                    Add-Result 'OK' "$scopeBase mode" 'DHCP re-enabled (the backup had DHCP enabled)'
                }
            } elseif ("$($ipInterfaceArray[0].Dhcp)" -ne 'Disabled') {
                Set-NetIPInterface -InterfaceIndex $if -AddressFamily 'IPv4' -Dhcp Disabled -ErrorAction Stop
                Add-Result 'OK' "$scopeBase mode" 'DHCP disabled (the backup carries a static IPv4 configuration)'
            } else {
                Add-Result 'ALREADY' "$scopeBase mode" 'already static (DHCP disabled)'
            }
        } catch {
            Add-Result 'FAIL' "$scopeBase mode" "setting the interface DHCP mode failed: $($_.Exception.Message)"
        }
    }

    $savedAddresses = ConvertTo-List -Value $Saved.$AddressFamily.StaticAddresses
    if ($savedAddresses.Count -eq 0) {
        # An empty static list means the adapter had no static addresses
        # of this family (DHCP or automatic) - the addresses are left
        # untouched; DHCP self-heals across the churn and the MODE was
        # reconciled above.  (Only the mode is a saved fact here; no
        # manual address exists to restore.)
        Add-Result 'ALREADY' "$scopeBase addresses" 'no static addresses in the backup - left untouched'
        return
    }

    $written = @()
    foreach ($address in $savedAddresses) {
        $ip = "$($address.IPAddress)"
        $scope = "$scopeBase address $ip"
        try {
            $prefixLength = [int]$address.PrefixLength
            $currentArray = ConvertTo-Array -Value (Invoke-CimRead -Query {
                Get-NetIPAddress -InterfaceIndex $if -IPAddress $ip -ErrorAction Stop
            })
            $exact = @($currentArray | Where-Object { [int]$_.PrefixLength -eq $prefixLength })
            if ($exact.Count -gt 0) {
                Add-Result 'ALREADY' $scope "already present with prefix /$prefixLength"
                continue
            }
            if ($currentArray.Count -gt 0) {
                # Present with a different prefix length - re-apply with
                # the saved one (Remove-NetIPAddress takes the matched
                # objects by pipeline).
                $currentArray | Remove-NetIPAddress -Confirm:$false -ErrorAction Stop
            }
            New-NetIPAddress -InterfaceIndex $if -IPAddress $ip -PrefixLength $prefixLength -ErrorAction Stop | Out-Null
            $written += [PSCustomObject]@{ IPAddress = $ip; PrefixLength = $prefixLength }
            Add-Result 'OK' $scope "restored with prefix /$prefixLength"
        } catch {
            Add-Result 'FAIL' $scope "restoring the address failed: $($_.Exception.Message)"
        }
    }

    # New-NetIPAddress has a documented side effect on IPv4: adding a
    # static address DISABLES DHCP on the interface it applies to.
    # Without this re-check a mixed backup (DHCP enabled alongside
    # manual addresses) would exit with the freshly restored address
    # AND the DHCP mode silently off - the only divergence between the
    # backup and the machine, invisible in every summary up to now.
    # Whenever an address was newly written, the saved IPv4 mode is
    # re-established and VERIFIED, and the written addresses are
    # verified to have survived their own writes (an address whose
    # restore already FAILED is not re-reported here - its failure is
    # carried once by the loop above and once by the summary).  A
    # steady-state run (everything already correct, nothing written)
    # never enters this block, so its summary counts are unchanged.
    if ($written.Count -gt 0) {
        $scope = "$scopeBase post-write verification"
        try {
            $postModeArray = ConvertTo-Array -Value (Invoke-CimRead -Query {
                Get-NetIPInterface -InterfaceIndex $if -AddressFamily $AddressFamily -ErrorAction Stop
            })
            if ($postModeArray.Count -ne 1) {
                Add-Result 'FAIL' "$scopeBase mode" "expected one $AddressFamily IP interface after the address writes, got $($postModeArray.Count)"
            } else {
                if ($AddressFamily -eq 'IPv4') {
                    $modeWanted = "$($Saved.IPv4.Dhcp)"
                    $modeNow = "$($postModeArray[0].Dhcp)"
                    if ($modeNow -ne $modeWanted) {
                        # New-NetIPAddress flipped the mode away from the
                        # backed-up one - put it back and re-read.
                        Set-NetIPInterface -InterfaceIndex $if -AddressFamily $AddressFamily -Dhcp $modeWanted -ErrorAction Stop
                        $verifyArray = ConvertTo-Array -Value (Invoke-CimRead -Query {
                            Get-NetIPInterface -InterfaceIndex $if -AddressFamily $AddressFamily -ErrorAction Stop
                        })
                        if ($verifyArray.Count -ne 1 -or "$($verifyArray[0].Dhcp)" -ne $modeWanted) {
                            Add-Result 'FAIL' "$scopeBase mode" "could not re-establish the saved DHCP mode '$modeWanted' after the address writes (New-NetIPAddress had left it '$modeNow')"
                        } else {
                            Add-Result 'OK' "$scopeBase mode" "re-established DHCP '$modeWanted' after the address writes (New-NetIPAddress had left it '$modeNow')"
                        }
                    }
                }
                # The written addresses must still be there with their
                # saved prefix lengths - a write that did not stick is a
                # FAIL, not a silent gap.
                foreach ($writtenAddress in $written) {
                    $ip = "$($writtenAddress.IPAddress)"
                    $checkArray = ConvertTo-Array -Value (Invoke-CimRead -Query {
                        Get-NetIPAddress -InterfaceIndex $if -IPAddress $ip -ErrorAction Stop
                    })
                    $kept = @($checkArray | Where-Object { [int]$_.PrefixLength -eq [int]$writtenAddress.PrefixLength })
                    if ($kept.Count -eq 0) {
                        Add-Result 'FAIL' "$scopeBase address $ip" "did not survive the address writes (found: $($checkArray.Count) live copies, none at the saved prefix)"
                    }
                }
            }
        } catch {
            # The message names the OPERATION generically, on purpose:
            # this try covers both the mode re-read/re-apply and the
            # address re-reads - the exception Message from the provider
            # names the failing cmdlet itself.
            Add-Result 'FAIL' $scope "verification after the address writes failed: $($_.Exception.Message)"
        }
    }
}

function Restore-InterfaceMetric {
    param($Saved, $Current, [string]$AddressFamily)
    if (-not $Saved.$AddressFamily.Present) { return }
    $if = [int]$Current.ifIndex
    $scope = "$($Saved.MacAddress) $AddressFamily interface metric"
    try {
        $savedMetric = [int]$Saved.$AddressFamily.InterfaceMetric
        $ipInterfaceArray = ConvertTo-Array -Value (Invoke-CimRead -Query {
            Get-NetIPInterface -InterfaceIndex $if -AddressFamily $AddressFamily -ErrorAction Stop
        })
        if ($ipInterfaceArray.Count -ne 1) {
            Add-Result 'FAIL' $scope "expected one $AddressFamily IP interface, got $($ipInterfaceArray.Count)"
            return
        }
        if ([int]$ipInterfaceArray[0].InterfaceMetric -eq $savedMetric) {
            Add-Result 'ALREADY' $scope "already $savedMetric"
        } else {
            Set-NetIPInterface -InterfaceIndex $if -AddressFamily $AddressFamily -InterfaceMetric $savedMetric -ErrorAction Stop
            Add-Result 'OK' $scope "set to $savedMetric (was $([int]$ipInterfaceArray[0].InterfaceMetric))"
        }
    } catch {
        Add-Result 'FAIL' $scope "reading or applying the interface metric failed: $($_.Exception.Message)"
    }
}

function Restore-DefaultGateways {
    param($Saved, $Current, [string]$AddressFamily, [hashtable]$PersistentKeys)
    if (-not $Saved.$AddressFamily.Present) { return }
    $if = [int]$Current.ifIndex
    $scopeBase = "$($Saved.MacAddress) $AddressFamily"
    $defaultPrefix = '0.0.0.0/0'
    if ($AddressFamily -eq 'IPv6') { $defaultPrefix = '::/0' }

    $savedGateways = ConvertTo-List -Value $Saved.$AddressFamily.DefaultGateways

    # Only MANUALLY CONFIGURED gateways are restored.  A learned default
    # route (DHCP, router advertisement) re-appears on its own once the
    # interface re-connects; creating it as a static route would pin it
    # across reboots and stop it tracking its source.  Backups written
    # before this rule carry a Protocol field precisely so this guard
    # can skip their learned routes.
    $staticGateways = @($savedGateways | Where-Object { "$($_.Protocol)" -eq 'NetMgmt' })
    if ($staticGateways.Count -lt $savedGateways.Count) {
        Add-Result 'ALREADY' "$scopeBase gateways" ("{0} learned (non-NetMgmt) gateway(s) in the backup - left to the stack" -f ($savedGateways.Count - $staticGateways.Count))
    }
    if ($staticGateways.Count -eq 0) {
        Add-Result 'ALREADY' "$scopeBase gateways" 'no manually configured gateways in the backup - left untouched'
        return
    }

    # Read the current default routes of this family once.  Each saved
    # gateway carries its own STORE: a persistent gateway restores
    # through New-NetRoute's no-PolicyStore default (the provider
    # writes both the active and the persistent store - a 'route add
    # -p' equivalent that must survive reboots), an ACTIVE-ONLY
    # gateway restores through -PolicyStore ActiveStore and must never
    # be pinned into the persistent store.  The saved set is the
    # intended MANUAL set: current manual (NetMgmt) default routes that
    # are not in it - including a live copy in the WRONG store - are
    # removed, so the set is replaced whichever side changed.  Learned
    # routes (DHCP, RA) are the stack's business and are never removed
    # here.
    try {
        $currentRoutes = ConvertTo-Array -Value (Invoke-CimRead -Query {
            Get-NetRoute -InterfaceIndex $if -DestinationPrefix $defaultPrefix -ErrorAction Stop
        })
    } catch {
        Add-Result 'FAIL' "$scopeBase gateways" "reading the current default routes failed: $($_.Exception.Message)"
        return
    }

    # Normalize each saved gateway: the metric must be a number, an
    # on-link next-hop spelling (empty / 0.0.0.0 / ::) is canonicalized
    # for creation exactly like the static-routes step does, and the
    # saved Store decides the creation policy.  A MISSING Store field
    # (a backup written before the per-store gateway fidelity) means
    # persistent: that is exactly what the pre-fix restore created (the
    # no-PolicyStore default), so old backups keep their old semantics.
    $onLinkNextHop = '0.0.0.0'
    if ($AddressFamily -eq 'IPv6') { $onLinkNextHop = '::' }
    $toApply = @()
    foreach ($gateway in $staticGateways) {
        $nextHop = "$($gateway.NextHop)"
        try {
            $metric = [int]$gateway.RouteMetric
        } catch {
            Add-Result 'FAIL' "$scopeBase gateway $nextHop" "the saved route metric is not a number: $($_.Exception.Message)"
            continue
        }
        $store = "$($gateway.Store)"
        if ($store -ne 'Active') { $store = 'Persistent' }
        $createNextHop = $nextHop
        if ($createNextHop -eq '' -or $createNextHop -eq '0.0.0.0' -or $createNextHop -eq '::') { $createNextHop = $onLinkNextHop }
        $toApply += [PSCustomObject]@{ NextHop = $nextHop; Metric = $metric; CreateNextHop = $createNextHop; Store = $store }
    }
    if ($toApply.Count -eq 0) { return }

    $missing = @()
    foreach ($gateway in $toApply) {
        $match = $false
        foreach ($route in $currentRoutes) {
            # The match must be a MANUALLY configured route IN THE SAVED
            # STORE: a learned default route that happens to coincide
            # with the saved gateway must not suppress creating the
            # manual one, and a persistent live copy does not satisfy a
            # saved active-only gateway (or the reverse) - the store is
            # part of the saved state, exactly as for static routes.
            $sameHop = ((ConvertTo-RouteKey -Prefix $defaultPrefix -NextHop "$($route.NextHop)") -eq
                        (ConvertTo-RouteKey -Prefix $defaultPrefix -NextHop $gateway.NextHop))
            if (-not $sameHop) { continue }
            $routeKey = "$if|" + (ConvertTo-RouteKey -Prefix $defaultPrefix -NextHop "$($route.NextHop)")
            $routeIsPersistent = $PersistentKeys.ContainsKey($routeKey)
            if (([int]$route.RouteMetric -eq $gateway.Metric) -and
                ("$($route.Protocol)" -eq 'NetMgmt') -and
                ($routeIsPersistent -eq ($gateway.Store -eq 'Persistent'))) { $match = $true; break }
        }
        if ($match) {
            Add-Result 'ALREADY' "$scopeBase gateway $($gateway.NextHop)" "already present with metric $($gateway.Metric) ($($gateway.Store))"
        } else {
            $missing += $gateway
        }
    }

    $extras = @()
    foreach ($route in $currentRoutes) {
        if ("$($route.Protocol)" -ne 'NetMgmt') { continue }
        $routeKey = "$if|" + (ConvertTo-RouteKey -Prefix $defaultPrefix -NextHop "$($route.NextHop)")
        $routeIsPersistent = $PersistentKeys.ContainsKey($routeKey)
        $isSaved = $false
        foreach ($gateway in $toApply) {
            $sameHop = ((ConvertTo-RouteKey -Prefix $defaultPrefix -NextHop "$($route.NextHop)") -eq
                        (ConvertTo-RouteKey -Prefix $defaultPrefix -NextHop $gateway.NextHop))
            if ($sameHop -and ([int]$route.RouteMetric -eq $gateway.Metric) -and
                ($routeIsPersistent -eq ($gateway.Store -eq 'Persistent'))) { $isSaved = $true; break }
        }
        if (-not $isSaved) { $extras += $route }
    }
    if ($extras.Count -gt 0) {
        try {
            $extras | Remove-NetRoute -Confirm:$false -ErrorAction Stop
            Add-Result 'OK' "$scopeBase gateway set" ("removed {0} manually configured default route(s) not present in the backup" -f $extras.Count)
        } catch {
            Add-Result 'FAIL' "$scopeBase gateway set" "removing a default route not present in the backup failed: $($_.Exception.Message)"
        }
    }

    foreach ($gateway in $missing) {
        $scope = "$scopeBase gateway $($gateway.NextHop)"
        try {
            if ($gateway.Store -eq 'Active') {
                New-NetRoute -InterfaceIndex $if -DestinationPrefix $defaultPrefix -NextHop $gateway.CreateNextHop -RouteMetric $gateway.Metric -PolicyStore ActiveStore -ErrorAction Stop | Out-Null
                Add-Result 'OK' $scope "restored with metric $($gateway.Metric) (active store only)"
            } else {
                New-NetRoute -InterfaceIndex $if -DestinationPrefix $defaultPrefix -NextHop $gateway.CreateNextHop -RouteMetric $gateway.Metric -ErrorAction Stop | Out-Null
                Add-Result 'OK' $scope "restored with metric $($gateway.Metric) (persistent)"
            }
        } catch {
            Add-Result 'FAIL' $scope "restoring the gateway failed: $($_.Exception.Message)"
        }
    }
}

function Restore-DnsServers {
    param($Saved, $Current)
    $if = [int]$Current.ifIndex
    foreach ($family in @('IPv4', 'IPv6')) {
        if (-not $Saved.$family.Present) { continue }
        $scope = "$($Saved.MacAddress) $family DNS servers"
        $savedList = ConvertTo-List -Value $Saved.$family.DnsServers
        $savedServers = @($savedList | ForEach-Object { "$_" })
        if ($savedServers.Count -eq 0) {
            Add-Result 'ALREADY' $scope 'none in the backup - left untouched'
            continue
        }
        if (-not [bool]$Saved.$family.DnsStatic) {
            # Lease-provided DNS (the export reads the origin from the
            # per-interface NameServer registry value): a new lease
            # brings its own servers back, and pinning the captured list
            # as static would stop the interface tracking the lease.
            Add-Result 'ALREADY' $scope ("{0} lease-provided DNS server(s) in the backup - left to the stack" -f $savedServers.Count)
            continue
        }
        try {
            $row = Invoke-CimRead -Query {
                Get-DnsClientServerAddress -InterfaceIndex $if -AddressFamily $family -ErrorAction Stop
            }
            if ($null -eq $row) {
                Add-Result 'FAIL' $scope "Get-DnsClientServerAddress returned nothing for this interface"
                continue
            }
            $rowArray = ConvertTo-Array -Value $row
            if ($rowArray.Count -ne 1) {
                Add-Result 'FAIL' $scope "expected one DNS client row, got $($rowArray.Count)"
                continue
            }
            $currentServers = @($rowArray[0].ServerAddresses | ForEach-Object { "$_" })
            $same = ($currentServers.Count -eq $savedServers.Count)
            if ($same) {
                for ($i = 0; $i -lt $savedServers.Count; $i++) {
                    if ($currentServers[$i] -ne $savedServers[$i]) { $same = $false; break }
                }
            }
            if ($same) {
                Add-Result 'ALREADY' $scope ("already {0}" -f ($savedServers -join ', '))
            } else {
                Set-DnsClientServerAddress -InterfaceIndex $if -ServerAddresses $savedServers -ErrorAction Stop
                Add-Result 'OK' $scope ("set to {0}" -f ($savedServers -join ', '))
            }
        } catch {
            Add-Result 'FAIL' $scope "reading or applying the DNS servers failed: $($_.Exception.Message)"
        }
    }
}

function Restore-DnsRegistration {
    param($Saved, $Current)
    $if = [int]$Current.ifIndex
    $scope = "$($Saved.MacAddress) DNS registration"
    $wanted = [bool]$Saved.DnsRegistration
    try {
        $row = Invoke-CimRead -Query {
            Get-DnsClient -InterfaceIndex $if -ErrorAction Stop
        }
        if ($null -eq $row) {
            Add-Result 'FAIL' $scope 'Get-DnsClient returned nothing for this interface'
            return
        }
        $rowArray = ConvertTo-Array -Value $row
        if ($rowArray.Count -ne 1) {
            Add-Result 'FAIL' $scope "expected one DNS client row, got $($rowArray.Count)"
            return
        }
        if ([bool]$rowArray[0].RegisterThisConnectionsAddress -eq $wanted) {
            Add-Result 'ALREADY' $scope ("already {0}" -f $(if ($wanted) { 'enabled' } else { 'disabled' }))
        } else {
            Set-DnsClient -InterfaceIndex $if -RegisterThisConnectionsAddress $wanted -ErrorAction Stop
            Add-Result 'OK' $scope ("set {0}" -f $(if ($wanted) { 'enabled' } else { 'disabled' }))
        }
    } catch {
        Add-Result 'FAIL' $scope "reading or applying the registration flag failed: $($_.Exception.Message)"
    }
}

function Restore-NetBiosOption {
    param($Saved, $Current)
    $scope = "$($Saved.MacAddress) NetBIOS option"
    $savedOption = $Saved.NetBiosOption
    if ($null -eq $savedOption) {
        # Never configured on the source (Default) - nothing to enforce.
        Add-Result 'ALREADY' $scope 'not set in the backup - left untouched'
        return
    }
    $macColon = ("$($Saved.MacAddress)" -replace '-', ':')
    try {
        $savedOption = [int]$savedOption
        $wmiConfig = Invoke-CimRead -Query {
            Get-CimInstance -ClassName Win32_NetworkAdapterConfiguration -Filter "MACAddress='$macColon'" -ErrorAction Stop
        }
        if ($null -eq $wmiConfig) {
            Add-Result 'FAIL' $scope "no WMI adapter configuration was found for MAC $macColon"
            return
        }
        $wmiArray = ConvertTo-Array -Value $wmiConfig
        if ($wmiArray.Count -ne 1) {
            Add-Result 'FAIL' $scope "expected one WMI adapter configuration for MAC $macColon, got $($wmiArray.Count)"
            return
        }
        $currentOption = $wmiArray[0].TcpipNetbiosOptions
        if ($null -ne $currentOption) { $currentOption = [int]$currentOption }
        if ($currentOption -eq $savedOption) {
            Add-Result 'ALREADY' $scope ("already {0}" -f (Get-NetBiosText $savedOption))
        } else {
            # The NetBIOS option lives in the per-interface NetBT key,
            # named by the WMI SettingID (the interface GUID).  Setting
            # it through the registry is the supported mechanism (the
            # WMI class has no setter for it).
            $settingId = "$($wmiArray[0].SettingID)"
            $regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\NetBT\Parameters\Interfaces\Tcpip_$settingId"
            if (-not (Test-Path -LiteralPath $regPath)) {
                Add-Result 'FAIL' $scope "the NetBT interface key '$regPath' does not exist"
                return
            }
            Set-ItemProperty -LiteralPath $regPath -Name 'NetbiosOptions' -Value $savedOption -Type DWord -ErrorAction Stop
            Add-Result 'OK' $scope ("set to {0}" -f (Get-NetBiosText $savedOption))
        }
    } catch {
        Add-Result 'FAIL' $scope "reading or applying the NetBIOS option failed: $($_.Exception.Message)"
    }
}

function Restore-StaticRoutes {
    param($Saved, $Current, [string]$AddressFamily, [hashtable]$PersistentKeys)
    if (-not $Saved.$AddressFamily.Present) { return }
    $if = [int]$Current.ifIndex
    $scopeBase = "$($Saved.MacAddress) $AddressFamily"

    $savedRoutes = ConvertTo-List -Value $Saved.$AddressFamily.StaticRoutes
    foreach ($route in $savedRoutes) {
        $prefix = "$($route.DestinationPrefix)"
        $scope = "$scopeBase route $prefix"
        try {
            $nextHop = "$($route.NextHop)"
            $metric = [int]$route.RouteMetric
            $savedStore = "$($route.Store)"
            # On-link next-hop spellings are canonicalized for creation:
            # an empty next hop means on-link; the provider takes 0.0.0.0
            # (IPv4) or :: (IPv6) for those.
            $createNextHop = $nextHop
            if ($createNextHop -eq '' -or $createNextHop -eq '0.0.0.0' -or $createNextHop -eq '::') {
                if ($AddressFamily -eq 'IPv6') { $createNextHop = '::' } else { $createNextHop = '0.0.0.0' }
            }
            $key = "$if|" + (ConvertTo-RouteKey -Prefix $prefix -NextHop $nextHop)

            $currentRoutes = ConvertTo-Array -Value (Invoke-CimRead -Query {
                Get-NetRoute -InterfaceIndex $if -DestinationPrefix $prefix -ErrorAction Stop
            })
            # The exact match: same prefix, same (normalized) next hop,
            # same metric.  Variants of the same route with a different
            # metric are replaced; routes with a different next hop are
            # a different route and are left alone.
            $plainKey = ConvertTo-RouteKey -Prefix $prefix -NextHop $nextHop
            $exact = @($currentRoutes | Where-Object {
                ((ConvertTo-RouteKey -Prefix "$($_.DestinationPrefix)" -NextHop "$($_.NextHop)") -eq $plainKey) -and
                ([int]$_.RouteMetric -eq $metric)
            })
            $variants = @($currentRoutes | Where-Object {
                ((ConvertTo-RouteKey -Prefix "$($_.DestinationPrefix)" -NextHop "$($_.NextHop)") -eq $plainKey) -and
                ([int]$_.RouteMetric -ne $metric)
            })
            # Interface-scoped persistent membership: another adapter's
            # persistent route to the same (prefix, next hop) must not
            # satisfy the persistence check here - that is how a saved
            # persistent target could take the ALREADY branch against
            # its own active-only copy and silently lose the route at
            # the next reboot.  Only a persistent entry of THIS
            # interface counts.
            $inPersistent = $PersistentKeys.ContainsKey($key)

            if ($savedStore -eq 'Persistent') {
                if ($exact.Count -gt 0 -and $inPersistent) {
                    if ($variants.Count -gt 0) {
                        $variants | Remove-NetRoute -Confirm:$false -ErrorAction Stop
                        Add-Result 'OK' $scope "removed a wrong-metric variant, kept metric $metric (persistent)"
                    } else {
                        Add-Result 'ALREADY' $scope "already present with metric $metric (persistent)"
                    }
                    continue
                }
                # Either absent, or present in the active view without
                # its persistent-store membership - recreate so it lands
                # in both stores (the no-PolicyStore default).
                if ($exact.Count -gt 0 -or $variants.Count -gt 0) {
                    @($exact + $variants) | Remove-NetRoute -Confirm:$false -ErrorAction Stop
                }
                New-NetRoute -InterfaceIndex $if -DestinationPrefix $prefix -NextHop $createNextHop -RouteMetric $metric -ErrorAction Stop | Out-Null
                Add-Result 'OK' $scope "restored with metric $metric (persistent)"
            } else {
                # Active-only route.
                if ($exact.Count -gt 0 -and -not $inPersistent) {
                    if ($variants.Count -gt 0) {
                        $variants | Remove-NetRoute -Confirm:$false -ErrorAction Stop
                        Add-Result 'OK' $scope "removed a wrong-metric variant, kept metric $metric (active store only)"
                    } else {
                        Add-Result 'ALREADY' $scope "already present with metric $metric (active store only)"
                    }
                    continue
                }
                if ($exact.Count -gt 0 -or $variants.Count -gt 0) {
                    @($exact + $variants) | Remove-NetRoute -Confirm:$false -ErrorAction Stop
                }
                New-NetRoute -InterfaceIndex $if -DestinationPrefix $prefix -NextHop $createNextHop -RouteMetric $metric -PolicyStore ActiveStore -ErrorAction Stop | Out-Null
                Add-Result 'OK' $scope "restored with metric $metric (active store only)"
            }
        } catch {
            Add-Result 'FAIL' $scope "restoring the route failed: $($_.Exception.Message)"
        }
    }
}

function Restore-Adapter {
    # The per-adapter sequence: name, bindings, addresses, gateways and
    # metrics, DNS / registration / NetBIOS, routes.  After the rename
    # step the adapter is RE-QUERIED and re-matched by MAC: the
    # enumerated MSFT_NetAdapter objects are snapshots, so their Name
    # property goes stale the moment the rename lands, and the
    # name-based binding calls must see the new name.  The saved IPv6
    # configuration is only applied when IPv6 was present at export
    # time; when the backup says IPv6 was present but the interface is
    # not there yet (the ms_tcpip6 binding was just re-enabled by the
    # bindings step), a short bounded wait covers the provider's
    # settling time.
    param($Saved, $Current, [hashtable]$PersistentKeys)

    Write-Host ''
    Write-Host ("  Restoring adapter {0} -> '{1}' (currently '{2}')" -f $Saved.MacAddress, $Saved.ConnectionName, $Current.Name) -ForegroundColor White

    Restore-ConnectionName -Saved $Saved -Current $Current
    $currentAdapters = Get-NetkvmAdapters
    $current = Get-AdapterByMac -MacAddress "$($Saved.MacAddress)" -Adapters $currentAdapters
    if ($null -eq $current) { $current = $Current }    # cannot happen mid-run; belt and braces
    Restore-Bindings -Saved $Saved -Current $current

    $wantV6 = $false
    if ($Saved.IPv6.Present) {
        $wantV6 = $true
        $deadline = (Get-Date).AddSeconds(15)
        while ((Get-Date) -lt $deadline) {
            try {
                $v6Interface = ConvertTo-Array -Value (Invoke-CimRead -Query {
                    Get-NetIPInterface -InterfaceIndex ([int]$current.ifIndex) -AddressFamily 'IPv6' -ErrorAction Stop
                })
                if ($v6Interface.Count -gt 0) { break }
            } catch {
                break    # a real read error: stop waiting, the IPv6 steps report it per item
            }
            Start-Sleep -Seconds 1
        }
    }

    Restore-StaticAddresses -Saved $Saved -Current $current -AddressFamily 'IPv4'
    Restore-StaticAddresses -Saved $Saved -Current $current -AddressFamily 'IPv6'
    Restore-InterfaceMetric  -Saved $Saved -Current $current -AddressFamily 'IPv4'
    Restore-InterfaceMetric  -Saved $Saved -Current $current -AddressFamily 'IPv6'
    Restore-DefaultGateways  -Saved $Saved -Current $current -AddressFamily 'IPv4' -PersistentKeys $PersistentKeys
    Restore-DefaultGateways  -Saved $Saved -Current $current -AddressFamily 'IPv6' -PersistentKeys $PersistentKeys
    Restore-DnsServers       -Saved $Saved -Current $current
    Restore-DnsRegistration  -Saved $Saved -Current $current
    Restore-NetBiosOption    -Saved $Saved -Current $current
    Restore-StaticRoutes     -Saved $Saved -Current $current -AddressFamily 'IPv4' -PersistentKeys $PersistentKeys
    Restore-StaticRoutes     -Saved $Saved -Current $current -AddressFamily 'IPv6' -PersistentKeys $PersistentKeys
    if (-not $wantV6) {
        Write-Host '    (IPv6 was not present on this adapter in the backup - IPv6 untouched)' -ForegroundColor DarkGray
    }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

Assert-Administrator

if ([string]::IsNullOrWhiteSpace($Path)) {
    Fail-Restore '-Path is empty.'
}
try {
    $Path = [System.IO.Path]::GetFullPath($Path)
} catch {
    Fail-Restore "-Path '$Path' is not a valid file path: $($_.Exception.Message)"
}

Write-Banner 'Restore-NetConfig: netkvm network configuration restore'
Write-Host "  Input file  : $Path"
Write-Host "  Started     : $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') (local time)"

if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
    Fail-Restore "the backup file '$Path' was not found. Run Export-NetConfig.ps1 BEFORE the upgrade, or pass -Path."
}
try {
    $raw = Get-Content -LiteralPath $Path -Raw -ErrorAction Stop
    $backup = $raw | ConvertFrom-Json -ErrorAction Stop
} catch {
    Fail-Restore "the backup file '$Path' could not be read or parsed as JSON: $($_.Exception.Message)"
}
if ($null -eq $backup -or $null -eq $backup.Adapters) {
    Fail-Restore "the backup file '$Path' carries no Adapters array - it is not an Export-NetConfig.ps1 file."
}
try {
    $schemaVersion = [int]$backup.SchemaVersion
} catch {
    Fail-Restore "the backup file's schema version is '$($backup.SchemaVersion)' - not a number, so this is not a valid Export-NetConfig.ps1 backup."
}
if ($schemaVersion -ne 1) {
    Fail-Restore "the backup file's schema version is $schemaVersion, this script understands version 1 only."
}
$savedAdapters = ConvertTo-List -Value $backup.Adapters
if ($savedAdapters.Count -eq 0) {
    # An empty Adapters array is the legitimate "nothing to capture"
    # marker written by Export-NetConfig.ps1 -AllowEmpty (a machine with
    # no netkvm adapters, e.g. a tools-only install driven by the
    # installer's configuration hook).  Nothing to restore is a SUCCESS
    # on this path - an automated restore run with no adapters to apply
    # must never fail an install for having nothing to do.
    Write-Host ''
    Write-Host 'Restore complete: nothing to restore' -ForegroundColor Green
    Write-Host "(the backup '$Path' contains an empty Adapters array - an -AllowEmpty capture" -ForegroundColor Green
    Write-Host 'of a machine with no netkvm adapters).' -ForegroundColor Green
    exit 0
}
Test-BackupShape -Backup $backup

Write-Host ''
Write-Host ("  Backup      : exported {0} (UTC) on '{1}' by script version {2}, {3} adapter(s)" -f `
    $backup.ExportedAtUtc, $backup.ComputerName, $backup.ScriptVersion, $savedAdapters.Count)
if ("$($backup.ComputerName)" -ne '' -and "$($backup.ComputerName)" -ne $env:COMPUTERNAME) {
    Write-Host ''
    Write-Host ("  WARNING: the backup was taken on '$($backup.ComputerName)', this machine is '$env:COMPUTERNAME'." ) -ForegroundColor Yellow
    Write-Host '  Adapters are matched by MAC; verify this is the right machine before trusting the result.' -ForegroundColor Yellow
}

Write-Host ''
Write-Host 'Enumerating current netkvm adapters...'
$currentAdapters = Get-NetkvmAdapters
if ($currentAdapters.Count -eq 0) {
    Fail-Restore 'no netkvm (virtio) network adapter was found on this machine - there is nothing to restore onto. Verify the virtio drivers installed after the upgrade, then re-run (the restore is idempotent).'
}
foreach ($adapter in $currentAdapters) {
    Write-Host ("  found: {0}  '{1}'  ({2})" -f $adapter.MacAddress, $adapter.Name, $adapter.InterfaceDescription)
}

$persistentKeys = Get-PersistentRouteKeys
Write-Host ("  persistent route store: {0} entr(y/ies)" -f $persistentKeys.Count)

foreach ($saved in $savedAdapters) {
    $mac = "$($saved.MacAddress)"
    $current = Get-AdapterByMac -MacAddress $mac -Adapters $currentAdapters
    if ($null -eq $current) {
        Add-Result 'FAIL' "adapter $mac" 'from the backup was NOT found among the current netkvm adapters - its configuration is NOT restored. If the upgrade is still settling, wait for the devices and re-run (the restore is idempotent).'
        continue
    }
    Restore-Adapter -Saved $saved -Current $current -PersistentKeys $persistentKeys
}

# Current netkvm adapters the backup knows nothing about: informational
# only (a NIC added after the export, or an export limited to other
# adapters) - never a failure, never touched.
foreach ($adapter in $currentAdapters) {
    $known = $false
    foreach ($saved in $savedAdapters) {
        if ((ConvertTo-MacKey -MacAddress "$($saved.MacAddress)") -eq (ConvertTo-MacKey -MacAddress "$($adapter.MacAddress)")) {
            $known = $true
            break
        }
    }
    if (-not $known) {
        Write-Host ''
        Write-Host ("  note: netkvm adapter {0} ('{1}') has no entry in the backup - left untouched" -f $adapter.MacAddress, $adapter.Name) -ForegroundColor Yellow
    }
}

# --- summary ---------------------------------------------------------
Write-Banner 'Restore summary'
Write-Host ("  Items applied     : {0}" -f $script:OkCount)
Write-Host ("  Already correct   : {0}" -f $script:AlreadyCount)
Write-Host ("  Failed items      : {0}" -f $script:FailCount)
if ($script:FailCount -gt 0) {
    Write-Host ''
    Write-Host '  FAILED items (repeated):' -ForegroundColor Red
    foreach ($failure in $script:Failures) {
        Write-Host "    - $failure" -ForegroundColor Red
    }
    Write-Host ''
    Write-Host '====================== RESTORE FINISHED WITH FAILURES ======================' -ForegroundColor Red
    Write-Host '  The configuration above is NOT fully restored. Fix the cause and re-run'    -ForegroundColor Red
    Write-Host '  Restore-NetConfig.ps1 - it is idempotent and completes the remaining work.' -ForegroundColor Red
    Write-Host '==========================================================================' -ForegroundColor Red
    exit 1
}
Write-Host ''
Write-Host 'Restore complete: every item is applied or already correct.' -ForegroundColor Green
Write-Host 'If the upgrade requested a reboot, reboot now and - optionally - re-run this' -ForegroundColor Green
Write-Host 'script afterwards to confirm a clean idempotent pass.' -ForegroundColor Green
exit 0

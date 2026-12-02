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

#include <map>

#include "ConfigFile.h"
#include "ManagementClass.h"

const PCWSTR CLASS_NAME = _TEXT("Win32_NetworkAdapterConfiguration");


const PCWSTR FILE_NAME = _TEXT("C:\\virtio.cfg");

const PCWSTR STRING_FORMAT = _TEXT("%s\t%d\t%s\r\n");
const PCWSTR INTEGER_FORMAT = _TEXT("%s\t%d\t%d\r\n");
const PCWSTR PARAMS_DELIM = _TEXT("\t");;
const PCWSTR STRING_DELIM = _TEXT(",");;
const PCWSTR IPV4_FORMAT = _TEXT("%hhd.%hhd.%hhd.%hhd");


const PCWSTR MACADDR = _TEXT("MACAddress");
const PCWSTR DESCR = _TEXT("Description");
const PCWSTR DHCPEN = _TEXT("DHCPEnabled");
const PCWSTR IPADDR = _TEXT("IPAddress");
const PCWSTR IPSUBNET = _TEXT("IPSubnet");
const PCWSTR IPCONMET = _TEXT("IPConnectionMetric");
const PCWSTR DNSDOM = _TEXT("DNSDomain");
const PCWSTR IPEN = _TEXT("IPEnabled");
const PCWSTR DEFIPGW = _TEXT("DefaultIPGateway");
const PCWSTR IPFLTSECEN = _TEXT("IPFilterSecurityEnabled");
const PCWSTR DNSDMSUFSRCHORD = _TEXT("DNSDomainSuffixSearchOrder");
const PCWSTR DNSHOSTNAME = _TEXT("DNSHostName");
const PCWSTR DNSWINSRES = _TEXT("DNSEnabledForWINSResolution");
const PCWSTR DNSSRCHORD = _TEXT("DNSServerSearchOrder");
const PCWSTR INDX = _TEXT("Index");
const PCWSTR SRVSNAME = _TEXT("ServiceName");
const PCWSTR IFINDEX = _TEXT("InterfaceIndex");
const PCWSTR UPGRADEID = _TEXT("UpgradeId");
const PCWSTR COMPLETE = _TEXT("Complete");

const PCWSTR NETKVM = _TEXT("netkvm");

const PCWSTR ENIPFLTSEC_METHOD = _TEXT("EnableIPFilterSec");
const PCWSTR ENSTATIC_METHOD = _TEXT("EnableStatic");
const PCWSTR SUBNETMSK = _TEXT("SubnetMask");
const PCWSTR ENDNS_METHOD = _TEXT("EnableDNS");
const PCWSTR SETGW_METHOD = _TEXT("SetGateways");

const PCWSTR SETDNSSRCORD_METHOD = _TEXT("SetDNSServerSearchOrder");

const PCWSTR ROUTE = _TEXT("Route");

// Route records are 'prefix,nexthop[,metric[,store]]'.  The optional
// 4th field is the store marker and is only ever written for routes
// that were captured from the active store alone; records without it
// (everything written by earlier versions) are persistent, so files
// written by older versions keep their meaning for this reader, and
// a 3-field record round-trips in both directions.  The reverse
// direction is asymmetric, deliberately: an older reader drops a
// 4-field record of an untagged legacy file, but its exact
// record-shape validation rejects a tagged candidate that carries
// one as a whole - downgrading to such a build loses the pre-upgrade
// backup's restoration when it holds active-only routes (the legacy
// fallback may be unreachable under a custom INSTALLERDIR).  That is
// accepted over the alternative of restoring active-only routes as
// persistent, which changes machine state.
const PCWSTR ROUTE_ACTIVE_FLAG = _TEXT("a");

const PCWSTR NETROUTE_CLASS = _TEXT("MSFT_NetRoute");
const PCWSTR NETROUTE_NAMESPACE = _TEXT("ROOT\\StandardCimv2");
const PCWSTR DSTPREFIX = _TEXT("DestinationPrefix");
const PCWSTR NEXTHOP = _TEXT("NextHop");
const PCWSTR ROUTEMETRIC = _TEXT("RouteMetric");
const PCWSTR ROUTEPROTO = _TEXT("Protocol");
const PCWSTR CREATE_ROUTE_METHOD = _TEXT("Create");
const PCWSTR POLICYSTORE = _TEXT("PolicyStore");

// The static IPv6 addresses are created through the NetTCPIP
// provider as well (the same ROOT\StandardCimv2 namespace as the
// route class): the legacy IP-configuration API rejects every
// IPv6 address outright, while MSFT_NetIPAddress::Create assigns
// them.  IPAddress and InterfaceIndex reuse the IPADDR and IFINDEX
// record/property constants - the parameter names are the same
// strings
const PCWSTR NETIPADDR_CLASS = _TEXT("MSFT_NetIPAddress");
const PCWSTR PREFIXLEN = _TEXT("PrefixLength");
const PCWSTR CREATE_ADDRESS_METHOD = _TEXT("Create");

// The capture-side origin filter: MSFT_NetIPAddress.PrefixOrigin
// reports Manual (1) exactly for a statically configured address
// (verified on a live guest alongside the variant types: 1 for
// New-NetIPAddress entries, 2 WellKnown for the autoconfigured
// link-local, 3 Dhcp for a leased address, 4 RouterAdvertisement
// for a SLAAC one).  The origin is the guard in both directions:
// only a manual address is captured, so nothing the stack
// re-creates on its own is ever saved, and nothing manually
// configured is ever missed
const PCWSTR PREFIXORIGIN = _TEXT("PrefixOrigin");
const int PREFIX_ORIGIN_MANUAL = 1;

// The manual IPv6 addresses are saved as IPV6ADDR records, one per
// address, 'address/prefix' (CIDR notation - '/' occurs in neither
// component, so the pair is unambiguous).  They are written for
// every adapter that has them, independently of the static-IPv4
// block: an adapter can lease its IPv4 address by DHCP and still
// carry a manually configured IPv6 address, and static-ness is a
// per-family property - the IPv4 records stay exactly as they are
// (serialized only for statically configured IPv4 adapters), so a
// leased IPv4 address is never captured and never re-applied as
// static.  For a statically configured IPv4 adapter the same manual
// address also rides the IPAddress array of the legacy block - an
// array that holds the stack-autoconfigured addresses of the
// adapter (SLAAC, DHCPv6) just as much as the manual ones, because
// Win32_NetworkAdapterConfiguration reports the whole list.  The
// restore therefore splits its sources by the format marker below
// (V6FORMAT, see ConfigRead::m_v6_origin_format): a marker file
// restores its manual IPv6 addresses from these records alone and
// never consults the array's IPv6 entries (an empty record set
// means the capture deliberately found no manual address), while a
// file without the marker - written by any earlier version,
// including the builds that introduced these records without it -
// dedups the two sources against each other (ProcessIpv6Addr) and
// classifies the merged list against the live interface at restore
// time (SkipStackOwnedIPv6Addresses), because a file without the
// marker never recorded an origin.
//
// Cross-version, deliberately asymmetric like the 4-field route
// record (see ROUTE_ACTIVE_FLAG above): the stock reader drops an
// unknown VT_BSTR record silently, so a file with IPV6ADDR records
// degrades to its legacy content there, while the exact-shape
// readers (every build since the record-validation fix) reject a
// tagged candidate that carries the unknown record as a whole -
// downgrading to such a build loses the pre-upgrade backup's
// restoration when it holds a manual IPv6 address (the legacy
// fallback may be unreachable under a custom INSTALLERDIR).  That
// is accepted over the alternative of not saving the manual IPv6
// addresses of DHCP adapters at all, which loses them on every
// upgrade - the defect this record exists to fix
const PCWSTR IPV6ADDR = _TEXT("IPV6ADDR");
const PCWSTR IPV6ADDR_DELIM = _TEXT("/");

// The format marker record, 'V6Format<TAB>3<TAB>1': written
// unconditionally as the record right after the optional UpgradeId
// header of EVERY capture this writer takes - including a capture
// that finds no manual IPv6 address (the zero-manual case) and the
// headerless legacy uninstall save, which passes an empty upgrade
// id.  The upgrade id header cannot serve as the new-vs-legacy
// discriminator precisely because of that save: a new capture can
// be headerless, and in the zero-manual case it would be
// indistinguishable from a legacy file.  The marker is what the
// restore keys its IPv6 source decision on (ConfigRead::
// m_v6_origin_format): a marker file's manual IPv6 addresses are
// the origin-qualified IPV6ADDR records alone (or the explicit
// IPV6UNKNOWN record, or neither - deliberately none), while a
// markerless file restores through the legacy live-presence
// heuristic instead.
//
// The marker is a structural record like the provenance header:
// exact shape (record name, VT_I4, the value 1), prologue position
// (before any adapter content), at most one.  Any other shape of a
// record with this name - including a value this reader does not
// know, i.e. a newer format whose semantics it must not guess -
// skips the candidate file outright.
//
// Cross-version, deliberately asymmetric like the IPV6ADDR record
// (see above): the stock reader drops an unknown record silently,
// so a file with the marker degrades to its legacy content there,
// while the exact-shape readers (every build since the
// record-validation fix) reject a tagged candidate that carries the
// unknown record as a whole.  That is accepted over the alternative
// of a discriminator that misreads a new headerless capture as
// legacy, which would restore the stack's own addresses as manual
// configuration - the defect the marker exists to prevent
const PCWSTR V6FORMAT = _TEXT("V6Format");

// The per-adapter unknown record for the manual IPv6 addresses,
// 'IPV6UNKNOWN<TAB>3<TAB>1', written in place of the IPV6ADDR
// records inside the adapter block (right after its MACAddress
// record, before the legacy block, so the reader knows the state
// before the block's arrays arrive): it is emitted whenever the
// capture could not determine an adapter's manual IPv6 addresses -
// the adapter's interface index was unreadable, so the collected
// addresses cannot be attached to its block, or the collection
// query itself failed after its retries, which leaves the state
// unknown for every adapter of that capture.  The record keeps
// "unknown" distinguishable from "deliberately none": an adapter
// with neither the records nor this marker has no manual IPv6
// address as far as the capture could tell, while an adapter with
// this marker might have any.  The restore treats unknown as
// unknown - it classifies whatever unqualified address list the
// adapter's legacy block carries against the live interface (the
// same heuristic a markerless file takes) and reports the state,
// never restoring nothing on the word of a list that was never
// read.
//
// Cross-version: the same asymmetry as the IPV6ADDR record - the
// stock reader drops it silently, the exact-shape readers reject a
// tagged candidate carrying it, and a headerless new file degrades
// to its legacy content on those readers
const PCWSTR IPV6UNKNOWN = _TEXT("IPV6UNKNOWN");

// The NetTCPIP provider writes a route created without an explicit
// PolicyStore to both the active and the persistent store ('route add
// -p' semantics); an explicit store scopes the creation to it (and
// Create rejects PersistentStore outright - persistence is only
// reachable through the store-pairing default).
const PCWSTR POLICY_STORE_ACTIVE = _TEXT("ActiveStore");
const PCWSTR POLICY_STORE_PERSISTENT = _TEXT("PersistentStore");

// Routes added by 'route add -p', netsh or New-NetRoute report
// MSFT_NetRoute.Protocol == NetMgmt (3). The value is also passed
// explicitly to MSFT_NetRoute.Create on restore, so that the restored
// routes are reported as NetMgmt and picked up again by the next
// upgrade.
const int ROUTE_PROTO_NETMGMT = 3;


class Config
{
public:
    Config(const PCWSTR filename);
    ~Config();
    virtual bool Run() = 0;
    bool Init(bool read = false);
    void Close();
protected:
    ManagementClass* nac;
    ConfigFile* cf;
    std::wstring name;
};

struct RouteConfig
{
    std::wstring dst_prefix;
    std::wstring next_hop;
    unsigned int metric = 0;
    // True when the route was captured from the persistent store as
    // well as the active one.  The default keeps records written
    // before the distinction existed (and a capture whose persistent
    // store enumeration failed) on the safe side: restoring a route
    // as persistent preserves it, marking it active-only loses it at
    // the next reboot.
    bool persistent = true;
    bool restored = false;
};

// A manually configured IPv6 address, captured by origin through the
// NetTCPIP provider (see CollectManualIPv6Addresses): the address
// and its prefix length are saved as a pair, exactly the two values
// MSFT_NetIPAddress::Create needs to assign it back
struct Ipv6AddressConfig
{
    std::wstring address;
    unsigned int prefix_length = 0;
};

class ConfigWrite : public Config
{
public:
    ConfigWrite(const PCWSTR filename, const PCWSTR upgradeId = nullptr)
        : Config(filename)
    {
        if (upgradeId != nullptr)
        {
            upgrade_id = upgradeId;
        }
    }
    bool Run();
private:
    bool CollectStaticRoutes(std::map<int, std::vector<RouteConfig> >& routes);
    bool CollectManualIPv6Addresses(std::map<int, std::vector<Ipv6AddressConfig> >& addresses);
    std::wstring upgrade_id;
};

struct AdapterConfig
{
    std::vector<std::wstring> ipv4_addr;
    std::vector<std::wstring> ipv4_subnet;
    std::vector<std::wstring> ipv4_def_gw;
    std::vector<std::wstring> ipv6_addr;
    std::vector<std::wstring> ipv6_subnet;
    std::vector<std::wstring> ipv6_def_gw;
    std::vector<std::wstring> dns_dom_suff_srch_ord;
    std::vector<std::wstring> dns_serv_srch_ord;
    std::vector<RouteConfig> routes;

    std::wstring mac_addr;
    std::wstring descr;
    std::wstring dns_dom;
    std::wstring srvc_name;
    std::wstring dns_host_name;

    bool dhcp_en = false;
    bool ip_en = false;
    bool ip_filt_sec_en = false;
    bool dns_for_wins_res_en = false;

    // Set once the IP configuration has been applied to the matched
    // adapter: the restore attempts must not reapply it on every
    // retry of an adapter whose routes are still pending
    bool ip_settings_applied = false;

    // Set once an IPv6 address of the matched adapter is settled,
    // index-paired with ipv6_addr: created on it, or confirmed by
    // the legacy live-presence check (SkipStackOwnedIPv6Addresses)
    // as already present - the stack owns it, or it is manual
    // already.  MSFT_NetIPAddress::Create is not idempotent
    // (re-creating an address the interface already has fails), so
    // a retry of a still-pending adapter must not re-create an
    // address it already applied, and a settled address must not be
    // reported as a restoration failure either
    std::vector<bool> ipv6_addr_applied;

    // Set by the IPV6UNKNOWN record: the capture could not
    // determine this adapter's manual IPv6 addresses (an unreadable
    // interface index, or a failed collection), which is a state
    // apart from an empty ipv6_addr - "unknown" is never "none".
    // In a marker file (m_v6_origin_format) it also makes the
    // legacy block's unqualified IPv6 list a restore source again:
    // the live-presence heuristic runs on it, exactly as in a
    // markerless file
    bool ipv6_unknown = false;

    unsigned int ip_conn_metr = 0;
    unsigned int index = 0;
};

class ConfigRead : public Config
{
public:
    ConfigRead(const PCWSTR filename, const PCWSTR upgradeId = nullptr);
    bool Run();
    size_t RestoredCount() const { return m_restored_count; }
    size_t AdapterCount() const { return m_adapters_count; }
    size_t RoutesTotalCount() const { return m_routes_total; }
    size_t RoutesRestoredCount() const { return m_routes_restored; }
    const std::wstring& FailedRoutes() const { return m_failed_routes; }
    bool IpConfigFailed() const { return m_ip_config_failed; }
protected:
    enum SplitType
    {
        None,
        Ipv4,
        Ipv6
    };
    std::vector<std::wstring> SplitStringAsVector(std::wstring const& line, const PCWSTR delim, SplitType type = SplitType::None);
    bool ProcessInteger(std::vector<std::wstring>& vector);
    bool ProcessString(std::vector<std::wstring>& vector);
    bool ProcessRoute(std::vector<std::wstring>& vector);
    bool ProcessIpv6Addr(std::vector<std::wstring>& vector);
    bool ProcessBoolean(std::vector<std::wstring>& vector);
    bool ProcessArrayOfStrings(std::vector<std::wstring>& vector);
    bool ProcessParametesAsVector(std::vector<std::wstring>& vector);
    bool ApplyAdapterConfig(AdapterConfig const& cfg);
    bool RestoreIPv6Addresses(AdapterConfig& cfg, int ifIndex);
    // The live-presence classification of an unqualified IPv6 list
    // - a markerless file's, or a marker file's unknown-state
    // adapter's (see RestoreIPv6Addresses): leaves every saved
    // address the live stack already owns unchanged (marked
    // settled, origin and prefix mismatches reported).  Returns
    // false when the live view could not be read after the check's
    // own retries - the caller then creates nothing and reports the
    // unknown result, it must never fall back to creating blindly
    bool SkipStackOwnedIPv6Addresses(AdapterConfig& cfg, int ifIndex);
    bool RestoreRoutes(AdapterConfig& cfg, int ifIndex);
private:
    // The address and subnet lists are passed explicitly, so the
    // method does not dig them out of the configuration itself.
    // IPv4 only: the legacy API rejects every IPv6 address (see
    // RestoreIPv6Addresses for the NetTCPIP path the static IPv6
    // addresses take instead)
    bool EnableStatic(std::vector<std::wstring> const& addr,
                      std::vector<std::wstring> const& subnet);
    bool SetDNSServer(AdapterConfig const& cfg);
    bool SetGateWays(AdapterConfig const& cfg, bool ipv4 = true);
    bool EnableDNS(AdapterConfig const& cfg);
    bool BuildSafeArrayFromVector(SAFEARRAY** sa, std::vector<std::wstring> const& arr);
    bool IsValidIPv4Address(std::wstring const& address);
    bool IsLinkLocalIPv6Address(std::wstring const& address);
    bool HasStaticIpv6Address(AdapterConfig const& cfg);
    // The comma-joined saved IPv6 addresses that are neither
    // link-local nor settled: the list a failure summary names
    std::wstring PendingIpv6AddressList(AdapterConfig const& cfg);
protected:
    AdapterConfig cur;
    std::vector<AdapterConfig> adapters;
    std::wstring expected_upgrade_id;
    size_t m_restored_count = 0;
    size_t m_adapters_count = 0;
    size_t m_routes_total = 0;
    size_t m_routes_restored = 0;
    std::wstring m_failed_routes;
    // Sticky for the whole run: an IP configuration call failed;
    // matched-adapter and route counts cannot see such failures
    bool m_ip_config_failed = false;
    // Per invocation of ApplyAdapterConfig, unlike the sticky flag
    // above: tells the restore retry loop whether THIS application
    // succeeded, so a failed one is retried while the adapter is
    // still pending for its routes, while the run-level summary
    // semantics stay unchanged
    bool m_ip_config_failed_last_call = false;
    // Sticky for the whole run: a record failed to parse - malformed
    // route content, a wrong field count, or a record shape (name
    // or name/type combination) the writer never emits.  A tagged
    // (UpgradeId) candidate is rejected wholesale, a legacy file
    // only drops the record
    bool m_route_parse_failed = false;
    // Set once the V6FORMAT marker record has been seen and
    // accepted: the new-vs-legacy discriminator of the IPv6 address
    // restoration.  Every capture this writer takes writes the
    // marker - the upgrade-run capture with its UpgradeId header
    // and the headerless legacy uninstall save alike - and no file
    // written by an earlier version ever has one, so its presence
    // selects the restore source: a marker file's manual IPv6
    // addresses are the origin-qualified IPV6ADDR records alone,
    // and the IPv6 entries of the legacy IPAddress array are not
    // parsed into the restore list at all (an empty record set
    // means the capture deliberately found no manual address, and
    // the automatic addresses riding the array are left un-restored
    // by design), except for an adapter carrying the IPV6UNKNOWN
    // record, whose unknown state falls back to the unqualified
    // list and the live-presence heuristic.  A markerless file -
    // any file written by an earlier version, the
    // IPV6ADDR-introducing builds included - keeps the array-derived
    // list and classifies it against the live interface instead
    // (SkipStackOwnedIPv6Addresses).  A marker file whose marker
    // record was lost to damage parses as legacy and takes that
    // classification path - the safe direction: a manual address
    // absent from the live interface is still created, and one the
    // stack already owns is still skipped
    bool m_v6_origin_format = false;
};

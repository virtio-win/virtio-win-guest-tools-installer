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
#include "ConfigClass.h"
#include <set>
#include <cwctype>

static const int RESTORE_MAX_RETRIES = 5;
static const DWORD RESTORE_RETRY_DELAY_MS = 3000;

// Routes are retried separately from the adapter retry loop: once the
// adapter has been matched, only the routes that are still missing are
// re-attempted, with a short delay - the transient window (the WMI
// stack settling right after EnableStatic) is much shorter than the
// device re-enumeration the adapter loop waits for
static const int ROUTE_RESTORE_ATTEMPTS = 5;
static const DWORD ROUTE_RETRY_DELAY_MS = 1000;

// Static IPv6 addresses are retried the same way the routes are:
// created through the NetTCPIP provider once the adapter is
// matched, re-attempting only the ones that are still missing
static const int ADDR_RESTORE_ATTEMPTS = 5;
static const DWORD ADDR_RETRY_DELAY_MS = 1000;

// A failed route collection is retried in place, like a failed route
// creation: a transient failure must not silently drop routes from
// the capture
static const int ROUTE_COLLECT_ATTEMPTS = 3;
static const DWORD ROUTE_COLLECT_RETRY_DELAY_MS = 1000;

// The live-presence classification of a headerless file's IPv6
// addresses (SkipStackOwnedIPv6Addresses) waits for the RA-driven
// autoconfiguration before it reads the live address list: the
// interface was just re-enumerated by the driver installation, and
// the stack solicits a router advertisement within moments of
// coming up, so a few seconds let the common case land before the
// list is read.  The wait is bounded and the residual race is
// documented at the classification itself
static const DWORD V6_AUTOCONFIG_SETTLE_MS = 5000;

// The live-view enumeration of that classification is retried in
// place, like the route collection: a transient failure must turn
// into neither a blind creation (which would restore the stack's
// own addresses as manual configuration) nor a silent loss
static const int V6_LIVE_CHECK_ATTEMPTS = 3;
static const DWORD V6_LIVE_CHECK_RETRY_DELAY_MS = 1000;

// The manual-IPv6 capture query is retried in place as well: with a
// persistent failure degrading the capture to the explicit unknown
// state instead of failing it (see ConfigWrite::Run), the in-place
// retries are the only transient-failure recovery the collection
// has - Save no longer sees it fail
static const int V6_COLLECT_ATTEMPTS = 3;
static const DWORD V6_COLLECT_RETRY_DELAY_MS = 1000;

Config::Config(const PCWSTR filename)
{
    nac = nullptr;
    cf = nullptr;
    name = filename;
}

Config::~Config()
{
    Close();
}

bool Config::Init(bool read)
{
    HRESULT hr = S_OK;

    hr = ::CoInitializeEx(NULL,
        COINIT_MULTITHREADED);

    if (FAILED(hr))
    {
        LogReport(hr, L"Cannot initialize COM");
        return false;
    }

    nac = new ManagementClass(CLASS_NAME);
    cf = new ConfigFile(name.c_str());

    return cf->Open(read);
}

void Config::Close()
{
    if (cf)
    {
        delete cf;
        cf = nullptr;
    }

    if (nac)
    {
        delete nac;
        nac = nullptr;
    }

    ::CoUninitialize();
}

bool ConfigWrite::Run()
{
    if (!upgrade_id.empty())
    {
        // Provenance header: allows the restore to verify that this
        // file was written by the current upgrade run
        cf->WriteLine(STRING_FORMAT, UPGRADEID, VT_BSTR, upgrade_id.c_str());
    }

    // The format marker, written unconditionally by every capture
    // this writer takes - the tagged upgrade-run capture and the
    // headerless legacy uninstall save alike, and a capture that
    // finds no manual IPv6 address just as much as one that finds
    // them (see V6FORMAT in ConfigClass.h): the restore keys its
    // IPv6 source decision on this record, not on the presence of
    // the provenance header above, precisely because the uninstall
    // save writes no header and a new-but-headerless capture would
    // otherwise be indistinguishable from a legacy file in the
    // zero-manual case
    cf->WriteLine(INTEGER_FORMAT, V6FORMAT, VT_I4, 1);

    // Static routes are not part of Win32_NetworkAdapterConfiguration,
    // so collect them separately, keyed by the interface index, to be
    // able to attach them to the owning adapter below. A failed
    // collection is retried in place (each attempt uses a fresh map,
    // CollectStaticRoutes accumulates into it): a transient failure
    // must not silently drop routes, and a persistent one keeps the
    // partial collection of the last attempt instead of losing it.
    std::map<int, std::vector<RouteConfig> > routes;

    for (int attempt = 1; attempt <= ROUTE_COLLECT_ATTEMPTS; attempt++)
    {
        std::map<int, std::vector<RouteConfig> > collected;

        if (CollectStaticRoutes(collected))
        {
            routes.swap(collected);
            break;
        }

        LogReport(S_OK, L"Failed to collect static routes (attempt %d of %d)",
                 attempt, ROUTE_COLLECT_ATTEMPTS);

        if (attempt == ROUTE_COLLECT_ATTEMPTS)
        {
            routes.swap(collected);
            LogReport(S_OK, L"Saving the network settings with a possibly "
                     L"incomplete route collection");
        }
        else
        {
            Sleep(ROUTE_COLLECT_RETRY_DELAY_MS);
        }
    }

    // The manually configured IPv6 addresses are collected through
    // the NetTCPIP provider before the adapter loop, keyed by the
    // interface index like the routes: the legacy block saves the
    // address list only of a statically configured IPv4 adapter
    // (bStaticIP below), so an adapter that leases its IPv4 address
    // by DHCP would lose a manually configured IPv6 address -
    // static-ness is a per-family property.  A failed collection is
    // retried in place like the route collection, but a persistent
    // failure does not fail the capture and does not keep a partial
    // set either: an address list silently shortened by a failed
    // read would restore a subset of the manual addresses while the
    // file still claims a complete capture, so the partial map of
    // the failed attempts is discarded and the state of EVERY
    // adapter is recorded as unknown in the file (IPV6UNKNOWN) -
    // the restore then treats unknown as unknown, never as none,
    // and recovers what it can through the legacy live-presence
    // heuristic.  Failing the whole upgrade over one unreadable
    // query, as this path once did, was overreach: the IPv4
    // settings and the routes are still saved, and the loss stays
    // visible at both ends - logged here and reported by the
    // restore
    std::map<int, std::vector<Ipv6AddressConfig> > manual_v6;
    bool v6_collection_unknown = false;

    for (int attempt = 1; attempt <= V6_COLLECT_ATTEMPTS; attempt++)
    {
        std::map<int, std::vector<Ipv6AddressConfig> > collected;

        if (CollectManualIPv6Addresses(collected))
        {
            manual_v6.swap(collected);
            break;
        }

        LogReport(S_OK, L"Failed to collect the manual IPv6 addresses "
                 L"(attempt %d of %d)", attempt, V6_COLLECT_ATTEMPTS);

        if (attempt == V6_COLLECT_ATTEMPTS)
        {
            v6_collection_unknown = true;
            LogReport(S_OK, L"Saving the network settings without the manual "
                     L"IPv6 addresses: their collection failed after %d "
                     L"attempts, and the IPv6 state of every adapter is "
                     L"recorded as unknown", V6_COLLECT_ATTEMPTS);
        }
        else
        {
            Sleep(V6_COLLECT_RETRY_DELAY_MS);
        }
    }

    if (nac->GetInstances())
    {
        while (nac->MoveNext())
        {
            std::wstring srvname = nac->GetStringProperty(SRVSNAME);
            if (nac->IsReadFailed())
            {
                // An unreadable service name must not read as
                // "not netkvm": the adapter would be dropped from
                // the capture while the file still looks complete,
                // masking the fallback candidates.  With the
                // completion marker in place the safe response is to
                // fail the capture outright, exactly like an
                // unreadable MAC address: the file is left without
                // the marker, Save retries it, and on persistent
                // failure the restore rejects it and the legacy
                // fallback applies.
                // Name the adapter as precisely as the reads allow -
                // every other capture failure in this loop is
                // attributed by MAC address or interface index, and
                // "an adapter" would leave the loss unattributed
                std::wstring failed_mac = nac->GetStringProperty(MACADDR);
                if (!nac->IsReadFailed())
                {
                    LogReport(S_OK, L"Failed to read the service name of "
                             L"mac=%ws, failing the capture",
                             failed_mac.c_str());
                }
                else
                {
                    int failed_ifindex = nac->GetIntProperty(IFINDEX);
                    if (!nac->IsReadFailed())
                    {
                        LogReport(S_OK, L"Failed to read the service name of "
                                 L"the adapter with the interface index %d, "
                                 L"failing the capture",
                                 failed_ifindex);
                    }
                    else
                    {
                        LogReport(S_OK, L"Failed to read the service name of "
                                 L"an adapter whose MAC address and interface "
                                 L"index are also unreadable, failing the "
                                 L"capture");
                    }
                }
                return false;
            }
            if ((srvname.compare(NETKVM)) == 0)
            {
                int ifindex = nac->GetIntProperty(IFINDEX);
                bool ifindex_ok = !nac->IsReadFailed();
                if (!ifindex_ok)
                {
                    // The interface index is unknown, so the routes of
                    // this adapter cannot be looked up below: its IP
                    // configuration is more important, and the
                    // collection retry above covers route-level
                    // failures only.  Its manual IPv6 addresses cannot
                    // be attached either, but they are not silently
                    // dropped: the block below carries the explicit
                    // IPV6UNKNOWN record, so the restore sees an
                    // unknown state instead of a list that reads as
                    // none
                    LogReport(S_OK, L"Failed to read the interface index "
                             L"of mac=%ws, cannot attach its routes; its "
                             L"manual IPv6 addresses are recorded as "
                             L"unknown",
                             nac->GetStringProperty(MACADDR).c_str());
                }
                // Never look the routes or the manual IPv6 addresses up
                // by the read-failure default 0: as far as this capture
                // can tell, an adapter with an unknown index owns
                // neither
                std::map<int, std::vector<RouteConfig> >::const_iterator it =
                    ifindex_ok ? routes.find(ifindex) : routes.end();
                bool hasRoutes = (it != routes.end() && !it->second.empty());
                std::map<int, std::vector<Ipv6AddressConfig> >::const_iterator v6it =
                    ifindex_ok ? manual_v6.find(ifindex) : manual_v6.end();
                bool hasManualV6 = (v6it != manual_v6.end() && !v6it->second.empty());
                // The adapter's manual IPv6 state is unknown when the
                // collection failed for the whole file (its partial map
                // was discarded above) or when this adapter's interface
                // index cannot be read (its addresses cannot be
                // attached): the state must never read as "none", so it
                // is carried by the explicit IPV6UNKNOWN record below
                // instead of an absent record set
                const bool adapter_v6_unknown = v6_collection_unknown || !ifindex_ok;
                // IPEnabled is only set for IPv4-bound adapters, but
                // IPv6-only adapters can still own static routes.
                // Both reads always run: the old expression
                // short-circuited past DHCPEnabled whenever IPEnabled
                // was false, read failure or not.
                bool ip_en = nac->GetBoolProperty(IPEN);
                bool ip_en_ok = !nac->IsReadFailed();
                bool dhcp_en = nac->GetBoolProperty(DHCPEN);
                bool dhcp_en_ok = !nac->IsReadFailed();
                bool bStaticIP = ip_en && !dhcp_en;

                if (!ip_en_ok || !dhcp_en_ok)
                {
                    // A failed IPEnabled/DHCPEnabled read must not
                    // read as "not static" either: that would silently
                    // drop the IP records of a static adapter, and an
                    // IPv6-only adapter with routes would be skipped
                    // below and lose them as well.  Save the IP
                    // settings conservatively instead: the restore
                    // applies them per field and skips what was not
                    // readable (empty arrays), so an adapter that is
                    // really DHCP-enabled at worst gets its readable
                    // arrays reapplied, and the assumption is logged
                    // here rather than hidden in the file.
                    LogReport(S_OK, L"Failed to read the IP configuration "
                             L"flags of mac=%ws, saving the IP settings "
                             L"conservatively",
                             nac->GetStringProperty(MACADDR).c_str());
                    bStaticIP = true;
                }

                if (!bStaticIP && !hasRoutes && !hasManualV6 && !adapter_v6_unknown)
                {
                    // DHCP-enabled and IPv6-only adapters don't need
                    // their IPv4 settings saved, but they still can
                    // own static routes and manually configured IPv6
                    // addresses.  An adapter with none of those and a
                    // known-empty manual IPv6 state has nothing to
                    // save; an adapter whose IPv6 state is unknown is
                    // saved - its IPV6UNKNOWN record is information,
                    // and dropping the adapter would turn the unknown
                    // state back into a silent none
                    continue;
                }

                LogReport(S_OK, L"srvname = %ws", srvname.c_str());

                // The MAC address is the key the restore matches
                // adapters by.  A block written with an unreadable
                // (empty) MAC can never match any adapter, yet the
                // capture would still complete and the file would
                // mask the fallback candidates, so fail the capture
                // before the block is written: the file is left
                // without the Complete marker, Save retries it, and
                // on persistent failure the restore rejects the file
                // and the legacy fallback applies
                std::wstring mac_addr = nac->GetStringProperty(MACADDR);
                if (nac->IsReadFailed())
                {
                    // The interface index read above may have failed
                    // too, in which case ifindex is the read-failure
                    // default 0: never log it as the adapter's real
                    // index, it would point whoever reads the log at
                    // the wrong adapter
                    if (ifindex_ok)
                    {
                        LogReport(S_OK, L"Failed to read the MAC address of "
                                 L"the adapter with the interface index %d",
                                 ifindex);
                    }
                    else
                    {
                        LogReport(S_OK, L"Failed to read the MAC address of "
                                 L"an adapter whose interface index is also "
                                 L"unreadable");
                    }
                    return false;
                }

                cf->WriteLine(STRING_FORMAT, MACADDR, VT_BSTR, mac_addr.c_str());

                // The adapter's manual IPv6 state, written right
                // after the MAC address and before the legacy block
                // so the reader knows it when the block's arrays
                // arrive: the explicit IPV6UNKNOWN record whenever
                // the state could not be determined, and the
                // IPV6ADDR records (possibly none - deliberately no
                // manual address) further below whenever it could
                if (adapter_v6_unknown)
                {
                    cf->WriteLine(INTEGER_FORMAT, IPV6UNKNOWN, VT_I4, 1);
                }

                if (bStaticIP)
                {
                    // Read every array property the restore re-applies
                    // before any of the block is written: an
                    // unreadable value is unknown state, not empty
                    // state.  The empty string the getter returns on a
                    // failed read is byte-identical to the record of a
                    // genuinely unset setting (e.g. no default
                    // gateway), so a block written from it would
                    // restore an adapter without its static address or
                    // DNS servers while the file still claims a
                    // complete capture - the empty address then skips
                    // EnableStatic at restore and the static IP is
                    // silently lost.  Fail the capture instead, exactly
                    // like an unreadable MAC address or service name:
                    // the block is not written, the file is left
                    // without the Complete marker, Save retries it,
                    // and on persistent failure Save discards the
                    // staged file, so no tagged candidate is ever
                    // published and the legacy fallback applies.  A
                    // property that is genuinely unset does NOT fail
                    // the capture: the array getter flags failed
                    // reads only, never a null or empty variant.
                    //
                    // The remaining reads of this block are
                    // deliberately not gated on their read status:
                    // Description, Index, IPConnectionMetric,
                    // IPFilterSecurityEnabled and
                    // DNSEnabledForWINSResolution are never re-applied
                    // by the restore, so a substituted value cannot
                    // change machine state, and DNSHostName/DNSDomain
                    // cannot be told apart from a genuinely unset
                    // value by the string getter (a NULL variant fails
                    // its type check), whose empty restored value is
                    // what a machine without them produces anyway -
                    // each failed read is still logged by its getter,
                    // with the property named.
                    std::wstring ip_addrs = nac->GetSafeArrayProperty(IPADDR);
                    const bool ip_addrs_ok = !nac->IsReadFailed();
                    std::wstring ip_subnets = nac->GetSafeArrayProperty(IPSUBNET);
                    const bool ip_subnets_ok = !nac->IsReadFailed();
                    std::wstring def_gws = nac->GetSafeArrayProperty(DEFIPGW);
                    const bool def_gws_ok = !nac->IsReadFailed();
                    std::wstring dns_suffixes = nac->GetSafeArrayProperty(DNSDMSUFSRCHORD);
                    const bool dns_suffixes_ok = !nac->IsReadFailed();
                    std::wstring dns_servers = nac->GetSafeArrayProperty(DNSSRCHORD);
                    const bool dns_servers_ok = !nac->IsReadFailed();

                    if (!ip_addrs_ok || !ip_subnets_ok || !def_gws_ok ||
                        !dns_suffixes_ok || !dns_servers_ok)
                    {
                        // The getters already logged their own failure
                        // line with the property name and the error;
                        // this one attributes the failed capture to
                        // the adapter the property belongs to
                        LogReport(S_OK, L"Failed to read the %ws of "
                                 L"mac=%ws, failing the capture",
                                 (!ip_addrs_ok ? IPADDR :
                                  !ip_subnets_ok ? IPSUBNET :
                                  !def_gws_ok ? DEFIPGW :
                                  !dns_suffixes_ok ? DNSDMSUFSRCHORD :
                                  DNSSRCHORD),
                                 mac_addr.c_str());
                        return false;
                    }

                    cf->WriteLine(STRING_FORMAT, DESCR, VT_BSTR, nac->GetStringProperty(DESCR).c_str());
//                    cf->WriteLine(INTEGER_FORMAT, DHCPEN, VT_BOOL, nac->GetBoolProperty(DHCPEN));
                    cf->WriteLine(STRING_FORMAT, IPADDR, VT_ARRAY | VT_BSTR, ip_addrs.c_str());
                    cf->WriteLine(STRING_FORMAT, IPSUBNET, VT_ARRAY | VT_BSTR, ip_subnets.c_str());
                    cf->WriteLine(INTEGER_FORMAT, IPCONMET, VT_I4, nac->GetIntProperty(IPCONMET));
                    cf->WriteLine(STRING_FORMAT, DNSDOM, VT_BSTR, nac->GetStringProperty(DNSDOM).c_str());
//                    cf->WriteLine(INTEGER_FORMAT, IPEN, VT_BOOL, nac->GetBoolProperty(IPEN));
                    cf->WriteLine(STRING_FORMAT, DEFIPGW, VT_ARRAY | VT_BSTR, def_gws.c_str());
                    cf->WriteLine(INTEGER_FORMAT, IPFLTSECEN, VT_BOOL, nac->GetBoolProperty(IPFLTSECEN));
                    cf->WriteLine(STRING_FORMAT, DNSDMSUFSRCHORD, VT_ARRAY | VT_BSTR, dns_suffixes.c_str());
                    cf->WriteLine(STRING_FORMAT, DNSHOSTNAME, VT_BSTR, nac->GetStringProperty(DNSHOSTNAME).c_str());
                    cf->WriteLine(INTEGER_FORMAT, DNSWINSRES, VT_BOOL, nac->GetBoolProperty(DNSWINSRES));
                    cf->WriteLine(STRING_FORMAT, DNSSRCHORD, VT_ARRAY | VT_BSTR, dns_servers.c_str());
                    cf->WriteLine(INTEGER_FORMAT, INDX, VT_I4, nac->GetIntProperty(INDX));
                }

                // The manual IPv6 addresses are saved for every
                // adapter that has them, independently of the
                // static-IPv4 block above: the records are the only
                // carrier of a manual IPv6 address on an adapter
                // whose IPv4 is leased (no legacy block is written
                // for it), while on a statically configured adapter
                // the same address also rides the IPAddress array of
                // the block above.  The restore splits the two
                // sources by the format marker: a marker file
                // ignores the array's IPv6 entries and assigns each
                // record exactly once, while a markerless file
                // (written by an earlier version) dedups the two
                // sources (ProcessIpv6Addr), because
                // MSFT_NetIPAddress::Create is not idempotent and
                // the restore must assign each address exactly once.
                // An adapter whose state is unknown carries the
                // IPV6UNKNOWN record written above instead - never
                // a record set that would read as "none"
                if (!adapter_v6_unknown && v6it != manual_v6.end())
                {
                    for (size_t i = 0; i < v6it->second.size(); i++)
                    {
                        std::wstring value = v6it->second[i].address +
                            IPV6ADDR_DELIM +
                            std::to_wstring(v6it->second[i].prefix_length);
                        cf->WriteLine(STRING_FORMAT, IPV6ADDR, VT_BSTR, value.c_str());
                    }
                }

                if (it != routes.end())
                {
                    for (size_t i = 0; i < it->second.size(); i++)
                    {
                        const RouteConfig& rc = it->second[i];
                        std::wstring value = rc.dst_prefix + STRING_DELIM +
                            rc.next_hop + STRING_DELIM +
                            std::to_wstring(rc.metric);
                        if (!rc.persistent)
                        {
                            // The store marker is only appended for
                            // active-only routes, so every 3-field record
                            // ever written keeps its persistent meaning
                            value += STRING_DELIM;
                            value += ROUTE_ACTIVE_FLAG;
                        }
                        cf->WriteLine(STRING_FORMAT, ROUTE, VT_BSTR, value.c_str());
                    }
                }
                // ServiceName must be last: ConfigRead::Run() uses it as the adapter block boundary
                cf->WriteLine(STRING_FORMAT, SRVSNAME, VT_BSTR, srvname.c_str());
            }
        }

        // A timeout or a failure of Next() also ends the loop above,
        // after the adapters enumerated so far were written: without
        // this check the flush below succeeds and the capture is
        // reported as good with the remaining adapters missing - the
        // same check CollectStaticRoutes performs after its loop
        if (nac->IsEnumFailed())
        {
            LogReport(S_OK, L"Enumeration of %ws instances failed after "
                     L"a partial capture", CLASS_NAME);
            return false;
        }

        // Completion marker: lets the restore tell a completed capture
        // (possibly with zero adapters to save, e.g. a DHCP-only
        // machine) apart from a file left behind by a failed
        // enumeration, which must not mask the fallback candidates
        cf->WriteLine(INTEGER_FORMAT, COMPLETE, VT_I4, 1);

        // WriteLine failures are not propagated, so verify the stream
        // before declaring success: a write or flush error (e.g. a
        // full disk, or a record that could not even be formatted)
        // must fail the capture so that Save retries it, instead of
        // trusting a truncated file
        if (cf->WriteFailed() ||
            fflush(cf->GetHandle()) != 0 || ferror(cf->GetHandle()))
        {
            LogReport(S_OK, L"Failed to write the configuration file");
            return false;
        }

        return true;
    }

    LogReport(S_OK, L"Cannot enumerate %ws instances", CLASS_NAME);
    return false;
}

// The match key of the persistent-store lookup below: the prefix
// and the next hop, lowercased and with the on-link next-hop forms
// collapsed to a single token.  The active view and the persistent
// store are two views served by the same provider, and they are not
// guaranteed to spell an on-link route the same way - an empty next
// hop, 0.0.0.0 and :: all designate one - or an IPv6 prefix with the
// same case; a raw string comparison would then misclassify a
// persistent on-link route as active-only and restore it without its
// reboot-surviving store.  Collapsing the forms cannot collide two
// different routes: a literal 0.0.0.0/:: next hop is on-link by
// definition, and the prefix, not the next hop, keeps the families
// apart.
static std::pair<std::wstring, std::wstring> MakeRouteMatchKey(
    const std::wstring& dst_prefix, const std::wstring& next_hop)
{
    std::wstring dst = dst_prefix;
    std::wstring nh = next_hop;
    for (size_t i = 0; i < dst.size(); ++i)
    {
        dst[i] = towlower(dst[i]);
    }
    for (size_t i = 0; i < nh.size(); ++i)
    {
        nh[i] = towlower(nh[i]);
    }
    if (nh.empty() || (nh == L"0.0.0.0") || (nh == L"::"))
    {
        nh = L"on-link";
    }
    return std::make_pair(dst, nh);
}

// One log line per route that reaches the configuration file, with
// the store class the record is written with.  Shared by the two
// paths a route can leave CollectStaticRoutes on: the classification
// pass of a successful collection, and the partial set of a failed
// final attempt (whose caller keeps the routes, under the persistent
// default of the flag) - without the second call site those routes
// would reach the file with no per-route line at all, and a degraded
// capture could not be triaged from the log
static void LogCollectedRoute(const RouteConfig& rc, int ifindex)
{
    LogReport(S_OK, L"Found a static route %ws via %ws (metric %d) on interface %d%ws",
             rc.dst_prefix.c_str(), rc.next_hop.c_str(), rc.metric, ifindex,
             rc.persistent ? L"" : L" (active store only)");
}

bool ConfigWrite::CollectStaticRoutes(std::map<int, std::vector<RouteConfig> >& routes)
{
    ManagementClass netroute(NETROUTE_CLASS, NETROUTE_NAMESPACE);

    if (!netroute.GetInstances())
    {
        LogReport(S_OK, L"Cannot enumerate %ws instances", NETROUTE_CLASS);
        return false;
    }

    int total = 0;
    bool read_failed = false;

    while (netroute.MoveNext())
    {
        // Only save manually added routes (route add -p, netsh,
        // New-NetRoute); connected, DHCP and autoconfigured routes
        // are re-created by the TCP/IP stack itself.
        if (netroute.GetIntProperty(ROUTEPROTO) != ROUTE_PROTO_NETMGMT)
        {
            if (netroute.IsReadFailed())
            {
                // The protocol read itself failed (returned 0, which
                // doesn't match NetMgmt) — don't silently skip this route
                LogReport(S_OK, L"Failed to read the route protocol");
                read_failed = true;
            }
            continue;
        }

        RouteConfig rc;
        int metric = 0;
        bool route_ok = true;

        // DestinationPrefix
        rc.dst_prefix = netroute.GetStringProperty(DSTPREFIX);
        if (netroute.IsReadFailed()) route_ok = false;

        // NextHop
        rc.next_hop = netroute.GetStringProperty(NEXTHOP);
        if (netroute.IsReadFailed()) route_ok = false;

        // RouteMetric
        metric = netroute.GetIntProperty(ROUTEMETRIC);
        if (netroute.IsReadFailed()) route_ok = false;

        // InterfaceIndex
        int ifindex = netroute.GetIntProperty(IFINDEX);
        if (netroute.IsReadFailed()) route_ok = false;

        if (!route_ok)
        {
            LogReport(S_OK, L"Skipping a route with unreadable properties");
            read_failed = true;
            continue;
        }

        if (rc.dst_prefix.empty())
        {
            continue;
        }

        rc.metric = (unsigned int)metric;
        routes[ifindex].push_back(rc);
        ++total;
    }

    if (netroute.IsEnumFailed() || read_failed)
    {
        LogReport(S_OK, L"Route collection incomplete after a partial "
                 L"enumeration or a failed property read");
        // The caller keeps this attempt's partial collection (its
        // routes still reach the file, unclassified and therefore
        // persistent), and the classification pass below is not
        // reached on this path: log every route that reaches the
        // file from here instead
        for (std::map<int, std::vector<RouteConfig> >::iterator it = routes.begin();
             it != routes.end(); ++it)
        {
            for (size_t i = 0; i < it->second.size(); i++)
            {
                LogCollectedRoute(it->second[i], it->first);
            }
        }
        return false;
    }

    // The persistent-store view, needed to tell persistent routes
    // apart from active-only ones: every instance the default
    // (active) view serves reports the active store, so store
    // membership can only come from a second, PolicyStore-scoped
    // enumeration.  The persistent entries carry an empty or 'any'
    // (65535) protocol and may have no interface binding at all
    // ('route add -p' without 'if' persists unbound routes), so the
    // only stable match key is the prefix and next hop pair.
    //
    // The snapshot is taken after the active enumeration, not before
    // it: the two queries are not atomic, and their order decides
    // which mid-capture change a misclassification needs.  With the
    // snapshot first, a 'route add -p' in the window between the
    // queries leaves the route present in the active view but
    // missing from the snapshot - it would be classified active-only
    // and lost at the reboot the upgrade itself requires.  With the
    // snapshot last, the same misclassification needs a persistent
    // route to be removed inside the window instead, and a route
    // whose persistent entry is gone is not expected to survive the
    // next reboot either: the misclassification then matches the
    // machine's trajectory instead of defeating it.
    //
    // This enumeration is best-effort by design: when it fails, the
    // routes are still collected and saved, but all of them are
    // marked persistent - the historical behavior, which promotes
    // active-only routes to persistent on restore - because the
    // alternative (marking them active-only on a guess) would lose
    // them at the next reboot.  Losing the distinction is recoverable,
    // losing the routes is not.
    std::set<std::pair<std::wstring, std::wstring> > persistent_routes;
    bool persistent_known = false;
    {
        ManagementClass persistent(NETROUTE_CLASS, NETROUTE_NAMESPACE);

        // No WHERE clause in this query: combined with the PolicyStore
        // context the provider returns instances without their
        // properties, so the store is enumerated in full instead
        // (it only holds manually added routes and stays small)
        if (!persistent.GetInstances(POLICY_STORE_PERSISTENT))
        {
            LogReport(S_OK, L"Cannot enumerate the persistent route store, "
                     L"all captured routes will be restored as persistent");
        }
        else
        {
            bool persistent_read_failed = false;

            while (persistent.MoveNext())
            {
                std::wstring dst = persistent.GetStringProperty(DSTPREFIX);
                bool dst_ok = !persistent.IsReadFailed();
                std::wstring nh = persistent.GetStringProperty(NEXTHOP);
                bool nh_ok = !persistent.IsReadFailed();

                if (!dst_ok || !nh_ok)
                {
                    LogReport(S_OK, L"Skipping a persistent route entry "
                             L"with unreadable properties");
                    persistent_read_failed = true;
                    continue;
                }

                if (!dst.empty())
                {
                    persistent_routes.insert(
                        MakeRouteMatchKey(dst, nh));
                }
            }

            if (persistent.IsEnumFailed() || persistent_read_failed)
            {
                LogReport(S_OK, L"The persistent route store enumeration "
                         L"was incomplete, all captured routes will be "
                         L"restored as persistent");
            }
            else
            {
                persistent_known = true;
            }
        }
    }

    // Classification pass: a route is persistent exactly when the
    // persistent view holds a matching entry; an unreadable
    // persistent view degrades to persistent for every route (the
    // default of the flag).  The per-route log lives here, after the
    // classification, so that the store class it reports is the one
    // the record is written with
    for (std::map<int, std::vector<RouteConfig> >::iterator it = routes.begin();
         it != routes.end(); ++it)
    {
        for (size_t i = 0; i < it->second.size(); i++)
        {
            RouteConfig& rc = it->second[i];
            if (persistent_known)
            {
                rc.persistent = (persistent_routes.find(
                    MakeRouteMatchKey(rc.dst_prefix, rc.next_hop)) !=
                    persistent_routes.end());
            }
            LogCollectedRoute(rc, it->first);
        }
    }

    LogReport(S_OK, L"Collected %d static route(s)", total);

    return true;
}

// The manually configured IPv6 addresses, collected by origin through
// the NetTCPIP provider (the same MSFT_NetIPAddress class the restore
// assigns them with) and keyed by the interface index, like the
// routes.  The origin filter is the guard in both directions: an
// address is kept exactly when PrefixOrigin is Manual, so the
// SLAAC/router-advertisement, DHCPv6 and link-local (WellKnown)
// addresses the stack re-creates on its own are never captured, and
// nothing manually configured is missed.  A failed read or a failed
// enumeration fails the collection - never an empty list as data (an
// address list silently shortened by a failed read would restore a
// subset while the file claims completeness); the caller retries the
// collection in place and, on persistent failure, discards the
// partial map and records every adapter's state as unknown in the
// file instead of failing the capture
bool ConfigWrite::CollectManualIPv6Addresses(std::map<int, std::vector<Ipv6AddressConfig> >& addresses)
{
    ManagementClass netaddr(NETIPADDR_CLASS, NETROUTE_NAMESPACE);

    if (!netaddr.GetInstances())
    {
        LogReport(S_OK, L"Cannot enumerate %ws instances", NETIPADDR_CLASS);
        return false;
    }

    int total = 0;
    bool read_failed = false;

    while (netaddr.MoveNext())
    {
        int origin = netaddr.GetIntProperty(PREFIXORIGIN);
        if (netaddr.IsReadFailed())
        {
            // A failed origin read must not read as "not manual": the
            // address would be dropped from the capture while the file
            // still looks complete
            LogReport(S_OK, L"Failed to read the prefix origin of an "
                     L"address, skipping it");
            read_failed = true;
            continue;
        }

        if (origin != PREFIX_ORIGIN_MANUAL)
        {
            continue;
        }

        std::wstring address = netaddr.GetStringProperty(IPADDR);
        if (netaddr.IsReadFailed())
        {
            LogReport(S_OK, L"Failed to read the %ws of a manual address, "
                     L"skipping it", IPADDR);
            read_failed = true;
            continue;
        }

        // The family test on the address text: an IPv6 address always
        // contains a colon and an IPv4 one never does - the same
        // discriminator the route restore uses for an empty next hop.
        // A manual IPv4 address stays on the bStaticIP-gated IPv4
        // path: capturing it here would re-apply a static IPv4
        // address to an adapter whose IPv4 is leased, exactly what
        // the per-family split forbids
        if (address.find(L':') == std::wstring::npos)
        {
            continue;
        }

        // PrefixLength is the CA's first CIM uint8 property: it
        // arrives as VT_UI1, the one integer width GetIntProperty
        // rejects, so it has its own reader (see GetUint8Property)
        int prefix = netaddr.GetUint8Property(PREFIXLEN);
        if (netaddr.IsReadFailed())
        {
            LogReport(S_OK, L"Failed to read the %ws of the IPv6 address "
                     L"%ws, skipping it", PREFIXLEN, address.c_str());
            read_failed = true;
            continue;
        }

        int ifindex = netaddr.GetIntProperty(IFINDEX);
        if (netaddr.IsReadFailed())
        {
            LogReport(S_OK, L"Failed to read the %ws of the IPv6 address "
                     L"%ws, skipping it", IFINDEX, address.c_str());
            read_failed = true;
            continue;
        }

        Ipv6AddressConfig ac;
        ac.address = address;
        ac.prefix_length = (unsigned int)prefix;
        addresses[ifindex].push_back(ac);
        ++total;
        LogReport(S_OK, L"Found a manual IPv6 address %ws/%d on interface %d",
                 address.c_str(), prefix, ifindex);
    }

    if (netaddr.IsEnumFailed() || read_failed)
    {
        LogReport(S_OK, L"The manual IPv6 address collection is incomplete "
                 L"after a partial enumeration or a failed property read");
        return false;
    }

    LogReport(S_OK, L"Collected %d manual IPv6 address(es)", total);

    return true;
}

ConfigRead::ConfigRead(const PCWSTR filename, const PCWSTR upgradeId) : Config(filename)
{
    if (upgradeId != nullptr)
    {
        expected_upgrade_id = upgradeId;
    }
}

bool ConfigRead::IsValidIPv4Address(std::wstring const& address)
{
    unsigned char a, b, c, d;
    return (swscanf_s(address.c_str(), IPV4_FORMAT, &a, &b, &c, &d) == 4);
}

// An IPv6 address is link-local when its first hextet carries the
// fe80::/10 prefix, i.e. reads fe80 through febf: the stack
// autoconfigures such an address per interface, so it can never be
// statically assigned.  The test is exact - a prefix comparison on
// the parsed hextet, nothing else: an address that does not
// provably carry the prefix (a real static address, a malformed
// entry) is never classified link-local here, it is applied and
// left to WMI to accept or reject
bool ConfigRead::IsLinkLocalIPv6Address(std::wstring const& address)
{
    const size_t end = address.find(L':');
    // Without a first hextet of 1 to 4 hex digits the prefix is
    // not decidable: treat the address as not link-local, the
    // conservative direction
    if ((end == std::wstring::npos) || (end == 0) || (end > 4))
    {
        return false;
    }
    unsigned int hextet = 0;
    for (size_t i = 0; i < end; i++)
    {
        const wchar_t c = address[i];
        unsigned int digit;
        if ((c >= L'0') && (c <= L'9'))
        {
            digit = (unsigned int)(c - L'0');
        }
        else if ((c >= L'a') && (c <= L'f'))
        {
            digit = 10 + (unsigned int)(c - L'a');
        }
        else if ((c >= L'A') && (c <= L'F'))
        {
            digit = 10 + (unsigned int)(c - L'A');
        }
        else
        {
            return false;
        }
        hextet = (hextet << 4) | digit;
    }
    return ((hextet & 0xffc0U) == 0xfe80U);
}

// The split is deliberately non-consuming: the array records are
// classified twice over the same value (an IPv4 and an IPv6 pass),
// and a consuming split used to leave the second pass the final
// token alone - every IPv6 entry but the last one was silently
// dropped from the restore, so an adapter with a static IPv4
// address, its link-local and a manual static IPv6 address parsed
// to the manual address alone.  The const reference makes the
// no-consumption contract compiler-enforced
std::vector<std::wstring> ConfigRead::SplitStringAsVector(std::wstring const& line, const PCWSTR delim, SplitType type)
{
    std::vector<std::wstring> rdata;
    size_t start = 0;
    size_t end = line.find(delim, start);
    while (end != std::wstring::npos)
    {
        const std::wstring token = line.substr(start, end - start);
        if ((type == SplitType::None) ||
            ((type == SplitType::Ipv4) && IsValidIPv4Address(token.c_str())) ||
            ((type == SplitType::Ipv6) && !IsValidIPv4Address(token.c_str())))
        {
            rdata.push_back(token);
        }
        start = end + 1;
        end = line.find(delim, start);
    }

    const std::wstring token = line.substr(start);
    if ((type == SplitType::None) ||
        ((type == SplitType::Ipv4) && IsValidIPv4Address(token.c_str())) ||
        ((type == SplitType::Ipv6) && !IsValidIPv4Address(token.c_str())))
    {
        rdata.push_back(token);
    }

    return rdata;
}

bool ConfigRead::ProcessInteger(std::vector<std::wstring>& vector)
{
    std::wstring method(vector[0].c_str());

    if (method == IPCONMET)
    {
        cur.ip_conn_metr = _wtoi(vector[2].c_str());
    }
    else if (method == INDX)
    {
        cur.index = _wtoi(vector[2].c_str());
    }
    else if (method == IPV6UNKNOWN)
    {
        // The writer emits the record with the exact value 1 (see
        // IPV6UNKNOWN in ConfigClass.h); the exact-token test follows
        // the completion marker's, since _wtoi accepts numeric
        // prefixes like "1junk".  A record alongside saved IPv6
        // addresses, or a second one, is a shape the writer never
        // emits - the unknown record and the IPV6ADDR records are
        // mutually exclusive states of the same capture - so it is
        // rejected as damage: the flag refuses a tagged candidate
        // wholesale, a legacy file drops the record
        if ((vector[2] != L"1") || cur.ipv6_unknown || !cur.ipv6_addr.empty())
        {
            LogReport(S_OK, L"Skipping a malformed %ws record '%ws'",
                     IPV6UNKNOWN, vector[2].c_str());
            m_route_parse_failed = true;
            return false;
        }
        cur.ipv6_unknown = true;
    }
    else
    {
        return false;
    }

    return true;
}

bool ConfigRead::ProcessString(std::vector<std::wstring>& vector)
{
    std::wstring method(vector[0].c_str());

    if (method == MACADDR)
    {
        cur.mac_addr = vector[2].c_str();
    }
    else if (method == DESCR)
    {
        cur.descr = vector[2].c_str();
    }
    else if (method == DNSDOM)
    {
        cur.dns_dom = vector[2].c_str();
    }
    else if (method == SRVSNAME)
    {
        cur.srvc_name = vector[2].c_str();
    }
    else if (method == DNSHOSTNAME)
    {
        cur.dns_host_name = vector[2].c_str();
    }
    else if (method == ROUTE)
    {
        return ProcessRoute(vector);
    }
    else if (method == IPV6ADDR)
    {
        return ProcessIpv6Addr(vector);
    }
    else
    {
        return false;
    }

    return true;
}

// A saved IPv6 subnet prefix, validated exactly - the writer stores
// WMI's own IPSubnet value for an IPv6 address and the prefix length
// of an IPV6ADDR record, both a prefix length ("64"), and a damaged
// value must be rejected rather than numeric-prefix-accepted:
// _wtoi("64junk") would silently create the address with the
// prefix 64
static bool ParsePrefixLength(std::wstring const& value, unsigned int& prefix)
{
    if (value.empty() || (value.size() > 3))
    {
        return false;
    }
    unsigned int parsed = 0;
    for (size_t i = 0; i < value.size(); i++)
    {
        const wchar_t c = value[i];
        if ((c < L'0') || (c > L'9'))
        {
            return false;
        }
        parsed = (parsed * 10) + (unsigned int)(c - L'0');
    }
    if ((parsed < 1) || (parsed > 128))
    {
        return false;
    }
    prefix = parsed;
    return true;
}

// Case-insensitive equality of two IPv6 address spellings: the two
// sides compared (a list the writer saved and an address read back
// from WMI) can be served by two different providers, which are not
// guaranteed to spell the same address with the same case - the same
// divergence the route match key collapses (MakeRouteMatchKey).  The
// providers were verified to agree on the full spelling of a manual
// address (lowercase, compressed, both canonicalizing an uppercase
// expanded input identically) on a live guest, so the case fold is
// the remaining insurance, not a workaround for a known divergence
static bool Ipv6AddressEqual(std::wstring const& a, std::wstring const& b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t j = 0; j < a.size(); j++)
    {
        if (towlower(a[j]) != towlower(b[j]))
        {
            return false;
        }
    }
    return true;
}

// True when the saved IPv6 address list already holds the address,
// compared case-insensitively (see Ipv6AddressEqual): the sources of
// the list (the IPAddress array of the legacy block and the IPV6ADDR
// records) are served by two different WMI providers
static bool Ipv6AddressSaved(std::vector<std::wstring> const& list,
                             std::wstring const& address)
{
    for (size_t i = 0; i < list.size(); i++)
    {
        if (Ipv6AddressEqual(list[i], address))
        {
            return true;
        }
    }
    return false;
}

bool ConfigRead::ProcessRoute(std::vector<std::wstring>& vector)
{
    std::vector<std::wstring> fields = SplitStringAsVector(vector[2], STRING_DELIM);

    // The writer emits exactly three fields - prefix, next hop,
    // metric - for a persistent route, and a fourth one - the store
    // marker - for a route captured from the active store alone, so
    // a record with any other field count was not produced by it:
    // damage or tampering, not a shorter variant of a valid record
    // (a two-field record used to be accepted with the
    // most-preferred metric 0 silently substituted)
    if (((fields.size() != 3) && (fields.size() != 4)) || fields[0].empty())
    {
        LogReport(S_OK, L"Skipping a malformed route entry '%ws'", vector[2].c_str());
        m_route_parse_failed = true;
        return false;
    }

    RouteConfig rc;
    rc.dst_prefix = fields[0];
    rc.next_hop = fields[1];

    unsigned int metric = 0;

    // An explicit metric must be a plain decimal number within
    // the route provider's uint16 range (the writer only ever
    // emits 0-65535, so anything else is damage or tampering):
    // _wtoi("garbage") returns 0 and _wtoi("-1") casts to a huge
    // unsigned value, and either would silently corrupt the
    // restored route
    const std::wstring& digits = fields[2];
    // Leading zeros are skipped first so that the significant
    // length can bound the conversion below: a digit run long
    // enough to overflow _wtoi is out of the uint16 range anyway
    const size_t start = digits.find_first_not_of(L'0');
    const size_t significant = (start == std::wstring::npos) ?
        0 : (digits.size() - start);
    const bool numeric = !digits.empty() &&
        (digits.find_first_not_of(L"0123456789") == std::wstring::npos);
    // Five significant digits at most, so _wtoi cannot overflow
    const int parsed = (numeric && (significant <= 5) &&
        (start != std::wstring::npos)) ? _wtoi(digits.c_str() + start) : 0;

    if (!numeric || (significant > 5) || (parsed > 65535))
    {
        LogReport(S_OK, L"Skipping a route entry with an invalid "
                 L"metric '%ws'", vector[2].c_str());
        m_route_parse_failed = true;
        return false;
    }

    metric = (unsigned int)parsed;

    if (fields.size() == 4)
    {
        // The 4th field is the store marker: the writer only ever emits
        // ROUTE_ACTIVE_FLAG here (the record of a route captured from
        // the active store alone), so anything else is damage or
        // tampering and takes the same rejection path as a malformed
        // metric.  Records without the field keep the persistent
        // default set on the RouteConfig above
        if (fields[3].compare(ROUTE_ACTIVE_FLAG) != 0)
        {
            LogReport(S_OK, L"Skipping a route entry with an invalid store "
                     L"marker '%ws'", vector[2].c_str());
            m_route_parse_failed = true;
            return false;
        }

        rc.persistent = false;
    }

    rc.metric = metric;

    cur.routes.push_back(rc);

    return true;
}

// An IPV6ADDR record holds one manually configured IPv6 address,
// 'address/prefix' (see IPV6ADDR in ConfigClass.h).  The validation
// follows the route records: the field count, the non-empty address
// and the prefix length must match what the writer emits exactly, or
// the record is damage - the flag refuses a tagged candidate
// wholesale, a legacy file drops the record.  A record the writer
// does emit whose address the saved list already holds is NOT damage:
// on a statically configured IPv4 adapter a manual IPv6 address rides
// both the IPAddress array of the legacy block and the IPV6ADDR
// records by design, so the duplicate is dropped without feeding the
// parse-failure flag - the entry the array saved stays, and the
// restore assigns the address once (MSFT_NetIPAddress::Create is not
// idempotent).  The rides-both case reaches this dedup only in a
// markerless file (written by an earlier version, the
// IPV6ADDR-introducing builds included): a marker file's list holds
// the records alone, because the IPv6 entries of its IPAddress
// array are not a restore source at all (see
// ProcessArrayOfStrings).  The one shape the writer never emits
// that takes the same path is the same address twice among the
// IPV6ADDR records themselves: the outcome is identical to the
// intended state either way, so it is folded into the same
// informational drop.  The dedup runs in the writer's emission order
// (the IPAddress array precedes the IPV6ADDR records of a block);
// the reverse order is not a shape the writer emits, and its
// duplicate address fails loudly at restore (Create of an address
// the interface already has) instead of silently
bool ConfigRead::ProcessIpv6Addr(std::vector<std::wstring>& vector)
{
    std::vector<std::wstring> fields = SplitStringAsVector(vector[2], IPV6ADDR_DELIM);

    // The writer emits exactly two fields - the address and its
    // prefix length - so a record with any other field count was not
    // produced by it: damage or tampering, not a shorter variant of
    // a valid record
    if ((fields.size() != 2) || fields[0].empty())
    {
        LogReport(S_OK, L"Skipping a malformed %ws record '%ws'",
                 IPV6ADDR, vector[2].c_str());
        m_route_parse_failed = true;
        return false;
    }

    // An IPV6ADDR record alongside the unknown marker is a shape the
    // writer never emits - the two are mutually exclusive states of
    // the same capture (an unknown adapter carries no records) - so
    // it is rejected as damage like a malformed record
    if (cur.ipv6_unknown)
    {
        LogReport(S_OK, L"Skipping a %ws record alongside a %ws record: "
                 L"the writer never emits both for one adapter",
                 IPV6ADDR, IPV6UNKNOWN);
        m_route_parse_failed = true;
        return false;
    }

    unsigned int prefix = 0;
    if (!ParsePrefixLength(fields[1], prefix))
    {
        LogReport(S_OK, L"Skipping an %ws record with an invalid prefix "
                 "length '%ws'", IPV6ADDR, vector[2].c_str());
        m_route_parse_failed = true;
        return false;
    }

    if (Ipv6AddressSaved(cur.ipv6_addr, fields[0]))
    {
        LogReport(S_OK, L"The manual IPv6 address %ws is already in the "
                 "saved address list, keeping the saved entry",
                 fields[0].c_str());
        return true;
    }

    // The address and its prefix join the same index-paired lists the
    // IPAddress/IPSubnet arrays of the legacy block fill, so the
    // restore path is shared: RestoreIPv6Addresses assigns every
    // non-link-local entry through the NetTCPIP provider, whichever
    // source saved it
    cur.ipv6_addr.push_back(fields[0]);
    cur.ipv6_subnet.push_back(std::to_wstring(prefix));

    return true;
}

bool ConfigRead::ProcessBoolean(std::vector<std::wstring>& vector)
{
    std::wstring method(vector[0].c_str());

    if (method == DHCPEN)
    {
        cur.dhcp_en = !!(_wtoi(vector[2].c_str()));
    }
    else if (method == IPEN)
    {
        cur.ip_en = !!(_wtoi(vector[2].c_str()));
    }
    else if (method == IPFLTSECEN)
    {
        cur.ip_filt_sec_en = !!(_wtoi(vector[2].c_str()));
    }
    else if (method == DNSWINSRES)
    {
        cur.dns_for_wins_res_en = !!(_wtoi(vector[2].c_str()));
    }
    else
    {
        return false;
    }

    return true;
}

// A non-empty array value with an empty token - a doubled
// delimiter, or a leading or a trailing one: the writer joins real
// array elements and never emits one, so it is damage, and merely
// dropping the empty element would silently shift the index
// pairing of the parallel address and subnet arrays (an address
// would pick up the prefix of its neighbor)
static bool HasEmptyArrayToken(std::wstring const& value)
{
    if (value.empty())
    {
        return false;
    }
    const std::wstring doubled = std::wstring(STRING_DELIM) + STRING_DELIM;
    return (value[0] == *STRING_DELIM) ||
           (value[value.size() - 1] == *STRING_DELIM) ||
           (value.find(doubled) != std::wstring::npos);
}

// An unset array record carries an empty value, and the split of an
// empty value yields the empty string as its single entry: the
// empty-string element passes the !empty() guards of the restore
// and reaches WMI as a value (SetGateWays with an empty default
// gateway fails with the error code 71 on every adapter whose
// gateways were simply unset).  An entry that is empty is not a
// value, it is the absence of one - drop it, so an unset record
// parses to an empty list and the restore skips the call entirely
static void DropEmptyElements(std::vector<std::wstring>& list)
{
    for (size_t i = 0; i < list.size(); )
    {
        if (list[i].empty())
        {
            list.erase(list.begin() + i);
        }
        else
        {
            i++;
        }
    }
}

bool ConfigRead::ProcessArrayOfStrings(std::vector<std::wstring>& vector)
{
    std::wstring method(vector[0].c_str());

    // A non-empty value with an empty token is damage the writer
    // never emits (see HasEmptyArrayToken): reject the record the
    // way the route records reject damage - the flag refuses a
    // tagged candidate wholesale, a legacy file drops the record
    if (HasEmptyArrayToken(vector[2]))
    {
        LogReport(S_OK, L"Skipping a malformed %ws record '%ws'",
                 method.c_str(), vector[2].c_str());
        m_route_parse_failed = true;
        return false;
    }

    if (method == IPADDR)
    {
        cur.ipv4_addr = SplitStringAsVector(vector[2], STRING_DELIM, SplitType::Ipv4);
        DropEmptyElements(cur.ipv4_addr);
        // The format marker decides whether this array is an IPv6
        // restore source (see m_v6_origin_format): a marker file's
        // manual IPv6 addresses are the IPV6ADDR records, qualified
        // by origin at capture time, while this array holds the
        // stack-autoconfigured addresses of the adapter just as much
        // as the manual ones - so for a marker file its IPv6 entries
        // are not parsed into the restore list at all, and an empty
        // record set is the deliberate zero-manual case (nothing to
        // restore).  The one exception is an adapter whose state the
        // capture recorded as unknown (IPV6UNKNOWN): its records
        // were never written, and the unqualified array is the only
        // list left to restore from - it is kept and classified
        // against the live interface at restore time
        // (SkipStackOwnedIPv6Addresses), exactly as in a markerless
        // file, which has no records and no recorded origin either
        if (m_v6_origin_format && !cur.ipv6_unknown)
        {
            std::vector<std::wstring> ignored =
                SplitStringAsVector(vector[2], STRING_DELIM, SplitType::Ipv6);
            DropEmptyElements(ignored);
            if (!ignored.empty())
            {
                std::wstring joined;
                for (size_t i = 0; i < ignored.size(); i++)
                {
                    if (!joined.empty())
                    {
                        joined += L", ";
                    }
                    joined += ignored[i];
                }
                LogReport(S_OK, L"The IPv6 address(es) %ws of the %ws array of "
                         L"mac=%ws are not a restore source for this file: a "
                         L"capture with the %ws marker restores its manual IPv6 "
                         L"addresses from the %ws records alone",
                         joined.c_str(), IPADDR, cur.mac_addr.c_str(),
                         V6FORMAT, IPV6ADDR);
            }
        }
        else
        {
            cur.ipv6_addr = SplitStringAsVector(vector[2], STRING_DELIM, SplitType::Ipv6);
            DropEmptyElements(cur.ipv6_addr);
        }
    }
    else if (method == IPSUBNET)
    {
        cur.ipv4_subnet = SplitStringAsVector(vector[2], STRING_DELIM, SplitType::Ipv4);
        DropEmptyElements(cur.ipv4_subnet);
        // The same marker split as the IPADDR branch above,
        // unknown-adapter exception included: a marker file's IPv6
        // prefix list comes from the IPV6ADDR records, so the IPv6
        // entries of this array are not parsed into the index-paired
        // list either - an unpaired prefix tail would otherwise read
        // as damage at restore time (RestoreIPv6Addresses)
        if (!m_v6_origin_format || cur.ipv6_unknown)
        {
            cur.ipv6_subnet = SplitStringAsVector(vector[2], STRING_DELIM, SplitType::Ipv6);
            DropEmptyElements(cur.ipv6_subnet);
        }
    }
    else if (method == DEFIPGW)
    {
        // Deliberately NOT split by the header, unlike IPADDR above:
        // this array's IPv6 entries are default gateways, not
        // addresses - nothing here is ever created as a manual
        // address, so the origin concern the IPADDR split addresses
        // does not apply.  They are re-applied by the legacy
        // SetGateways call, which rejects an IPv6 gateway loudly
        // (the error code 71, verified - see ApplyAdapterConfig);
        // that pre-existing behavior is left exactly as it is
        cur.ipv4_def_gw = SplitStringAsVector(vector[2], STRING_DELIM, SplitType::Ipv4);
        cur.ipv6_def_gw = SplitStringAsVector(vector[2], STRING_DELIM, SplitType::Ipv6);
        DropEmptyElements(cur.ipv4_def_gw);
        DropEmptyElements(cur.ipv6_def_gw);
    }
    else if (method == DNSDMSUFSRCHORD)
    {
        cur.dns_dom_suff_srch_ord = SplitStringAsVector(vector[2], STRING_DELIM);
        DropEmptyElements(cur.dns_dom_suff_srch_ord);
    }
    else if (method == DNSSRCHORD)
    {
        cur.dns_serv_srch_ord = SplitStringAsVector(vector[2], STRING_DELIM);
        DropEmptyElements(cur.dns_serv_srch_ord);
    }
    else
    {
        return false;
    }

    return false;
}

// The writer emits a fixed set of records, each with a fixed
// variant type.  The dispatch in ProcessParametesAsVector must not
// send a record to the handler of another type: a Route entry
// typed VT_I4, for example, would reach ProcessInteger, whose
// unknown-name fallback drops it silently - indistinguishable from
// an unknown record - instead of rejecting the malformed shape.
// Unknown record names are rejected as well: the writer never
// emits them, so in a file it produced they are damage
static bool RecordTypeMatches(const std::wstring& name, int type)
{
    static const struct
    {
        PCWSTR name;
        int type;
    } record_types[] = {
        { MACADDR, VT_BSTR },
        { DESCR, VT_BSTR },
        { DNSDOM, VT_BSTR },
        { DNSHOSTNAME, VT_BSTR },
        { SRVSNAME, VT_BSTR },
        { ROUTE, VT_BSTR },
        { IPV6ADDR, VT_BSTR },
        { IPCONMET, VT_I4 },
        { INDX, VT_I4 },
        { IPV6UNKNOWN, VT_I4 },
        { DHCPEN, VT_BOOL },
        { IPEN, VT_BOOL },
        { IPFLTSECEN, VT_BOOL },
        { DNSWINSRES, VT_BOOL },
        { IPADDR, VT_ARRAY | VT_BSTR },
        { IPSUBNET, VT_ARRAY | VT_BSTR },
        { DEFIPGW, VT_ARRAY | VT_BSTR },
        { DNSDMSUFSRCHORD, VT_ARRAY | VT_BSTR },
        { DNSSRCHORD, VT_ARRAY | VT_BSTR },
    };

    for (const auto& record : record_types)
    {
        if (name == record.name)
        {
            return (type == record.type);
        }
    }
    return false;
}

// The writer emits a record's variant type as a plain %d token.
// Accept only the exact token: _wtoi accepts numeric prefixes
// ("3junk" reads as 3), and a damaged token must not pass for the
// type the writer emits
static bool IsExactTypeToken(const std::wstring& token, int type)
{
    return (token == std::to_wstring(type));
}

bool ConfigRead::ProcessParametesAsVector(std::vector<std::wstring>& vector)
{
    assert(vector.size() == 3);
    bool res = false;

    if (vector.size() != 3)
    {
        LogReport(S_OK, L"Record %ws has an unexpected field count %d",
                 vector[0].c_str(), (int)vector.size());
        // A shape failure is a parse failure like any other: it
        // feeds the flag that rejects a tagged candidate, exactly
        // like a mistyped or malformed record below
        m_route_parse_failed = true;
        return res;
    }

    int type = _wtoi(vector[1].c_str());

    if (!RecordTypeMatches(vector[0], type))
    {
        // A record name the writer never emits, or a known name
        // with a type it never emits for it, is damage: reject the
        // record instead of letting the dispatch below hand it to
        // the handler of another type, which would drop it as
        // unrecognized.  A shape failure is a parse failure like
        // any other, so it feeds the same flag a malformed route
        // record does
        LogReport(S_OK, L"Record %ws with type %d does not match any "
                 L"record the writer emits", vector[0].c_str(), type);
        m_route_parse_failed = true;
        return false;
    }

    switch (type)
    {
    case VT_I4:
        res = ProcessInteger(vector);
        break;
    case VT_BSTR:
        res = ProcessString(vector);
        break;
    case VT_BOOL:
        res = ProcessBoolean(vector);
        break;
    case (VT_ARRAY | VT_BSTR):
        res = ProcessArrayOfStrings(vector);
        break;
    default:
        break;
    }

    return res;
}

bool ConfigRead::BuildSafeArrayFromVector(SAFEARRAY** sa, std::vector<std::wstring> const& arr)
{
    HRESULT hr;
    UINT count = (UINT)arr.size();
    if (count > 0)
    {
        SAFEARRAY* param1_list = SafeArrayCreateVector(VT_BSTR, 0, count);
        long idx[] = { 0 };

        for (UINT i = 0; i < count; i++)
        {
            idx[0] = (LONG)i;
            hr = SafeArrayPutElement(param1_list, idx, (BSTR)bstr_t(arr[i].c_str()));
            if (FAILED(hr))
            {
                SafeArrayDestroy(param1_list);
                *sa = nullptr;
                return (false);
            }
        }

        *sa = param1_list;
        return true;
    }
    *sa = nullptr;
    return false;
}

bool ConfigRead::EnableStatic(std::vector<std::wstring> const& addr,
                              std::vector<std::wstring> const& subnet)
{
    CComPtr<IWbemClassObject> pInInstClass = nullptr;
    bool result = false;

    if (nac->GetMethod(ENSTATIC_METHOD, pInInstClass))
    {
        SAFEARRAY* sa1 = nullptr;
        SAFEARRAY* sa2 = nullptr;
        if (BuildSafeArrayFromVector(&sa1, addr) &&
            BuildSafeArrayFromVector(&sa2, subnet))
        {
            CComVariant var1;
            var1.vt = VT_ARRAY | VT_BSTR;
            var1.parray = sa1;
            CComVariant var2;
            var2.vt = VT_ARRAY | VT_BSTR;
            var2.parray = sa2;
            if (nac->Put(pInInstClass, IPADDR, &var1) &&
                nac->Put(pInInstClass, SUBNETMSK, &var2))
            {
                int ret = 0;
                if (nac->ExecMethod(pInInstClass, ENSTATIC_METHOD, &ret, true))
                {
                    // Per the Win32_NetworkAdapterConfiguration
                    // documentation, only 0 and 1 mean success (1: a
                    // reboot is required).  The test must be exact:
                    // WMI hands the uint32 return code over as a
                    // signed VT_I4, so codes at or above 2^31 (e.g.
                    // EnableStatic's 2147786788) arrive negative and
                    // would pass a 'ret > 1' check as success
                    if ((ret != 0) && (ret != 1))
                    {
                        LogReport(S_OK, L"%ws method completed with the error code %d", ENSTATIC_METHOD, ret);
                    }
                    else
                    {
                        if (ret == 1)
                        {
                            LogReport(S_OK, L"%ws method completed, a reboot is required", ENSTATIC_METHOD);
                        }
                        result = true;
                    }
                }
            }
            var1.vt = VT_EMPTY;
            var1.parray = nullptr;
            var2.vt = VT_EMPTY;
            var2.parray = nullptr;
            SafeArrayDestroy(sa1);
            sa1 = nullptr;
            SafeArrayDestroy(sa2);
            sa2 = nullptr;
            return result;
        }
        if (sa1)
        {
            SafeArrayDestroy(sa1);
            sa1 = nullptr;
        }
    }
    return false;
}

bool ConfigRead::SetDNSServer(AdapterConfig const& cfg)
{
    CComPtr<IWbemClassObject> pInInstClass = nullptr;
    bool result = false;

    if (nac->GetMethod(SETDNSSRCORD_METHOD, pInInstClass))
    {
        SAFEARRAY* sa1 = nullptr;
        if (BuildSafeArrayFromVector(&sa1, cfg.dns_serv_srch_ord))
        {
            CComVariant var1;
            var1.vt = VT_ARRAY | VT_BSTR;
            var1.parray = sa1;
            if (nac->Put(pInInstClass, DNSSRCHORD, &var1))
            {
                int ret = 0;
                if (nac->ExecMethod(pInInstClass, SETDNSSRCORD_METHOD, &ret, true))
                {
                    // Per the Win32_NetworkAdapterConfiguration
                    // documentation, only 0 and 1 mean success (1: a
                    // reboot is required).  The test must be exact:
                    // WMI hands the uint32 return code over as a
                    // signed VT_I4, so codes at or above 2^31 (e.g.
                    // EnableStatic's 2147786788) arrive negative and
                    // would pass a 'ret > 1' check as success
                    if ((ret != 0) && (ret != 1))
                    {
                        LogReport(S_OK, L"%ws method completed with the error code %d", SETDNSSRCORD_METHOD, ret);
                    }
                    else
                    {
                        if (ret == 1)
                        {
                            LogReport(S_OK, L"%ws method completed, a reboot is required", SETDNSSRCORD_METHOD);
                        }
                        result = true;
                    }
                }
            }
            var1.vt = VT_EMPTY;
            var1.parray = nullptr;
            SafeArrayDestroy(sa1);
            sa1 = nullptr;
            return result;
        }
    }

    return false;
}

bool ConfigRead::EnableDNS(AdapterConfig const& cfg)
{
    CComPtr<IWbemClassObject> pInInstClass = nullptr;
    bool result = false;

    if (nac->GetMethod(ENDNS_METHOD, pInInstClass))
    {
        // An omitted in-parameter leaves the setting unchanged, so
        // each array is only put when the capture saved one: an
        // unset search order must not be re-applied as an array
        // (before the unset-record parse fix it reached this call
        // as a one-element array of the empty string).  Verified
        // on every supported platform (Server 2025, Windows 10,
        // Server 2016): the method is marked Static in the class
        // MOF there (EnableWINS is marked static as well), so an
        // instance-path invocation is rejected with 'Invalid
        // method' and the class-path invocation this call makes is
        // the formally valid one - but a static EnableDNS carries
        // no adapter identity and applies nothing (the
        // pre-existing RHEL-277333 behavior), so no DNS setting
        // can change here regardless of which parameters are put,
        // and the omitted-parameter convention above matters only
        // where the method is implemented as an instance method
        SAFEARRAY* sa1 = nullptr;
        SAFEARRAY* sa2 = nullptr;
        if ((cfg.dns_serv_srch_ord.empty() ||
             BuildSafeArrayFromVector(&sa1, cfg.dns_serv_srch_ord)) &&
            (cfg.dns_dom_suff_srch_ord.empty() ||
             BuildSafeArrayFromVector(&sa2, cfg.dns_dom_suff_srch_ord)))
        {
            CComVariant var1(cfg.dns_host_name.c_str());
            CComVariant var2(cfg.dns_dom.c_str());

            CComVariant var3;
            if (sa1)
            {
                var3.vt = VT_ARRAY | VT_BSTR;
                var3.parray = sa1;
            }
            CComVariant var4;
            if (sa2)
            {
                var4.vt = VT_ARRAY | VT_BSTR;
                var4.parray = sa2;
            }
            if (nac->Put(pInInstClass, DNSHOSTNAME, &var1) &&
                nac->Put(pInInstClass, DNSDOM, &var2) &&
                (!sa1 || nac->Put(pInInstClass, DNSSRCHORD, &var3)) &&
                (!sa2 || nac->Put(pInInstClass, DNSDMSUFSRCHORD, &var4)))
            {
                int ret = 0;
                if (nac->ExecMethod(pInInstClass, ENDNS_METHOD, &ret, false))
                {
                    // Per the Win32_NetworkAdapterConfiguration
                    // documentation, only 0 and 1 mean success (1: a
                    // reboot is required).  The test must be exact:
                    // WMI hands the uint32 return code over as a
                    // signed VT_I4, so codes at or above 2^31 (e.g.
                    // EnableStatic's 2147786788) arrive negative and
                    // would pass a 'ret > 1' check as success
                    if ((ret != 0) && (ret != 1))
                    {
                        LogReport(S_OK, L"%ws method completed with the error code %d", ENDNS_METHOD, ret);
                    }
                    else
                    {
                        if (ret == 1)
                        {
                            LogReport(S_OK, L"%ws method completed, a reboot is required", ENDNS_METHOD);
                        }
                        result = true;
                    }
                }
            }
            var3.vt = VT_EMPTY;
            var3.parray = nullptr;
            var4.vt = VT_EMPTY;
            var4.parray = nullptr;
            if (sa1)
            {
                SafeArrayDestroy(sa1);
                sa1 = nullptr;
            }
            if (sa2)
            {
                SafeArrayDestroy(sa2);
                sa2 = nullptr;
            }
            return result;
        }
        if (sa1)
        {
            SafeArrayDestroy(sa1);
            sa1 = nullptr;
        }
    }

    return false;
}

bool ConfigRead::SetGateWays(AdapterConfig const& cfg, bool ipv4)
{
    CComPtr<IWbemClassObject> pInInstClass = nullptr;
    bool result = false;

    if (nac->GetMethod(SETGW_METHOD, pInInstClass))
    {
        SAFEARRAY* sa1 = nullptr;
        if (BuildSafeArrayFromVector(&sa1, ipv4 ? cfg.ipv4_def_gw : cfg.ipv6_def_gw))
        {
            CComVariant var1;
            var1.vt = VT_ARRAY | VT_BSTR;
            var1.parray = sa1;
            if (nac->Put(pInInstClass, DEFIPGW, &var1))
            {
                int ret = 0;
                if (nac->ExecMethod(pInInstClass, SETGW_METHOD, &ret, true))
                {
                    // Per the Win32_NetworkAdapterConfiguration
                    // documentation, only 0 and 1 mean success (1: a
                    // reboot is required).  The test must be exact:
                    // WMI hands the uint32 return code over as a
                    // signed VT_I4, so codes at or above 2^31 (e.g.
                    // EnableStatic's 2147786788) arrive negative and
                    // would pass a 'ret > 1' check as success
                    if ((ret != 0) && (ret != 1))
                    {
                        LogReport(S_OK, L"%ws method completed with the error code %d", SETGW_METHOD, ret);
                    }
                    else
                    {
                        if (ret == 1)
                        {
                            LogReport(S_OK, L"%ws method completed, a reboot is required", SETGW_METHOD);
                        }
                        result = true;
                    }
                }
            }
            var1.vt = VT_EMPTY;
            var1.parray = nullptr;
            SafeArrayDestroy(sa1);
            sa1 = nullptr;
            return result;
        }
    }

    return false;
}

bool ConfigRead::ApplyAdapterConfig(AdapterConfig const& cfg)
{
    // The legacy WMI IP-configuration half of the restore: the
    // static IPv4 addresses, the DNS servers and the default
    // gateways.  The static IPv6 addresses are deliberately NOT
    // applied here: EnableStatic rejects every IPv6 address on the
    // supported platforms - verified on the suite's guests: the
    // error code 70 for an IPv6 list with a prefix-length or a
    // mask subnet, pure or mixed with IPv4, on a DHCP-enabled or
    // an already-static adapter - so they are restored by
    // RestoreIPv6Addresses through the NetTCPIP provider instead.
    // An IPv6 default gateway hits the same wall (SetGateways
    // rejects it with the error code 71, verified): a
    // configuration that carries one fails here loudly and shows
    // in the restoration summary rather than being silently
    // dropped - restoring it would be a default route, which is
    // route-restoration territory
    //
    // A failed call is logged and the restore proceeds - the routes
    // of the adapter are restored regardless of the IP outcome, so
    // the return value must stay true (a pre-existing contract, and
    // the coupling it would create is exactly what the restore loop
    // must not have). The flag keeps the failure visible to the
    // restoration summary, which the matched-adapter count alone
    // cannot be
    //
    // The per-call flag is cleared at the start of every invocation,
    // unlike the sticky one: it tells the retry logic in Run()
    // whether this application succeeded, so a failed application
    // does not mark the adapter's IP settings applied and a later
    // attempt of an adapter that is still pending applies them
    // again
    m_ip_config_failed_last_call = false;
    bool bOK = true;

    if (!cfg.ipv4_addr.empty() && !EnableStatic(cfg.ipv4_addr, cfg.ipv4_subnet))
    {
        bOK = false;
        LogReport(S_OK, L"EnableStatic IPv4 failed");
    }

    if (!cfg.dns_serv_srch_ord.empty() && !SetDNSServer(cfg))
    {
        bOK = false;
        LogReport(S_OK, L"SetDNSServer failed");
    }

    if (!cfg.ipv4_def_gw.empty() && !SetGateWays(cfg, true))
    {
        bOK = false;
        LogReport(S_OK, L"SetGateWays IPv4 failed");
    }

    if (!cfg.ipv6_def_gw.empty() && !SetGateWays(cfg, false))
    {
        bOK = false;
        LogReport(S_OK, L"SetGateWays IPv6 failed");
    }

    // EnableDNS applies the host name, the domain and the two
    // search orders: invoke it when ANY of them was captured, and
    // let it omit the parameters that were not - an omitted
    // in-parameter leaves the setting unchanged.  The old gate
    // required both search orders non-empty, which only ever
    // passed because an unset record used to parse to a
    // one-element list of the empty string: an adapter with a
    // connection-specific DNS domain and no custom suffix list
    // would have had its domain silently skipped.  On the
    // supported platforms the call is inert - the method is marked
    // static in the MOF and the class-path invocation below
    // applies nothing (see EnableDNS for the verification)
    if ((!cfg.dns_serv_srch_ord.empty() || !cfg.dns_dom_suff_srch_ord.empty() ||
         !cfg.dns_dom.empty() || !cfg.dns_host_name.empty()) && !EnableDNS(cfg))
    {
        bOK = false;
        LogReport(S_OK, L"EnableDNS failed");
    }

    // Sticky for the whole run: a successful adapter later on must
    // not clear an earlier failure
    if (!bOK)
    {
        m_ip_config_failed = true;
        m_ip_config_failed_last_call = true;
    }

    return true;
}

// True when the saved IPv6 address list holds an entry the restore
// applies: a static address, not an autoconfigured link-local one
bool ConfigRead::HasStaticIpv6Address(AdapterConfig const& cfg)
{
    for (size_t i = 0; i < cfg.ipv6_addr.size(); i++)
    {
        if (!IsLinkLocalIPv6Address(cfg.ipv6_addr[i]))
        {
            return true;
        }
    }
    return false;
}

// The comma-joined saved IPv6 addresses that are neither link-local
// nor settled: the list a failure summary names, shared by the
// live-check failure and the creation-failure epilogue so the two
// cannot drift apart
std::wstring ConfigRead::PendingIpv6AddressList(AdapterConfig const& cfg)
{
    std::wstring failed;
    for (size_t i = 0; i < cfg.ipv6_addr.size(); i++)
    {
        if (!IsLinkLocalIPv6Address(cfg.ipv6_addr[i]) && !cfg.ipv6_addr_applied[i])
        {
            if (!failed.empty())
            {
                failed += L", ";
            }
            failed += cfg.ipv6_addr[i];
        }
    }
    return failed;
}

// A restore source without origin-qualified IPv6 records - a
// markerless (legacy) file, or the unknown state of a marker file's
// adapter (IPV6UNKNOWN) - is classified against the live interface
// before anything is created: the writer of such a source saved the
// adapter's whole address list (or, for the unknown state, whatever
// unqualified list its legacy block carries), the manual addresses
// alongside the SLAAC, DHCPv6 and link-local ones the stack
// autoconfigures, with nothing to tell them apart, and restoring
// that list verbatim would create the stack's own addresses as
// manual configuration.  The live interface is the remaining oracle:
// after the driver installation re-enumerated the adapter, the stack
// re-autoconfigures the addresses it owns, so an address already
// present on the live interface either belongs to the stack
// (confirmed through its PrefixOrigin - anything but Manual is
// stack-managed) or was already restored as manual, and in both
// cases is left unchanged, its current origin logged; an address
// absent from the live interface is created with its SAVED prefix
// as a heuristic, not a confirmed manual address - the stack never
// recreates a manual address itself, but a delayed router
// advertisement, a changed DHCPv6 lease or a rotated privacy address
// can equally make an automatic address appear absent.  Every
// address the check settles is marked applied - the flag's "do not
// attempt and do not report as failed" contract - with a log line
// naming the reason, and a kept address whose saved prefix disagrees
// with the live one gets a mismatch report: the live configuration
// is left unchanged either way, and the report is what an
// administrator needs to reconcile the two.
//
// The residual race, documented rather than closed: a router
// advertisement that has not arrived by the end of the settle window
// means its future address is still absent from the live interface
// and is created as manual configuration.  The window cannot be
// sized to close this - RA intervals are minutes, not seconds - and
// the source never recorded the origin that would settle it.  The
// harm is bounded: the address keeps working, it only stops rotating
// with the RA lifetimes, and it affects unqualified sources alone -
// a marker file's known-state addresses are origin-qualified by
// their IPV6ADDR records and never reach this check.  The mirror
// image of the race is narrower and louder: an RA that lands between
// this check and the creation makes Create fail on the address the
// stack just autoconfigured, which is reported as a restoration
// failure after the retries.  The settle window also extends the
// time the interface index - read from the matched adapter before
// the restore began - is held before its first use.  An interface
// re-enumerated inside the window leaves the index retired: the
// creations then fail loudly on it (reported, retried, never
// silent) - the same accepted exposure the creation retries always
// had, widened by the settle.  The narrower SILENT mode needs the
// retired index to be reused by another arriving adapter inside
// the window and one of that adapter's live addresses to collide
// with a saved one: the view read through the stale index would
// then settle the saved address as stack-owned with a wrong
// justification, and the manual address would be neither created
// nor reported.  Both conditions together are strictly rarer than
// the conceded index-change window the capture side already
// accepts, which is why this residual is documented rather than
// closed
bool ConfigRead::SkipStackOwnedIPv6Addresses(AdapterConfig& cfg, int ifIndex)
{
    LogReport(S_OK, L"Waiting %lu ms for the IPv6 autoconfiguration of "
             L"interface %d to settle before reading its live addresses",
             V6_AUTOCONFIG_SETTLE_MS, ifIndex);
    Sleep(V6_AUTOCONFIG_SETTLE_MS);

    for (int attempt = 1; attempt <= V6_LIVE_CHECK_ATTEMPTS; attempt++)
    {
        ManagementClass netaddr(NETIPADDR_CLASS, NETROUTE_NAMESPACE);

        if (!netaddr.GetInstances())
        {
            LogReport(S_OK, L"Cannot enumerate %ws instances (attempt %d of %d)",
                     NETIPADDR_CLASS, attempt, V6_LIVE_CHECK_ATTEMPTS);
        }
        else
        {
            // The live addresses of the interface, each with the
            // origin and the prefix length WMI reports for it: the
            // origin value decides the skip reason and names it in
            // the log, the prefix length feeds the mismatch report
            // of a kept address.  A failed property read fails the
            // whole view - an unreadable address could be the live
            // twin of a saved one, and an unreadable origin cannot
            // confirm anything - never an empty list as data
            std::vector<std::pair<std::wstring, std::pair<int, int> > > live;
            bool read_failed = false;

            while (netaddr.MoveNext())
            {
                int live_ifindex = netaddr.GetIntProperty(IFINDEX);
                if (netaddr.IsReadFailed())
                {
                    // Name the instance as precisely as the reads
                    // allow, the capture path's pattern: the address
                    // first, the view's interface index otherwise
                    std::wstring failed_addr = netaddr.GetStringProperty(IPADDR);
                    if (!netaddr.IsReadFailed())
                    {
                        LogReport(S_OK, L"Failed to read the interface index "
                                 L"of the live address %ws",
                                 failed_addr.c_str());
                    }
                    else
                    {
                        LogReport(S_OK, L"Failed to read the interface index "
                                 L"of a live address whose %ws is also "
                                 L"unreadable", IPADDR);
                    }
                    read_failed = true;
                    continue;
                }
                if (live_ifindex != ifIndex)
                {
                    continue;
                }

                std::wstring live_addr = netaddr.GetStringProperty(IPADDR);
                if (netaddr.IsReadFailed())
                {
                    LogReport(S_OK, L"Failed to read the %ws of a live address "
                             L"on interface %d", IPADDR, ifIndex);
                    read_failed = true;
                    continue;
                }

                int origin = netaddr.GetIntProperty(PREFIXORIGIN);
                if (netaddr.IsReadFailed())
                {
                    LogReport(S_OK, L"Failed to read the %ws of the live "
                             L"address %ws on interface %d", PREFIXORIGIN,
                             live_addr.c_str(), ifIndex);
                    read_failed = true;
                    continue;
                }

                // PrefixLength is a CIM uint8 property and arrives as
                // VT_UI1, the one integer width GetIntProperty rejects
                // (see GetUint8Property)
                int live_prefix = netaddr.GetUint8Property(PREFIXLEN);
                if (netaddr.IsReadFailed())
                {
                    LogReport(S_OK, L"Failed to read the %ws of the live "
                             L"address %ws on interface %d", PREFIXLEN,
                             live_addr.c_str(), ifIndex);
                    read_failed = true;
                    continue;
                }

                live.push_back(std::make_pair(live_addr,
                    std::make_pair(origin, live_prefix)));
            }

            if (netaddr.IsEnumFailed() || read_failed)
            {
                LogReport(S_OK, L"The live address view of interface %d is "
                         L"incomplete after a partial enumeration or a failed "
                         L"property read (attempt %d of %d)", ifIndex, attempt,
                         V6_LIVE_CHECK_ATTEMPTS);
            }
            else
            {
                for (size_t i = 0; i < cfg.ipv6_addr.size(); i++)
                {
                    // The link-local entries never reach the live
                    // match: they are skipped by the creation below
                    // and named by its own log line already
                    if (IsLinkLocalIPv6Address(cfg.ipv6_addr[i]) ||
                        cfg.ipv6_addr_applied[i])
                    {
                        continue;
                    }

                    bool present = false;
                    int origin = 0;
                    int live_prefix = 0;
                    for (size_t j = 0; j < live.size(); j++)
                    {
                        if (Ipv6AddressEqual(cfg.ipv6_addr[i], live[j].first))
                        {
                            present = true;
                            origin = live[j].second.first;
                            live_prefix = live[j].second.second;
                            break;
                        }
                    }

                    if (!present)
                    {
                        continue;
                    }

                    cfg.ipv6_addr_applied[i] = true;
                    if (origin == PREFIX_ORIGIN_MANUAL)
                    {
                        LogReport(S_OK, L"The IPv6 address %ws of mac=%ws is "
                                 L"already configured on interface %d as a "
                                 L"manual address, keeping it",
                                 cfg.ipv6_addr[i].c_str(), cfg.mac_addr.c_str(),
                                 ifIndex);
                    }
                    else
                    {
                        LogReport(S_OK, L"Not creating the IPv6 address %ws of "
                                 L"mac=%ws as a manual address: the live "
                                 L"interface %d already holds it with the "
                                 L"prefix origin %d, so the stack owns it",
                                 cfg.ipv6_addr[i].c_str(), cfg.mac_addr.c_str(),
                                 ifIndex, origin);
                    }

                    // The prefix comparison of the kept address: the
                    // live configuration is left unchanged either way,
                    // and the report is the deliverable
                    unsigned int saved_prefix = 0;
                    if ((i < cfg.ipv6_subnet.size()) &&
                        ParsePrefixLength(cfg.ipv6_subnet[i], saved_prefix))
                    {
                        if (saved_prefix != (unsigned int)live_prefix)
                        {
                            LogReport(S_OK, L"Prefix mismatch for the kept IPv6 "
                                     L"address %ws of mac=%ws: saved as /%d, "
                                     L"live on interface %d as /%d - the live "
                                     L"configuration is left unchanged",
                                     cfg.ipv6_addr[i].c_str(),
                                     cfg.mac_addr.c_str(),
                                     (int)saved_prefix, ifIndex, live_prefix);
                        }
                    }
                    else
                    {
                        LogReport(S_OK, L"Cannot compare the prefix of the kept "
                                 L"IPv6 address %ws of mac=%ws: its saved "
                                 L"prefix '%ws' is not a valid prefix length",
                                 cfg.ipv6_addr[i].c_str(),
                                 cfg.mac_addr.c_str(),
                                 (i < cfg.ipv6_subnet.size()) ?
                                     cfg.ipv6_subnet[i].c_str() : L"(none)");
                    }
                }
                return true;
            }
        }

        if (attempt < V6_LIVE_CHECK_ATTEMPTS)
        {
            Sleep(V6_LIVE_CHECK_RETRY_DELAY_MS);
        }
    }

    return false;
}

// The static IPv6 addresses are restored through the NetTCPIP
// provider, not the legacy IP-configuration API: EnableStatic
// rejects every IPv6 address outright on the supported platforms
// (verified on the suite's guests: the error code 70 for an IPv6
// list with a prefix-length or a mask subnet, pure or mixed with
// IPv4, on a DHCP-enabled or an already-static adapter), while
// MSFT_NetIPAddress::Create assigns them - verified as well: the
// address lands with PrefixOrigin=Manual and WMI reports it back
// in IPAddress/IPSubnet exactly as the capture saved them, so the
// next capture round-trips.  Create reports success as an absent
// ReturnValue (VT_NULL, exactly like MSFT_NetRoute::Create) and
// is NOT idempotent - re-creating an address the interface already
// has fails - so every address is created at most once per run:
// the per-address applied flags survive the retries of a
// still-pending adapter, and an applied address is never
// re-created.
//
// The restore list itself is split by the format marker: a marker
// file's known-state list is the origin-qualified IPV6ADDR records
// alone (see ProcessArrayOfStrings), while an unqualified list - a
// markerless file's array-derived one, or the legacy block of a
// marker file's unknown-state adapter - is classified against the
// live interface first (SkipStackOwnedIPv6Addresses), so that only
// the addresses the stack does not already own are created
bool ConfigRead::RestoreIPv6Addresses(AdapterConfig& cfg, int ifIndex)
{
    // The autoconfigured link-local entries are skipped per
    // address: they are generated per interface and cannot be
    // statically assigned, so Create would reject them - an
    // adapter with a real static IPv6 address alongside its
    // link-local still gets the real one restored.  The legacy
    // capture saves them - the file keeps the full fidelity of the
    // adapter's address list - and files written by earlier
    // versions carry them too: the skip lives here, where the file
    // is consumed.  The IPV6ADDR records cannot carry one unless a
    // link-local was manually assigned (their capture filters by
    // origin), but they share these lists with the legacy array of
    // an unqualified source, so the skip guards both sources there
    std::wstring skipped;
    for (size_t i = 0; i < cfg.ipv6_addr.size(); i++)
    {
        if (IsLinkLocalIPv6Address(cfg.ipv6_addr[i]))
        {
            if (!skipped.empty())
            {
                skipped += L", ";
            }
            skipped += cfg.ipv6_addr[i];
        }
    }
    if (!skipped.empty())
    {
        LogReport(S_OK, L"Not applying the autoconfigured IPv6 link-local "
                 L"address(es) %ws of mac=%ws: they are generated per "
                 L"interface and cannot be statically assigned",
                 skipped.c_str(), cfg.mac_addr.c_str());
    }
    if (cfg.ipv6_subnet.size() > cfg.ipv6_addr.size())
    {
        // A subnet prefix with no paired address cannot be applied
        // by anyone: the writer saves the two arrays index-paired,
        // so an unpaired tail is damage.  It is dropped either way -
        // say so instead of letting it vanish silently, in the same
        // style as the skipped addresses above
        std::wstring unpaired;
        for (size_t i = cfg.ipv6_addr.size(); i < cfg.ipv6_subnet.size(); i++)
        {
            if (!unpaired.empty())
            {
                unpaired += L", ";
            }
            unpaired += cfg.ipv6_subnet[i];
        }
        LogReport(S_OK, L"Not applying the IPv6 subnet prefix(es) %ws of "
                 L"mac=%ws: no address is paired with them in the saved "
                 L"configuration",
                 unpaired.c_str(), cfg.mac_addr.c_str());
    }

    // An unqualified source takes the live-presence heuristic: a
    // markerless file, or the unknown state of a marker file's
    // adapter.  The addresses created from such a source are
    // heuristic results, not confirmed manual ones, and the creation
    // log below says so
    const bool heuristic = !m_v6_origin_format || cfg.ipv6_unknown;

    if (!HasStaticIpv6Address(cfg))
    {
        // Nothing to classify and nothing to create.  For an
        // unknown-state adapter of a marker file that is NOT the
        // "deliberately none" of a known state: the capture could
        // not read the addresses and no unqualified list can stand
        // in (the adapter has no legacy block, or its array holds
        // nothing classifiable), so the outcome is unknown and must
        // be reported, not passed off as an empty restoration
        if (cfg.ipv6_unknown && m_v6_origin_format)
        {
            m_ip_config_failed = true;
            LogReport(S_OK, L"The manual IPv6 addresses of mac=%ws are "
                     L"unknown: the capture could not read them, and the "
                     L"saved configuration carries no non-link-local "
                     L"address to classify, so none were restored",
                     cfg.mac_addr.c_str());
            return false;
        }
        return true;
    }

    if (cfg.ipv6_addr_applied.size() != cfg.ipv6_addr.size())
    {
        cfg.ipv6_addr_applied.assign(cfg.ipv6_addr.size(), false);
    }

    if (cfg.ipv6_unknown && m_v6_origin_format)
    {
        LogReport(S_OK, L"The manual IPv6 addresses of mac=%ws were not "
                 L"captured (recorded as unknown): classifying the "
                 L"unqualified IPv6 list of its saved legacy block against "
                 L"the live interface instead, as a heuristic",
                 cfg.mac_addr.c_str());
    }

    // An unqualified list is classified against the live interface
    // before anything is created, so the addresses the stack
    // re-autoconfigured on its own are left unchanged and only the
    // absent ones reach the creation loop below
    if (heuristic && !SkipStackOwnedIPv6Addresses(cfg, ifIndex))
    {
        // The live view stayed unreadable after the check's own
        // retries: the IPv6 result for this adapter is UNKNOWN -
        // creating the saved addresses blindly would restore the
        // stack's own addresses as manual configuration, the very
        // defect the classification exists to prevent, and an
        // unreadable view must never be treated as an empty one.
        // Nothing is created; IPv4 and routes continue
        // independently; the unknown result is reported like a
        // failed creation, through the same sticky flag
        m_ip_config_failed = true;
        LogReport(S_OK, L"The IPv6 restoration of mac=%ws is unknown: the "
                 L"live address view of interface %d could not be read "
                 L"after %d attempts, so none of the saved addresses were "
                 L"created - an unreadable view is never treated as an "
                 L"empty one: %ws",
                 cfg.mac_addr.c_str(), ifIndex, V6_LIVE_CHECK_ATTEMPTS,
                 PendingIpv6AddressList(cfg).c_str());
        return false;
    }

    // The WMI connection, the method lookup and the address
    // creation are retried together, like the routes: a transient
    // failure of any of them must not lose the addresses, while
    // addresses already created successfully are never re-created
    for (int attempt = 1; attempt <= ADDR_RESTORE_ATTEMPTS; attempt++)
    {
        ManagementClass netaddr(NETIPADDR_CLASS, NETROUTE_NAMESPACE);

        if (!netaddr.Connect())
        {
            LogReport(S_OK, L"Cannot connect to %ws (attempt %d of %d)",
                     NETROUTE_NAMESPACE, attempt, ADDR_RESTORE_ATTEMPTS);
        }
        else
        {
            bool bAll = true;

            for (size_t i = 0; i < cfg.ipv6_addr.size(); i++)
            {
                if (IsLinkLocalIPv6Address(cfg.ipv6_addr[i]) ||
                    cfg.ipv6_addr_applied[i])
                {
                    continue;
                }

                // The saved subnet prefix of the address, paired by
                // index the way the writer saves the two arrays
                unsigned int prefix = 0;
                if ((i >= cfg.ipv6_subnet.size()) ||
                    !ParsePrefixLength(cfg.ipv6_subnet[i], prefix))
                {
                    LogReport(S_OK, L"Cannot restore the IPv6 address %ws of "
                             L"mac=%ws: its saved subnet prefix '%ws' is not "
                             L"a valid prefix length",
                             cfg.ipv6_addr[i].c_str(), cfg.mac_addr.c_str(),
                             (i < cfg.ipv6_subnet.size()) ?
                                 cfg.ipv6_subnet[i].c_str() : L"(none)");
                    bAll = false;
                    continue;
                }

                // The input instance is spawned per address: a Put
                // on an instance reused across addresses leaves the
                // property in place for the later ones
                CComPtr<IWbemClassObject> pInInstClass = nullptr;
                if (!netaddr.GetMethod(CREATE_ADDRESS_METHOD, pInInstClass))
                {
                    LogReport(S_OK, L"Cannot get the %ws method of %ws "
                             L"(attempt %d of %d)",
                             CREATE_ADDRESS_METHOD, NETIPADDR_CLASS,
                             attempt, ADDR_RESTORE_ATTEMPTS);
                    bAll = false;
                    continue;
                }

                CComVariant var_addr(cfg.ipv6_addr[i].c_str());
                CComVariant var_prefix((int)prefix);
                CComVariant var_ifindex((int)ifIndex);
                int ret = -1;

                if (netaddr.Put(pInInstClass, IPADDR, &var_addr) &&
                    netaddr.Put(pInInstClass, PREFIXLEN, &var_prefix) &&
                    netaddr.Put(pInInstClass, IFINDEX, &var_ifindex) &&
                    netaddr.ExecMethod(pInInstClass, CREATE_ADDRESS_METHOD, &ret, false))
                {
                    if (ret == 0)
                    {
                        cfg.ipv6_addr_applied[i] = true;
                        if (heuristic)
                        {
                            // The heuristic must not read as a confirmed
                            // manual restoration: the address was absent
                            // from the live interface, which presumes -
                            // but cannot prove - a manual address
                            LogReport(S_OK, L"Created the IPv6 address %ws/%d "
                                     L"on interface %d heuristically: it was "
                                     L"absent from the live interface, which "
                                     L"presumes but cannot confirm a manual "
                                     L"address - a delayed router "
                                     L"advertisement, a changed DHCPv6 lease "
                                     L"or a rotated privacy address can also "
                                     L"make an automatic address appear "
                                     L"absent",
                                     cfg.ipv6_addr[i].c_str(), (int)prefix,
                                     ifIndex);
                        }
                        else
                        {
                            LogReport(S_OK, L"Restored the IPv6 address %ws/%d "
                                     L"on interface %d",
                                     cfg.ipv6_addr[i].c_str(), (int)prefix, ifIndex);
                        }
                    }
                    else
                    {
                        LogReport(S_OK, L"%ws failed for the IPv6 address %ws "
                                 L"on interface %d with error %d (attempt %d "
                                 L"of %d)",
                                 CREATE_ADDRESS_METHOD, cfg.ipv6_addr[i].c_str(),
                                 ifIndex, ret, attempt, ADDR_RESTORE_ATTEMPTS);
                        bAll = false;
                    }
                }
                else
                {
                    LogReport(S_OK, L"Failed to restore the IPv6 address %ws "
                             L"on interface %d (attempt %d of %d)",
                             cfg.ipv6_addr[i].c_str(), ifIndex,
                             attempt, ADDR_RESTORE_ATTEMPTS);
                    bAll = false;
                }
            }

            if (bAll)
            {
                return true;
            }
        }

        if (attempt < ADDR_RESTORE_ATTEMPTS)
        {
            LogReport(S_OK, L"Retrying the failed IPv6 address(es) on "
                     L"interface %d in %lu ms",
                     ifIndex, ADDR_RETRY_DELAY_MS);
            Sleep(ADDR_RETRY_DELAY_MS);
        }
    }

    // Sticky for the whole run, like every IP-configuration
    // failure: the restoration summary must name it, which the
    // matched-adapter count cannot
    m_ip_config_failed = true;

    LogReport(S_OK, L"IPv6 addresses not restored after %d attempts on "
             L"interface %d: %ws",
             ADDR_RESTORE_ATTEMPTS, ifIndex,
             PendingIpv6AddressList(cfg).c_str());

    return false;
}

bool ConfigRead::RestoreRoutes(AdapterConfig& cfg, int ifIndex)
{
    if (cfg.routes.empty())
    {
        return true;
    }

    // The WMI connection, the method lookup and the route creation
    // are retried together: a transient failure of any of them must
    // not lose the routes, while routes already created successfully
    // are never re-created (per-route restored flags)
    for (int attempt = 1; attempt <= ROUTE_RESTORE_ATTEMPTS; attempt++)
    {
        ManagementClass netroute(NETROUTE_CLASS, NETROUTE_NAMESPACE);

        if (!netroute.Connect())
        {
            LogReport(S_OK, L"Cannot connect to %ws (attempt %d of %d)",
                     NETROUTE_NAMESPACE, attempt, ROUTE_RESTORE_ATTEMPTS);
        }
        else
        {
            // Each route is restored into the store it was captured
            // from, instead of silently promoting active-only ones to
            // persistent.  A persistent route is created without
            // PolicyStore: per the NetTCPIP documentation the provider
            // then writes both the active and the persistent store,
            // surviving reboots exactly like 'route add -p'.  An
            // active-only route is created with PolicyStore=ActiveStore
            // ('route add' without -p semantics); the accepted
            // consequence is that it does not survive the reboot a
            // driver upgrade often requires - admins should anticipate
            // this.  (Create rejects PolicyStore=PersistentStore, so
            // persistence is only reachable through the store-pairing
            // default.)

            bool bAll = true;

            for (size_t i = 0; i < cfg.routes.size(); i++)
            {
                RouteConfig& rc = cfg.routes[i];

                if (rc.restored)
                {
                    continue;
                }

                // The input instance is spawned per route: a Put on
                // an instance reused across routes leaves the property
                // in place, so the PolicyStore parameter put for an
                // active-only route would create a later persistent
                // route in the active store alone
                CComPtr<IWbemClassObject> pInInstClass = nullptr;
                if (!netroute.GetMethod(CREATE_ROUTE_METHOD, pInInstClass))
                {
                    LogReport(S_OK, L"Cannot get the %ws method of %ws (attempt %d of %d)",
                             CREATE_ROUTE_METHOD, NETROUTE_CLASS,
                             attempt, ROUTE_RESTORE_ATTEMPTS);
                    bAll = false;
                    continue;
                }

                std::wstring next_hop = rc.next_hop;
                if (next_hop.empty())
                {
                    // An empty next hop designates an on-link route; IPv6
                    // prefixes always contain a colon, IPv4 ones never do
                    next_hop = (rc.dst_prefix.find(L':') != std::wstring::npos) ?
                        L"::" : L"0.0.0.0";
                }

                CComVariant var_prefix(rc.dst_prefix.c_str());
                CComVariant var_nexthop(next_hop.c_str());
                CComVariant var_ifindex((int)ifIndex);
                CComVariant var_metric((int)rc.metric);
                CComVariant var_protocol(ROUTE_PROTO_NETMGMT);
                CComVariant var_store;
                if (!rc.persistent)
                {
                    var_store = POLICY_STORE_ACTIVE;
                }
                int ret = -1;

                if (netroute.Put(pInInstClass, DSTPREFIX, &var_prefix) &&
                    netroute.Put(pInInstClass, NEXTHOP, &var_nexthop) &&
                    netroute.Put(pInInstClass, IFINDEX, &var_ifindex) &&
                    netroute.Put(pInInstClass, ROUTEMETRIC, &var_metric) &&
                    netroute.Put(pInInstClass, ROUTEPROTO, &var_protocol) &&
                    // PolicyStore is only passed for active-only routes:
                    // a persistent route must rely on the no-PolicyStore
                    // store pairing above
                    (rc.persistent ||
                     netroute.Put(pInInstClass, POLICYSTORE, &var_store)) &&
                    netroute.ExecMethod(pInInstClass, CREATE_ROUTE_METHOD, &ret, false))
                {
                    if (ret == 0)
                    {
                        rc.restored = true;
                        LogReport(S_OK, L"Restored the route %ws via %ws on interface %d%ws",
                                 rc.dst_prefix.c_str(), next_hop.c_str(), ifIndex,
                                 rc.persistent ? L"" : L" (active store only)");
                    }
                    else
                    {
                        LogReport(S_OK, L"%ws failed for the route %ws via %ws on interface %d with error %d (attempt %d of %d)",
                                 CREATE_ROUTE_METHOD, rc.dst_prefix.c_str(), next_hop.c_str(), ifIndex, ret,
                                 attempt, ROUTE_RESTORE_ATTEMPTS);
                        bAll = false;
                    }
                }
                else
                {
                    LogReport(S_OK, L"Failed to restore the route %ws via %ws on interface %d (attempt %d of %d)",
                             rc.dst_prefix.c_str(), next_hop.c_str(), ifIndex,
                             attempt, ROUTE_RESTORE_ATTEMPTS);
                    bAll = false;
                }
            }

            if (bAll)
            {
                return true;
            }
        }

        if (attempt < ROUTE_RESTORE_ATTEMPTS)
        {
            LogReport(S_OK, L"Retrying the failed route(s) on interface %d in %lu ms",
                     ifIndex, ROUTE_RETRY_DELAY_MS);
            Sleep(ROUTE_RETRY_DELAY_MS);
        }
    }

    std::wstring failed;

    for (size_t i = 0; i < cfg.routes.size(); i++)
    {
        if (!cfg.routes[i].restored)
        {
            if (!failed.empty())
            {
                failed += L", ";
            }
            failed += cfg.routes[i].dst_prefix;
        }
    }

    LogReport(S_OK, L"Routes not restored after %d attempts: %ws",
             ROUTE_RESTORE_ATTEMPTS, failed.c_str());

    return false;
}

bool ConfigRead::Run()
{
    std::wstring line;
    bool first = true;
    bool has_header = false;
    bool complete = false;
    bool any_line = false;
    // The writer closes every adapter block with its ServiceName
    // record, so content that is still open when the completion
    // marker arrives is a truncated capture
    bool block_open = false;

    while (cf->ReadLine(line))
    {
        // Blankness is decided on the original record, before the
        // split: a blank line neither counts as content (a
        // whitespace-only file is rejected like an empty one) nor
        // consumes the first-record check that guards the
        // provenance header.  The split itself is non-consuming
        // (its parameter is a const reference), so the line stays
        // intact either way - the order is kept from the original
        // fix that introduced the check
        const bool blank = (line.find_first_not_of(L" \t") ==
            std::wstring::npos);
        std::vector<std::wstring> params;
        params = SplitStringAsVector(line, PARAMS_DELIM);

        if (blank)
        {
            continue;
        }

        any_line = true;

        if (first)
        {
            first = false;
            // Recognize the provenance header by its record NAME, not
            // by its field count: a malformed UpgradeId record (e.g. a
            // stale id with an extra field) used to fall through to
            // the legacy record parsing, silently dropping the
            // provenance check and applying the file as legacy
            if (!params.empty() && (params[0] == UPGRADEID))
            {
                // The writer emits the header as
                // "UpgradeId<TAB>8<TAB>{guid}" (record name, VT_BSTR,
                // value): any other shape of a record with this name
                // is damage, and the candidate is rejected
                if ((params.size() != 3) ||
                    !IsExactTypeToken(params[1], VT_BSTR))
                {
                    LogReport(S_OK, L"The configuration file has a "
                             L"malformed upgrade id header, skipping to "
                             L"the next candidate file");
                    return false;
                }
                if (params[2] != expected_upgrade_id)
                {
                    LogReport(S_OK, L"The configuration was saved for a "
                             L"different upgrade run (upgrade id %ws)",
                             params[2].c_str());
                    return false;
                }
                has_header = true;
                continue;
            }
        }

        if (complete)
        {
            // The completion marker is terminal: the writer emits
            // nothing after it, so any record that follows - another
            // marker included - is damage
            LogReport(S_OK, L"Unexpected record after the completion "
                     L"marker, skipping to the next candidate file");
            return false;
        }

        if (!params.empty() && (params[0] == COMPLETE))
        {
            // The writer emits the marker as "Complete<TAB>3<TAB>1"
            // (record name, VT_I4, value 1): accept it only in that
            // exact shape - the type and value tokens must match
            // exactly, since _wtoi accepts numeric prefixes like
            // "3junk" - so that damaged content cannot pass for a
            // completed capture.  A malformed marker simply leaves
            // complete false, and the incomplete-capture check after
            // the record loop rejects the file
            if ((params.size() == 3) &&
                IsExactTypeToken(params[1], VT_I4) &&
                (params[2] == L"1"))
            {
                if (block_open)
                {
                    // An adapter block that was never closed by its
                    // ServiceName record must not be certified
                    // complete: the capture was cut short
                    LogReport(S_OK, L"The configuration file has an "
                             L"unfinished adapter block, skipping to "
                             L"the next candidate file");
                    return false;
                }
                complete = true;
            }
            continue;
        }

        if (!params.empty() && (params[0] == V6FORMAT))
        {
            // The format marker is a structural record like the
            // provenance header, not a block record: the writer
            // emits it exactly once, in the prologue (after the
            // optional UpgradeId header, before any adapter
            // content), as "V6Format<TAB>3<TAB>1".  Any deviation -
            // a malformed shape, a duplicate, a marker after adapter
            // content has started - is damage or a format this
            // reader does not know, and the candidate is skipped
            // rather than interpreted: guessing legacy semantics for
            // a file that declares a newer format would be exactly
            // the silent substitution the record machinery forbids.
            // The marker does not change the parse-strictness rules:
            // those stay keyed on the provenance header (a tagged
            // candidate is rejected on any parse failure, a
            // headerless file drops the bad record), whose
            // lenient-headerless policy is pre-existing and out of
            // this record's scope
            if (m_v6_origin_format)
            {
                LogReport(S_OK, L"The configuration file has a second %ws "
                         L"record, skipping to the next candidate file",
                         V6FORMAT);
                return false;
            }
            if (!adapters.empty() || block_open)
            {
                LogReport(S_OK, L"The configuration file has a %ws record "
                         L"after its adapter content, skipping to the next "
                         L"candidate file", V6FORMAT);
                return false;
            }
            if ((params.size() != 3) ||
                !IsExactTypeToken(params[1], VT_I4) ||
                (params[2] != L"1"))
            {
                LogReport(S_OK, L"The configuration file has a malformed or "
                         L"unknown %ws record, skipping to the next "
                         L"candidate file", V6FORMAT);
                return false;
            }
            m_v6_origin_format = true;
            continue;
        }

        block_open = true;
        if (ProcessParametesAsVector(params) == true && params[0] == SRVSNAME)
        {
            adapters.push_back(cur);
            cur = AdapterConfig();
            block_open = false;
        }
    }

    if (!any_line)
    {
        LogReport(S_OK, L"The configuration file is empty, skipping to "
                 L"the next candidate");
        return false;
    }

    if ((has_header || m_v6_origin_format) && !complete)
    {
        // A file that carries the format marker was written by a
        // writer that always closes a published capture with the
        // completion marker (the staging in Save discards anything
        // else), so a marker file without it is provably truncated -
        // headerless or not.  A headerless file WITHOUT the marker
        // keeps the lenient reading: the oldest legacy writers never
        // wrote the marker at all, and the absence proves nothing
        // there
        LogReport(S_OK, L"The configuration capture did not complete, "
                 L"skipping to the next candidate file");
        return false;
    }

    if (has_header && m_route_parse_failed)
    {
        // The writer never emits a record the parsing rejects, so a
        // rejected record in a tagged file means damage: reject the
        // candidate instead of restoring a subset of its content, and
        // let the fallback chain move on.  Untagged legacy files keep
        // the lenient behavior - the record is dropped and logged
        LogReport(S_OK, L"The configuration file contains a malformed "
                 L"record, skipping to the next candidate file");
        return false;
    }

    LogReport(S_OK, L"Parsed %d adapter(s) from config file", (int)adapters.size());

    std::set<size_t> restored;

    for (int attempt = 1;
         attempt <= RESTORE_MAX_RETRIES && restored.size() < adapters.size();
         attempt++)
    {
        if (attempt > 1)
        {
            LogReport(S_OK, L"Attempt %d/%d: %d adapter(s) pending, "
                     L"waiting %lu ms for device re-enumeration",
                     attempt, RESTORE_MAX_RETRIES,
                     (int)(adapters.size() - restored.size()),
                     RESTORE_RETRY_DELAY_MS);
            Sleep(RESTORE_RETRY_DELAY_MS);
        }

        if (!nac->GetInstances())
            continue;

        while (nac->MoveNext())
        {
            std::wstring mac = nac->GetStringProperty(MACADDR);
            std::wstring svc = nac->GetStringProperty(SRVSNAME);

            for (size_t i = 0; i < adapters.size(); i++)
            {
                if (restored.count(i))
                    continue;
                if (mac == adapters[i].mac_addr && svc == adapters[i].srvc_name)
                {
                    LogReport(S_OK, L"Restoring adapter mac=%ws (attempt %d)",
                             mac.c_str(), attempt);
                    // The interface index anchors the routes and the
                    // static IPv6 addresses, so it must not gate the
                    // legacy-IP settings: an adapter with those whose
                    // index cannot be read is left pending below
                    // (RestoreRoutes ignores the index for an empty
                    // route list, so 0 is a harmless placeholder),
                    // and the IP configuration is applied as soon as
                    // the adapter is matched - once it succeeds,
                    // because a pending adapter is revisited by every
                    // attempt and a successful application must not
                    // be repeated, while a failed one is retried on
                    // those visits.  The converse must never hold:
                    // the routes below are not gated by the IP
                    // outcome, so an IP failure costs the IP settings
                    // alone, never the routes
                    int ifindex = 0;
                    bool ifindex_ok = true;
                    const bool has_routes = !adapters[i].routes.empty();
                    const bool has_static_ipv6 = HasStaticIpv6Address(adapters[i]);
                    if (has_routes || has_static_ipv6)
                    {
                        ifindex = nac->GetIntProperty(IFINDEX);
                        ifindex_ok = !nac->IsReadFailed();
                        if (!ifindex_ok)
                        {
                            // Binding the routes and the IPv6
                            // addresses to a bogus interface index
                            // and marking the adapter as restored
                            // would lose them for good: leave them
                            // pending so the retry loop above
                            // revisits the adapter - the IP settings
                            // are applied below regardless
                            LogReport(S_OK, L"Cannot read the interface index "
                                     L"of mac=%ws, retrying %ws in the next "
                                     L"attempt",
                                     mac.c_str(),
                                     (has_routes && has_static_ipv6) ?
                                         L"the routes and the static IPv6 addresses" :
                                         (has_routes ? L"the routes" :
                                          L"the static IPv6 addresses"));
                        }
                    }
                    if (!adapters[i].ip_settings_applied)
                    {
                        ApplyAdapterConfig(adapters[i]);
                        // Applied only when this application actually
                        // succeeded: a failed one must not mark the
                        // settings applied, or a later attempt of a
                        // still-pending adapter would skip
                        // re-applying them and the failure of the
                        // first attempt would lose the IP
                        // configuration for good.  Re-applying the
                        // same settings on a retry is harmless.  The
                        // sticky m_ip_config_failed is not consulted
                        // here on purpose - a transient failure that
                        // a retry repairs must still show in the
                        // final summary.  The static IPv6 addresses
                        // are outside this flag on purpose: they are
                        // created through their own provider with
                        // their own per-address state, and their
                        // failure must not force the idempotent
                        // legacy-IP application to repeat
                        adapters[i].ip_settings_applied =
                            !m_ip_config_failed_last_call;
                    }
                    if (!ifindex_ok)
                    {
                        break;
                    }
                    // The static IPv6 addresses are created through
                    // the NetTCPIP provider, like the routes, and
                    // retried the same way: only the addresses that
                    // are still missing are re-attempted.  The
                    // autoconfigured link-local entries are skipped
                    // with a log line naming the adapter, the
                    // capture keeps saving them
                    RestoreIPv6Addresses(adapters[i], ifindex);
                    // Route restoration retries independently of
                    // the adapter loop above, which only covers the
                    // adapter not being re-enumerated yet: once the
                    // adapter is matched, RestoreRoutes re-attempts
                    // only the routes that are still missing, with
                    // a short delay between attempts, and reports
                    // the failed ones per route.  It runs regardless
                    // of the IP outcome above: the two are separate
                    // halves of the adapter's restoration, and the
                    // failure of one must not abandon the other.
                    // The adapter completes here, routes-based - the
                    // pending mechanism above stays reserved for a
                    // world that is not ready yet, never for an IP
                    // failure that already happened
                    RestoreRoutes(adapters[i], ifindex);

                    for (size_t r = 0; r < adapters[i].routes.size(); r++)
                    {
                        m_routes_total++;
                        if (adapters[i].routes[r].restored)
                        {
                            m_routes_restored++;
                        }
                        else
                        {
                            if (!m_failed_routes.empty())
                            {
                                m_failed_routes += L", ";
                            }
                            m_failed_routes += adapters[i].routes[r].dst_prefix;
                        }
                    }
                    restored.insert(i);
                    break;
                }
            }
        }
    }

    for (size_t i = 0; i < adapters.size(); i++)
    {
        if (!restored.count(i))
        {
            // An adapter can reach this point with its IP settings
            // already applied: the interface-index read failed on
            // every attempt, so only its routes or its static IPv6
            // addresses stayed pending.  Say which half is missing -
            // a blanket "not restored" would send whoever reads the
            // log to reconfigure an adapter whose IP configuration
            // is already back, and a blanket "routes" would send
            // them hunting for routes an adapter without any never
            // had
            if (adapters[i].ip_settings_applied)
            {
                LogReport(S_OK, L"ERROR: %ws of adapter mac=%ws svc=%ws "
                         L"not restored after %d attempts (the IP settings "
                         L"were applied; see the restoration summary for "
                         L"their outcome)",
                         (!adapters[i].routes.empty() &&
                          HasStaticIpv6Address(adapters[i])) ?
                             L"routes and static IPv6 addresses" :
                             (!adapters[i].routes.empty() ? L"routes" :
                              L"static IPv6 addresses"),
                         adapters[i].mac_addr.c_str(),
                         adapters[i].srvc_name.c_str(),
                         RESTORE_MAX_RETRIES);
            }
            else
            {
                LogReport(S_OK, L"ERROR: adapter mac=%ws svc=%ws not restored "
                         L"after %d attempts",
                         adapters[i].mac_addr.c_str(),
                         adapters[i].srvc_name.c_str(),
                         RESTORE_MAX_RETRIES);
            }
        }
    }

    // Count routes on adapters that were never matched: their routes
    // are just as lost, and the summary must reflect them
    for (size_t i = 0; i < adapters.size(); i++)
    {
        if (!restored.count(i))
        {
            for (size_t r = 0; r < adapters[i].routes.size(); r++)
            {
                m_routes_total++;
                if (!m_failed_routes.empty())
                {
                    m_failed_routes += L", ";
                }
                m_failed_routes += adapters[i].routes[r].dst_prefix;
            }
        }
    }

    m_adapters_count = adapters.size();
    m_restored_count = restored.size();

    return true;
}


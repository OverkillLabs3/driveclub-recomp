// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef WIN32
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <Ws2tcpip.h>
#include <iphlpapi.h>
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#endif

#include <common/singleton.h>
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/network/net_ctl_codes.h"
#include "core/libraries/network/netctl.h"
#include "net_util.h"

namespace Libraries::NetCtl {

static NetCtlInternal netctl;

int PS4_SYSV_ABI sceNetCtlCheckCallback() {
    LOG_DEBUG(Lib_NetCtl, "called");
    netctl.CheckCallback();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetInfo(int code, OrbisNetCtlInfo* info) {
    LOG_DEBUG(Lib_NetCtl, "code = {}", code);
    if (!EmulatorSettings.IsConnectedToNetwork()) {
        return ORBIS_NET_CTL_ERROR_NOT_CONNECTED;
    }

    auto* netinfo = Common::Singleton<NetUtil::NetUtilInternal>::Instance();

    switch (code) {
    case ORBIS_NET_CTL_INFO_DEVICE:
        info->device = ORBIS_NET_CTL_DEVICE_WIRED;
        break;
    case ORBIS_NET_CTL_INFO_ETHER_ADDR: {
        netinfo->RetrieveEthernetAddr();
        memcpy(info->ether_addr.data, netinfo->GetEthernetAddr().data(), 6);
    } break;
    case ORBIS_NET_CTL_INFO_MTU:
        info->mtu = 1500; // default value
        break;
    case ORBIS_NET_CTL_INFO_LINK:
        info->link = EmulatorSettings.IsConnectedToNetwork() ? ORBIS_NET_CTL_LINK_CONNECTED
                                                             : ORBIS_NET_CTL_LINK_DISCONNECTED;
        break;
    case ORBIS_NET_CTL_INFO_IP_ADDRESS: {
        strcpy(info->ip_address,
               "127.0.0.1"); // placeholder in case ip retrieval failed
        auto success = netinfo->RetrieveIp();
        if (success) {
            strncpy(info->ip_address, netinfo->GetIp().data(), sizeof(info->ip_address));
        } else {
            LOG_WARNING(Lib_NetCtl, "local ip: failed to retrieve");
        }
        break;
    }
    case ORBIS_NET_CTL_INFO_NETMASK: {
        auto success = netinfo->RetrieveNetmask();
        if (success) {
            strncpy(info->netmask, netinfo->GetNetmask().data(), sizeof(info->netmask));
            LOG_DEBUG(Lib_NetCtl, "netmask: {}", info->netmask);
        } else {
            LOG_WARNING(Lib_NetCtl, "netmask: failed to retrieve");
        }
        break;
    }
    case ORBIS_NET_CTL_INFO_DEFAULT_ROUTE: {
        auto success = netinfo->RetrieveDefaultGateway();
        if (success) {
            strncpy(info->default_route, netinfo->GetDefaultGateway().data(),
                    sizeof(info->default_route));
            LOG_DEBUG(Lib_NetCtl, "default gateway: {}", info->default_route);
        } else {
            LOG_WARNING(Lib_NetCtl, "default gateway: failed to retrieve");
        }
        break;
    }
    case ORBIS_NET_CTL_INFO_HTTP_PROXY_CONFIG:
        info->http_proxy_config = 0; // off
        LOG_DEBUG(Lib_NetCtl, "http proxy config: {}", info->http_proxy_config);
        break;
    case ORBIS_NET_CTL_INFO_PRIMARY_DNS:
        strcpy(info->primary_dns, "1.1.1.1");
        LOG_DEBUG(Lib_NetCtl, "http primary dns: {}", info->primary_dns);
        break;
    case ORBIS_NET_CTL_INFO_SECONDARY_DNS:
        strcpy(info->secondary_dns, "1.1.1.1");
        LOG_DEBUG(Lib_NetCtl, "http secondary dns: {}", info->secondary_dns);
        break;
    case ORBIS_NET_CTL_INFO_HTTP_PROXY_SERVER:
        info->http_proxy_server[0] = '\0';
        LOG_DEBUG(Lib_NetCtl, "http proxy server: none");
        break;
    case ORBIS_NET_CTL_INFO_HTTP_PROXY_PORT:
        info->http_proxy_port = 0;
        LOG_DEBUG(Lib_NetCtl, "http proxy config: {}", info->http_proxy_port);
        break;
    case ORBIS_NET_CTL_INFO_IP_CONFIG:
        info->ip_config = 1; // static
        LOG_DEBUG(Lib_NetCtl, "ip config: {}", info->ip_config);
        break;
    case ORBIS_NET_CTL_INFO_DHCP_HOSTNAME:
        LOG_DEBUG(Lib_NetCtl, "dhcp hostname: none");
        break;
    default:
        LOG_ERROR(Lib_NetCtl, "{} unsupported code", code);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetNatInfo(OrbisNetCtlNatInfo* nat_info) {
    if (!nat_info) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    if (nat_info->size != sizeof(OrbisNetCtlNatInfo)) {
        return ORBIS_NET_CTL_ERROR_INVALID_SIZE;
    }

    auto* netinfo = Common::Singleton<NetUtil::NetUtilInternal>::Instance();
    nat_info->nat_type = netinfo->GetNatType();
    const u32 ext_ip = netinfo->GetExternalIp();
    if (ext_ip != 0) {
        nat_info->stun_status = 1;
        nat_info->mapped_addr = ext_ip;
    } else {
        nat_info->stun_status = 0;
        nat_info->mapped_addr = inet_addr("127.0.0.1");
        if (netinfo->RetrieveIp()) {
            nat_info->mapped_addr = inet_addr(netinfo->GetIp().c_str());
        }
    }

    LOG_DEBUG(Lib_NetCtl, "stun_status={} nat_type={} mapped_addr={:#x}", nat_info->stun_status,
              nat_info->nat_type, nat_info->mapped_addr);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetResult(int eventType, int* errorCode) {
    if (!errorCode) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    LOG_DEBUG(Lib_NetCtl, "(STUBBED) called eventType = {} ", eventType);
    *errorCode = 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetState(int* state) {
    const auto connected = EmulatorSettings.IsConnectedToNetwork();
    LOG_DEBUG(Lib_NetCtl, "connected = {}", connected);
    const auto current_state =
        connected ? ORBIS_NET_CTL_STATE_IPOBTAINED : ORBIS_NET_CTL_STATE_DISCONNECTED;
    *state = current_state;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlInit() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallback(OrbisNetCtlCallback func, void* arg, int* cid) {
    if (!func || !cid) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    s32 result = netctl.RegisterCallback(func, arg);
    if (result < 0) {
        return result;
    } else {
        *cid = result;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlTerm() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlUnregisterCallback() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlCheckCallbackForNpToolkit() {
    LOG_DEBUG(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallbackForNpToolkit(OrbisNetCtlCallbackForNpToolkit func,
                                                       void* arg, int* cid) {
    if (!func || !cid) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    s32 result = netctl.RegisterNpToolkitCallback(func, arg);
    if (result < 0) {
        return result;
    } else {
        *cid = result;
    }
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("iQw3iQPhvUQ", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlCheckCallback);
    LIB_FUNCTION("obuxdTiwkF8", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlGetInfo);
    LIB_FUNCTION("JO4yuTuMoKI", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlGetNatInfo);
    LIB_FUNCTION("0cBgduPRR+M", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlGetResult);
    LIB_FUNCTION("uBPlr0lbuiI", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlGetState);
    LIB_FUNCTION("gky0+oaNM4k", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlInit);
    LIB_FUNCTION("UJ+Z7Q+4ck0", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlRegisterCallback);
    LIB_FUNCTION("Z4wwCFiBELQ", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlTerm);
    LIB_FUNCTION("Rqm2OnZMCz0", "libSceNetCtl", 1, "libSceNetCtl", sceNetCtlUnregisterCallback);
};

} // namespace Libraries::NetCtl

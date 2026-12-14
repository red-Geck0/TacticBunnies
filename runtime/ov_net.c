// The network for Mario + Rabbids Kingdom Battle: a console that is not connected. The game links Ubiservices, libcurl
// and nn::ssl and starts them on its own; nothing of that is needed to play. nn::socket and nn::ssl come up, every
// attempt to reach something fails the way it does with the wireless off, and the user has no linked network account.
// No host socket is ever opened.
// The pure helpers (nn::socket::InetHtons and the like) run as the lifted SDK code.
#include <stdint.h>

#include "cpu.h"
#include "host.h"
#include "platform/platform.h"

// nn::Result: module | description << 9
#define RES(module, desc) ((uint32_t)(module) | (uint32_t)(desc) << 9)
#define R_NIFM_NOT_CONNECTED RES(110, 300)
#define R_SSL_CONNECTION RES(123, 204)
#define R_ACC_NO_NSA RES(124, 200)      // the user has no network service account
#define R_ACC_NO_TOKEN RES(124, 430)    // no id token in the cache
#define R_NSD_NOT_FOUND RES(141, 7)

#define SOCK_ENETDOWN 100               // nn::socket's errno values are Linux's
#define SOCK_EBADF 9
#define EAI_AGAIN_ 2                    // nn::socket::AddrInfoErrno: temporary failure in name resolution

static _Thread_local int32_t t_errno;

static void set_w(Cpu *c, uint32_t v) { c->x[0] = v; }

static void ov_ok(Cpu *c) { set_w(c, 0); }
static void ov_false(Cpu *c) { set_w(c, 0); }
static void ov_void(Cpu *c) { (void)c; }
static void ov_net_down(Cpu *c) {
    t_errno = SOCK_ENETDOWN;
    set_w(c, (uint32_t)-1);
    c->x[0] = (uint64_t)(int64_t)-1;    // ssize_t for the transfers
}
static void ov_bad_fd(Cpu *c) {
    t_errno = SOCK_EBADF;
    c->x[0] = (uint64_t)(int64_t)-1;
}
static void ov_errno(Cpu *c) { set_w(c, (uint32_t)t_errno); }
static void ov_set_errno(Cpu *c) { t_errno = (int32_t)c->x[0]; }
static void ov_null(Cpu *c) { c->x[0] = 0; }

// nn::socket::GetAddrInfo(node, service, hints, res): no name resolves
static void ov_addrinfo(Cpu *c) {
    if (c->x[3]) ST64(c->x[3], 0);
    set_w(c, EAI_AGAIN_);
}
static void ov_eai(Cpu *c) { set_w(c, EAI_AGAIN_); }

// nn::socket::Initialize(void *pool, size, allocator size, concurrency) and the Config form
static void ov_socket_init(Cpu *c) {
    static volatile int32_t once;
    if (!plat_xchg32(&once, 1)) rt_log("net: nn::socket started, offline");
    set_w(c, 0);
}

static void ov_nifm_down(Cpu *c) { set_w(c, R_NIFM_NOT_CONNECTED); }
static void ov_ssl_fail(Cpu *c) { set_w(c, R_SSL_CONNECTION); }
static void ov_nsd_fail(Cpu *c) { set_w(c, R_NSD_NOT_FOUND); }

// nn::account::IsNetworkServiceAccountAvailable(bool *out, const UserHandle &)
static void ov_nsa_available(Cpu *c) {
    if (c->x[0]) ST8(c->x[0], 0);
    set_w(c, 0);
}
static void ov_no_nsa(Cpu *c) { set_w(c, R_ACC_NO_NSA); }
static void ov_no_token(Cpu *c) { set_w(c, R_ACC_NO_TOKEN); }

HOST_OVERRIDE("_ZN2nn6socket10InitializeEPvmmi", ov_socket_init);
HOST_OVERRIDE("_ZN2nn6socket8FinalizeEv", ov_ok);
HOST_OVERRIDE("_ZN2nn6socket6SocketEiii", ov_net_down);
HOST_OVERRIDE("_ZN2nn6socket5CloseEi", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket7ConnectEiPK8sockaddrj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket4BindEiPK8sockaddrj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket6ListenEii", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket6AcceptEiP8sockaddrPj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket4SendEiPKvmi", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket6SendToEiPKvmiPK8sockaddrj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket4RecvEiPvmi", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket5IoctlEijPvm", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket6SelectEiP6fd_setS2_S2_P7timeval", ov_net_down);
HOST_OVERRIDE("_ZN2nn6socket10GetSockOptEiiiPvPj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket10SetSockOptEiiiPKvj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket11GetSockNameEiP8sockaddrPj", ov_bad_fd);
HOST_OVERRIDE("_ZN2nn6socket12GetLastErrnoEv", ov_errno);
HOST_OVERRIDE("_ZN2nn6socket11GetAddrInfoEPKcS2_PK8addrinfoPPS3_", ov_addrinfo);
HOST_OVERRIDE("_ZN2nn6socket12FreeAddrInfoEP8addrinfo", ov_void);
HOST_OVERRIDE("_ZN2nn6socket11GetNameInfoEPK8sockaddrjPcjS4_ji", ov_eai);

HOST_OVERRIDE("nnsocketSocket", ov_net_down);
HOST_OVERRIDE("nnsocketClose", ov_bad_fd);
HOST_OVERRIDE("nnsocketConnect", ov_bad_fd);
HOST_OVERRIDE("nnsocketBind", ov_bad_fd);
HOST_OVERRIDE("nnsocketSend", ov_bad_fd);
HOST_OVERRIDE("nnsocketRecv", ov_bad_fd);
HOST_OVERRIDE("nnsocketPoll", ov_net_down);
HOST_OVERRIDE("nnsocketFcntl", ov_bad_fd);
HOST_OVERRIDE("nnsocketGetSockOpt", ov_bad_fd);
HOST_OVERRIDE("nnsocketSetSockOpt", ov_bad_fd);
HOST_OVERRIDE("nnsocketGetSockName", ov_bad_fd);
HOST_OVERRIDE("nnsocketGetPeerName", ov_bad_fd);
HOST_OVERRIDE("nnsocketGetLastErrno", ov_errno);
HOST_OVERRIDE("nnsocketSetLastErrno", ov_set_errno);
HOST_OVERRIDE("nnsocketGetHostByNameWithOptions", ov_null);
HOST_OVERRIDE("nnsocketRequestCancelHandle", ov_ok);
HOST_OVERRIDE("nnsocketCancel", ov_ok);

HOST_OVERRIDE("_ZN2nn4nifm18IsNetworkAvailableEv", ov_false);
HOST_OVERRIDE("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", ov_false);
HOST_OVERRIDE("_ZN2nn4nifm20SubmitNetworkRequestEv", ov_void);
HOST_OVERRIDE("_ZN2nn4nifm20CancelNetworkRequestEv", ov_void);
HOST_OVERRIDE("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", ov_nifm_down);
HOST_OVERRIDE("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", ov_nifm_down);
HOST_OVERRIDE("_ZN2nn3nsd9ResolveExEPNS0_4FqdnERKS1_", ov_nsd_fail);

HOST_OVERRIDE("nnsslInitialize", ov_ok);
HOST_OVERRIDE("nnsslFinalize", ov_ok);
HOST_OVERRIDE("_ZN2nn3ssl7Context6CreateENS1_10SslVersionE", ov_ssl_fail);
HOST_OVERRIDE("nnsslContextDestroy", ov_ok);
HOST_OVERRIDE("nnsslConnectionCreate", ov_ssl_fail);
HOST_OVERRIDE("nnsslConnectionDestroy", ov_ok);

HOST_OVERRIDE("_ZN2nn7account32IsNetworkServiceAccountAvailableEPbRKNS0_10UserHandleE", ov_nsa_available);
HOST_OVERRIDE("_ZN2nn7account26GetNetworkServiceAccountIdEPNS0_23NetworkServiceAccountIdERKNS0_10UserHandleE", ov_no_nsa);
HOST_OVERRIDE("_ZN2nn7account37LoadNetworkServiceAccountIdTokenCacheEPmPcmRKNS0_10UserHandleE", ov_no_token);
HOST_OVERRIDE("_ZN2nn7account44EnsureNetworkServiceAccountIdTokenCacheAsyncEPNS0_12AsyncContextERKNS0_10UserHandleE",
              ov_no_nsa);

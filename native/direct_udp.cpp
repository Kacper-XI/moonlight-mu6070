#include "direct_udp.h"
#include "moonlight.hpp"

#include "ppapi/c/pp_errors.h"
#include "ppapi/c/pp_var.h"
#include "ppapi/c/ppb_core.h"
#include "ppapi/c/ppb_net_address.h"
#include "ppapi/c/ppb_udp_socket.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>

// Chromium 47's PPB_UDPSocket rejects receive buffers larger than 2 MB.
#define DIRECT_UDP_MAX_RCVBUF (2 * 1024 * 1024)
#define DIRECT_UDP_MIN_RCVBUF (64 * 1024)

struct DirectUdpSocket {
    const PPB_UDPSocket_1_2* udp12;
    const PPB_UDPSocket_1_0* udp10;
    const PPB_NetAddress_1_0* net;
    const PPB_Core* core;
    PP_Resource res;
    volatile int closed;
    volatile int lastError;
    // Cached destination address for the ping thread (avoids allocating a NetAddress every 500 ms)
    pthread_mutex_t sendMutex;
    PP_Resource cachedDestRes;
    struct sockaddr_storage cachedDestAddr;
    socklen_t cachedDestLen;
};

#define UDP_CALL(s, call) ((s)->udp12 ? (s)->udp12->call : (s)->udp10->call)

static PP_Resource SockAddrToNetAddress(const PPB_NetAddress_1_0* net,
                                        PP_Instance instance,
                                        const struct sockaddr* addr,
                                        socklen_t addrLen) {
    if (addr == NULL) {
        return 0;
    }
    if (addr->sa_family == AF_INET && addrLen >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in* in = (const struct sockaddr_in*)addr;
        PP_NetAddress_IPv4 v4;
        v4.port = in->sin_port;
        memcpy(v4.addr, &in->sin_addr, sizeof(v4.addr));
        return net->CreateFromIPv4Address(instance, &v4);
    }
#ifdef AF_INET6
    if (addr->sa_family == AF_INET6 && addrLen >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
        PP_NetAddress_IPv6 v6;
        v6.port = in6->sin6_port;
        memcpy(v6.addr, &in6->sin6_addr, sizeof(v6.addr));
        return net->CreateFromIPv6Address(instance, &v6);
    }
#endif
    return 0;
}

DirectUdpSocket* directUdpBind(int addressFamily,
                               const struct sockaddr_storage* localAddr,
                               socklen_t addrLen,
                               int recvBufferSize) {
    if (g_Instance == NULL) {
        return NULL;
    }

    pp::Module* mod = pp::Module::Get();
    const PPB_UDPSocket_1_2* udp12 = (const PPB_UDPSocket_1_2*)mod->GetBrowserInterface(PPB_UDPSOCKET_INTERFACE_1_2);
    const PPB_UDPSocket_1_0* udp10 = (const PPB_UDPSocket_1_0*)mod->GetBrowserInterface(PPB_UDPSOCKET_INTERFACE_1_0);
    const PPB_NetAddress_1_0* net = (const PPB_NetAddress_1_0*)mod->GetBrowserInterface(PPB_NETADDRESS_INTERFACE_1_0);
    const PPB_Core* core = (const PPB_Core*)mod->GetBrowserInterface(PPB_CORE_INTERFACE);
    if ((udp12 == NULL && udp10 == NULL) || net == NULL || core == NULL) {
        return NULL;
    }

    DirectUdpSocket* s = (DirectUdpSocket*)calloc(1, sizeof(DirectUdpSocket));
    if (s == NULL) {
        return NULL;
    }
    s->udp12 = udp12;
    s->udp10 = udp10;
    s->net = net;
    s->core = core;
    pthread_mutex_init(&s->sendMutex, NULL);

    PP_Instance instance = g_Instance->pp_instance();
    s->res = UDP_CALL(s, Create(instance));
    if (s->res == 0) {
        pthread_mutex_destroy(&s->sendMutex);
        free(s);
        return NULL;
    }

    struct sockaddr_storage bindAddr;
    memset(&bindAddr, 0, sizeof(bindAddr));
    socklen_t bindLen = 0;
    if (localAddr != NULL && localAddr->ss_family != 0) {
        memcpy(&bindAddr, localAddr, addrLen);
        if (bindAddr.ss_family == AF_INET) {
            ((struct sockaddr_in*)&bindAddr)->sin_port = 0;
            bindLen = sizeof(struct sockaddr_in);
        }
#ifdef AF_INET6
        else if (bindAddr.ss_family == AF_INET6) {
            ((struct sockaddr_in6*)&bindAddr)->sin6_port = 0;
            bindLen = sizeof(struct sockaddr_in6);
        }
#endif
    } else {
        bindAddr.ss_family = addressFamily;
#ifdef AF_INET6
        bindLen = (addressFamily == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
#else
        bindLen = sizeof(struct sockaddr_in);
#endif
    }

    PP_Resource bindRes = SockAddrToNetAddress(net, instance, (const struct sockaddr*)&bindAddr, bindLen);
    if (bindRes == 0) {
        core->ReleaseResource(s->res);
        pthread_mutex_destroy(&s->sendMutex);
        free(s);
        return NULL;
    }

    int32_t err = UDP_CALL(s, Bind(s->res, bindRes, PP_BlockUntilComplete()));
    core->ReleaseResource(bindRes);
    if (err != PP_OK) {
        MoonlightInstance::ClLogMessage("DirectUdp: Bind failed: %d", err);
        core->ReleaseResource(s->res);
        pthread_mutex_destroy(&s->sendMutex);
        free(s);
        return NULL;
    }

    // Set receive buffer size after Bind() (required on PPB_UDPSocket 1.0, valid on 1.1/1.2).
    if (recvBufferSize > 0) {
        int size = recvBufferSize > DIRECT_UDP_MAX_RCVBUF ? DIRECT_UDP_MAX_RCVBUF : recvBufferSize;
        while (size >= DIRECT_UDP_MIN_RCVBUF) {
            int32_t optErr = UDP_CALL(s, SetOption(s->res, PP_UDPSOCKET_OPTION_RECV_BUFFER_SIZE,
                                                   PP_MakeInt32(size), PP_BlockUntilComplete()));
            if (optErr == PP_OK) {
                break;
            }
            size /= 2;
        }
    }

    return s;
}

int directUdpSendTo(DirectUdpSocket* s,
                    const void* data,
                    int length,
                    const struct sockaddr* destAddr,
                    socklen_t addrLen) {
    if (s == NULL || s->closed || destAddr == NULL) {
        return -1;
    }

    pthread_mutex_lock(&s->sendMutex);
    if (s->cachedDestRes == 0 || s->cachedDestLen != addrLen ||
            memcmp(&s->cachedDestAddr, destAddr, addrLen) != 0) {
        if (s->cachedDestRes != 0) {
            s->core->ReleaseResource(s->cachedDestRes);
            s->cachedDestRes = 0;
        }
        s->cachedDestRes = SockAddrToNetAddress(s->net, g_Instance->pp_instance(), destAddr, addrLen);
        if (s->cachedDestRes != 0 && addrLen <= (socklen_t)sizeof(s->cachedDestAddr)) {
            memcpy(&s->cachedDestAddr, destAddr, addrLen);
            s->cachedDestLen = addrLen;
        }
    }
    PP_Resource to = s->cachedDestRes;
    int32_t err = (to != 0)
        ? UDP_CALL(s, SendTo(s->res, (const char*)data, length, to, PP_BlockUntilComplete()))
        : PP_ERROR_BADARGUMENT;
    pthread_mutex_unlock(&s->sendMutex);

    if (err < 0 && !s->closed && err != PP_ERROR_ABORTED) {
        s->lastError = err;
    }
    return (int)err;
}

int directUdpRecvFrom(DirectUdpSocket* s, void* buffer, int size) {
    if (s == NULL || s->closed) {
        return 0;
    }
    PP_Resource from = 0;
    int32_t err = UDP_CALL(s, RecvFrom(s->res, (char*)buffer, size, &from, PP_BlockUntilComplete()));
    if (from != 0) {
        s->core->ReleaseResource(from);
    }
    if (err > 0) {
        return (int)err;
    }
    if (s->closed || err == PP_ERROR_ABORTED) {
        return 0;
    }
    s->lastError = err;
    return (int)err;
}

void directUdpClose(DirectUdpSocket* s) {
    if (s == NULL) {
        return;
    }
    if (!__sync_lock_test_and_set(&s->closed, 1)) {
        UDP_CALL(s, Close(s->res));
    }
}

void directUdpDestroy(DirectUdpSocket* s) {
    if (s == NULL) {
        return;
    }
    directUdpClose(s);
    if (s->cachedDestRes != 0) {
        s->core->ReleaseResource(s->cachedDestRes);
        s->cachedDestRes = 0;
    }
    if (s->res != 0) {
        s->core->ReleaseResource(s->res);
        s->res = 0;
    }
    pthread_mutex_destroy(&s->sendMutex);
    free(s);
}

int directUdpGetLastError(DirectUdpSocket* s) {
    return s ? s->lastError : 0;
}

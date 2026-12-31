#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DirectUdpSocket DirectUdpSocket;

// Creates and binds a UDP socket directly on PPB_UDPSocket (bypassing nacl_io's
// per-packet 64 KB work allocations, StreamFs thread hops, and poll() overhead).
// Returns NULL if PPB_UDPSocket is unavailable or bind fails.
DirectUdpSocket* directUdpBind(int addressFamily,
                               const struct sockaddr_storage* localAddr,
                               socklen_t addrLen,
                               int recvBufferSize);

// Sends a datagram synchronously. Returns bytes sent, or negative errno/PP_Error.
int directUdpSendTo(DirectUdpSocket* sock,
                    const void* data,
                    int length,
                    const struct sockaddr* destAddr,
                    socklen_t addrLen);

// Receives one datagram synchronously into buffer.
// Returns >0 bytes received, 0 if socket was closed/aborted cleanly, or <0 on error.
int directUdpRecvFrom(DirectUdpSocket* sock, void* buffer, int size);

// Cancels any blocked directUdpRecvFrom() immediately (returns 0 there).
// Safe to call before joining the receive/ping threads; does not free sock.
void directUdpClose(DirectUdpSocket* sock);

// Releases the underlying Pepper resource and frees sock.
// Must only be called after all threads using sock have joined.
void directUdpDestroy(DirectUdpSocket* sock);

// Returns the last non-abort error observed on sock (0 if none).
int directUdpGetLastError(DirectUdpSocket* sock);

#ifdef __cplusplus
}
#endif

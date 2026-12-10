/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

/*
    What POSIX gives and Windows doesn't, for the sockets of Winsock.

    A SOCKET is kept in an int, as the descriptors of POSIX : the values
    Windows gives fit in 32 bits (same assumption as libuv and OpenSSL).
*/

#ifndef __APE_PORT_WINDOWS_H
#define __APE_PORT_WINDOWS_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <io.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef intptr_t ssize_t;
#endif

#define sclose(x) closesocket((SOCKET)(x))
#define swrite(fd, data, bytes)                                                \
    send((SOCKET)(fd), (const char *)(data), (int)(bytes), 0)
#define sread(fd, buf, len) recv((SOCKET)(fd), (char *)(buf), (int)(len), 0)

/* The error of the last call of Winsock, as a value of errno */
#define SOCKERRNO (ape_socket_errno())
#define SET_SOCKERRNO(x) WSASetLastError(x)

typedef int sockopt_t;

/* The value of an option is a char * for Winsock */
#define setsockopt(fd, level, name, value, len)                                \
    setsockopt((SOCKET)(fd), (level), (name), (const char *)(value), (int)(len))
#define getsockopt(fd, level, name, value, len)                                \
    getsockopt((SOCKET)(fd), (level), (name), (char *)(value), (len))

/* Only used with FIONBIO */
#define ioctl(fd, request, arg)                                                \
    ioctlsocket((SOCKET)(fd), (long)(request), (u_long *)(arg))

#define strcasecmp _stricmp
#define strncasecmp _strnicmp

#ifndef SHUT_RD
#define SHUT_RD SD_RECEIVE
#define SHUT_WR SD_SEND
#define SHUT_RDWR SD_BOTH
#endif

/* No sendfile() : APE_sendfile() sends the content of the file as data */
#define APE_NO_SENDFILE 1

struct iovec {
    void *iov_base;
    size_t iov_len;
};

#ifdef __cplusplus
extern "C" {
#endif

/* WSAGetLastError() translated to errno values (EAGAIN, EINPROGRESS...) */
int ape_socket_errno(void);

/* writev() on a socket, with WSASend(). Sets errno (EAGAIN...) on failure */
ssize_t ape_writev(int fd, const struct iovec *iov, int iovcnt);

/* Random bytes from the system. Returns 0 on success */
int ape_random_bytes(void *buf, size_t len);

/* WSAStartup(), once per process */
void ape_winsock_init(void);

/* The one of glibc and BSD : *strp is allocated, freed with free() */
int vasprintf(char **strp, const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif

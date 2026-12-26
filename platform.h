/*
 * platform.h  -  Operating-system abstraction layer
 * 
 * TECHNIQUE 1: CROSS-PLATFORM PREPROCESSOR ABSTRACTION
 *
 * Windows (Winsock2) and Linux (BSD sockets) share almost the same socket API,
 * but a few types, function names and error codes differ.  Every difference is
 * hidden in this one header with #ifdef _WIN32.  All the other source files
 * are identical on both systems and contain no #ifdef at all.
 */
#ifndef PLATFORM_H
#define PLATFORM_H

#ifdef _WIN32
    /*  Windows  */
    #ifndef _WIN32_WINNT
        #define _WIN32_WINNT 0x0601            /* Windows 7 or newer: getaddrinfo() exists */
    #endif
    #ifdef _MSC_VER
        #define _CRT_SECURE_NO_WARNINGS        /* Visual Studio: allow fopen(), strtok() ... */
        #pragma comment(lib, "ws2_32.lib")     /* Visual Studio: link Winsock automatically */
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <direct.h>                        /* _mkdir() */

    typedef SOCKET socket_handle_t;            /* 64-bit handle on 64-bit Windows */
    #define INVALID_SOCKET_HANDLE  INVALID_SOCKET
    #define SEND_FLAGS             0
    #ifdef _WIN64
        #define PLATFORM_NAME      "Windows 64-bit"
    #else
        #define PLATFORM_NAME      "Windows 32-bit"
    #endif
#else
    /*  Linux  */
    #ifndef _DEFAULT_SOURCE
        #define _DEFAULT_SOURCE
    #endif
    #ifndef _POSIX_C_SOURCE
        #define _POSIX_C_SOURCE 200809L
    #endif
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <sys/stat.h>
    #include <sys/time.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>

    typedef int socket_handle_t;               /* a plain file descriptor */
    #define INVALID_SOCKET_HANDLE  (-1)
    #define SEND_FLAGS             MSG_NOSIGNAL   /* no SIGPIPE if the other side vanished */
    #define PLATFORM_NAME          "Linux"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*  Start-up / shut-down of the network library */
static inline int socket_startup(void)         /* returns 0 on success */
{
#ifdef _WIN32
    WSADATA wsa_data;
    return WSAStartup(MAKEWORD(2, 2), &wsa_data);
#else
    return 0;                                  /* Linux needs no start-up */
#endif
}

static inline void socket_cleanup(void)
{
#ifdef _WIN32
    WSACleanup();
#endif
}

static inline void close_socket(socket_handle_t sock)
{
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

/*  Error codes */
static inline int last_socket_error(void)
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

/* The call was interrupted before it did anything: simply try again. */
static inline int error_is_interrupted(int code)
{
#ifdef _WIN32
    return code == WSAEINTR;
#else
    return code == EINTR;
#endif
}

/* A non-blocking send()/recv() reports "nothing possible right now, try later" with this code. */
static inline int error_is_would_block(int code)
{
#ifdef _WIN32
    return code == WSAEWOULDBLOCK;
#else
    return code == EAGAIN || code == EWOULDBLOCK;
#endif
}

/* A non-blocking connect() reports "still working on it" with this code. */
static inline int error_is_connect_in_progress(int code)
{
#ifdef _WIN32
    return code == WSAEWOULDBLOCK;
#else
    return code == EINPROGRESS || code == EINTR;
#endif
}

/* Human readable text for an error code. */
static inline const char *socket_error_message(int code)
{
#ifdef _WIN32
    static char message[256];
    DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                  NULL, (DWORD)code, 0, message, sizeof message, NULL);
    while (length > 0 && (message[length - 1] == '\r' || message[length - 1] == '\n' ||
                          message[length - 1] == ' '))
        message[--length] = '\0';
    if (length == 0) snprintf(message, sizeof message, "error code %d", code);
    return message;
#else
    return strerror(code);
#endif
}

/*  Socket options */
static inline void set_socket_blocking(socket_handle_t sock, int blocking)
{
#ifdef _WIN32
    u_long non_blocking_mode = blocking ? 0 : 1;
    ioctlsocket(sock, FIONBIO, &non_blocking_mode);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) return;
    fcntl(sock, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
#endif
}

/* recv()/send() give up (with an error) instead of waiting forever. */
static inline void set_socket_timeouts(socket_handle_t sock, int seconds)
{
#ifdef _WIN32
    DWORD milliseconds = (DWORD)seconds * 1000;            /* Windows wants milliseconds */
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&milliseconds, sizeof milliseconds);
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&milliseconds, sizeof milliseconds);
#else
    struct timeval timeout;                                /* Linux wants a struct timeval */
    timeout.tv_sec = seconds;
    timeout.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
#endif
}

/*  Small operating-system services */
static inline void sleep_seconds(unsigned int seconds)
{
#ifdef _WIN32
    Sleep(seconds * 1000);
#else
    sleep(seconds);
#endif
}

/* Returns non-zero if the folder already exists - callers may ignore that. */
static inline int make_directory(const char *path)
{
#ifdef _WIN32
    return _mkdir(path);
#else
    return mkdir(path, 0755);
#endif
}

#endif /* PLATFORM_H */
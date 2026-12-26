/*
 * common.c  -  Network helpers shared by the server and the clients
 *
 * Techniques shown here
 *   - address resolution with getaddrinfo()          (create_listening_socket, connect_to_server)
 *   - select() used for a connect() time-out         (connect_with_timeout)
 *   - socket error recovery: next-address fallback, EINTR retry, time-outs
 *   - byte streaming: send_all() handles partial sends
 *   - TCP stream boundary parsing: SocketReader
 */
#include "platform.h"
#include "common.h"

#include <ctype.h>
#include <stdarg.h>

/*  SERVER SIDE: create a socket that listens for incoming connections */
socket_handle_t create_listening_socket(const char *port)
{
    struct addrinfo hints, *address_list = NULL, *address;
    socket_handle_t listener = INVALID_SOCKET_HANDLE;

    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_INET;         /* IPv4 only: keeps the demonstration simple    */
    hints.ai_socktype = SOCK_STREAM;     /* TCP                                          */
    hints.ai_flags    = AI_PASSIVE;      /* "listen on every network card of this PC"    */

    int status = getaddrinfo(NULL, port, &hints, &address_list);
    if (status != 0) {
        fprintf(stderr, "getaddrinfo(port %s) failed: %s\n", port, gai_strerror(status));
        return INVALID_SOCKET_HANDLE;
    }

    /* getaddrinfo() returns a LIST of possible addresses: use the first one that works. */
    for (address = address_list; address != NULL; address = address->ai_next) {
        listener = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (listener == INVALID_SOCKET_HANDLE) continue;

#ifndef _WIN32
        int yes = 1;       /* allow quick restarts of the server (Linux only; on Windows this   */
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);   /* means "steal") */
#endif
        if (bind(listener, address->ai_addr, (socklen_t)address->ai_addrlen) == 0 &&
            listen(listener, 16) == 0)
            break;                                    /* success */

        close_socket(listener);
        listener = INVALID_SOCKET_HANDLE;
    }
    freeaddrinfo(address_list);

    if (listener == INVALID_SOCKET_HANDLE)
        fprintf(stderr, "Cannot listen on port %s: %s\n", port, socket_error_message(last_socket_error()));
    return listener;
}

/*  CLIENT SIDE: connect to a server */

/*
 * A plain connect() can block for minutes when the server is switched off or
 * a firewall silently drops our packets.  So we switch the socket to
 * non-blocking mode, start the connection, and let select() wait at most
 * CONNECT_TIMEOUT_SECONDS for the result.
 */
static int connect_with_timeout(socket_handle_t sock, const struct sockaddr *address, socklen_t address_length)
{
    set_socket_blocking(sock, 0);

    if (connect(sock, address, address_length) != 0) {
        if (!error_is_connect_in_progress(last_socket_error()))
            return -1;                                /* refused immediately */

        fd_set writable, failed;
        FD_ZERO(&writable);  FD_SET(sock, &writable); /* Linux: success shows up as "writable"   */
        FD_ZERO(&failed);    FD_SET(sock, &failed);   /* Windows: failure shows up here          */

        struct timeval timeout;
        timeout.tv_sec  = CONNECT_TIMEOUT_SECONDS;
        timeout.tv_usec = 0;
        if (select((int)sock + 1, NULL, &writable, &failed, &timeout) <= 0)
            return -1;                                /* timed out (or select() failed)          */

        int       socket_error = 0;
        socklen_t length = sizeof socket_error;
        getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&socket_error, &length);
        if (socket_error != 0)
            return -1;                                /* the connection attempt failed           */
    }

    set_socket_blocking(sock, 1);                     /* back to normal blocking mode            */
    return 0;
}

socket_handle_t connect_to_server(const char *host, const char *port)
{
    struct addrinfo hints, *address_list = NULL, *address;
    socket_handle_t sock = INVALID_SOCKET_HANDLE;

    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_UNSPEC;       /* IPv4 or IPv6, whatever the name resolves to */
    hints.ai_socktype = SOCK_STREAM;     /* TCP                                         */

    int status = getaddrinfo(host, port, &hints, &address_list);
    if (status != 0) {
        fprintf(stderr, "Cannot resolve \"%s\": %s\n", host, gai_strerror(status));
        return INVALID_SOCKET_HANDLE;
    }

    /* Error recovery: if one address does not answer, try the next one in the list
     * (for example "localhost" may give ::1 first and 127.0.0.1 second).            */
    for (address = address_list; address != NULL; address = address->ai_next) {
        sock = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (sock == INVALID_SOCKET_HANDLE) continue;

        if (connect_with_timeout(sock, address->ai_addr, (socklen_t)address->ai_addrlen) == 0)
            break;                                    /* connected */

        close_socket(sock);
        sock = INVALID_SOCKET_HANDLE;
    }
    freeaddrinfo(address_list);

    if (sock != INVALID_SOCKET_HANDLE)
        set_socket_timeouts(sock, NETWORK_TIMEOUT_SECONDS);   /* never wait forever later on */
    return sock;
}

/*  BYTE STREAMING */

/*
 * send() may accept FEWER bytes than we offered (the network buffer can be
 * full).  send_all() keeps calling send() until every byte has gone out.
 * Returns 0 on success, -1 on error.
 */
int send_all(socket_handle_t sock, const void *data, size_t length)
{
    const char *cursor    = (const char *)data;
    size_t      remaining = length;

    while (remaining > 0) {
        int slice = remaining > 65536 ? 65536 : (int)remaining;
        int sent  = (int)send(sock, cursor, slice, SEND_FLAGS);

        if (sent < 0) {
            if (error_is_interrupted(last_socket_error()))
                continue;                             /* error recovery: a signal interrupted us */
            return -1;                                /* real error or time-out                  */
        }
        if (sent == 0) return -1;
        cursor    += sent;
        remaining -= (size_t)sent;
    }
    return 0;
}

/* printf-style helper: sends one text line and adds the CR LF that SMTP requires. */
int send_text_line(socket_handle_t sock, const char *format, ...)
{
    char    line[1100];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof line - 2, format, arguments);
    va_end(arguments);
    line[sizeof line - 3] = '\0';          /* some old Windows runtimes do not terminate on overflow */

    size_t length = strlen(line);
    line[length++] = '\r';
    line[length++] = '\n';
    return send_all(sock, line, length);
}

/*  TCP STREAM BOUNDARY PARSING */
void reader_init(SocketReader *reader, socket_handle_t sock)
{
    reader->sock  = sock;
    reader->start = 0;
    reader->end   = 0;
}

/* recv() that quietly retries when a signal interrupted it. */
static int receive_some(socket_handle_t sock, void *destination, size_t capacity)
{
    for (;;) {
        int received = (int)recv(sock, (char *)destination, (int)capacity, 0);
        if (received >= 0) return received;
        if (!error_is_interrupted(last_socket_error())) return -1;
    }
}

/*
 * Cut ONE line out of the byte stream.
 *   - If a complete line is already in the buffer, hand it out.
 *   - Otherwise keep the unfinished part, receive more bytes, and look again.
 * The line is returned without its CR LF.  Result: line length, or -1 when
 * the connection closed / timed out / the line is longer than the buffer.
 */
int reader_read_line(SocketReader *reader, char *line, size_t line_size)
{
    for (;;) {
        size_t unread  = reader->end - reader->start;
        char  *newline = (char *)memchr(reader->buffer + reader->start, '\n', unread);

        if (newline != NULL) {                                    /* a complete line is there */
            size_t length      = (size_t)(newline - (reader->buffer + reader->start));
            size_t copy_length = length;
            if (copy_length > 0 && reader->buffer[reader->start + copy_length - 1] == '\r')
                copy_length--;                                    /* drop the CR before the LF */
            if (copy_length > line_size - 1) copy_length = line_size - 1;
            memcpy(line, reader->buffer + reader->start, copy_length);
            line[copy_length] = '\0';
            reader->start += length + 1;                          /* consume the line and its LF */
            return (int)copy_length;
        }

        /* No complete line yet: move the unfinished bytes to the front and receive more. */
        if (reader->start > 0) {
            memmove(reader->buffer, reader->buffer + reader->start, unread);
            reader->start = 0;
            reader->end   = unread;
        }
        if (reader->end == READER_BUFFER_SIZE)
            return -1;                                            /* protocol error: line too long */

        int received = receive_some(reader->sock, reader->buffer + reader->end,
                                    READER_BUFFER_SIZE - reader->end);
        if (received <= 0) return -1;                             /* 0 = closed, <0 = error/time-out */
        reader->end += (size_t)received;
    }
}

/*
 * Hand out raw bytes (a message that was announced as "N octets").
 * Bytes that already sit in the buffer - because they arrived together with
 * the previous line - are used first; only then do we ask the socket.
 */
int reader_read_bytes(SocketReader *reader, void *destination, size_t max_count)
{
    size_t unread = reader->end - reader->start;
    if (unread > 0) {
        size_t count = unread < max_count ? unread : max_count;
        memcpy(destination, reader->buffer + reader->start, count);
        reader->start += count;
        return (int)count;
    }
    return receive_some(reader->sock, destination, max_count);
}

/*  Small text helpers */
int ascii_equals_ignore_case(const char *first, const char *second)
{
    while (*first != '\0' && *second != '\0') {
        if (tolower((unsigned char)*first) != tolower((unsigned char)*second)) return 0;
        first++;
        second++;
    }
    return *first == *second;
}

int ascii_starts_with_ignore_case(const char *text, const char *prefix)
{
    while (*prefix != '\0') {
        if (*text == '\0' || tolower((unsigned char)*text) != tolower((unsigned char)*prefix)) return 0;
        text++;
        prefix++;
    }
    return 1;
}

void trim_in_place(char *text)
{
    size_t length = strlen(text);
    while (length > 0 && isspace((unsigned char)text[length - 1])) text[--length] = '\0';

    size_t leading = 0;
    while (isspace((unsigned char)text[leading])) leading++;
    if (leading > 0) memmove(text, text + leading, length - leading + 1);
}

void copy_truncated(char *destination, size_t size, const char *source)
{
    size_t length = strlen(source);
    if (length >= size) length = size - 1;
    memcpy(destination, source, length);
    destination[length] = '\0';
}

void format_mail_date(char *buffer, size_t size)
{
    time_t now = time(NULL);
    strftime(buffer, size, "%a, %d %b %Y %H:%M:%S +0000", gmtime(&now));
}
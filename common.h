/*
 * common.h  -  Network helpers shared by the server and the clients
 */
#ifndef MAIL_COMMON_H
#define MAIL_COMMON_H

#include "platform.h"

/* Ssettings that the server and the clients must agree on */
#define MAIL_DOMAIN             "network.programming"   /* addresses look like ali@mail.com        */
#define DEFAULT_SMTP_PORT       "2525"         /* receives mail  (real SMTP uses 25, needs root) */
#define DEFAULT_RETRIEVAL_PORT  "2110"         /* sends mail to the owner (POP3-style service)   */
#define MAX_MESSAGE_BYTES       (25L * 1024L * 1024L)   /* biggest e-mail the server accepts    */

#define CONNECT_TIMEOUT_SECONDS 5              /* give up connecting after this long           */
#define NETWORK_TIMEOUT_SECONDS 30             /* give up waiting for the other side           */
#define READER_BUFFER_SIZE      8192

/* address resolution with getaddrinfo() */
socket_handle_t create_listening_socket(const char *port);                 /* used by the server  */
socket_handle_t connect_to_server(const char *host, const char *port);     /* used by the clients */

/* byte streaming */
int send_all(socket_handle_t sock, const void *data, size_t length);
int send_text_line(socket_handle_t sock, const char *format, ...);

/* TCP stream boundary parsing (used by the clients)
 * TCP is a stream of bytes, not a stream of messages: one recv() may return
 * half a line, or three lines and the start of a fourth.  SocketReader keeps
 * the bytes that were received but not used yet, so lines and raw blocks can
 * be cut out of the stream exactly at their boundaries.                      */
typedef struct {
    socket_handle_t sock;
    char            buffer[READER_BUFFER_SIZE];
    size_t          start;      /* first byte that has not been handed out yet */
    size_t          end;        /* one past the last byte that was received    */
} SocketReader;

void reader_init(SocketReader *reader, socket_handle_t sock);
int  reader_read_line(SocketReader *reader, char *line, size_t line_size);       /* length, or -1 */
int  reader_read_bytes(SocketReader *reader, void *destination, size_t max_count); /* count, 0 = closed, -1 = error */

/* small text helpers */
int  ascii_equals_ignore_case(const char *first, const char *second);
int  ascii_starts_with_ignore_case(const char *text, const char *prefix);
void trim_in_place(char *text);
void copy_truncated(char *destination, size_t size, const char *source);   /* copy, cutting off what does not fit */
void format_mail_date(char *buffer, size_t size);   /* "Wed, 23 Dec 2026 10:00:00 +0000" */

#endif /* COMMON_H */
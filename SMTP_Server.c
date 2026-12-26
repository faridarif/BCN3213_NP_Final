/*
 * SMTP_Server.c  -  SMTP receiving service + mailbox download service
 * Platform: Ubuntu / Linux
 *
 * Compile:  gcc -Wall -Wextra -o Server SMTP_Server.c common.c
 * Run:    ./mail_server [smtp_port] [retrieval_port]        (defaults: 2525 and 2110)
 *
 * ONE single-threaded process offers TWO TCP services at the same time:
 *
 *   SMTP service        (port 2525)  clients SEND mail here
 *   POP2-style service  (port 2110)  clients DOWNLOAD their mail here
 *
 * Mail is stored on disk:    mailboxes/<user>/<time>_<number>.eml
 * Accounts live in:          users.txt   ("name:password" per line; created on first run)
 *
 * Techniques shown in this file
 *   - select() I/O multiplexing           main(): one loop serves every client, the READ set
 *                                         watches clients that talk, the WRITE set feeds clients
 *                                         that are downloading a big message (continue_download)
 *   - TCP stream boundary parsing         process_input_buffer(): bytes -> lines,
 *                                         "<CRLF>.<CRLF>" end marker + dot-unstuffing
 *   - file chunk buffering                deliver_to_mailbox(), continue_download()
 *   - socket error recovery               EINTR handling, idle time-outs, send time-out,
 *                                         clean-up of half-received mail
 *   - address resolution (getaddrinfo)    create_listening_socket(), getnameinfo()
 */
#include "platform.h"
#include "common.h"

#include <ctype.h>
#include <dirent.h>
#include <signal.h>
#include <stdarg.h>

#define MAX_CONNECTIONS        64
#define MAX_RECIPIENTS         10
#define MAX_USERS              20
#define MAX_MAILBOX_MESSAGES   100
#define USER_NAME_SIZE         32
#define INPUT_BUFFER_SIZE      4096          /* bytes received but not processed yet, per client */
#define FILE_CHUNK_SIZE        8192          /* size of one block when copying / sending files   */
#ifndef IDLE_TIMEOUT_SECONDS
#define IDLE_TIMEOUT_SECONDS   120           /* silent clients are disconnected (change with -D...)   */
#endif
#define SEND_TIMEOUT_SECONDS   10            /* a client that stops reading cannot freeze us     */

#define USERS_FILE   "users.txt"
#define MAILBOX_DIR  "mailboxes"
#define SPOOL_DIR    "spool"                 /* mail that is still being received               */

/*  Data structures */
typedef struct {
    char name[USER_NAME_SIZE];
    char password[USER_NAME_SIZE];
} UserAccount;

typedef enum { SERVICE_SMTP, SERVICE_RETRIEVAL } ServiceType;

typedef enum {
    STATE_SMTP_NEED_HELLO,          /* waiting for HELO / EHLO                          */
    STATE_SMTP_NEED_SENDER,         /* waiting for MAIL FROM                            */
    STATE_SMTP_NEED_RECIPIENTS,     /* waiting for RCPT TO (one or more) or DATA        */
    STATE_SMTP_RECEIVING_DATA,      /* every line now belongs to the email itself      */
    STATE_RETRIEVAL_NEED_USER,
    STATE_RETRIEVAL_NEED_PASSWORD,
    STATE_RETRIEVAL_LOGGED_IN
} SessionState;

typedef struct {
    char file_name[64];
    char sender[64];
    char subject[96];
    long size_bytes;
    int  marked_for_deletion;
} MailboxEntry;

/* Everything the server remembers about ONE connected client. */
typedef struct {
    socket_handle_t sock;                         /* INVALID_SOCKET_HANDLE = free slot        */
    ServiceType     service;
    SessionState    state;
    time_t          last_activity;
    char            peer_address[64];

    char   input_buffer[INPUT_BUFFER_SIZE];       /* received bytes that are not a full line yet */
    size_t input_length;

    /* SMTP: the mail transaction that is in progress */
    char   client_name[128];
    char   sender[256];
    char   recipients[MAX_RECIPIENTS][USER_NAME_SIZE];
    int    recipient_count;
    FILE  *spool_file;                            /* the incoming email is written here      */
    char   spool_path[128];
    long   spool_bytes;
    int    data_error_code;                       /* 0 = fine, else the SMTP code to answer   */

    /* POP3-Style: the logged-in user's mailbox */
    char         user_name[USER_NAME_SIZE];
    MailboxEntry mailbox[MAX_MAILBOX_MESSAGES];
    int          mailbox_count;

    /* POP3-Style: the message that is being sent right now (RETR) */
    FILE  *download_file;                         /* NULL = no download in progress           */
    long   download_remaining;                    /* bytes of the message not yet sent        */
    char   download_chunk[FILE_CHUNK_SIZE];       /* the block that is being sent             */
    size_t download_chunk_length;
    size_t download_chunk_sent;
} Connection;

static Connection                 connections[MAX_CONNECTIONS];
static UserAccount                users[MAX_USERS];
static int                        user_count = 0;
static unsigned long              message_counter = 0;
static volatile sig_atomic_t      keep_running = 1;


/*  Logging */
static void log_event(const char *format, ...)
{
    char   stamp[16];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%H:%M:%S", localtime(&now));

    printf("[%s] ", stamp);
    va_list arguments;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
    fflush(stdout);
}


/*  User accounts */

/* User names become folder names, so only harmless characters are allowed ("../" is impossible). */
static int is_safe_mailbox_name(const char *name)
{
    size_t length = strlen(name);
    if (length == 0 || length >= USER_NAME_SIZE) return 0;

    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-') return 0;
    }
    return 1;
}

static void load_users(void)
{
    FILE *file = fopen(USERS_FILE, "r");

    if (file == NULL) {                                   /* first start: create demo accounts */
        file = fopen(USERS_FILE, "w");
        if (file != NULL) {
            fputs("farid:ca24046\narif:umpsa\n", file);
            fclose(file);
            log_event("Created %s with two demo accounts", USERS_FILE);
        }
        file = fopen(USERS_FILE, "r");
    }
    if (file == NULL) {
        fprintf(stderr, "Cannot open %s\n", USERS_FILE);
        exit(1);
    }

    char line[128];
    while (fgets(line, sizeof line, file) != NULL && user_count < MAX_USERS) {
        trim_in_place(line);
        char *colon = strchr(line, ':');
        if (line[0] == '#' || colon == NULL) continue;

        *colon = '\0';                                    /* split into name and password */
        if (!is_safe_mailbox_name(line)) {
            log_event("Ignoring account \"%s\" in %s (use letters, digits, - and _ only)", line, USERS_FILE);
            continue;
        }
        copy_truncated(users[user_count].name,     sizeof users[user_count].name,     line);
        copy_truncated(users[user_count].password, sizeof users[user_count].password, colon + 1);
        user_count++;
    }
    fclose(file);
}

static const UserAccount *find_user(const char *name)
{
    for (int i = 0; i < user_count; i++)
        if (ascii_equals_ignore_case(users[i].name, name)) return &users[i];
    return NULL;
}

/*  Sending answers / closing connections */
static void reset_mail_transaction(Connection *c);

static void close_connection(Connection *c, const char *reason)
{
    if (c->sock == INVALID_SOCKET_HANDLE) return;

    log_event("Closing connection from %s (%s)", c->peer_address, reason);
    reset_mail_transaction(c);                  /* deletes a half-received email, if any */
    if (c->download_file != NULL) {             /* a download was still running */
        fclose(c->download_file);
        c->download_file = NULL;
    }
    close_socket(c->sock);
    c->sock = INVALID_SOCKET_HANDLE;
}

/* printf-style: send one answer line.  If the client cannot be reached we drop it. */
static void reply(Connection *c, const char *format, ...)
{
    if (c->sock == INVALID_SOCKET_HANDLE) return;

    char    text[600];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof text, format, arguments);
    va_end(arguments);
    text[sizeof text - 1] = '\0';

    if (send_text_line(c->sock, "%s", text) != 0)
        close_connection(c, "could not send an answer");
}


/*  SMTP service */

/* Forget the current mail transaction (and delete the half-written spool file). */
static void reset_mail_transaction(Connection *c)
{
    if (c->spool_file != NULL) {
        fclose(c->spool_file);
        c->spool_file = NULL;
        remove(c->spool_path);
    }
    c->sender[0]        = '\0';
    c->recipient_count  = 0;
    c->spool_bytes      = 0;
    c->data_error_code  = 0;
}

static int extract_address(const char *arguments, char *address, size_t size)
{
    const char *colon = strchr(arguments, ':');
    if (colon == NULL) return 0;

    const char *start = colon + 1;
    while (*start == ' ') start++;

    const char *end;
    if (*start == '<') {
        start++;
        end = strchr(start, '>');
        if (end == NULL) return 0;
    } else {
        end = start + strcspn(start, " ");
    }

    size_t length = (size_t)(end - start);
    if (length >= size) return 0;
    memcpy(address, start, length);
    address[length] = '\0';
    return 1;
}

/*
 * Copy the finished e-mail from the spool folder into one user's mailbox.
 * FILE CHUNK BUFFERING: the file is copied block by block, so even a 20 MB
 * attachment needs only an 8 KB buffer.  The copy gets the name "*.part" and is
 * renamed when complete, so a user who logs in right now never sees half a mail.
 */
static int deliver_to_mailbox(const char *source_path, const char *user_name)
{
    char directory[128], final_path[256], temp_path[272];

    snprintf(directory, sizeof directory, "%s/%s", MAILBOX_DIR, user_name);
    make_directory(directory);

    snprintf(final_path, sizeof final_path, "%s/%010ld_%06lu.eml", directory, (long)time(NULL), ++message_counter);
    snprintf(temp_path,  sizeof temp_path,  "%s.part", final_path);

    FILE *source = fopen(source_path, "rb");
    FILE *target = fopen(temp_path, "wb");
    int   ok = (source != NULL && target != NULL);

    char chunk[FILE_CHUNK_SIZE];
    while (ok) {
        size_t bytes_read = fread(chunk, 1, sizeof chunk, source);
        if (bytes_read == 0) {
            if (ferror(source)) ok = 0;
            break;                                           /* end of file */
        }
        if (fwrite(chunk, 1, bytes_read, target) != bytes_read) ok = 0;   /* e.g. disk full */
    }

    if (source != NULL) fclose(source);
    if (target != NULL && fclose(target) != 0) ok = 0;
    if (ok) ok = (rename(temp_path, final_path) == 0);
    if (!ok) remove(temp_path);
    return ok;
}

/* The lone "." line has arrived: the email is complete. */
static void finish_message(Connection *c)
{
    int error_code = c->data_error_code;
    int delivered  = 0;

    if (c->spool_file != NULL) {
        if (fclose(c->spool_file) != 0 && error_code == 0) error_code = 452;
        c->spool_file = NULL;
    }
    if (error_code == 0) {
        for (int i = 0; i < c->recipient_count; i++)
            if (deliver_to_mailbox(c->spool_path, c->recipients[i])) delivered++;
        if (delivered < c->recipient_count) error_code = 452;
    }
    remove(c->spool_path);

    if (error_code == 0) {
        log_event("Mail from <%s> stored for %d recipient(s), %ld bytes", c->sender, c->recipient_count, c->spool_bytes);
        reply(c, "250 OK message accepted for %d recipient(s)", c->recipient_count);
    } else if (error_code == 552) {
        log_event("Rejected a message from <%s>: too large", c->sender);
        reply(c, "552 Message too large");
    } else {
        log_event("Storage error while handling a message from <%s>", c->sender);
        reply(c, "452 Storage error, please try again later");
    }

    reset_mail_transaction(c);
    c->state = STATE_SMTP_NEED_SENDER;
}

/* One line of the email itself (the client is in the DATA phase). */
static void handle_data_line(Connection *c, const char *line, size_t length)
{
    if (length == 1 && line[0] == '.') {       /* a line with only a dot ends the e-mail */
        finish_message(c);
        return;
    }
    if (c->data_error_code != 0) return;       /* already failed: swallow the rest of the e-mail */

    /* DOT-UNSTUFFING.  The sender doubled every leading dot so that a text line
     * containing only "." could not be mistaken for the end marker.  Undo that.  */
    if (length > 1 && line[0] == '.') {
        line++;
        length--;
    }

    if (fwrite(line, 1, length, c->spool_file) != length || fwrite("\r\n", 1, 2, c->spool_file) != 2) {
        c->data_error_code = 452;              /* disk full or similar */
        return;
    }
    c->spool_bytes += (long)length + 2;
    if (c->spool_bytes > MAX_MESSAGE_BYTES) c->data_error_code = 552;
}

static void start_data_transfer(Connection *c)
{
    snprintf(c->spool_path, sizeof c->spool_path, "%s/incoming_%lu.tmp", SPOOL_DIR, ++message_counter);
    c->spool_file = fopen(c->spool_path, "wb");
    if (c->spool_file == NULL) {
        reply(c, "451 Cannot create a temporary file");
        return;
    }

    /* "Received:" is the trace header every SMTP server must add. */
    char date[64];
    format_mail_date(date, sizeof date);
    fprintf(c->spool_file, "Received: from %.100s ([%s]) by %s with ESMTP; %s\r\n",
            c->client_name, c->peer_address, MAIL_DOMAIN, date);

    c->spool_bytes     = 0;
    c->data_error_code = 0;
    c->state           = STATE_SMTP_RECEIVING_DATA;
    reply(c, "354 Start mail input; end with <CRLF>.<CRLF>");
}

static void handle_rcpt_command(Connection *c, const char *arguments)
{
    char address[256];
    if (!ascii_starts_with_ignore_case(arguments, "TO:") || !extract_address(arguments, address, sizeof address)) {
        reply(c, "501 Syntax: RCPT TO:<address>");
        return;
    }

    char *at_sign = strchr(address, '@');
    if (at_sign != NULL) {
        *at_sign = '\0';                                     /* split into name and domain */
        if (!ascii_equals_ignore_case(at_sign + 1, MAIL_DOMAIN)) {
            reply(c, "550 Relaying denied: this server only delivers mail for %s", MAIL_DOMAIN);
            return;
        }
    }

    const UserAccount *user = find_user(address);
    if (user == NULL) {
        reply(c, "550 No such user here");
        return;
    }
    for (int i = 0; i < c->recipient_count; i++)
        if (strcmp(c->recipients[i], user->name) == 0) {     /* listed twice: deliver only once */
            reply(c, "250 OK");
            return;
        }
    if (c->recipient_count >= MAX_RECIPIENTS) {
        reply(c, "452 Too many recipients");
        return;
    }

    snprintf(c->recipients[c->recipient_count++], USER_NAME_SIZE, "%s", user->name);
    reply(c, "250 OK");
}

static void handle_smtp_command(Connection *c, const char *command, const char *arguments)
{
    if (strcmp(command, "HELO") == 0 || strcmp(command, "EHLO") == 0) {
        snprintf(c->client_name, sizeof c->client_name, "%s", arguments[0] != '\0' ? arguments : "unknown");
        reset_mail_transaction(c);
        c->state = STATE_SMTP_NEED_SENDER;
        reply(c, "250 %s Hello %s", MAIL_DOMAIN, c->client_name);
    }
    else if (strcmp(command, "MAIL") == 0) {
        if (c->state == STATE_SMTP_NEED_HELLO)
            reply(c, "503 Say HELO or EHLO first");
        else if (c->state != STATE_SMTP_NEED_SENDER)
            reply(c, "503 Bad sequence of commands");
        else if (!ascii_starts_with_ignore_case(arguments, "FROM:") ||
                 !extract_address(arguments, c->sender, sizeof c->sender))
            reply(c, "501 Syntax: MAIL FROM:<address>");
        else {
            c->state = STATE_SMTP_NEED_RECIPIENTS;
            reply(c, "250 OK");
        }
    }
    else if (strcmp(command, "RCPT") == 0) {
        if (c->state != STATE_SMTP_NEED_RECIPIENTS)
            reply(c, "503 Need MAIL FROM first");
        else
            handle_rcpt_command(c, arguments);
    }
    else if (strcmp(command, "DATA") == 0) {
        if (c->state != STATE_SMTP_NEED_RECIPIENTS || c->recipient_count == 0)
            reply(c, "503 Need MAIL FROM and RCPT TO first");
        else
            start_data_transfer(c);
    }
    else if (strcmp(command, "RSET") == 0) {
        reset_mail_transaction(c);
        if (c->state != STATE_SMTP_NEED_HELLO) c->state = STATE_SMTP_NEED_SENDER;
        reply(c, "250 OK");
    }
    else if (strcmp(command, "NOOP") == 0) {
        reply(c, "250 OK");
    }
    else if (strcmp(command, "QUIT") == 0) {
        reply(c, "221 %s closing connection", MAIL_DOMAIN);
        close_connection(c, "client sent QUIT");
    }
    else {
        reply(c, "500 Command not recognized");
    }
}


/*  Retrieval service (POP3-style): lets a user download the mail we stored    */

/* Header values come from other people: remove control characters before we show them. */
static void remove_control_characters(char *text)
{
    for (; *text != '\0'; text++)
        if ((unsigned char)*text < 32 || *text == 127) *text = '?';
}

/* Read the header block of a stored e-mail and remember From and Subject for the LIST answer. */
static void read_sender_and_subject(const char *path, MailboxEntry *entry)
{
    FILE *file = fopen(path, "rb");
    char  line[512];
    if (file == NULL) return;

    while (fgets(line, sizeof line, file) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '\0') break;                          /* blank line = end of the headers */

        if (ascii_starts_with_ignore_case(line, "From:")) {
            copy_truncated(entry->sender, sizeof entry->sender, line + 5);
            trim_in_place(entry->sender);
        } else if (ascii_starts_with_ignore_case(line, "Subject:")) {
            copy_truncated(entry->subject, sizeof entry->subject, line + 8);
            trim_in_place(entry->subject);
        }
    }
    fclose(file);
    remove_control_characters(entry->sender);
    remove_control_characters(entry->subject);
}

static int compare_mailbox_entries(const void *first, const void *second)
{
    /* file names start with the arrival time, so sorting by name = oldest first */
    return strcmp(((const MailboxEntry *)first)->file_name, ((const MailboxEntry *)second)->file_name);
}

/* Look into the user's folder and remember every *.eml file. */
static void load_mailbox(Connection *c)
{
    char directory[128];
    snprintf(directory, sizeof directory, "%s/%s", MAILBOX_DIR, c->user_name);
    c->mailbox_count = 0;

    DIR *folder = opendir(directory);
    if (folder == NULL) return;                              /* no mail yet */

    struct dirent *item;
    while ((item = readdir(folder)) != NULL && c->mailbox_count < MAX_MAILBOX_MESSAGES) {
        size_t name_length = strlen(item->d_name);
        if (name_length < 5 || name_length >= sizeof c->mailbox[0].file_name) continue;
        if (strcmp(item->d_name + name_length - 4, ".eml") != 0) continue;   /* skips *.part files */

        char path[400];                                      /* directory (127) + "/" + file name (255) */
        snprintf(path, sizeof path, "%s/%s", directory, item->d_name);
        struct stat info;
        if (stat(path, &info) != 0) continue;

        MailboxEntry *entry = &c->mailbox[c->mailbox_count];
        memset(entry, 0, sizeof *entry);
        copy_truncated(entry->file_name, sizeof entry->file_name, item->d_name);   /* length was checked above */
        snprintf(entry->sender,    sizeof entry->sender,    "%s", "(unknown)");
        snprintf(entry->subject,   sizeof entry->subject,   "%s", "(no subject)");
        entry->size_bytes = (long)info.st_size;
        read_sender_and_subject(path, entry);
        c->mailbox_count++;
    }
    closedir(folder);

    qsort(c->mailbox, (size_t)c->mailbox_count, sizeof c->mailbox[0], compare_mailbox_entries);
}

/* "3" -> the third message, or NULL if there is no such (undeleted) message. */
static MailboxEntry *find_message(Connection *c, const char *argument)
{
    int number = atoi(argument);
    if (number < 1 || number > c->mailbox_count) return NULL;

    MailboxEntry *entry = &c->mailbox[number - 1];
    return entry->marked_for_deletion ? NULL : entry;
}

static void handle_stat(Connection *c)
{
    int  count = 0;
    long total = 0;
    for (int i = 0; i < c->mailbox_count; i++)
        if (!c->mailbox[i].marked_for_deletion) {
            count++;
            total += c->mailbox[i].size_bytes;
        }
    reply(c, "+OK %d %ld", count, total);
}

/* Answer:  "+OK n messages"  then one line per message  "<number> <bytes> <from> | <subject>"  then "." */
static void handle_list(Connection *c)
{
    int count = 0;
    for (int i = 0; i < c->mailbox_count; i++)
        if (!c->mailbox[i].marked_for_deletion) count++;

    reply(c, "+OK %d messages", count);
    for (int i = 0; i < c->mailbox_count; i++) {
        const MailboxEntry *entry = &c->mailbox[i];
        if (!entry->marked_for_deletion)
            reply(c, "%d %ld %s | %s", i + 1, entry->size_bytes, entry->sender, entry->subject);
    }
    reply(c, ".");
}

/*
 * RETR n:  "+OK <size> octets"  followed by EXACTLY <size> raw bytes.
 * (LENGTH-PREFIXED FRAMING: the receiver counts bytes instead of looking for an
 * end marker, so attachments need no special escaping.)
 *
 * This function only announces the message and opens the file.  The bytes are
 * sent by continue_download(), one block per select() round (see below).
 */
static void handle_retr(Connection *c, const char *argument)
{
    MailboxEntry *entry = find_message(c, argument);
    if (entry == NULL) {
        reply(c, "-ERR No such message");
        return;
    }

    char path[256];
    snprintf(path, sizeof path, "%s/%s/%s", MAILBOX_DIR, c->user_name, entry->file_name);
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        reply(c, "-ERR Message is no longer available");
        return;
    }

    reply(c, "+OK %ld octets", entry->size_bytes);
    if (c->sock == INVALID_SOCKET_HANDLE) {                  /* the client was already gone */
        fclose(file);
        return;
    }

    c->download_file         = file;
    c->download_remaining    = entry->size_bytes;
    c->download_chunk_length = 0;
    c->download_chunk_sent   = 0;
    c->last_activity         = time(NULL);
    log_event("%s is downloading %s (%ld bytes)", c->user_name, entry->file_name, entry->size_bytes);
}

/*
 * NON-BLOCKING FILE STREAMING.
 * A blocking send() of a 20 MB message would freeze the whole server until the
 * last byte is gone, and forever if the client stops reading.  Instead, main()
 * puts a downloading client into select()'s WRITE set.  Whenever select() says
 * "this socket can take more data", we send ONE block of at most 8 KB without
 * waiting (MSG_DONTWAIT) and return, so every other client is served in between.
 * FILE CHUNK BUFFERING: the file is read block by block, never as a whole.
 */
static void process_input_buffer(Connection *c);

static void continue_download(Connection *c)
{
    if (c->download_chunk_sent == c->download_chunk_length) {         /* block finished: read the next one */
        size_t wanted = (size_t)c->download_remaining < sizeof c->download_chunk
                            ? (size_t)c->download_remaining : sizeof c->download_chunk;
        c->download_chunk_length = fread(c->download_chunk, 1, wanted, c->download_file);
        c->download_chunk_sent   = 0;
        if (c->download_chunk_length == 0) {      /* we promised <size> bytes and cannot deliver them */
            close_connection(c, "could not read the message file");
            return;
        }
    }

    int sent = (int)send(c->sock, c->download_chunk + c->download_chunk_sent,
                         (int)(c->download_chunk_length - c->download_chunk_sent), SEND_FLAGS | MSG_DONTWAIT);
    if (sent < 0) {
        int error = last_socket_error();
        if (error_is_interrupted(error) || error_is_would_block(error))
            return;                               /* network buffer full: try again next round */
        close_connection(c, socket_error_message(error));
        return;
    }

    c->download_chunk_sent += (size_t)sent;
    c->download_remaining  -= sent;
    c->last_activity        = time(NULL);         /* progress was made: the client is alive */

    if (c->download_remaining == 0) {             /* whole message sent */
        fclose(c->download_file);
        c->download_file = NULL;
        log_event("%s finished a download", c->user_name);
        process_input_buffer(c);                  /* commands that arrived meanwhile can run now */
    }
}

/* Like POP3: DELE only marks a message, the files disappear when the client says QUIT. */
static void delete_marked_messages(Connection *c)
{
    for (int i = 0; i < c->mailbox_count; i++) {
        if (!c->mailbox[i].marked_for_deletion) continue;

        char path[256];
        snprintf(path, sizeof path, "%s/%s/%s", MAILBOX_DIR, c->user_name, c->mailbox[i].file_name);
        remove(path);
        log_event("%s deleted %s", c->user_name, c->mailbox[i].file_name);
    }
}

static void handle_retrieval_command(Connection *c, const char *command, const char *arguments)
{
    if (strcmp(command, "USER") == 0) {
        if (c->state != STATE_RETRIEVAL_NEED_USER) {
            reply(c, "-ERR USER is not allowed now");
            return;
        }
        snprintf(c->user_name, sizeof c->user_name, "%s", arguments);   /* only checked at PASS */
        c->state = STATE_RETRIEVAL_NEED_PASSWORD;
        reply(c, "+OK Send your password");
    }
    else if (strcmp(command, "PASS") == 0) {
        if (c->state != STATE_RETRIEVAL_NEED_PASSWORD) {
            reply(c, "-ERR Send USER first");
            return;
        }
        const UserAccount *user = find_user(c->user_name);
        if (user == NULL || strcmp(user->password, arguments) != 0) {
            log_event("Failed login from %s", c->peer_address);
            c->state = STATE_RETRIEVAL_NEED_USER;
            reply(c, "-ERR Invalid user name or password");
            return;
        }
        snprintf(c->user_name, sizeof c->user_name, "%s", user->name);   /* use the trusted spelling */
        load_mailbox(c);
        c->state = STATE_RETRIEVAL_LOGGED_IN;
        log_event("%s logged in from %s (%d message(s))", c->user_name, c->peer_address, c->mailbox_count);
        reply(c, "+OK Logged in, %d message(s) waiting", c->mailbox_count);
    }
    else if (strcmp(command, "QUIT") == 0) {
        if (c->state == STATE_RETRIEVAL_LOGGED_IN) delete_marked_messages(c);
        reply(c, "+OK Goodbye");
        close_connection(c, "client sent QUIT");
    }
    else if (strcmp(command, "NOOP") == 0) {
        reply(c, "+OK");
    }
    else if (c->state != STATE_RETRIEVAL_LOGGED_IN) {
        reply(c, "-ERR Log in first");
    }
    else if (strcmp(command, "STAT") == 0) {
        handle_stat(c);
    }
    else if (strcmp(command, "LIST") == 0) {
        handle_list(c);
    }
    else if (strcmp(command, "RETR") == 0) {
        handle_retr(c, arguments);
    }
    else if (strcmp(command, "DELE") == 0) {
        MailboxEntry *entry = find_message(c, arguments);
        if (entry == NULL) {
            reply(c, "-ERR No such message");
        } else {
            entry->marked_for_deletion = 1;
            reply(c, "+OK Message marked for deletion");
        }
    }
    else if (strcmp(command, "RSET") == 0) {
        for (int i = 0; i < c->mailbox_count; i++) c->mailbox[i].marked_for_deletion = 0;
        reply(c, "+OK");
    }
    else {
        reply(c, "-ERR Unknown command");
    }
}


/*  Turning received bytes into lines (TCP stream boundary parsing) */

/* "MAIL FROM:<x>"  ->  command "MAIL" (upper case) and arguments "FROM:<x>" */
static void split_command(const char *line, char *command, size_t command_size, const char **arguments)
{
    size_t length = 0;
    while (line[length] != '\0' && line[length] != ' ' && length + 1 < command_size) {
        command[length] = (char)toupper((unsigned char)line[length]);
        length++;
    }
    command[length] = '\0';

    const char *rest = line + length;
    while (*rest == ' ') rest++;
    *arguments = rest;
}

static void handle_line(Connection *c, const char *line, size_t length)
{
    if (c->state == STATE_SMTP_RECEIVING_DATA) {             /* inside an e-mail: not a command */
        handle_data_line(c, line, length);
        return;
    }

    char        command[16];
    const char *arguments;
    split_command(line, command, sizeof command, &arguments);

    if (c->service == SERVICE_SMTP)
        handle_smtp_command(c, command, arguments);
    else
        handle_retrieval_command(c, command, arguments);
}

/*
 * recv() returns whatever bytes happen to be available: half a line, one line,
 * or five lines and the start of a sixth.  So we
 *   1. look for line ends (LF, with an optional CR before it) in the buffer,
 *   2. handle every COMPLETE line,
 *   3. keep the unfinished rest at the start of the buffer for the next recv().
 * An email whose end marker "<CRLF>.<CRLF>" is split over two packets is
 * therefore recognised correctly.
 */
static void process_input_buffer(Connection *c)
{
    size_t line_start = 0;

    while (c->sock != INVALID_SOCKET_HANDLE && c->download_file == NULL) {   /* pause during a download */
        char *newline = (char *)memchr(c->input_buffer + line_start, '\n', c->input_length - line_start);
        if (newline == NULL) break;                          /* the rest is not a full line yet */

        size_t line_length = (size_t)(newline - (c->input_buffer + line_start));
        if (line_length > 0 && c->input_buffer[line_start + line_length - 1] == '\r')
            line_length--;                                   /* strip the CR of CR LF */
        c->input_buffer[line_start + line_length] = '\0';

        handle_line(c, c->input_buffer + line_start, line_length);
        line_start = (size_t)(newline - c->input_buffer) + 1;
    }
    if (c->sock == INVALID_SOCKET_HANDLE) return;            /* the client was disconnected meanwhile */

    c->input_length -= line_start;                           /* keep the unfinished line */
    memmove(c->input_buffer, c->input_buffer + line_start, c->input_length);

    if (c->download_file == NULL && c->input_length == INPUT_BUFFER_SIZE) {   /* a "line" that never ends: abuse */
        reply(c, c->service == SERVICE_SMTP ? "500 Line too long" : "-ERR Line too long");
        close_connection(c, "line too long");
    }
}

/* select() says this client has sent something: read it once and process it. */
static void handle_client_data(Connection *c)
{
    size_t room     = INPUT_BUFFER_SIZE - c->input_length;
    int    received = (int)recv(c->sock, c->input_buffer + c->input_length, (int)room, 0);

    if (received == 0) {
        close_connection(c, "client disconnected");
        return;
    }
    if (received < 0) {
        int error = last_socket_error();
        if (error_is_interrupted(error)) return;             /* error recovery: try again next round */
        close_connection(c, socket_error_message(error));
        return;
    }

    c->input_length += (size_t)received;
    c->last_activity = time(NULL);
    process_input_buffer(c);
}


/*  Accepting new clients, removing idle ones */
static void accept_new_connection(socket_handle_t listener, ServiceType service)
{
    struct sockaddr_storage peer;
    socklen_t               peer_length = sizeof peer;

    socket_handle_t client = accept(listener, (struct sockaddr *)&peer, &peer_length);
    if (client == INVALID_SOCKET_HANDLE) {
        log_event("accept() failed: %s", socket_error_message(last_socket_error()));
        return;
    }

    Connection *slot = NULL;                                 /* find a free slot */
    for (int i = 0; i < MAX_CONNECTIONS; i++)
        if (connections[i].sock == INVALID_SOCKET_HANDLE) {
            slot = &connections[i];
            break;
        }
    if (slot == NULL) {
        send_text_line(client, "%s", service == SERVICE_SMTP ? "421 Server busy, try again later" : "-ERR Server busy");
        close_socket(client);
        return;
    }

    memset(slot, 0, sizeof *slot);
    slot->sock          = client;
    slot->service       = service;
    slot->last_activity = time(NULL);
    set_socket_timeouts(client, SEND_TIMEOUT_SECONDS);

    /* Turn the binary peer address into text such as "192.168.1.20". */
    char host[64];
    if (getnameinfo((struct sockaddr *)&peer, peer_length, host, sizeof host, NULL, 0, NI_NUMERICHOST) != 0)
        snprintf(host, sizeof host, "unknown");
    snprintf(slot->peer_address, sizeof slot->peer_address, "%s", host);

    log_event("%s client connected from %s", service == SERVICE_SMTP ? "SMTP" : "Retrieval", slot->peer_address);

    if (service == SERVICE_SMTP) {
        slot->state = STATE_SMTP_NEED_HELLO;
        reply(slot, "220 %s ESMTP server ready", MAIL_DOMAIN);
    } else {
        slot->state = STATE_RETRIEVAL_NEED_USER;
        reply(slot, "+OK %s mailbox service ready", MAIL_DOMAIN);
    }
}

static void close_idle_connections(void)
{
    time_t now = time(NULL);
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        Connection *c = &connections[i];
        if (c->sock != INVALID_SOCKET_HANDLE && now - c->last_activity > IDLE_TIMEOUT_SECONDS) {
            /* One last polite word - but without waiting: this client may not be listening any more. */
            const char *goodbye = c->service == SERVICE_SMTP ? "421 Time-out, closing connection\r\n" : "-ERR Time-out\r\n";
            send(c->sock, goodbye, (int)strlen(goodbye), SEND_FLAGS | MSG_DONTWAIT);
            close_connection(c, "idle for too long");
        }
    }
}


/*  main(): the select() loop */
static void handle_stop_signal(int signal_number)
{
    (void)signal_number;
    keep_running = 0;                         /* Ctrl+C: leave the loop and shut down cleanly */
}

int main(int argc, char *argv[])
{
    const char *smtp_port      = argc > 1 ? argv[1] : DEFAULT_SMTP_PORT;
    const char *retrieval_port = argc > 2 ? argv[2] : DEFAULT_RETRIEVAL_PORT;

    signal(SIGINT,  handle_stop_signal);
    signal(SIGTERM, handle_stop_signal);
    signal(SIGPIPE, SIG_IGN);

    if (socket_startup() != 0) {
        fprintf(stderr, "Network start-up failed\n");
        return 1;
    }
    for (int i = 0; i < MAX_CONNECTIONS; i++) connections[i].sock = INVALID_SOCKET_HANDLE;

    make_directory(MAILBOX_DIR);
    make_directory(SPOOL_DIR);
    load_users();

    socket_handle_t smtp_listener      = create_listening_socket(smtp_port);
    socket_handle_t retrieval_listener = create_listening_socket(retrieval_port);
    if (smtp_listener == INVALID_SOCKET_HANDLE || retrieval_listener == INVALID_SOCKET_HANDLE) return 1;

    log_event("Mail server for @%s is running", MAIL_DOMAIN);
    log_event("  SMTP service (send mail)        : port %s", smtp_port);
    log_event("  Retrieval service (read mail)   : port %s", retrieval_port);
    log_event("  %d account(s) loaded from %s - press Ctrl+C to stop", user_count, USERS_FILE);

    while (keep_running) {
        /* 1. Tell select() which sockets we want to watch: both listeners and every client. */
        fd_set read_set, write_set;
        FD_ZERO(&read_set);
        FD_ZERO(&write_set);
        FD_SET(smtp_listener, &read_set);
        FD_SET(retrieval_listener, &read_set);
        int highest = smtp_listener > retrieval_listener ? smtp_listener : retrieval_listener;

        for (int i = 0; i < MAX_CONNECTIONS; i++)
            if (connections[i].sock != INVALID_SOCKET_HANDLE) {
                if (connections[i].download_file != NULL)
                    FD_SET(connections[i].sock, &write_set);   /* "tell me when I can send more"       */
                else
                    FD_SET(connections[i].sock, &read_set);    /* "tell me when the client has spoken" */
                if (connections[i].sock > highest) highest = connections[i].sock;
            }

        /* 2. Sleep until something happens, but wake up every second to check for idle clients. */
        struct timeval timeout;
        timeout.tv_sec  = 1;
        timeout.tv_usec = 0;
        int ready = select(highest + 1, &read_set, &write_set, NULL, &timeout);

        if (ready < 0) {
            if (error_is_interrupted(last_socket_error())) continue;     /* e.g. Ctrl+C */
            log_event("select() failed: %s", socket_error_message(last_socket_error()));
            break;
        }

        /* 3. Serve whoever has something to say. */
        if (ready > 0) {
            if (FD_ISSET(smtp_listener, &read_set))      accept_new_connection(smtp_listener, SERVICE_SMTP);
            if (FD_ISSET(retrieval_listener, &read_set)) accept_new_connection(retrieval_listener, SERVICE_RETRIEVAL);

            for (int i = 0; i < MAX_CONNECTIONS; i++) {
                Connection *c = &connections[i];
                if (c->sock == INVALID_SOCKET_HANDLE) continue;

                if (c->download_file != NULL && FD_ISSET(c->sock, &write_set))
                    continue_download(c);
                else if (c->download_file == NULL && FD_ISSET(c->sock, &read_set))
                    handle_client_data(c);
            }
        }
        close_idle_connections();
    }

    log_event("Shutting down...");
    for (int i = 0; i < MAX_CONNECTIONS; i++) close_connection(&connections[i], "server shutdown");
    close_socket(smtp_listener);
    close_socket(retrieval_listener);
    socket_cleanup();
    return 0;
}
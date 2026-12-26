/*
 * SMTP_XClient.c  -  console e-mail client for Windows 64-bit AND Linux
 *
 * ONE source file, TWO clients (Cross-Platform).  It contains no #ifdef: platform.h hides every
 * operating-system difference, so the same code is simply compiled twice.
 *
 *   Linux client: gcc -Wall -Wextra -o SMTP_Linux_Client SMTP_XClient.c common.c mime.c
 *   Windows 64-bit client:   x86_64-w64-mingw32-gcc -Wall -Wextra -statice -o SMTP_Win64_Client.exe SMTP_XClient.c common.c mime.c -lws2_32
 *                            (MinGW-w64; on Ubuntu use x86_64-w64-mingw32-gcc ... -static)
 *
 * Run:   <binary-file> <server-name-or-ip> [smtp_port] [retrieval_port]
 *
 * What the client can do
 *   1. SEND an email with up to 5 attachments (pictures, music, video, PDF ...)
 *        - speaks SMTP:  EHLO, MAIL FROM, RCPT TO, DATA, QUIT
 *        - builds a MIME "multipart/mixed" message, attachments are Base64 text
 *   2. RECEIVE email: log in, list the inbox, download a message, show its text
 *        and save every attachment into the "downloads" folder.
 *
 * Techniques shown in this file
 *   - cross-platform code through platform.h          (whole file)
 *   - address resolution with getaddrinfo()           (connect_to_server, in common.c)
 *   - byte streaming with a user-space send buffer    (SendBuffer)
 *   - TCP stream boundary parsing                     (SocketReader: SMTP replies are read line
 *                                                      by line, a downloaded email is read as an
 *                                                      exact number of bytes)
 *   - file chunk buffering                            (send_attachment_part, download_and_show_message)
 *   - socket error recovery                           (send_email_with_retry, connect_with_retry)
 */
#include "platform.h"
#include "common.h"
#include "mime.h"

#include <ctype.h>
#include <stdarg.h>

#define MAX_RECIPIENTS          10
#define MAX_ATTACHMENTS         5
#define MAX_BODY_BYTES          (64 * 1024)
#define MAX_ATTACHMENT_TOTAL    (18L * 1024L * 1024L)   /* Base64 adds 1/3: stays below the server's 25 MB limit */
#define LINES_PER_CHUNK         100
#define ATTACHMENT_CHUNK_BYTES  (BASE64_RAW_BYTES_PER_LINE * LINES_PER_CHUNK)   /* 5700 bytes per fread() */
#define SEND_BUFFER_SIZE        16384
#define FILE_CHUNK_SIZE         8192
#define MAX_SEND_ATTEMPTS       3
#define MAX_CONNECT_ATTEMPTS    3
#define MAX_LISTED_MESSAGES     100
#define DOWNLOAD_DIR            "downloads"


/*  Data structures */
typedef struct {
    const char *host;
    const char *smtp_port;
    const char *retrieval_port;
    char        user_name[64];
    char        password[64];
} ClientSettings;

typedef struct {
    char        path[512];          /* where the file is on this computer             */
    char        file_name[128];     /* the name the receiver will see                 */
    const char *mime_type;          /* "image/jpeg", "audio/mpeg" ...                 */
    long        size_bytes;
} Attachment;

typedef struct {
    char       sender[128];
    char       recipients[MAX_RECIPIENTS][128];
    int        recipient_count;
    char       subject[200];
    char       body[MAX_BODY_BYTES];            /* text lines separated by '\n */
    Attachment attachments[MAX_ATTACHMENTS];
    int        attachment_count;
} EmailDraft;

typedef enum {
    DELIVERY_OK,
    DELIVERY_TEMPORARY_FAILURE,     /* network problem or 4xx answer: worth another try */
    DELIVERY_PERMANENT_FAILURE      /* 5xx answer: trying again would not help          */
} DeliveryResult;


/*  Console input */
static int read_console_line(const char *prompt, char *buffer, size_t size)
{
    printf("%s", prompt);
    fflush(stdout);
    if (fgets(buffer, (int)size, stdin) == NULL) return 0;        /* end of input */
    buffer[strcspn(buffer, "\r\n")] = '\0';
    return 1;
}

static int ask_yes_no(const char *question)
{
    char answer[16];
    if (!read_console_line(question, answer, sizeof answer)) return 0;
    return answer[0] == 'y' || answer[0] == 'Y';
}

/* Dragging a file into a Windows console pastes its path inside quotes: remove them. */
static void strip_surrounding_quotes(char *text)
{
    size_t length = strlen(text);
    if (length >= 2 && text[0] == '"' && text[length - 1] == '"') {
        memmove(text, text + 1, length - 2);
        text[length - 2] = '\0';
    }
}


/*  Writing a new email: ask the user */
static void ask_for_recipients(EmailDraft *draft)
{
    char line[1024];
    draft->recipient_count = 0;
    if (!read_console_line("To (several people: separate with commas): ", line, sizeof line)) return;

    char *name = strtok(line, ",");
    while (name != NULL && draft->recipient_count < MAX_RECIPIENTS) {
        trim_in_place(name);
        if (name[0] != '\0') {
            char *address = draft->recipients[draft->recipient_count++];
            if (strchr(name, '@') != NULL)
                snprintf(address, sizeof draft->recipients[0], "%.120s", name);
            else
                snprintf(address, sizeof draft->recipients[0], "%.100s@%s", name, MAIL_DOMAIN);  /* bob -> bob@mail.local */
        }
        name = strtok(NULL, ",");
    }
}

static void ask_for_body(EmailDraft *draft)
{
    char   line[900];                       /* SMTP allows at most 998 characters per line */
    size_t used = 0;
    int    too_long = 0;

    draft->body[0] = '\0';
    printf("Message text - finish with a line that contains only a dot (.)\n");

    while (read_console_line("", line, sizeof line) && strcmp(line, ".") != 0) {
        size_t length = strlen(line);
        if (used + length + 2 > sizeof draft->body) {
            too_long = 1;                   /* keep reading so the prompts stay in step, but ignore the rest */
            continue;
        }
        memcpy(draft->body + used, line, length);
        used += length;
        draft->body[used++] = '\n';
        draft->body[used]   = '\0';
    }
    if (too_long) printf("  (The text was too long, the end was cut off.)\n");
}

static void ask_for_attachments(EmailDraft *draft)
{
    char path[512];
    long total_bytes = 0;
    draft->attachment_count = 0;

    while (draft->attachment_count < MAX_ATTACHMENTS) {
        if (!read_console_line("Attach a file (path, or just Enter to finish): ", path, sizeof path) || path[0] == '\0')
            break;
        strip_surrounding_quotes(path);

        FILE *file = fopen(path, "rb");
        if (file == NULL) {
            printf("  Cannot open \"%s\".\n", path);
            continue;
        }

        /* On Linux fopen() also "succeeds" for a folder, but reading from it fails. */
        int first_byte = fgetc(file);
        if (first_byte == EOF && ferror(file)) {
            printf("  \"%s\" is not a readable file.\n", path);
            fclose(file);
            continue;
        }
        fseek(file, 0, SEEK_END);
        long size = ftell(file);
        fclose(file);

        if (size < 0) {
            printf("  Cannot determine the size of \"%s\".\n", path);
            continue;
        }
        if (size > MAX_ATTACHMENT_TOTAL - total_bytes) {
            printf("  Not added: the attachments may be at most %ld MB in total.\n", MAX_ATTACHMENT_TOTAL / (1024L * 1024L));
            continue;
        }

        Attachment *attachment = &draft->attachments[draft->attachment_count++];
        snprintf(attachment->path, sizeof attachment->path, "%s", path);
        make_safe_file_name(path, attachment->file_name, sizeof attachment->file_name);
        attachment->mime_type  = guess_mime_type(attachment->file_name);
        attachment->size_bytes = size;
        total_bytes += size;
        printf("  Added: %s  (%s, %ld bytes)\n", attachment->file_name, attachment->mime_type, size);
    }
}


/*  BYTE STREAMING: a small buffer in front of the socket                      */
/*                                                                             */
/*  Sending every short line with its own send() is slow (one system call and  */
/*  one tiny packet each).  SendBuffer collects bytes and sends them in blocks */
/*  of 16 KB.  Errors are remembered in `failed`, so the code that builds the  */
/*  email does not need an "if" after every line.                             */

typedef struct {
    socket_handle_t sock;
    char            data[SEND_BUFFER_SIZE];
    size_t          length;
    int             failed;
} SendBuffer;

static void send_buffer_init(SendBuffer *out, socket_handle_t sock)
{
    out->sock   = sock;
    out->length = 0;
    out->failed = 0;
}

static void send_buffer_flush(SendBuffer *out)
{
    if (out->length > 0 && !out->failed && send_all(out->sock, out->data, out->length) != 0)
        out->failed = 1;
    out->length = 0;
}

static void send_buffer_append(SendBuffer *out, const char *bytes, size_t count)
{
    while (count > 0) {
        size_t room = sizeof out->data - out->length;
        size_t part = count < room ? count : room;

        memcpy(out->data + out->length, bytes, part);
        out->length += part;
        bytes       += part;
        count       -= part;
        if (out->length == sizeof out->data) send_buffer_flush(out);
    }
}

/*
 * One line of the email.  SMTP "transparency": the end of an email is marked by
 * a line with only a dot, so a text line that STARTS with a dot gets a second dot.
 * The server removes it again (dot-unstuffing).
 */
static void send_buffer_text_line(SendBuffer *out, const char *text, size_t length)
{
    if (length > 0 && text[0] == '.') send_buffer_append(out, ".", 1);
    send_buffer_append(out, text, length);
    send_buffer_append(out, "\r\n", 2);
}

static void send_buffer_blank_line(SendBuffer *out)
{
    send_buffer_append(out, "\r\n", 2);
}

static void send_buffer_printf(SendBuffer *out, const char *format, ...)
{
    char    line[1200];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    line[sizeof line - 1] = '\0';
    send_buffer_text_line(out, line, strlen(line));
}


/*  Building the MIME message while streaming it to the server */

/*
 * One attachment becomes one MIME part:  a few header lines, a blank line, then
 * the file as Base64 text.  The file is read in CHUNKS of 5700 bytes (100 lines
 * of 57 bytes), each chunk is encoded and sent, so the memory use does not
 * depend on the size of the file.  57 is a multiple of 3, so only the very last
 * group of the file ever needs '=' padding.
 */
static void send_attachment_part(SendBuffer *out, const char *boundary, const Attachment *attachment)
{
    send_buffer_printf(out, "--%s", boundary);
    send_buffer_printf(out, "Content-Type: %s; name=\"%s\"", attachment->mime_type, attachment->file_name);
    send_buffer_printf(out, "Content-Transfer-Encoding: base64");
    send_buffer_printf(out, "Content-Disposition: attachment; filename=\"%s\"", attachment->file_name);
    send_buffer_blank_line(out);

    FILE *file = fopen(attachment->path, "rb");
    if (file == NULL) {                       /* the file disappeared after we checked it */
        out->failed = 1;
        return;
    }
    printf("  Uploading %s (%ld bytes)...\n", attachment->file_name, attachment->size_bytes);

    unsigned char raw[ATTACHMENT_CHUNK_BYTES];
    char          encoded[LINES_PER_CHUNK * (BASE64_CHARS_PER_LINE + 2)];
    size_t        bytes_read;

    while ((bytes_read = fread(raw, 1, sizeof raw, file)) > 0) {
        size_t encoded_length = 0;
        for (size_t offset = 0; offset < bytes_read; offset += BASE64_RAW_BYTES_PER_LINE) {
            size_t group = bytes_read - offset;
            if (group > BASE64_RAW_BYTES_PER_LINE) group = BASE64_RAW_BYTES_PER_LINE;

            encoded_length += base64_encode_block(raw + offset, group, encoded + encoded_length);
            encoded[encoded_length++] = '\r';
            encoded[encoded_length++] = '\n';
        }
        send_buffer_append(out, encoded, encoded_length);
    }
    if (ferror(file)) out->failed = 1;
    fclose(file);
}

static void send_body_lines(SendBuffer *out, const char *body)
{
    const char *line_start = body;
    while (*line_start != '\0') {
        const char *line_end = strchr(line_start, '\n');
        size_t      length   = line_end != NULL ? (size_t)(line_end - line_start) : strlen(line_start);

        send_buffer_text_line(out, line_start, length);
        line_start += length;
        if (*line_start == '\n') line_start++;
    }
}

/* Streams the complete email (headers, text, attachments, end marker). Returns 0 on success. */
static int stream_message(socket_handle_t sock, const EmailDraft *draft)
{
    SendBuffer out;
    char       date[64], boundary[80], to_header[1200];

    send_buffer_init(&out, sock);
    format_mail_date(date, sizeof date);
    snprintf(boundary, sizeof boundary, "=_MailBoundary_%u_%d", (unsigned)time(NULL), rand() % 100000);

    to_header[0] = '\0';
    for (int i = 0; i < draft->recipient_count; i++) {
        size_t used = strlen(to_header);
        snprintf(to_header + used, sizeof to_header - used, "%s%s", i > 0 ? ", " : "", draft->recipients[i]);
    }

    /* ---- main headers ---- */
    send_buffer_printf(&out, "From: %s", draft->sender);
    send_buffer_printf(&out, "To: %s", to_header);
    send_buffer_printf(&out, "Subject: %s", draft->subject);
    send_buffer_printf(&out, "Date: %s", date);
    send_buffer_printf(&out, "MIME-Version: 1.0");
    send_buffer_printf(&out, "Content-Type: multipart/mixed; boundary=\"%s\"", boundary);
    send_buffer_blank_line(&out);                    /* the blank line ends the headers */

    /* part 1: the text */
    send_buffer_printf(&out, "--%s", boundary);
    send_buffer_printf(&out, "Content-Type: text/plain; charset=UTF-8");
    send_buffer_printf(&out, "Content-Transfer-Encoding: 8bit");
    send_buffer_blank_line(&out);
    send_body_lines(&out, draft->body);

    /* parts 2...n: the attachments */
    for (int i = 0; i < draft->attachment_count; i++)
        send_attachment_part(&out, boundary, &draft->attachments[i]);

    send_buffer_printf(&out, "--%s--", boundary);    /* closing boundary */
    send_buffer_append(&out, ".\r\n", 3);            /* end of the e-mail: CRLF . CRLF */
    send_buffer_flush(&out);
    return out.failed ? -1 : 0;
}


/*  The SMTP conversation */

/* Reads one SMTP answer.  "250-more to come" lines are skipped until the last one ("250 text"). */
static int read_smtp_reply(SocketReader *reader, char *text, size_t text_size)
{
    char line[600];

    for (;;) {
        if (reader_read_line(reader, line, sizeof line) < 0) return -1;     /* connection problem */
        if (strlen(line) < 3 || !isdigit((unsigned char)line[0])) return -1; /* not an SMTP answer */

        snprintf(text, text_size, "%s", line);
        if (line[3] != '-') return atoi(line);                              /* the last line of the answer */
    }
}

/*
 * One step of the conversation: send a command (unless command_format is NULL,
 * which means "just read the server's greeting") and check the answer code.
 * 2xx/3xx = fine.  4xx = temporary problem.  5xx = the server says no.
 */
static DeliveryResult smtp_step(socket_handle_t sock, SocketReader *reader, int expected_code,
                                const char *command_format, ...)
{
    if (command_format != NULL) {
        char    command[600];
        va_list arguments;

        va_start(arguments, command_format);
        vsnprintf(command, sizeof command, command_format, arguments);
        va_end(arguments);
        command[sizeof command - 1] = '\0';

        if (send_text_line(sock, "%s", command) != 0) {
            printf("  Connection lost while sending a command.\n");
            return DELIVERY_TEMPORARY_FAILURE;
        }
    }

    char reply_text[600];
    int  code = read_smtp_reply(reader, reply_text, sizeof reply_text);
    if (code < 0) {
        printf("  No answer from the server (connection lost or time-out).\n");
        return DELIVERY_TEMPORARY_FAILURE;
    }
    if (code / 100 == expected_code / 100) return DELIVERY_OK;

    printf("  The server answered: %s\n", reply_text);
    return (code >= 400 && code < 500) ? DELIVERY_TEMPORARY_FAILURE : DELIVERY_PERMANENT_FAILURE;
}

static DeliveryResult run_smtp_conversation(socket_handle_t sock, SocketReader *reader, const EmailDraft *draft)
{
    DeliveryResult result;
    char           my_name[128] = "client";
    gethostname(my_name, sizeof my_name);
    my_name[sizeof my_name - 1] = '\0';

    if ((result = smtp_step(sock, reader, 220, NULL)) != DELIVERY_OK) return result;                      /* greeting */
    if ((result = smtp_step(sock, reader, 250, "EHLO %s", my_name)) != DELIVERY_OK) return result;
    if ((result = smtp_step(sock, reader, 250, "MAIL FROM:<%s>", draft->sender)) != DELIVERY_OK) return result;

    for (int i = 0; i < draft->recipient_count; i++) {
        result = smtp_step(sock, reader, 250, "RCPT TO:<%s>", draft->recipients[i]);
        if (result != DELIVERY_OK) {
            printf("  Recipient %s was not accepted.\n", draft->recipients[i]);
            return result;
        }
    }

    if ((result = smtp_step(sock, reader, 354, "DATA")) != DELIVERY_OK) return result;
    if (stream_message(sock, draft) != 0) {
        printf("  Connection lost while sending the message.\n");
        return DELIVERY_TEMPORARY_FAILURE;
    }
    if ((result = smtp_step(sock, reader, 250, NULL)) != DELIVERY_OK) return result;                      /* "250 accepted" */

    smtp_step(sock, reader, 221, "QUIT");            /* polite goodbye; the answer does not matter */
    return DELIVERY_OK;
}

static DeliveryResult deliver_email_once(const ClientSettings *settings, const EmailDraft *draft)
{
    socket_handle_t sock = connect_to_server(settings->host, settings->smtp_port);
    if (sock == INVALID_SOCKET_HANDLE) {
        printf("  Cannot connect to %s (port %s).\n", settings->host, settings->smtp_port);
        return DELIVERY_TEMPORARY_FAILURE;
    }

    SocketReader reader;
    reader_init(&reader, sock);
    DeliveryResult result = run_smtp_conversation(sock, &reader, draft);
    close_socket(sock);
    return result;
}

/*
 * SOCKET ERROR RECOVERY.  If the network drops or the server says "try later"
 * (4xx), wait a little and start the whole transaction again.  The wait doubles
 * each time (2 s, 4 s ...).  A permanent refusal (5xx) is NOT retried.
 */
static void send_email_with_retry(const ClientSettings *settings, const EmailDraft *draft)
{
    unsigned int wait_seconds = 2;

    for (int attempt = 1; attempt <= MAX_SEND_ATTEMPTS; attempt++) {
        printf("Sending (attempt %d of %d)...\n", attempt, MAX_SEND_ATTEMPTS);
        DeliveryResult result = deliver_email_once(settings, draft);

        if (result == DELIVERY_OK) {
            printf("Message delivered.\n");
            return;
        }
        if (result == DELIVERY_PERMANENT_FAILURE) {
            printf("The server refused the message. It will not be retried.\n");
            return;
        }
        if (attempt < MAX_SEND_ATTEMPTS) {
            printf("Temporary problem. Trying again in %u seconds...\n", wait_seconds);
            sleep_seconds(wait_seconds);
            wait_seconds *= 2;
        }
    }
    printf("Giving up after %d attempts. Please try again later.\n", MAX_SEND_ATTEMPTS);
}

static void compose_and_send_email(const ClientSettings *settings)
{
    static EmailDraft draft;                      /* large, so not on the stack */
    memset(&draft, 0, sizeof draft);

    if (strchr(settings->user_name, '@') != NULL)
        snprintf(draft.sender, sizeof draft.sender, "%.120s", settings->user_name);
    else
        snprintf(draft.sender, sizeof draft.sender, "%.100s@%s", settings->user_name, MAIL_DOMAIN);

    ask_for_recipients(&draft);
    if (draft.recipient_count == 0) {
        printf("No recipient given - nothing sent.\n");
        return;
    }
    read_console_line("Subject: ", draft.subject, sizeof draft.subject);
    ask_for_body(&draft);
    ask_for_attachments(&draft);

    send_email_with_retry(settings, &draft);
}


/*  Files that we create (downloaded e-mails and attachments) */

/* Opens "folder/name" for writing.  If that file exists, "name_1", "name_2" ... is used,
 * so a download never overwrites an older file.                                          */
static FILE *open_unique_output_file(const char *folder, const char *file_name, char *final_path, size_t path_size)
{
    char        stem[128];
    const char *extension = "";
    const char *dot = strrchr(file_name, '.');

    if (dot != NULL && dot != file_name) {
        snprintf(stem, sizeof stem, "%.*s", (int)(dot - file_name), file_name);
        extension = dot;
    } else {
        snprintf(stem, sizeof stem, "%s", file_name);
    }

    for (int copy_number = 0; copy_number < 1000; copy_number++) {
        if (copy_number == 0)
            snprintf(final_path, path_size, "%s/%s%s", folder, stem, extension);
        else
            snprintf(final_path, path_size, "%s/%s_%d%s", folder, stem, copy_number, extension);

        FILE *existing = fopen(final_path, "rb");
        if (existing == NULL) return fopen(final_path, "wb");     /* name is free */
        fclose(existing);
    }
    return NULL;
}


/*  Reading a received email (MIME) */
typedef struct {
    char from[256];
    char to[512];
    char subject[256];
    char date[96];
    char content_type[300];
    char transfer_encoding[48];
    char content_disposition[300];
} MailHeaders;

static int read_file_line(FILE *file, char *line, size_t size)
{
    if (fgets(line, (int)size, file) == NULL) return 0;           /* end of file */
    line[strcspn(line, "\r\n")] = '\0';
    return 1;
}

/* "Subject: Hello"  ->  headers->subject = "Hello" */
static void store_header(MailHeaders *headers, const char *header_line)
{
    const char *colon = strchr(header_line, ':');
    if (colon == NULL) return;

    char   name[64];
    size_t name_length = (size_t)(colon - header_line);
    if (name_length >= sizeof name) return;
    memcpy(name, header_line, name_length);
    name[name_length] = '\0';

    const char *value = colon + 1;
    while (*value == ' ' || *value == '\t') value++;

    if (ascii_equals_ignore_case(name, "From"))                           copy_truncated(headers->from, sizeof headers->from, value);
    else if (ascii_equals_ignore_case(name, "To"))                        copy_truncated(headers->to, sizeof headers->to, value);
    else if (ascii_equals_ignore_case(name, "Subject"))                   copy_truncated(headers->subject, sizeof headers->subject, value);
    else if (ascii_equals_ignore_case(name, "Date"))                      copy_truncated(headers->date, sizeof headers->date, value);
    else if (ascii_equals_ignore_case(name, "Content-Type"))              copy_truncated(headers->content_type, sizeof headers->content_type, value);
    else if (ascii_equals_ignore_case(name, "Content-Transfer-Encoding")) copy_truncated(headers->transfer_encoding, sizeof headers->transfer_encoding, value);
    else if (ascii_equals_ignore_case(name, "Content-Disposition"))       copy_truncated(headers->content_disposition, sizeof headers->content_disposition, value);
}

/* Reads header lines up to the blank line.  A line that starts with a space or tab continues the previous header. */
static void read_headers(FILE *file, MailHeaders *headers)
{
    char line[2048];
    char header[3000];
    header[0] = '\0';
    memset(headers, 0, sizeof *headers);

    while (read_file_line(file, line, sizeof line)) {
        if ((line[0] == ' ' || line[0] == '\t') && header[0] != '\0') {
            size_t      used = strlen(header);
            const char *text = line;
            while (*text == ' ' || *text == '\t') text++;
            snprintf(header + used, sizeof header - used, " %s", text);
            continue;
        }
        if (header[0] != '\0') store_header(headers, header);
        if (line[0] == '\0') return;                              /* blank line: end of the headers */
        copy_truncated(header, sizeof header, line);
    }
    if (header[0] != '\0') store_header(headers, header);         /* the file ended inside the headers */
}

/* Is this line "--boundary" (another part follows) or "--boundary--" (the last part is finished)? */
static int is_boundary_line(const char *line, const char *boundary, int *is_last_part)
{
    size_t boundary_length = strlen(boundary);
    if (strncmp(line, "--", 2) != 0 || strncmp(line + 2, boundary, boundary_length) != 0) return 0;

    *is_last_part = (line[2 + boundary_length] == '-' && line[3 + boundary_length] == '-');
    return 1;
}

/* A text line of the message: show it on the screen (decode it first if it is Base64). */
static void print_text_line(const char *line, int is_base64, Base64Decoder *decoder)
{
    if (is_base64) {
        unsigned char decoded[2048];
        size_t        count = base64_decode_text(decoder, line, strlen(line), decoded);
        fwrite(decoded, 1, count, stdout);
    } else {
        printf("%s\n", line);
    }
}

/* A line of an attachment: write it to the file.  Returns the number of bytes written. */
static size_t write_attachment_line(FILE *output, const char *line, int is_base64, Base64Decoder *decoder)
{
    if (is_base64) {
        unsigned char decoded[2048];
        size_t        count = base64_decode_text(decoder, line, strlen(line), decoded);
        fwrite(decoded, 1, count, output);
        return count;
    }
    fprintf(output, "%s\r\n", line);                              /* 7bit / 8bit text attachment */
    return strlen(line) + 2;
}

/*
 * Handles ONE part of a multipart message: everything between two boundary lines.
 *   - part with a file name  -> decode it and save it into the downloads folder
 *   - any other part         -> it is the readable text: print it
 * Returns 1 if the part ended with a boundary line, 0 if the file ended first.
 */
static int read_part_body(FILE *file, const char *boundary, const MailHeaders *part,
                          int *is_last_part, int *attachments_saved)
{
    char          line[2048];
    char          file_name[256] = "";
    char          saved_path[512] = "";
    FILE         *output = NULL;
    size_t        saved_bytes = 0;
    Base64Decoder decoder;
    int           is_base64 = ascii_starts_with_ignore_case(part->transfer_encoding, "base64");

    base64_decoder_init(&decoder);

    /* The file name is in "Content-Disposition: ...; filename=x" or "Content-Type: ...; name=x". */
    get_header_parameter(part->content_disposition, "filename", file_name, sizeof file_name);
    if (file_name[0] == '\0') get_header_parameter(part->content_type, "name", file_name, sizeof file_name);
    int is_attachment = file_name[0] != '\0' || ascii_starts_with_ignore_case(part->content_disposition, "attachment");

    if (is_attachment) {
        char safe_name[256];
        make_safe_file_name(file_name[0] != '\0' ? file_name : "attachment.bin", safe_name, sizeof safe_name);
        make_directory(DOWNLOAD_DIR);
        output = open_unique_output_file(DOWNLOAD_DIR, safe_name, saved_path, sizeof saved_path);
        if (output == NULL) printf("  Could not create a file for the attachment \"%s\".\n", safe_name);
    }

    int found_boundary = 0;
    while (read_file_line(file, line, sizeof line)) {
        if (is_boundary_line(line, boundary, is_last_part)) {
            found_boundary = 1;
            break;
        }
        if (is_attachment) {
            if (output != NULL) saved_bytes += write_attachment_line(output, line, is_base64, &decoder);
        } else {
            print_text_line(line, is_base64, &decoder);
        }
    }

    if (output != NULL) {
        fclose(output);
        (*attachments_saved)++;
        printf("\n  >> Attachment saved: %s  (%lu bytes)\n", saved_path, (unsigned long)saved_bytes);
    }
    return found_boundary;
}

static void read_multipart_body(FILE *file, const char *boundary, int *attachments_saved)
{
    char line[2048];
    int  is_last_part   = 0;
    int  found_boundary = 0;

    /* Skip the preamble: everything in front of the first boundary line. */
    while (read_file_line(file, line, sizeof line))
        if (is_boundary_line(line, boundary, &is_last_part)) {
            found_boundary = 1;
            break;
        }

    while (found_boundary && !is_last_part) {
        MailHeaders part_headers;
        read_headers(file, &part_headers);
        found_boundary = read_part_body(file, boundary, &part_headers, &is_last_part, attachments_saved);
    }
}

/* Shows the headers and the text of a downloaded email and saves its attachments. */
static void show_downloaded_message(const char *eml_path)
{
    FILE *file = fopen(eml_path, "rb");
    if (file == NULL) return;

    MailHeaders headers;
    read_headers(file, &headers);

    printf("\n==============================================================\n");
    printf(" From:    %s\n To:      %s\n Subject: %s\n Date:    %s\n", headers.from, headers.to, headers.subject, headers.date);
    printf("==============================================================\n");

    char boundary[200];
    int  attachments_saved = 0;

    if (ascii_starts_with_ignore_case(headers.content_type, "multipart/") &&
        get_header_parameter(headers.content_type, "boundary", boundary, sizeof boundary)) {
        read_multipart_body(file, boundary, &attachments_saved);
    } else {                                                      /* a simple message without attachments */
        char          line[2048];
        Base64Decoder decoder;
        int           is_base64 = ascii_starts_with_ignore_case(headers.transfer_encoding, "base64");

        base64_decoder_init(&decoder);
        while (read_file_line(file, line, sizeof line)) print_text_line(line, is_base64, &decoder);
    }

    printf("==============================================================\n");
    printf(" %d attachment(s) saved in the \"%s\" folder.\n\n", attachments_saved, DOWNLOAD_DIR);
    fclose(file);
}


/*  Receiving email: the mailbox session */

/* Connects, and tries again a few times if the server does not answer (error recovery). */
static socket_handle_t connect_with_retry(const char *host, const char *port)
{
    for (int attempt = 1; attempt <= MAX_CONNECT_ATTEMPTS; attempt++) {
        socket_handle_t sock = connect_to_server(host, port);
        if (sock != INVALID_SOCKET_HANDLE) return sock;

        if (attempt < MAX_CONNECT_ATTEMPTS) {
            printf("  Could not connect (attempt %d of %d). Trying again in 2 seconds...\n", attempt, MAX_CONNECT_ATTEMPTS);
            sleep_seconds(2);
        }
    }
    return INVALID_SOCKET_HANDLE;
}

/* The text after "+OK " / "-ERR " (safe even if the line is shorter). */
static const char *status_text(const char *answer)
{
    return strlen(answer) > 4 ? answer + 4 : "";
}

/*
 * Sends one command (unless format is NULL = only read) and reads the one-line answer.
 * Returns 1 for "+OK", 0 for "-ERR", -1 if the connection failed.
 */
static int retrieval_command(socket_handle_t sock, SocketReader *reader, char *answer, size_t answer_size,
                             const char *format, ...)
{
    answer[0] = '\0';

    if (format != NULL) {
        char    command[300];
        va_list arguments;

        va_start(arguments, format);
        vsnprintf(command, sizeof command, format, arguments);
        va_end(arguments);
        command[sizeof command - 1] = '\0';

        if (send_text_line(sock, "%s", command) != 0) return -1;
    }
    if (reader_read_line(reader, answer, answer_size) < 0) return -1;
    return strncmp(answer, "+OK", 3) == 0 ? 1 : 0;
}

/* Asks for the inbox list, prints it, and stores the message numbers.  Returns the count, or -1. */
static int list_messages(socket_handle_t sock, SocketReader *reader, int *numbers, int max_numbers)
{
    char line[700];

    if (retrieval_command(sock, reader, line, sizeof line, "LIST") != 1) return -1;
    printf("\nInbox: %s\n", status_text(line));
    printf("  No. Bytes From | Subject\n");

    int count = 0;
    for (;;) {
        if (reader_read_line(reader, line, sizeof line) < 0) return -1;
        if (strcmp(line, ".") == 0) break;                        /* a lone dot ends the list */

        printf("  %s\n", line);
        if (count < max_numbers) numbers[count++] = atoi(line);
    }
    return count;
}

/*
 * Downloads one message with "RETR n".  The server answers "+OK <size> octets" and
 * then sends exactly <size> raw bytes.  We copy them into a file in chunks, so a
 * message with a big attachment never has to fit into memory.
 * Returns 1 = done, 0 = the server refused (session still fine), -1 = connection broken.
 */
static int download_and_show_message(socket_handle_t sock, SocketReader *reader, int number)
{
    char answer[700], saved_path[512], file_name[64];

    int status = retrieval_command(sock, reader, answer, sizeof answer, "RETR %d", number);
    if (status < 0) return -1;
    if (status == 0) {
        printf("  The server says: %s\n", status_text(answer));
        return 0;
    }

    long message_size = 0;
    if (sscanf(answer, "+OK %ld", &message_size) != 1 || message_size < 0) {
        printf("  Unexpected answer from the server: %s\n", answer);
        return -1;
    }

    make_directory(DOWNLOAD_DIR);
    snprintf(file_name, sizeof file_name, "message_%d.eml", number);
    FILE *file = open_unique_output_file(DOWNLOAD_DIR, file_name, saved_path, sizeof saved_path);
    if (file == NULL) {
        printf("  Cannot create a file in the \"%s\" folder.\n", DOWNLOAD_DIR);
        return -1;                          /* the data is already on its way: we cannot stay in step */
    }

    unsigned char chunk[FILE_CHUNK_SIZE];
    long          remaining = message_size;

    while (remaining > 0) {
        size_t wanted   = (size_t)remaining < sizeof chunk ? (size_t)remaining : sizeof chunk;
        int    received = reader_read_bytes(reader, chunk, wanted);   /* buffered bytes first, then the socket */

        if (received <= 0 || fwrite(chunk, 1, (size_t)received, file) != (size_t)received) {
            printf("  Download interrupted after %ld of %ld bytes.\n", message_size - remaining, message_size);
            fclose(file);
            remove(saved_path);
            return -1;
        }
        remaining -= received;
    }
    fclose(file);

    printf("  Downloaded %ld bytes -> %s\n", message_size, saved_path);
    show_downloaded_message(saved_path);
    return 1;
}

static void run_inbox_session(socket_handle_t sock, SocketReader *reader, const ClientSettings *settings)
{
    char answer[700], input[64];
    int  numbers[MAX_LISTED_MESSAGES];

    if (retrieval_command(sock, reader, answer, sizeof answer, NULL) != 1) {          /* greeting */
        printf("Unexpected greeting from the server.\n");
        return;
    }
    if (retrieval_command(sock, reader, answer, sizeof answer, "USER %s", settings->user_name) != 1 ||
        retrieval_command(sock, reader, answer, sizeof answer, "PASS %s", settings->password) != 1) {
        printf("Login failed: %s\n", status_text(answer));
        return;
    }
    printf("%s\n", status_text(answer));

    for (;;) {
        int count = list_messages(sock, reader, numbers, MAX_LISTED_MESSAGES);
        if (count < 0) {
            printf("Lost the connection to the server.\n");
            return;
        }
        if (count == 0) {
            printf("Your inbox is empty.\n");
            break;
        }

        if (!read_console_line("Message to download (number, 'a' = all, Enter = finish): ", input, sizeof input) ||
            input[0] == '\0')
            break;

        if (input[0] == 'a' || input[0] == 'A') {
            for (int i = 0; i < count; i++)
                if (download_and_show_message(sock, reader, numbers[i]) < 0) return;
        } else {
            int number  = atoi(input);
            int outcome = download_and_show_message(sock, reader, number);

            if (outcome < 0) return;
            if (outcome == 1 && ask_yes_no("Delete this message from the server? (y/n): "))
                retrieval_command(sock, reader, answer, sizeof answer, "DELE %d", number);
        }
    }
    retrieval_command(sock, reader, answer, sizeof answer, "QUIT");     /* the server now removes deleted mail */
}

static void check_inbox(const ClientSettings *settings)
{
    socket_handle_t sock = connect_with_retry(settings->host, settings->retrieval_port);
    if (sock == INVALID_SOCKET_HANDLE) {
        printf("Could not reach the mailbox service on %s (port %s).\n", settings->host, settings->retrieval_port);
        return;
    }

    SocketReader reader;
    reader_init(&reader, sock);
    run_inbox_session(sock, &reader, settings);
    close_socket(sock);
}


/*  main() */
int main(int argc, char *argv[])
{
    ClientSettings settings;
    char           choice[16];

    settings.host           = argc > 1 ? argv[1] : "127.0.0.1";
    settings.smtp_port      = argc > 2 ? argv[2] : DEFAULT_SMTP_PORT;
    settings.retrieval_port = argc > 3 ? argv[3] : DEFAULT_RETRIEVAL_PORT;

    if (socket_startup() != 0) {
        fprintf(stderr, "Network start-up failed.\n");
        return 1;
    }
    srand((unsigned)time(NULL));

    printf("=== E-Mail client (%s) ===\n", PLATFORM_NAME);
    printf("Server: %s   SMTP port: %s   mailbox port: %s\n\n", settings.host, settings.smtp_port, settings.retrieval_port);

    if (!read_console_line("Your user name: ", settings.user_name, sizeof settings.user_name) ||
        !read_console_line("Your password:  ", settings.password, sizeof settings.password)) {
        socket_cleanup();
        return 0;
    }

    for (;;) {
        printf("\n  1) Send an email\n  2) Check my inbox (download mail and attachments)\n  3) Quit\n");
        if (!read_console_line("Choose: ", choice, sizeof choice)) break;

        if (choice[0] == '1')      compose_and_send_email(&settings);
        else if (choice[0] == '2') check_inbox(&settings);
        else if (choice[0] == '3') break;
    }

    socket_cleanup();
    return 0;
}
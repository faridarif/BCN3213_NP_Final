/*
 * mime.c  -  Base64 and MIME helpers (used by the clients)
 */
#include "platform.h"
#include "common.h"
#include "mime.h"

#include <ctype.h>

/*  Base64 encoding:  3 bytes (24 bits)  ->  4 characters (4 x 6 bits) */
static const char BASE64_ALPHABET[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t base64_encode_block(const unsigned char *input, size_t input_length, char *output)
{
    size_t written = 0;

    for (size_t i = 0; i < input_length; i += 3) {
        unsigned int byte0 = input[i];
        unsigned int byte1 = (i + 1 < input_length) ? input[i + 1] : 0;
        unsigned int byte2 = (i + 2 < input_length) ? input[i + 2] : 0;

        output[written++] = BASE64_ALPHABET[byte0 >> 2];
        output[written++] = BASE64_ALPHABET[((byte0 & 0x03) << 4) | (byte1 >> 4)];
        /* '=' pads the end when the last group has fewer than 3 bytes */
        output[written++] = (i + 1 < input_length) ? BASE64_ALPHABET[((byte1 & 0x0F) << 2) | (byte2 >> 6)] : '=';
        output[written++] = (i + 2 < input_length) ? BASE64_ALPHABET[byte2 & 0x3F] : '=';
    }
    return written;
}

/*  Base64 decoding:  4 characters (4 x 6 bits)  ->  3 bytes */
static int base64_value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;                      
}

void base64_decoder_init(Base64Decoder *decoder)
{
    decoder->bit_buffer = 0;
    decoder->bit_count  = 0;
}

/*
 * Every Base64 character carries 6 bits.  We collect bits until 8 are
 * available, then write one byte.  Because the unfinished bits stay inside
 * the decoder, the text may be cut into lines of ANY length.
 * `output` must have room for `length` bytes.
 */
size_t base64_decode_text(Base64Decoder *decoder, const char *text, size_t length, unsigned char *output)
{
    size_t produced = 0;

    for (size_t i = 0; i < length; i++) {
        int value = base64_value(text[i]);
        if (value < 0) continue;

        decoder->bit_buffer = (decoder->bit_buffer << 6) | (unsigned int)value;
        decoder->bit_count += 6;
        if (decoder->bit_count >= 8) {
            decoder->bit_count -= 8;
            output[produced++] = (unsigned char)((decoder->bit_buffer >> decoder->bit_count) & 0xFF);
        }
    }
    return produced;
}

/*  MIME content types */
typedef struct {
    const char *extension;
    const char *mime_type;
} MimeTypeEntry;

static const MimeTypeEntry MIME_TABLE[] = {
    { "jpg",  "image/jpeg" },       { "jpeg", "image/jpeg" },      { "png",  "image/png" },
    { "gif",  "image/gif" },        { "bmp",  "image/bmp" },       { "webp", "image/webp" },
    { "mp3",  "audio/mpeg" },       { "wav",  "audio/wav" },       { "ogg",  "audio/ogg" },
    { "mp4",  "video/mp4" },        { "avi",  "video/x-msvideo" }, { "mkv",  "video/x-matroska" },
    { "webm", "video/webm" },       { "mov",  "video/quicktime" }, { "pdf",  "application/pdf" },
    { "zip",  "application/zip" },  { "txt",  "text/plain" },      { "html", "text/html" },
    { "csv",  "text/csv" },         { "doc",  "application/msword" },
};

const char *guess_mime_type(const char *file_name)
{
    const char *dot = strrchr(file_name, '.');
    if (dot == NULL) return "application/octet-stream";

    for (size_t i = 0; i < sizeof MIME_TABLE / sizeof MIME_TABLE[0]; i++)
        if (ascii_equals_ignore_case(dot + 1, MIME_TABLE[i].extension))
            return MIME_TABLE[i].mime_type;

    return "application/octet-stream";          /* unknown type: "just some bytes" */
}

/*  File names */

/* Last part of a path, understands both '/' and '\' so it works for Windows and Linux paths. */
const char *find_base_name(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

/*
 * A file name that arrives inside an e-mail was written by someone else, so it
 * cannot be trusted ("../../.bashrc" or "C:\Windows\x.dll" would write outside
 * our download folder).  We keep only the last path component and replace every
 * unusual character with '_'.
 */
void make_safe_file_name(const char *untrusted_name, char *safe_name, size_t size)
{
    const char *name = find_base_name(untrusted_name);
    size_t length = 0;

    for (; *name != '\0' && length + 1 < size; name++) {
        unsigned char c = (unsigned char)*name;
        int allowed = isalnum(c) || c == '.' || c == '-' || c == '_' || c == ' ' || c == '(' || c == ')';
        safe_name[length++] = allowed ? (char)c : '_';
    }
    safe_name[length] = '\0';

    if (length == 0 || safe_name[0] == '.') {            /* empty name or hidden file ".bashrc" */
        char fixed[256];
        snprintf(fixed, sizeof fixed, "attachment_%s", safe_name);
        snprintf(safe_name, size, "%s", fixed);
    }
}

/*  Header parameters:   Content-Type: multipart/mixed; boundary="abc" */
int get_header_parameter(const char *header_value, const char *parameter_name, char *value, size_t value_size)
{
    size_t name_length = strlen(parameter_name);

    for (const char *cursor = header_value; *cursor != '\0'; cursor++) {
        /* the name must start a parameter, so that "name=" does not match inside "filename=" */
        int starts_parameter = (cursor == header_value) || cursor[-1] == ';' ||
                               cursor[-1] == ' ' || cursor[-1] == '\t';

        if (starts_parameter && ascii_starts_with_ignore_case(cursor, parameter_name) &&
            cursor[name_length] == '=') {
            const char *text = cursor + name_length + 1;
            size_t length = 0;

            if (*text == '"') {                                  /* quoted value: up to the closing quote */
                text++;
                while (*text != '\0' && *text != '"' && length + 1 < value_size) {
                    if (text[0] == '\\' && text[1] == '"') text++;      /* \" inside the value is an escaped quote */
                    value[length++] = *text++;
                }
            } else {                                             /* plain value: up to ; or a space       */
                while (*text != '\0' && *text != ';' && !isspace((unsigned char)*text) && length + 1 < value_size)
                    value[length++] = *text++;
            }
            value[length] = '\0';
            return 1;
        }
    }
    value[0] = '\0';
    return 0;
}
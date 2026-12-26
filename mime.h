/*
 * mime.h  -  Base64 and MIME helpers (used by the clients)
 *
 * E-mail is a 7-bit text system, so a picture / song / PDF has to be turned
 * into plain text before it can travel inside an e-mail.  The standard way is:
 * Base64 (every 3 bytes become 4 printable characters).
 */
#ifndef MIME_UTILS_H
#define MIME_UTILS_H

#include <stddef.h>

#define BASE64_RAW_BYTES_PER_LINE  57     /* 57 bytes  ->  76 Base64 characters = one MIME line */
#define BASE64_CHARS_PER_LINE      76

/* Encode up to 57 bytes (or any amount), returns the number of characters written.
 * No terminating '\0' and no line break is added.                                  */
size_t base64_encode_block(const unsigned char *input, size_t input_length, char *output);

/* Streaming decoder: Feed it text line by line, it writes the bytes it can
 * already finish and remembers the unfinished bits for the next call.      */
typedef struct {
    unsigned int bit_buffer;
    int          bit_count;
} Base64Decoder;

void   base64_decoder_init(Base64Decoder *decoder);
size_t base64_decode_text(Base64Decoder *decoder, const char *text, size_t length, unsigned char *output);

/* file names and header fields */
const char *guess_mime_type(const char *file_name);                 /* "photo.jpg" -> "image/jpeg" */
const char *find_base_name(const char *path);                       /* "C:\a\b.txt" -> "b.txt"     */
void        make_safe_file_name(const char *untrusted_name, char *safe_name, size_t size);
int         get_header_parameter(const char *header_value, const char *parameter_name,
                                 char *value, size_t value_size);   /* boundary="x" -> x */

#endif /* MIME_H */
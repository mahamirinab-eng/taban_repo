/* Adapted from the original raw TCP HTTP downloader.
 * Header parsing, body framing and chunk decoding are retained; all transport
 * and filesystem access now execute through Netconn and the shared SD service.
 */
#include "http_file_download.h"
#include "prom_remote_write_tst.h"
#include "lwip/api.h"
#include "lwip/ip_addr.h"
#include "task.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if !LWIP_NETCONN || !LWIP_SO_RCVTIMEO || !LWIP_SO_SNDTIMEO
#error "Enable LWIP_NETCONN and both Netconn timeout options in lwipopts.h"
#endif

/* --------------------------------------------------------------------------
 * HTTP header and metadata parsing
 * -------------------------------------------------------------------------- */

static int HttpFile_StrNicmp(const char *a, const char *b, size_t length)
{
    size_t i;
    unsigned char ca;
    unsigned char cb;

    for (i = 0U; i < length; i++)
    {
        ca = (unsigned char)a[i];
        cb = (unsigned char)b[i];

        if ((ca >= 'A') && (ca <= 'Z'))
        {
            ca = (unsigned char)(ca + ('a' - 'A'));
        }

        if ((cb >= 'A') && (cb <= 'Z'))
        {
            cb = (unsigned char)(cb + ('a' - 'A'));
        }

        if (ca != cb)
        {
            return (ca < cb) ? -1 : 1;
        }

        if ((ca == '\0') || (cb == '\0'))
        {
            return 0;
        }
    }

    return 0;
}

static const char *HttpFile_FindHeaderValue(HttpFile_Context_t *ctx, const char *name)
{
    const char *line;
    const char *line_end;
    size_t name_length;

    if (name == NULL)
    {
        return NULL;
    }

    name_length = strlen(name);
    line = ctx->Header;

    /* Skip HTTP status line. */
    line = strstr(line, "\r\n");
    if (line == NULL)
    {
        return NULL;
    }
    line += 2;

    while (*line != '\0')
    {
        line_end = strstr(line, "\r\n");
        if (line_end == NULL)
        {
            break;
        }

        if (line_end == line)
        {
            break;
        }

        if (((size_t)(line_end - line) > name_length) &&
            (HttpFile_StrNicmp(line, name, name_length) == 0) &&
            (line[name_length] == ':'))
        {
            const char *value = &line[name_length + 1U];

            while ((*value == ' ') || (*value == '\t'))
            {
                value++;
            }

            return value;
        }

        line = line_end + 2;
    }

    return NULL;
}

static uint8_t HttpFile_HeaderValueEquals(const char *value, const char *word)
{
    size_t word_length;
    const char *end;

    if ((value == NULL) || (word == NULL))
    {
        return 0U;
    }

    word_length = strlen(word);
    end = value;
    while ((*end != '\0') && (*end != '\r') && (*end != '\n'))
    {
        end++;
    }
    while ((end > value) && ((end[-1] == ' ') || (end[-1] == '\t')))
    {
        end--;
    }
    return (uint8_t)(((size_t)(end - value) == word_length) &&
                     (HttpFile_StrNicmp(value, word, word_length) == 0));
}

static uint8_t HttpFile_ParseUint32(const char *text, uint32_t *value)
{
    uint64_t parsed = 0U;
    uint8_t saw_digit = 0U;

    if ((text == NULL) || (value == NULL))
    {
        return 0U;
    }

    while ((*text == ' ') || (*text == '\t'))
    {
        text++;
    }

    while ((*text >= '0') && (*text <= '9'))
    {
        saw_digit = 1U;
        parsed = (parsed * 10U) + (uint64_t)(*text - '0');

        if (parsed > 0xFFFFFFFFULL)
        {
            return 0U;
        }

        text++;
    }

    while ((*text == ' ') || (*text == '\t'))
    {
        text++;
    }
    if ((saw_digit == 0U) || ((*text != '\0') && (*text != '\r') && (*text != '\n')))
    {
        return 0U;
    }

    *value = (uint32_t)parsed;
    return 1U;
}

static uint8_t HttpFile_ParseChunkSize(const char *line, uint32_t *value)
{
    uint64_t parsed = 0U;
    uint8_t saw_digit = 0U;
    uint8_t digit;

    if ((line == NULL) || (value == NULL))
    {
        return 0U;
    }

    while ((*line == ' ') || (*line == '\t'))
    {
        line++;
    }

    while ((*line != '\0') && (*line != ';') && (*line != ' ') && (*line != '\t'))
    {
        if ((*line >= '0') && (*line <= '9'))
        {
            digit = (uint8_t)(*line - '0');
        }
        else if ((*line >= 'a') && (*line <= 'f'))
        {
            digit = (uint8_t)(10U + (*line - 'a'));
        }
        else if ((*line >= 'A') && (*line <= 'F'))
        {
            digit = (uint8_t)(10U + (*line - 'A'));
        }
        else
        {
            return 0U;
        }

        saw_digit = 1U;
        parsed = (parsed << 4U) | digit;

        if (parsed > 0xFFFFFFFFULL)
        {
            return 0U;
        }

        line++;
    }

    if (saw_digit == 0U)
    {
        return 0U;
    }

    *value = (uint32_t)parsed;
    return 1U;
}


static uint8_t HttpFile_CopyHeaderValue(HttpFile_Context_t *ctx, const char *name, char *destination, size_t destination_size)
{
    const char *value;
    size_t length;

    if ((name == NULL) || (destination == NULL) || (destination_size == 0U))
    {
        return 0U;
    }

    value = HttpFile_FindHeaderValue(ctx, name);

    if (value == NULL)
    {
        destination[0] = '\0';
        return 0U;
    }

    length = 0U;

    while ((value[length] != '\0') && (value[length] != '\r') && (value[length] != '\n'))
    {
        length++;
    }

    while ((length > 0U) && ((value[length - 1U] == ' ') || (value[length - 1U] == '\t')))
    {
        length--;
    }

    if ((length == 0U) || (length >= destination_size))
    {
        destination[0] = '\0';
        return 0U;
    }

    memcpy(destination, value, length);
    destination[length] = '\0';

    return 1U;
}

static uint8_t HttpFile_IsLeapYear(uint32_t year)
{
    if ((year % 400U) == 0U)
    {
        return 1U;
    }

    if ((year % 100U) == 0U)
    {
        return 0U;
    }

    return ((year % 4U) == 0U) ? 1U : 0U;
}

static uint8_t HttpFile_Parse2Digits(const char *text, uint32_t *value)
{
    if ((text == NULL) || (value == NULL))
    {
        return 0U;
    }

    if ((text[0] < '0') || (text[0] > '9') || (text[1] < '0') || (text[1] > '9'))
    {
        return 0U;
    }

    *value = (uint32_t)((text[0] - '0') * 10) + (uint32_t)(text[1] - '0');
    return 1U;
}

static uint8_t HttpFile_Parse4Digits(const char *text, uint32_t *value)
{
    uint32_t parsed;
    uint32_t i;

    if ((text == NULL) || (value == NULL))
    {
        return 0U;
    }

    parsed = 0U;

    for (i = 0U; i < 4U; i++)
    {
        if ((text[i] < '0') || (text[i] > '9'))
        {
            return 0U;
        }

        parsed = (parsed * 10U) + (uint32_t)(text[i] - '0');
    }

    *value = parsed;
    return 1U;
}

static uint8_t HttpFile_ParseHttpDate(const char *date_text, uint32_t *unix_seconds)
{
    static const char months[12][4] =
    {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    static const uint16_t days_before_month[12] =
    {
        0U, 31U, 59U, 90U, 120U, 151U,
        181U, 212U, 243U, 273U, 304U, 334U
    };

    uint32_t day;
    uint32_t month;
    uint32_t year;
    uint32_t hour;
    uint32_t minute;
    uint32_t second;
    uint32_t y;
    uint64_t days;
    uint64_t seconds;
    uint32_t i;

    if ((date_text == NULL) || (unix_seconds == NULL) || (strlen(date_text) != 29U))
    {
        return 0U;
    }

    if ((date_text[3] != ',') || (date_text[4] != ' ') || (date_text[7] != ' ') ||
        (date_text[11] != ' ') || (date_text[16] != ' ') || (date_text[19] != ':') ||
        (date_text[22] != ':') || (date_text[25] != ' '))
    {
        return 0U;
    }

    if ((HttpFile_Parse2Digits(&date_text[5], &day) == 0U) ||
        (HttpFile_Parse4Digits(&date_text[12], &year) == 0U) ||
        (HttpFile_Parse2Digits(&date_text[17], &hour) == 0U) ||
        (HttpFile_Parse2Digits(&date_text[20], &minute) == 0U) ||
        (HttpFile_Parse2Digits(&date_text[23], &second) == 0U))
    {
        return 0U;
    }

    month = 0U;

    for (i = 0U; i < 12U; i++)
    {
        if (HttpFile_StrNicmp(&date_text[8], months[i], 3U) == 0)
        {
            month = i + 1U;
            break;
        }
    }

    if ((month == 0U) || (year < 1970U) || (day == 0U) || (day > 31U) ||
        (hour > 23U) || (minute > 59U) || (second > 59U) ||
        (HttpFile_StrNicmp(&date_text[26], "GMT", 3U) != 0))
    {
        return 0U;
    }

    days = 0U;

    for (y = 1970U; y < year; y++)
    {
        days += (HttpFile_IsLeapYear(y) != 0U) ? 366U : 365U;
    }

    days += days_before_month[month - 1U];

    if ((month > 2U) && (HttpFile_IsLeapYear(year) != 0U))
    {
        days++;
    }

    days += day - 1U;

    seconds = (days * 86400ULL) + ((uint64_t)hour * 3600ULL) + ((uint64_t)minute * 60ULL) + second;

    if (seconds > 0xFFFFFFFFULL)
    {
        return 0U;
    }

    *unix_seconds = (uint32_t)seconds;
    return 1U;
}

static uint8_t HttpFile_CopyLineValue(const char *buffer, const char *key, char *destination, size_t destination_size)
{
    const char *value;
    size_t length;

    if ((buffer == NULL) || (key == NULL) || (destination == NULL) || (destination_size == 0U))
    {
        return 0U;
    }

    value = strstr(buffer, key);

    if (value == NULL)
    {
        destination[0] = '\0';
        return 0U;
    }

    value += strlen(key);
    length = 0U;

    while ((value[length] != '\0') && (value[length] != '\r') && (value[length] != '\n'))
    {
        length++;
    }

    if (length >= destination_size)
    {
        destination[0] = '\0';
        return 0U;
    }

    memcpy(destination, value, length);
    destination[length] = '\0';

    return 1U;
}


static void HttpFile_DebugCapture(HttpFile_Context_t *ctx, const uint8_t *data, size_t length)
{
    size_t copy_length;

    if ((PromRW_DebugLevel < PROM_RW_DEBUG_LEVEL2) ||
        (data == NULL) ||
        (length == 0U) ||
        (ctx->DebugPreviewLength >= HTTP_FILE_DEBUG_PREVIEW_SIZE))
    {
        return;
    }

    copy_length = HTTP_FILE_DEBUG_PREVIEW_SIZE - ctx->DebugPreviewLength;
    if (copy_length > length)
    {
        copy_length = length;
    }

    memcpy(&ctx->DebugPreview[ctx->DebugPreviewLength], data, copy_length);
    ctx->DebugPreviewLength += (uint16_t)copy_length;
}

static void HttpFile_DebugDumpPreview(HttpFile_Context_t *ctx)
{
    static const char hex[] = "0123456789ABCDEF";
    char line[96];
    size_t offset;
    size_t count;
    size_t i;
    size_t pos;

    if (PromRW_DebugLevel < PROM_RW_DEBUG_LEVEL2)
    {
        return;
    }

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL2, "[HTTPDL][L2] body preview %u bytes\r\n", (unsigned int)ctx->DebugPreviewLength);

    offset = 0U;
    while (offset < ctx->DebugPreviewLength)
    {
        count = ctx->DebugPreviewLength - offset;
        if (count > 16U)
        {
            count = 16U;
        }

        pos = (size_t)snprintf(line, sizeof(line), "[HTTPDL][L2] %04X: ", (unsigned int)offset);

        for (i = 0U; (i < count) && ((pos + 3U) < sizeof(line)); i++)
        {
            uint8_t b = ctx->DebugPreview[offset + i];
            line[pos++] = hex[(b >> 4U) & 0x0FU];
            line[pos++] = hex[b & 0x0FU];
            line[pos++] = ' ';
        }

        if ((pos + 2U) < sizeof(line))
        {
            line[pos++] = '\r';
            line[pos++] = '\n';
            line[pos] = '\0';
        }

        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL2, "%s", line);
        offset += count;
    }
}


/* --------------------------------------------------------------------------
 * Streaming body and HTTP framing
 * -------------------------------------------------------------------------- */

static uint8_t HttpFile_WriteBody(HttpFile_Context_t *ctx, const uint8_t *data, uint16_t length)
{
    uint32_t written;
    FRESULT fr;

    if (length == 0U)
    {
        return 1U;
    }

    if (((uint32_t)length > (UINT32_MAX - ctx->BytesReceived)) ||
        ((ctx->MaxBytes != 0U) && ((ctx->BytesReceived > ctx->MaxBytes) || ((uint32_t)length > (ctx->MaxBytes - ctx->BytesReceived)))))
    {
        ctx->LastError = HTTP_FILE_ERROR_FILE_TOO_LARGE;
        return 0U;
    }

    if ((ctx->Operation == HTTP_FILE_OPERATION_DOWNLOAD_MODBUS) && (memchr(data, '\0', length) != NULL))
    {
        ctx->LastError = HTTP_FILE_ERROR_INVALID_CONTENT;
        return 0U;
    }

    HttpFile_DebugCapture(ctx, data, length);

    /* RTOS adaptation: SdTask owns FatFs and replies before data is released. */
    fr = SdFile_Write(ctx->storage, ctx->File, data, (uint32_t)length, &written);
    ctx->LastFatFsResult = fr;

    if ((fr != FR_OK) || (written != (uint32_t)length))
    {
        return 0U;
    }

    ctx->BytesReceived += (uint32_t)written;
    return 1U;
}


static uint8_t HttpFile_ProcessChunked(HttpFile_Context_t *ctx, const uint8_t *data, uint16_t length)
{
    uint16_t pos = 0U;

    while ((pos < length) && (ctx->TransferComplete == 0U))
    {
        if (ctx->ChunkState == HTTP_FILE_CHUNK_DATA)
        {
            uint32_t available = (uint32_t)(length - pos);
            uint32_t take = ctx->ChunkRemaining;

            if (take > available)
            {
                take = available;
            }

            if (take > 0U)
            {
                if (HttpFile_WriteBody(ctx, &data[pos], (uint16_t)take) == 0U)
                {
                    return 0U;
                }

                pos += (uint16_t)take;
                ctx->ChunkRemaining -= take;
            }

            if (ctx->ChunkRemaining == 0U)
            {
                ctx->ChunkState = HTTP_FILE_CHUNK_DATA_CR;
            }

            continue;
        }

        if ((ctx->ChunkState == HTTP_FILE_CHUNK_SIZE_LINE) ||
            (ctx->ChunkState == HTTP_FILE_CHUNK_TRAILER_LINE))
        {
            uint8_t c = data[pos++];

            if (c == '\r')
            {
                continue;
            }

            if (c == '\n')
            {
                ctx->ChunkLine[ctx->ChunkLineLength] = '\0';

                if (ctx->ChunkState == HTTP_FILE_CHUNK_SIZE_LINE)
                {
                    uint32_t chunk_size;

                    if (HttpFile_ParseChunkSize(ctx->ChunkLine, &chunk_size) == 0U)
                    {
                        ctx->LastError = HTTP_FILE_ERROR_CHUNKED;
                        return 0U;
                    }

                    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL2, "[HTTPDL][L2] chunk size=%lu\r\n", (unsigned long)chunk_size);

                    ctx->ChunkLineLength = 0U;

                    if (chunk_size == 0U)
                    {
                        ctx->ChunkState = HTTP_FILE_CHUNK_TRAILER_LINE;
                    }
                    else
                    {
                        if ((ctx->BytesReceived > ctx->MaxBytes) ||
                            (chunk_size > (ctx->MaxBytes - ctx->BytesReceived)))
                        {
                            ctx->LastError = HTTP_FILE_ERROR_FILE_TOO_LARGE;
                            return 0U;
                        }
                        ctx->ChunkRemaining = chunk_size;
                        ctx->ChunkState = HTTP_FILE_CHUNK_DATA;
                    }
                }
                else
                {
                    /* Empty trailer line terminates a chunked response. */
                    if (ctx->ChunkLineLength == 0U)
                    {
                        ctx->ChunkState = HTTP_FILE_CHUNK_DONE;
                        ctx->TransferComplete = 1U;
                    }
                    else
                    {
                        ctx->ChunkLineLength = 0U;
                    }
                }

                continue;
            }

            if ((ctx->ChunkLineLength + 1U) >= HTTP_FILE_CHUNK_LINE_SIZE)
            {
                ctx->LastError = HTTP_FILE_ERROR_CHUNKED;
                return 0U;
            }

            ctx->ChunkLine[ctx->ChunkLineLength++] = (char)c;
            continue;
        }

        if (ctx->ChunkState == HTTP_FILE_CHUNK_DATA_CR)
        {
            if (data[pos++] != '\r')
            {
                ctx->LastError = HTTP_FILE_ERROR_CHUNKED;
                return 0U;
            }

            ctx->ChunkState = HTTP_FILE_CHUNK_DATA_LF;
            continue;
        }

        if (ctx->ChunkState == HTTP_FILE_CHUNK_DATA_LF)
        {
            if (data[pos++] != '\n')
            {
                ctx->LastError = HTTP_FILE_ERROR_CHUNKED;
                return 0U;
            }

            ctx->ChunkState = HTTP_FILE_CHUNK_SIZE_LINE;
            continue;
        }

        if (ctx->ChunkState == HTTP_FILE_CHUNK_DONE)
        {
            ctx->TransferComplete = 1U;
            break;
        }
    }

    return 1U;
}

static uint8_t HttpFile_ProcessBody(HttpFile_Context_t *ctx, const uint8_t *data, uint16_t length)
{
    if (ctx->Operation == HTTP_FILE_OPERATION_CHECK_MODBUS)
    {
        return 1U;
    }

    if ((data == NULL) || (length == 0U))
    {
        return 1U;
    }

    if (ctx->BodyMode == HTTP_FILE_BODY_CHUNKED)
    {
        return HttpFile_ProcessChunked(ctx, data, length);
    }

    if (ctx->BodyMode == HTTP_FILE_BODY_CONTENT_LENGTH)
    {
        uint32_t remaining;
        uint16_t write_length = length;

        if (ctx->BytesReceived >= ctx->ExpectedBytes)
        {
            ctx->TransferComplete = 1U;
            return 1U;
        }

        remaining = ctx->ExpectedBytes - ctx->BytesReceived;
        if ((uint32_t)write_length > remaining)
        {
            write_length = (uint16_t)remaining;
        }

        if (HttpFile_WriteBody(ctx, data, write_length) == 0U)
        {
            return 0U;
        }

        if (ctx->BytesReceived == ctx->ExpectedBytes)
        {
            ctx->TransferComplete = 1U;
        }

        return 1U;
    }

    return HttpFile_WriteBody(ctx, data, length);
}

static uint8_t HttpFile_ParseHeaders(HttpFile_Context_t *ctx)
{
    const char *value;
    const char *space;
    uint32_t content_length;
    int status;

    ctx->Header[ctx->HeaderLength] = '\0';

    if (strncmp(ctx->Header, "HTTP/1.", 7U) != 0)
    {
        ctx->LastError = HTTP_FILE_ERROR_BAD_HTTP;
        return 0U;
    }

    space = strchr(ctx->Header, ' ');

    if ((space == NULL) || (strlen(space) < 4U))
    {
        ctx->LastError = HTTP_FILE_ERROR_BAD_HTTP;
        return 0U;
    }

    status = 0;

    if ((space[1] >= '0') && (space[1] <= '9') &&
        (space[2] >= '0') && (space[2] <= '9') &&
        (space[3] >= '0') && (space[3] <= '9'))
    {
        status = ((space[1] - '0') * 100) + ((space[2] - '0') * 10) + (space[3] - '0');
    }

    if (status == 0)
    {
        ctx->LastError = HTTP_FILE_ERROR_BAD_HTTP;
        return 0U;
    }

    ctx->LastHttpStatus = (uint16_t)status;

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[HTTPDL][L1] HTTP status=%u\r\n", (unsigned int)ctx->LastHttpStatus);

    if (PromRW_DebugLevel >= PROM_RW_DEBUG_LEVEL2)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL2, "[HTTPDL][L2] headers:\r\n%s", ctx->Header);
    }

    if (ctx->LastHttpStatus != 200U)
    {
        ctx->LastError = HTTP_FILE_ERROR_HTTP_STATUS;
        return 0U;
    }

    ctx->ServerETagValid = HttpFile_CopyHeaderValue(ctx, "ETag", ctx->ServerETag, sizeof(ctx->ServerETag));
    ctx->ServerDateValid = HttpFile_CopyHeaderValue(ctx, "Last-Modified", ctx->ServerDate, sizeof(ctx->ServerDate));

    if (ctx->ServerDateValid != 0U)
    {
        if (HttpFile_ParseHttpDate(ctx->ServerDate, &ctx->ServerUnix) == 0U)
        {
            ctx->ServerDateValid = 0U;
            ctx->ServerUnix = 0U;
        }
    }

    value = HttpFile_FindHeaderValue(ctx, "Content-Length");
    ctx->ServerLengthValid = 0U;

    if (value != NULL)
    {
        if (HttpFile_ParseUint32(value, &content_length) == 0U)
        {
            ctx->LastError = HTTP_FILE_ERROR_CONTENT_LENGTH;
            return 0U;
        }

        ctx->ExpectedBytes = content_length;
        ctx->ServerLengthValid = 1U;

        if ((ctx->MaxBytes != 0U) && (content_length > ctx->MaxBytes))
        {
            ctx->LastError = HTTP_FILE_ERROR_FILE_TOO_LARGE;
            return 0U;
        }

        if ((ctx->Operation != HTTP_FILE_OPERATION_DOWNLOAD) && (content_length == 0U))
        {
            ctx->LastError = HTTP_FILE_ERROR_INVALID_CONTENT;
            return 0U;
        }
    }

    if (ctx->Operation == HTTP_FILE_OPERATION_CHECK_MODBUS)
    {
        ctx->TransferComplete = 1U;
        return 1U;
    }

    /* We store the decoded file body as received, not a compressed stream.
     * Reject unsupported content/transfer codings rather than installing
     * unusable data. HEAD has no body and was handled above. */
    value = HttpFile_FindHeaderValue(ctx, "Content-Encoding");
    if ((value != NULL) && (HttpFile_HeaderValueEquals(value, "identity") == 0U))
    {
        ctx->LastError = HTTP_FILE_ERROR_BAD_HTTP;
        return 0U;
    }

    value = HttpFile_FindHeaderValue(ctx, "Transfer-Encoding");
    if (value != NULL)
    {
        if ((HttpFile_HeaderValueEquals(value, "chunked") == 0U) ||
            (ctx->ServerLengthValid != 0U))
        {
            ctx->LastError = HTTP_FILE_ERROR_BAD_HTTP;
            return 0U;
        }
        ctx->BodyMode = HTTP_FILE_BODY_CHUNKED;
        ctx->ExpectedBytes = 0U;
        ctx->ServerLengthValid = 0U;
        ctx->ChunkState = HTTP_FILE_CHUNK_SIZE_LINE;
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[HTTPDL][L1] body mode=chunked\r\n");
        return 1U;
    }

    if (ctx->ServerLengthValid != 0U)
    {
        ctx->BodyMode = HTTP_FILE_BODY_CONTENT_LENGTH;
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[HTTPDL][L1] body mode=content-length bytes=%lu\r\n", (unsigned long)ctx->ExpectedBytes);

        if (ctx->ExpectedBytes == 0U)
        {
            ctx->TransferComplete = 1U;
        }

        return 1U;
    }

    ctx->BodyMode = HTTP_FILE_BODY_IDENTITY;
    ctx->ExpectedBytes = 0U;
    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[HTTPDL][L1] body mode=connection-close\r\n");
    return 1U;
}


static uint8_t HttpFile_ProcessIncoming(HttpFile_Context_t *ctx, const uint8_t *data, uint16_t length)
{
    uint16_t pos = 0U;

    while (pos < length)
    {
        if (ctx->HeaderComplete == 0U)
        {
            uint8_t c = data[pos++];

            if ((ctx->HeaderLength + 1U) >= HTTP_FILE_HEADER_BUFFER_SIZE)
            {
                ctx->LastError = HTTP_FILE_ERROR_HEADER_TOO_LARGE;
                return 0U;
            }

            ctx->Header[ctx->HeaderLength++] = (char)c;

            switch (ctx->HeaderEndState)
            {
                case 0U:
                    ctx->HeaderEndState = (c == '\r') ? 1U : 0U;
                    break;

                case 1U:
                    ctx->HeaderEndState = (c == '\n') ? 2U : ((c == '\r') ? 1U : 0U);
                    break;

                case 2U:
                    ctx->HeaderEndState = (c == '\r') ? 3U : 0U;
                    break;

                case 3U:
                    if (c == '\n')
                    {
                        ctx->HeaderComplete = 1U;
                        ctx->HeaderEndState = 4U;
                        ctx->Header[ctx->HeaderLength] = '\0';

                        if (HttpFile_ParseHeaders(ctx) == 0U)
                        {
                            return 0U;
                        }
                    }
                    else
                    {
                        ctx->HeaderEndState = 0U;
                    }
                    break;

                default:
                    break;
            }

            continue;
        }

        if (HttpFile_ProcessBody(ctx, &data[pos], (uint16_t)(length - pos)) == 0U)
        {
            if (ctx->LastError == HTTP_FILE_ERROR_NONE)
            {
                ctx->LastError = HTTP_FILE_ERROR_FILE_WRITE;
            }
            return 0U;
        }

        pos = length;
    }

    return 1U;
}

/* Initialize caller-owned state. A context is never reinitialized while its
 * connection, SD handle or staged file is still owned by the caller. */
void HttpFile_Init(HttpFile_Context_t *ctx, SdFile_Client_t *storage)
{
    if (ctx != NULL)
    {
        memset(ctx, 0, sizeof(*ctx));
        ctx->storage = storage;
        ctx->Result = HTTP_FILE_RESULT_IDLE;
    }
}

/* A missing file is a normal condition. All other storage errors must be
 * distinguished from 'not present' so an inaccessible active file is never
 * mistaken for an empty configuration. Directory names are rejected. */
/* --------------------------------------------------------------------------
 * On-card staging and server version checks
 * -------------------------------------------------------------------------- */

static FRESULT HttpFile_Exists(HttpFile_Context_t *ctx, const TCHAR *path, uint8_t *exists, FSIZE_t *size)
{
    BYTE attributes = 0U;
    FRESULT fr;
    *exists = 0U;
    fr = SdFile_Stat(ctx->storage, path, size, &attributes);
    if (fr == FR_NO_FILE)
    {
        return FR_OK;
    }
    if (fr != FR_OK)
    {
        return fr;
    }
    if ((attributes & AM_DIR) != 0U)
    {
        return FR_INVALID_NAME;
    }
    *exists = 1U;
    return FR_OK;
}

/* Idempotent removal of a reserved staging or backup filename. */
static FRESULT HttpFile_DeleteIfPresent(HttpFile_Context_t *ctx, const TCHAR *path)
{
    FRESULT fr = SdFile_Delete(ctx->storage, path);
    return (fr == FR_NO_FILE) ? FR_OK : fr;
}

/* Load the existing metadata format without any direct FatFs calls. A missing
 * version is not a storage error; it simply forces a fresh GET. */
static FRESULT HttpFile_LoadLocalVersion(HttpFile_Context_t *ctx, uint32_t *unix_seconds, uint8_t *unix_valid, char *etag, size_t etag_size, uint8_t *etag_valid, uint8_t *present)
{
    uint32_t file_id, read_count;
    FRESULT fr, close_fr;
    char buffer[HTTP_FILE_VERSION_BUFFER_SIZE];
    const char *unix_text;

    *unix_seconds = 0U;
    *unix_valid = 0U;
    *etag_valid = 0U;
    *present = 0U;
    etag[0] = '\0';
    fr = SdFile_Open(ctx->storage, HTTP_FILE_MODBUS_VER_PATH, FA_READ, &file_id);
    if (fr == FR_NO_FILE)
    {
        return FR_OK;
    }
    if (fr != FR_OK)
    {
        return fr;
    }
    fr = SdFile_Read(ctx->storage, file_id, buffer, sizeof(buffer) - 1U, &read_count);
    close_fr = SdFile_Close(ctx->storage, file_id);
    if ((fr != FR_OK) || (close_fr != FR_OK))
    {
        return (fr != FR_OK) ? fr : close_fr;
    }
    buffer[read_count] = '\0';
    unix_text = strstr(buffer, "UNIX=");
    if ((unix_text != NULL) && (HttpFile_ParseUint32(unix_text + 5U, unix_seconds) != 0U) && (*unix_seconds != 0U))
    {
        *unix_valid = 1U;
    }
    if ((HttpFile_CopyLineValue(buffer, "ETAG=", etag, etag_size) != 0U) && (etag[0] != '\0'))
    {
        *etag_valid = 1U;
    }
    *present = 1U;
    return FR_OK;
}

/* Retain the verified update policy: file existence and length, ETag and
 * increasing Last-Modified; no server validators forces a fresh download. */
static FRESULT HttpFile_ModbusUpdateRequired(HttpFile_Context_t *ctx, uint8_t *update_required)
{
    FRESULT fr;
    FSIZE_t size = 0U;
    uint8_t exists, local_version_present, local_unix_valid, local_etag_valid;
    uint32_t local_unix;
    char local_etag[HTTP_FILE_ETAG_SIZE];

    *update_required = 0U;
    fr = HttpFile_Exists(ctx, HTTP_FILE_MODBUS_SD_PATH, &exists, &size);
    if (fr != FR_OK)
    {
        return fr;
    }
    if ((exists == 0U) || (size == 0U))
    {
        *update_required = 1U;
        return FR_OK;
    }
    fr = HttpFile_LoadLocalVersion(ctx, &local_unix, &local_unix_valid, local_etag, sizeof(local_etag), &local_etag_valid, &local_version_present);
    if (fr != FR_OK)
    {
        return fr;
    }
    if (((ctx->ServerLengthValid != 0U) && ((uint32_t)size != ctx->ExpectedBytes)) || (local_version_present == 0U))
    {
        *update_required = 1U;
    }
    if ((ctx->ServerETagValid != 0U) && ((local_etag_valid == 0U) || (strcmp(ctx->ServerETag, local_etag) != 0)))
    {
        *update_required = 1U;
    }
    if ((ctx->ServerDateValid != 0U) && ((local_unix_valid == 0U) || (ctx->ServerUnix > local_unix)))
    {
        *update_required = 1U;
    }
    if ((ctx->ServerETagValid == 0U) && (ctx->ServerDateValid == 0U))
    {
        *update_required = 1U;
    }
    return FR_OK;
}

/* Release the Netconn from its owner task, not from a raw TCP callback.
 * netconn_delete frees the object only on ERR_OK. Retain the pointer if
 * allocation pressure prevents deletion; a later request retries cleanup. */
static err_t HttpFile_ReleaseConnection(HttpFile_Context_t *ctx)
{
    err_t err = ERR_OK;
    uint32_t attempt;
    if (ctx->connection != NULL)
    {
        for (attempt = 0U; attempt < 3U; ++attempt)
        {
            err = netconn_delete(ctx->connection);
            if (err == ERR_OK)
            {
                ctx->connection = NULL;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10U));
        }
    }
    return err;
}

/* Close any open logical SD handle. An unsuccessful close can be retried
 * after the SD service invalidates/remounts the card. */
static FRESULT HttpFile_CloseStage(HttpFile_Context_t *ctx)
{
    FRESULT fr = FR_OK;
    if (ctx->FileOpen != 0U)
    {
        fr = SdFile_Close(ctx->storage, ctx->File);
        if ((fr == FR_OK) || (fr == FR_INVALID_OBJECT) || (fr == FR_NOT_READY) || (fr == FR_DISK_ERR))
        {
            ctx->FileOpen = 0U;
            ctx->File = 0U;
        }
    }
    return fr;
}

/* A staged/failed transfer may only delete its own temporary file. The
 * original active YAML and version metadata are not touched here. */
FRESULT HttpFile_DiscardStaged(HttpFile_Context_t *ctx)
{
    FRESULT fr;
    if ((ctx == NULL) || (ctx->storage == NULL) || (ctx->Busy != 0U) || (ctx->RecoveryRequired != 0U))
    {
        return FR_INVALID_PARAMETER;
    }
    if (HttpFile_ReleaseConnection(ctx) != ERR_OK)
    {
        ctx->CleanupPending = 1U;
        return FR_TIMEOUT;
    }
    fr = HttpFile_CloseStage(ctx);
    if (fr == FR_INVALID_OBJECT)
    {
        fr = FR_OK;
    }
    if ((fr == FR_OK) && (ctx->TempPath[0] != '\0') && ((ctx->Staged != 0U) || (ctx->CleanupPending != 0U)))
    {
        fr = HttpFile_DeleteIfPresent(ctx, ctx->TempPath);
    }
    ctx->LastFatFsResult = fr;
    if (fr == FR_OK)
    {
        ctx->Staged = 0U;
        ctx->CleanupPending = 0U;
        ctx->TempPath[0] = '\0';
    }
    else
    {
        ctx->CleanupPending = 1U;
    }
    return fr;
}

/* --------------------------------------------------------------------------
 * Blocking HTTP transport (one Netconn owned by the calling task)
 * -------------------------------------------------------------------------- */

static HttpFile_Error_t HttpFile_SendRequest(HttpFile_Context_t *ctx)
{
    char request[HTTP_FILE_REQUEST_BUFFER_SIZE];
    const char *method = (ctx->Operation == HTTP_FILE_OPERATION_CHECK_MODBUS) ? "HEAD" : "GET";
    int request_length;
    size_t request_sent = 0U;
    size_t bytes_written;
    err_t err;

    const char *request_format =
        "%s %s HTTP/1.1\r\n"
        "Host: %s:%u\r\n"
        "User-Agent: STM32H723\r\n"
        "Accept: */*\r\n"
        "Accept-Encoding: identity\r\n"
        "Connection: close\r\n\r\n";

    request_length = snprintf(request, sizeof(request), request_format, method, ctx->RemotePath, ctx->ServerIp, (unsigned int)ctx->Port);
    if ((request_length <= 0) || ((size_t)request_length >= sizeof(request)))
    {
        return HTTP_FILE_ERROR_ARGUMENT;
    }
    /* lwIP 2.2.1 requires bytes_written when send_timeout is enabled.
     * A successful timed write can send only part of the HTTP request. */
    while (request_sent < (size_t)request_length)
    {
        bytes_written = 0U;
        err = netconn_write_partly(ctx->connection, &request[request_sent], (size_t)request_length - request_sent, NETCONN_COPY, &bytes_written);
        if ((err == ERR_OK) && (bytes_written == 0U))
        {
            err = ERR_TIMEOUT;
        }
        ctx->LastTcpError = err;
        if ((err != ERR_OK) || (bytes_written > ((size_t)request_length - request_sent)))
        {
            return (err == ERR_TIMEOUT) ? HTTP_FILE_ERROR_TIMEOUT : HTTP_FILE_ERROR_TCP_WRITE;
        }
        request_sent += bytes_written;
    }

    return HTTP_FILE_ERROR_NONE;
}

/* Process one complete response, releasing every netbuf before returning.
 * The SD client waits for each write before the Ethernet payload is released. */
static HttpFile_Error_t HttpFile_ReceiveResponse(HttpFile_Context_t *ctx)
{
    struct netbuf *buffer = NULL;
    void *payload;
    u16_t length;
    err_t err;
    HttpFile_Error_t error;

    while (ctx->TransferComplete == 0U)
    {
        buffer = NULL;
        err = netconn_recv(ctx->connection, &buffer);
        ctx->LastTcpError = err;
        if (err == ERR_CLSD)
        {
            /* An orderly FIN is a valid delimiter only for identity bodies.
             * Content-Length and chunked responses must have completed. */
            if ((ctx->HeaderComplete == 0U) || (ctx->BodyMode != HTTP_FILE_BODY_IDENTITY))
            {
                error = HTTP_FILE_ERROR_TRUNCATED;
                goto receive_failed;
            }
            ctx->TransferComplete = 1U;
            break;
        }
        if ((err != ERR_OK) || (buffer == NULL))
        {
            error = (err == ERR_TIMEOUT) ? HTTP_FILE_ERROR_TIMEOUT : HTTP_FILE_ERROR_TCP;
            goto receive_failed;
        }
        netbuf_first(buffer);
        do
        {
            err = netbuf_data(buffer, &payload, &length);
            if (err != ERR_OK)
            {
                ctx->LastTcpError = err;
                error = HTTP_FILE_ERROR_TCP;
                goto receive_failed;
            }
            if (HttpFile_ProcessIncoming(ctx, (const uint8_t *)payload, length) == 0U)
            {
                error = (ctx->LastError != HTTP_FILE_ERROR_NONE) ? ctx->LastError : HTTP_FILE_ERROR_FILE_WRITE;
                goto receive_failed;
            }
            /* The blocking SD service has finished using payload before
             * we advance or release the corresponding netbuf. */
        } while ((ctx->TransferComplete == 0U) && (netbuf_next(buffer) >= 0));
        netbuf_delete(buffer);
        buffer = NULL;
    }

    return HTTP_FILE_ERROR_NONE;

receive_failed:
    if (buffer != NULL)
    {
        netbuf_delete(buffer);
    }
    return error;
}

/* Stream one complete HTTP transaction in task context. All network waits
 * block only this application. The original HTTP parser consumes individual
 * contiguous netbuf pieces and calls the synchronous SD queue client. */
static HttpFile_Result_t HttpFile_Run(HttpFile_Context_t *ctx, const char *server_ip, uint16_t port, const char *remote_path, const char *staging_path, uint32_t max_bytes, HttpFile_Operation_t operation)
{
    ip_addr_t address;
    err_t err;
    FRESULT fr;
    SdFile_Client_t *storage;
    uint8_t update_required;
    HttpFile_Error_t error = HTTP_FILE_ERROR_NONE;

    if ((ctx == NULL) || (ctx->storage == NULL))
    {
        return HTTP_FILE_RESULT_FAILED;
    }
    if ((ctx->Busy != 0U) || (ctx->Staged != 0U) || (ctx->CleanupPending != 0U) || (ctx->RecoveryRequired != 0U))
    {
        ctx->LastError = HTTP_FILE_ERROR_BUSY;
        return HTTP_FILE_RESULT_FAILED;
    }
    if (HttpFile_ReleaseConnection(ctx) != ERR_OK)
    {
        ctx->LastError = HTTP_FILE_ERROR_TCP;
        ctx->Result = HTTP_FILE_RESULT_FAILED;
        return ctx->Result;
    }
    if ((server_ip == NULL) ||
        (remote_path == NULL) ||
        (port == 0U) ||
        (max_bytes == 0U) ||
        (remote_path[0] != '/') ||
        (strchr(remote_path, '\r') != NULL) ||
        (strchr(remote_path, '\n') != NULL) ||
        (strlen(server_ip) >= sizeof(ctx->ServerIp)) ||
        (strlen(remote_path) >= sizeof(ctx->RemotePath)) ||
        ((operation != HTTP_FILE_OPERATION_CHECK_MODBUS) &&
         ((staging_path == NULL) ||
          (strlen(staging_path) >= sizeof(ctx->TempPath)) ||
          (strncmp(staging_path, "0:/", 3U) != 0))))
    {
        ctx->LastError = HTTP_FILE_ERROR_ARGUMENT;
        ctx->Result = HTTP_FILE_RESULT_FAILED;
        return ctx->Result;
    }
    if (ipaddr_aton(server_ip, &address) == 0)
    {
        ctx->LastError = HTTP_FILE_ERROR_BAD_IP;
        ctx->Result = HTTP_FILE_RESULT_FAILED;
        return ctx->Result;
    }

    storage = ctx->storage;
    HttpFile_Init(ctx, storage);
    strcpy(ctx->ServerIp, server_ip);
    strcpy(ctx->RemotePath, remote_path);
    ctx->Port = port;
    ctx->Operation = operation;
    ctx->MaxBytes = max_bytes;
    ctx->Busy = 1U;
    ctx->Result = HTTP_FILE_RESULT_IN_PROGRESS;

    if (operation != HTTP_FILE_OPERATION_CHECK_MODBUS)
    {
        strcpy(ctx->TempPath, staging_path);
        /* CREATE_ALWAYS affects only the reserved staging path. */
        fr = SdFile_Open(ctx->storage, ctx->TempPath, FA_CREATE_ALWAYS | FA_WRITE, &ctx->File);
        ctx->LastFatFsResult = fr;
        if (fr != FR_OK)
        {
            /* No successful open: do not delete a path another peer owns. */
            error = HTTP_FILE_ERROR_FILE_OPEN;
            goto failed;
        }
        ctx->FileOpen = 1U;
        ctx->CleanupPending = 1U;
    }

    ctx->connection = netconn_new(NETCONN_TCP);
    if (ctx->connection == NULL)
    {
        error = HTTP_FILE_ERROR_TCP_NEW;
        ctx->LastTcpError = ERR_MEM;
        goto failed;
    }
    netconn_set_recvtimeout(ctx->connection, HTTP_FILE_TIMEOUT_MS);
    netconn_set_sendtimeout(ctx->connection, HTTP_FILE_TIMEOUT_MS);
    /* Blocking connect is governed by lwIP's SYN retry policy; send/receive
     * timeouts do not create a separate 30-second connection deadline. */
    err = netconn_connect(ctx->connection, &address, port);
    ctx->LastTcpError = err;
    if (err != ERR_OK)
    {
        error = HTTP_FILE_ERROR_TCP_CONNECT;
        goto failed;
    }
    error = HttpFile_SendRequest(ctx);
    if (error != HTTP_FILE_ERROR_NONE)
    {
        goto failed;
    }

    error = HttpFile_ReceiveResponse(ctx);
    if (error != HTTP_FILE_ERROR_NONE)
    {
        goto failed;
    }

    err = HttpFile_ReleaseConnection(ctx);
    if (err != ERR_OK)
    {
        ctx->LastTcpError = err;
        error = HTTP_FILE_ERROR_TCP;
        goto failed;
    }
    if (operation == HTTP_FILE_OPERATION_CHECK_MODBUS)
    {
        fr = HttpFile_ModbusUpdateRequired(ctx, &update_required);
        ctx->LastFatFsResult = fr;
        if (fr != FR_OK)
        {
            error = HTTP_FILE_ERROR_FILE_OPEN;
            goto failed;
        }
        ctx->Result = (update_required != 0U) ? HTTP_FILE_RESULT_UPDATE_REQUIRED : HTTP_FILE_RESULT_UNCHANGED;
    }
    else
    {
        if ((operation == HTTP_FILE_OPERATION_DOWNLOAD_MODBUS) && (ctx->BytesReceived == 0U))
        {
            error = HTTP_FILE_ERROR_INVALID_CONTENT;
            goto failed;
        }
        fr = SdFile_Sync(ctx->storage, ctx->File);
        ctx->LastFatFsResult = fr;
        if (fr != FR_OK)
        {
            error = HTTP_FILE_ERROR_FILE_SYNC;
            goto failed;
        }
        fr = HttpFile_CloseStage(ctx);
        ctx->LastFatFsResult = fr;
        if (fr != FR_OK)
        {
            error = HTTP_FILE_ERROR_FILE_CLOSE;
            goto failed;
        }
        /* Transfer complete; do not activate the file until validation. */
        ctx->Staged = 1U;
        ctx->CleanupPending = 0U;
        ctx->Result = HTTP_FILE_RESULT_SUCCESS;
        HttpFile_DebugDumpPreview(ctx);
    }
    ctx->LastError = HTTP_FILE_ERROR_NONE;
    ctx->LastTcpError = ERR_OK;
    ctx->Busy = 0U;
    return ctx->Result;

failed:
    (void)HttpFile_ReleaseConnection(ctx);
    ctx->Busy = 0U;
    if (ctx->CleanupPending != 0U)
    {
        FRESULT original_fr = ctx->LastFatFsResult;
        (void)HttpFile_DiscardStaged(ctx);
        /* Keep the original operation error visible in the debugger. */
        if (original_fr != FR_OK)
        {
            ctx->LastFatFsResult = original_fr;
        }
    }
    ctx->LastError = error;
    ctx->Result = HTTP_FILE_RESULT_FAILED;
    return ctx->Result;
}

/* Convenience wrappers use the established server and on-card filenames. */
HttpFile_Result_t HttpFile_CheckModbusYml(HttpFile_Context_t *ctx)
{
    return HttpFile_Run(ctx, HTTP_FILE_MODBUS_IP, HTTP_FILE_MODBUS_PORT, HTTP_FILE_MODBUS_PATH, NULL, HTTP_FILE_MODBUS_MAX_BYTES, HTTP_FILE_OPERATION_CHECK_MODBUS);
}

HttpFile_Result_t HttpFile_DownloadModbusYml(HttpFile_Context_t *ctx)
{
    return HttpFile_Run(ctx, HTTP_FILE_MODBUS_IP, HTTP_FILE_MODBUS_PORT, HTTP_FILE_MODBUS_PATH, HTTP_FILE_MODBUS_TEMP_PATH, HTTP_FILE_MODBUS_MAX_BYTES, HTTP_FILE_OPERATION_DOWNLOAD_MODBUS);
}

/* Generic callers must reserve a unique staging path. This API never renames
 * or installs the file, and rejects Taban's known active/transaction paths. */
HttpFile_Result_t HttpFile_DownloadToSD(HttpFile_Context_t *ctx, const char *server_ip, uint16_t port, const char *remote_path, const char *staging_path, uint32_t max_bytes)
{
    const char *reserved[] =
    {
        HTTP_FILE_MODBUS_SD_PATH,
        HTTP_FILE_MODBUS_VER_PATH,
        HTTP_FILE_MODBUS_TEMP_PATH,
        HTTP_FILE_MODBUS_BAK_PATH,
        HTTP_FILE_VERSION_TMP_PATH,
        HTTP_FILE_VERSION_BAK_PATH,
        "0:/DATA/LOG.CSV"
    };
    size_t i;
    if ((staging_path == NULL) || (strstr(staging_path, "..") != NULL) || (strchr(staging_path, '\\') != NULL))
    {
        if (ctx != NULL)
        {
            ctx->LastError = HTTP_FILE_ERROR_ARGUMENT;
        }
        return HTTP_FILE_RESULT_FAILED;
    }
    for (i = 0U; i < sizeof(reserved) / sizeof(reserved[0]); ++i)
    {
        if ((strlen(staging_path) == strlen(reserved[i])) &&
            (HttpFile_StrNicmp(staging_path, reserved[i], strlen(reserved[i])) == 0))
        {
            if (ctx != NULL)
            {
                ctx->LastError = HTTP_FILE_ERROR_ARGUMENT;
            }
            return HTTP_FILE_RESULT_FAILED;
        }
    }
    return HttpFile_Run(ctx, server_ip, port, remote_path, staging_path, max_bytes, HTTP_FILE_OPERATION_DOWNLOAD);
}

/* --------------------------------------------------------------------------
 * Config transaction: recovery, metadata, and validated commit
 * -------------------------------------------------------------------------- */

/* Recover an interrupted configuration transaction using existing filenames.
 * VTP is written/synced BEFORE any active-file rename. Its presence means
 * the metadata commit point was not reached. If a prior YAML backup exists,
 * restore it; otherwise leave the only active YAML intact. Invalidate version
 * metadata when its correspondence cannot be proven, forcing a fresh HEAD/GET.
 * These are conservative recovery rules, not an atomic multi-file filesystem
 * transaction; physical power-cut behavior must be verified on the target. */
FRESULT HttpFile_RecoverModbusYml(HttpFile_Context_t *ctx)
{
    uint8_t marker, yaml_backup, version_backup, active;
    FSIZE_t active_size = 0U;
    FRESULT fr;
    if ((ctx == NULL) || (ctx->storage == NULL) || (ctx->Busy != 0U) || (ctx->FileOpen != 0U))
    {
        return FR_INVALID_PARAMETER;
    }
    fr = HttpFile_Exists(ctx, HTTP_FILE_VERSION_TMP_PATH, &marker, NULL);
    if (fr != FR_OK)
    {
        goto done;
    }
    fr = HttpFile_Exists(ctx, HTTP_FILE_MODBUS_BAK_PATH, &yaml_backup, NULL);
    if (fr != FR_OK)
    {
        goto done;
    }
    fr = HttpFile_Exists(ctx, HTTP_FILE_VERSION_BAK_PATH, &version_backup, NULL);
    if (fr != FR_OK)
    {
        goto done;
    }
    if ((marker == 0U) && (yaml_backup == 0U) && (version_backup == 0U))
    {
        fr = FR_OK;
        goto done;
    }
    fr = HttpFile_Exists(ctx, HTTP_FILE_MODBUS_SD_PATH, &active, &active_size);
    if (fr != FR_OK)
    {
        goto done;
    }

    if ((marker != 0U) || (active == 0U) || (active_size == 0U))
    {
        /* Incomplete commit or missing active YAML: prefer the previous
         * configuration if it still exists. Do not delete the only copy. */
        if (yaml_backup != 0U)
        {
            if (active != 0U)
            {
                fr = HttpFile_DeleteIfPresent(ctx, HTTP_FILE_MODBUS_SD_PATH);
                if (fr != FR_OK)
                {
                    goto done;
                }
            }
            fr = SdFile_Rename(ctx->storage, HTTP_FILE_MODBUS_BAK_PATH, HTTP_FILE_MODBUS_SD_PATH);
            if (fr != FR_OK)
            {
                goto done;
            }
        }
        /* Restore old version if we can establish the old YAML was restored;
         * otherwise discard uncertain metadata and force a later refresh. */
        fr = HttpFile_DeleteIfPresent(ctx, HTTP_FILE_MODBUS_VER_PATH);
        if (fr != FR_OK)
        {
            goto done;
        }
        if ((yaml_backup != 0U) && (version_backup != 0U))
        {
            fr = SdFile_Rename(ctx->storage, HTTP_FILE_VERSION_BAK_PATH, HTTP_FILE_MODBUS_VER_PATH);
            if (fr != FR_OK)
            {
                goto done;
            }
            version_backup = 0U;
        }
        if (version_backup != 0U)
        {
            fr = HttpFile_DeleteIfPresent(ctx, HTTP_FILE_VERSION_BAK_PATH);
            if (fr != FR_OK)
            {
                goto done;
            }
        }
        if (marker != 0U)
        {
            fr = HttpFile_DeleteIfPresent(ctx, HTTP_FILE_VERSION_TMP_PATH);
            if (fr != FR_OK)
            {
                goto done;
            }
        }
    }
    else
    {
        /* VTP is absent and the active YAML exists: commit reached its
         * rename point; finish removing backups left by interrupted cleanup. */
        fr = HttpFile_DeleteIfPresent(ctx, HTTP_FILE_MODBUS_BAK_PATH);
        if (fr != FR_OK)
        {
            goto done;
        }
        fr = HttpFile_DeleteIfPresent(ctx, HTTP_FILE_VERSION_BAK_PATH);
        if (fr != FR_OK)
        {
            goto done;
        }
    }
    fr = FR_OK;
done:
    ctx->LastFatFsResult = fr;
    ctx->RecoveryRequired = (fr != FR_OK) ? 1U : 0U;
    return fr;
}

/* Prepare the existing text version format in VTP. This also supplies a
 * persistent marker for recovery, before renaming any old configuration. */
static FRESULT HttpFile_SaveModbusVersion(HttpFile_Context_t *ctx)
{
    char buffer[HTTP_FILE_VERSION_BUFFER_SIZE];
    uint32_t file_id, written;
    int length;
    FRESULT fr, close_fr;
    length = snprintf(buffer, sizeof(buffer), "UNIX=%lu\r\nDATE=%s\r\nETAG=%s\r\n", (unsigned long)ctx->ServerUnix, (ctx->ServerDateValid != 0U) ? ctx->ServerDate : "", (ctx->ServerETagValid != 0U) ? ctx->ServerETag : "");
    if ((length <= 0) || ((size_t)length >= sizeof(buffer)))
    {
        return FR_INVALID_PARAMETER;
    }
    fr = SdFile_Open(ctx->storage, HTTP_FILE_VERSION_TMP_PATH, FA_CREATE_ALWAYS | FA_WRITE, &file_id);
    if (fr != FR_OK)
    {
        return fr;
    }
    fr = SdFile_Write(ctx->storage, file_id, buffer, (uint32_t)length, &written);
    if ((fr == FR_OK) && (written == (uint32_t)length))
    {
        fr = SdFile_Sync(ctx->storage, file_id);
    }
    else if (fr == FR_OK)
    {
        fr = FR_DENIED;
    }
    close_fr = SdFile_Close(ctx->storage, file_id);
    return (fr != FR_OK) ? fr : close_fr;
}

/* Perform the existing backup/rename/rollback strategy after validation.
 * The order is deliberately changed: prepare VTP first, move both old files,
 * then move the new YAML and finally VTP -> modbus.ver. The final metadata
 * rename is the logical commit point. Each operation is serialized by SdTask
 * while history recording remains independently serviceable between commands. */
HttpFile_Result_t HttpFile_CommitModbusYml(HttpFile_Context_t *ctx, uint8_t validated)
{
    FRESULT fr;
    uint8_t active, version, staged;
    FSIZE_t staged_size = 0U;
    HttpFile_Error_t error = HTTP_FILE_ERROR_FILE_REPLACE;
    if ((ctx == NULL) || (ctx->storage == NULL))
    {
        return HTTP_FILE_RESULT_FAILED;
    }
    if ((validated == 0U) ||
        (ctx->Staged == 0U) ||
        (ctx->Operation != HTTP_FILE_OPERATION_DOWNLOAD_MODBUS) ||
        (ctx->FileOpen != 0U) ||
        (ctx->Busy != 0U))
    {
        ctx->LastError = HTTP_FILE_ERROR_VALIDATION_REQUIRED;
        return HTTP_FILE_RESULT_FAILED;
    }
    fr = HttpFile_RecoverModbusYml(ctx);
    if (fr != FR_OK)
    {
        ctx->LastError = HTTP_FILE_ERROR_RECOVERY;
        ctx->Result = HTTP_FILE_RESULT_FAILED;
        return ctx->Result;
    }
    fr = HttpFile_Exists(ctx, HTTP_FILE_MODBUS_TEMP_PATH, &staged, &staged_size);
    if ((fr != FR_OK) || (staged == 0U) || (staged_size != ctx->BytesReceived))
    {
        ctx->LastFatFsResult = (fr != FR_OK) ? fr : FR_INVALID_OBJECT;
        ctx->LastError = HTTP_FILE_ERROR_INVALID_CONTENT;
        ctx->CleanupPending = 1U;
        ctx->Result = HTTP_FILE_RESULT_FAILED;
        return ctx->Result;
    }
    fr = HttpFile_Exists(ctx, HTTP_FILE_MODBUS_SD_PATH, &active, NULL);
    if (fr != FR_OK)
    {
        goto failed;
    }
    fr = HttpFile_Exists(ctx, HTTP_FILE_MODBUS_VER_PATH, &version, NULL);
    if (fr != FR_OK)
    {
        goto failed;
    }
    fr = HttpFile_SaveModbusVersion(ctx);
    if (fr != FR_OK)
    {
        error = HTTP_FILE_ERROR_VERSION_WRITE;
        goto failed;
    }
    if (active != 0U)
    {
        fr = SdFile_Rename(ctx->storage, HTTP_FILE_MODBUS_SD_PATH, HTTP_FILE_MODBUS_BAK_PATH);
        if (fr != FR_OK)
        {
            goto failed;
        }
    }
    if (version != 0U)
    {
        fr = SdFile_Rename(ctx->storage, HTTP_FILE_MODBUS_VER_PATH, HTTP_FILE_VERSION_BAK_PATH);
        if (fr != FR_OK)
        {
            goto failed;
        }
    }
    fr = SdFile_Rename(ctx->storage, HTTP_FILE_MODBUS_TEMP_PATH, HTTP_FILE_MODBUS_SD_PATH);
    if (fr != FR_OK)
    {
        goto failed;
    }
    fr = SdFile_Rename(ctx->storage, HTTP_FILE_VERSION_TMP_PATH, HTTP_FILE_MODBUS_VER_PATH);
    if (fr != FR_OK)
    {
        error = HTTP_FILE_ERROR_VERSION_WRITE;
        goto failed;
    }
    ctx->Staged = 0U;
    ctx->CleanupPending = 0U;
    ctx->TempPath[0] = '\0';
    /* The two active names now refer to the validated update. If removal of
     * obsolete backups fails, keep the artifacts for the next recovery. */
    fr = HttpFile_RecoverModbusYml(ctx);
    ctx->LastFatFsResult = fr;
    ctx->LastError = HTTP_FILE_ERROR_NONE;
    ctx->Result = HTTP_FILE_RESULT_SUCCESS;
    return ctx->Result;

failed:
    /* If the card is gone, recovery leaves its marker/backups untouched and
     * is attempted after readiness returns. Do not overwrite them blindly. */
    (void)HttpFile_RecoverModbusYml(ctx);
    ctx->CleanupPending = 1U;
    ctx->LastFatFsResult = fr;
    ctx->LastError = error;
    ctx->Result = HTTP_FILE_RESULT_FAILED;
    return ctx->Result;
}

#include "yaml_app.h"
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>

/* Create the client's dedicated reply queue and bind its per-task HTTP
 * context. No network or SD operations are performed before scheduling. */
BaseType_t YamlApp_Init(YamlApp_Context_t *ctx, SdService_Context_t *service)
{
    if ((ctx == NULL) || (service == NULL) || (service->queue == NULL) || (ctx->storage.replies != NULL))
    {
        return pdFAIL;
    }
    memset(ctx, 0, sizeof(*ctx));
    if (SdFile_ClientInit(&ctx->storage, service->queue) != pdPASS)
    {
        return pdFAIL;
    }
    HttpFile_Init(&ctx->http, &ctx->storage);
    /* Built-in schema validator; callers can still register a runtime parser. */
    ctx->validate = YamlApp_ValidateModbusFile;
    ctx->parser_argument = &ctx->validation_report;
    return pdPASS;
}

/* Override the built-in validator when a runtime configuration parser
 * becomes available. The runtime publisher is intentionally not fabricated. */
void YamlApp_SetParser(YamlApp_Context_t *ctx, YamlApp_ValidateFn validate, YamlApp_PublishFn publish, void *argument)
{
    if (ctx != NULL)
    {
        ctx->validate = validate;
        ctx->publish = publish;
        ctx->parser_argument = argument;
    }
}

/* No-clear wait makes readiness a published level, not a consumable signal.
 * Other tasks can observe the same bit(s) without querying SdTask. */
static void YamlApp_WaitReady(osEventFlagsId_t events, uint32_t flags)
{
    uint32_t result;
    do
    {
        result = osEventFlagsWait(events, flags, osFlagsWaitAll | osFlagsNoClear, osWaitForever);
        if ((result & osFlagsError) != 0U)
        {
            osDelay(1U);
        }
    } while (((result & osFlagsError) != 0U) || ((result & flags) != flags));
}

/* Only successful validation authorizes activation of an on-card file. */
static YamlApp_Validation_t YamlApp_Validate(YamlApp_Context_t *ctx, const TCHAR *path)
{
    if (ctx->validate == NULL)
    {
        return YAML_VALIDATION_UNAVAILABLE;
    }
    return ctx->validate(&ctx->storage, path, ctx->parser_argument);
}

static void YamlApp_Publish(YamlApp_Context_t *ctx)
{
    ctx->configuration_valid = 1U;
    if (ctx->publish != NULL)
    {
        ctx->publish(ctx->parser_argument);
        ctx->publication_count++;
    }
}

/* Load the existing active configuration before requiring Ethernet. A failed
 * parse never overwrites an already published valid in-RAM configuration. */
static FRESULT YamlApp_LoadLocal(YamlApp_Context_t *ctx)
{
    FSIZE_t size = 0U;
    BYTE attributes = 0U;
    FRESULT fr;
    ctx->state = YAML_APP_LOAD_LOCAL;
    fr = SdFile_Stat(&ctx->storage, HTTP_FILE_MODBUS_SD_PATH, &size, &attributes);
    if (fr == FR_NO_FILE)
    {
        ctx->local_validation = YAML_VALIDATION_INVALID;
        ctx->local_checked = 1U;
        return FR_OK;
    }
    if (fr != FR_OK)
    {
        return fr;
    }
    if ((size == 0U) || (size > HTTP_FILE_MODBUS_MAX_BYTES) || ((attributes & AM_DIR) != 0U))
    {
        ctx->local_validation = YAML_VALIDATION_INVALID;
    }
    else
    {
        ctx->local_validation = YamlApp_Validate(ctx, HTTP_FILE_MODBUS_SD_PATH);
        if (ctx->local_validation == YAML_VALIDATION_IO_ERROR)
        {
            return FR_DISK_ERR;
        }
        if (ctx->local_validation == YAML_VALIDATION_VALID)
        {
            YamlApp_Publish(ctx);
        }
    }
    ctx->local_checked = 1U;
    return FR_OK;
}

/* A phase returns zero to proceed immediately, or the delay before the
 * next cycle. All waits block only the YAML task. */
static uint32_t YamlApp_Retry(YamlApp_Context_t *ctx, YamlApp_State_t state)
{
    ctx->state = state;
    ctx->failure_count++;
    return YAML_APP_RETRY_INTERVAL_MS;
}

/* Recover interrupted transactions and validate the existing local file.
 * No Ethernet connection is needed for this phase. */
static uint32_t YamlApp_PrepareStorage(YamlApp_Context_t *ctx)
{
    if ((ctx->local_checked == 0U) || (ctx->http.RecoveryRequired != 0U))
    {
        ctx->state = YAML_APP_RECOVER;
        if (HttpFile_RecoverModbusYml(&ctx->http) != FR_OK)
        {
            return YamlApp_Retry(ctx, YAML_APP_STORAGE_ERROR);
        }

        /* Recovery may have restored a prior active configuration. */
        ctx->local_checked = 0U;
    }

    if (ctx->http.CleanupPending != 0U)
    {
        if (HttpFile_DiscardStaged(&ctx->http) != FR_OK)
        {
            return YamlApp_Retry(ctx, YAML_APP_STORAGE_ERROR);
        }
    }

    if ((ctx->local_checked == 0U) && (YamlApp_LoadLocal(ctx) != FR_OK))
    {
        return YamlApp_Retry(ctx, YAML_APP_STORAGE_ERROR);
    }

    return 0U;
}

/* A staged file is already a candidate for validation; do not download it
 * again. Otherwise compare the server metadata and GET when needed. */
static uint32_t YamlApp_CheckAndDownload(YamlApp_Context_t *ctx, osEventFlagsId_t events)
{
    HttpFile_Result_t result;

    if (ctx->http.Staged != 0U)
    {
        return 0U;
    }

    ctx->state = YAML_APP_WAIT_NETWORK;
    YamlApp_WaitReady(events, TABAN_EVENT_SD_READY | TABAN_EVENT_NETWORK_READY);

    ctx->state = YAML_APP_HEAD;
    result = HttpFile_CheckModbusYml(&ctx->http);
    ctx->head_count++;

    if (result == HTTP_FILE_RESULT_FAILED)
    {
        return YamlApp_Retry(ctx, YAML_APP_DOWNLOAD_ERROR);
    }

    if ((result == HTTP_FILE_RESULT_UNCHANGED) &&
        (ctx->force_download == 0U) &&
        (ctx->local_validation != YAML_VALIDATION_INVALID))
    {
        ctx->state = YAML_APP_UNCHANGED;
        return YAML_APP_CHECK_INTERVAL_MS;
    }

    ctx->state = YAML_APP_GET;
    if (HttpFile_DownloadModbusYml(&ctx->http) != HTTP_FILE_RESULT_SUCCESS)
    {
        return YamlApp_Retry(ctx, YAML_APP_DOWNLOAD_ERROR);
    }

    ctx->download_count++;
    ctx->force_download = 0U;
    return 0U;
}

/* The card can be removed or replaced after GET. Recheck the staged file
 * before spending time parsing it or authorizing its installation. */
static uint32_t YamlApp_CheckStagedFile(YamlApp_Context_t *ctx)
{
    FSIZE_t size;
    BYTE attributes;
    FRESULT result = SdFile_Stat(&ctx->storage, HTTP_FILE_MODBUS_TEMP_PATH, &size, &attributes);

    if ((result == FR_OK) && ((attributes & AM_DIR) != 0U))
    {
        return YamlApp_Retry(ctx, YAML_APP_STORAGE_ERROR);
    }

    if ((result == FR_NO_FILE) ||
        ((result == FR_OK) && (size != ctx->http.BytesReceived)))
    {
        ctx->state = YAML_APP_REJECTED;
        ctx->failure_count++;
        (void)HttpFile_DiscardStaged(&ctx->http);
        ctx->local_checked = 0U;
        ctx->force_download = 1U;
        return YAML_APP_RETRY_INTERVAL_MS;
    }

    if (result != FR_OK)
    {
        return YamlApp_Retry(ctx, YAML_APP_STORAGE_ERROR);
    }

    return 0U;
}

/* Validation is the commit gate. A missing validator leaves the file staged
 * for inspection; an invalid candidate is discarded, never installed. */
static uint32_t YamlApp_ValidateAndCommit(YamlApp_Context_t *ctx)
{
    ctx->state = YAML_APP_VALIDATE;
    ctx->staged_validation = YamlApp_Validate(ctx, HTTP_FILE_MODBUS_TEMP_PATH);

    switch (ctx->staged_validation)
    {
        case YAML_VALIDATION_VALID:
            break;

        case YAML_VALIDATION_UNAVAILABLE:
            ctx->state = YAML_APP_STAGED_VALIDATOR_MISSING;
            return YAML_APP_CHECK_INTERVAL_MS;

        case YAML_VALIDATION_IO_ERROR:
            return YamlApp_Retry(ctx, YAML_APP_STORAGE_ERROR);

        default:
            ctx->state = YAML_APP_REJECTED;
            ctx->failure_count++;
            (void)HttpFile_DiscardStaged(&ctx->http);
            return YAML_APP_RETRY_INTERVAL_MS;
    }

    ctx->state = YAML_APP_COMMIT;
    if (HttpFile_CommitModbusYml(&ctx->http, 1U) != HTTP_FILE_RESULT_SUCCESS)
    {
        ctx->state = YAML_APP_COMMIT_ERROR;
        ctx->local_checked = 0U;
        ctx->failure_count++;
        return YAML_APP_RETRY_INTERVAL_MS;
    }

    ctx->commit_count++;
    ctx->local_validation = YAML_VALIDATION_VALID;
    YamlApp_Publish(ctx);
    ctx->state = YAML_APP_UPDATED;
    return YAML_APP_CHECK_INTERVAL_MS;
}

/* One complete update attempt. The first phase that needs to wait decides
 * the next polling interval. No changes to the existing Prometheus FSM. */
static uint32_t YamlApp_UpdateCycle(YamlApp_Context_t *ctx, osEventFlagsId_t events)
{
    uint32_t delay_ms;

    ctx->state = YAML_APP_WAIT_SD;
    YamlApp_WaitReady(events, TABAN_EVENT_SD_READY);

    delay_ms = YamlApp_PrepareStorage(ctx);
    if (delay_ms != 0U)
    {
        return delay_ms;
    }

    delay_ms = YamlApp_CheckAndDownload(ctx, events);
    if (delay_ms != 0U)
    {
        return delay_ms;
    }

    delay_ms = YamlApp_CheckStagedFile(ctx);
    if (delay_ms != 0U)
    {
        return delay_ms;
    }

    return YamlApp_ValidateAndCommit(ctx);
}

void YamlApp_Run(YamlApp_Context_t *ctx, osEventFlagsId_t events)
{
    if ((ctx == NULL) || (events == NULL) || (ctx->storage.replies == NULL))
    {
        /* Initialization failure must not spin at this task's priority. */
        for (;;)
        {
            osDelay(pdMS_TO_TICKS(1000U));
        }
    }

    for (;;)
    {
        uint32_t delay_ms = YamlApp_UpdateCycle(ctx, events);
        osDelay(pdMS_TO_TICKS(delay_ms));
    }
}

/* ========================================================================== */
/* Streaming validation of the supported modbus.yml block schema.             */
/* ========================================================================== */
/* Supported layout: modules -> module maps -> metrics -> metric maps.
 * Only the documented subset used by Taban is accepted. No flow collections,
 * anchors, aliases, directives, multiline scalars, escapes or arbitrary nesting.
 * Unknown keys are rejected so a new schema cannot silently change semantics.
 * Metric/label counts are not accumulated in a file-sized RAM buffer. */

enum
{
    YV_MODULE_NAME = 1U << 0,
    YV_PROTOCOL = 1U << 1,
    YV_DATABITS = 1U << 2,
    YV_STOPBITS = 1U << 3,
    YV_PARITY = 1U << 4,
    YV_BAUDRATE = 1U << 5,
    YV_TIMEOUT = 1U << 6,
    YV_WORKAROUNDS = 1U << 7,
    YV_METRICS = 1U << 8
};

enum
{
    YV_METRIC_NAME = 1U << 0,
    YV_HELP = 1U << 1,
    YV_LABELS = 1U << 2,
    YV_ADDRESS = 1U << 3,
    YV_DATATYPE = 1U << 4,
    YV_ENDIANNESS = 1U << 5,
    YV_METRICTYPE = 1U << 6,
    YV_FACTOR = 1U << 7
};

typedef struct
{
    uint32_t module_fields;
    uint32_t metric_fields;
    uint32_t workaround_fields;
    uint32_t module_metrics;
    uint32_t address;
    uint8_t function_code;
    uint8_t register_count;
    uint8_t root_seen;
    uint8_t in_module;
    uint8_t in_metric;
    uint8_t label_count;
    char label_keys[YAML_VALIDATION_MAX_LABELS][YAML_VALIDATION_LABEL_KEY_BYTES];
} YamlVal_State_t;

static uint8_t YamlVal_Alpha(char c)
{
    return (uint8_t)(((c >= 'A') && (c <= 'Z')) || ((c >= 'a') && (c <= 'z')));
}

static uint8_t YamlVal_Digit(char c)
{
    return (uint8_t)((c >= '0') && (c <= '9'));
}

static uint8_t YamlVal_Name(const char *s, uint8_t metric)
{
    if ((YamlVal_Alpha(*s) == 0U) && (*s != '_') && ((metric == 0U) || (*s != ':')))
    {
        return 0U;
    }
    for (++s; *s != '\0'; ++s)
    {
        if ((YamlVal_Alpha(*s) == 0U) && (YamlVal_Digit(*s) == 0U) && (*s != '_') && ((metric == 0U) || (*s != ':')))
        {
            return 0U;
        }
    }
    return 1U;
}

static void YamlVal_RTrim(char *s)
{
    size_t n = strlen(s);
    while ((n > 0U) && (s[n - 1U] == ' '))
    {
        s[--n] = '\0';
    }
}

/* Remove comments outside simple quotes. Escapes and doubled quotes are
 * intentionally unsupported: the scalar validator rejects them. */
static void YamlVal_Comment(char *s)
{
    char quote = '\0';
    char *p;
    for (p = s; *p != '\0'; ++p)
    {
        if (quote != '\0')
        {
            if (*p == quote)
            {
                quote = '\0';
            }
        }
        else if ((*p == '\'') || (*p == '"'))
        {
            quote = *p;
        }
        else if ((*p == '#') && ((p == s) || (p[-1] == ' ')))
        {
            *p = '\0';
            break;
        }
    }
    YamlVal_RTrim(s);
}

/* In-place scalar decoding. Reject unsupported YAML indicators, collections,
 * quotes embedded in plain scalars and unquoted mapping separators. */
static uint8_t YamlVal_Scalar(char **value, uint8_t allow_empty)
{
    char *s = *value;
    char *p;
    size_t n = strlen(s);
    if (n == 0U)
    {
        return allow_empty;
    }
    if ((*s == '\'') || (*s == '"'))
    {
        char quote = *s;
        if ((n < 2U) || (s[n - 1U] != quote))
        {
            return 0U;
        }
        s[n - 1U] = '\0';
        s++;
        for (p = s; *p != '\0'; ++p)
        {
            if ((*p == quote) || (*p == '\\'))
            {
                return 0U;
            }
        }
        *value = s;
        return (uint8_t)((*s != '\0') || (allow_empty != 0U));
    }
    if (strchr("[]{}&*!|>@`%?,#", *s) != NULL)
    {
        return 0U;
    }
    if (((*s == '-') || (*s == ':')) && ((s[1] == ' ') || (s[1] == '\0')))
    {
        return 0U;
    }
    for (p = s; *p != '\0'; ++p)
    {
        if ((*p == '"') || (*p == '\'') || (*p == '\\') ||
            ((*p == ':') && ((p[1] == ' ') || (p[1] == '\0'))))
        {
            return 0U;
        }
    }
    if ((!strcmp(s, "null")) || (!strcmp(s, "Null")) || (!strcmp(s, "NULL")) || (!strcmp(s, "~")))
    {
        return 0U;
    }
    return 1U;
}

static uint8_t YamlVal_Split(char *s, char **key, char **value)
{
    char *colon = strchr(s, ':');
    if ((colon == NULL) || ((colon[1] != '\0') && (colon[1] != ' ')))
    {
        return 0U;
    }
    *colon = '\0';
    YamlVal_RTrim(s);
    if (YamlVal_Name(s, 0U) == 0U)
    {
        return 0U;
    }
    *key = s;
    *value = colon + 1U;
    while (**value == ' ')
    {
        (*value)++;
    }
    return 1U;
}

static uint8_t YamlVal_Uint(const char *s, uint32_t *value, const char **tail)
{
    uint32_t n = 0U;
    if (YamlVal_Digit(*s) == 0U)
    {
        return 0U;
    }
    do
    {
        uint32_t d = (uint32_t)(*s++ - '0');
        if (n > ((UINT32_MAX - d) / 10U))
        {
            return 0U;
        }
        n = n * 10U + d;
    } while (YamlVal_Digit(*s) != 0U);
    *value = n;
    if (tail != NULL)
    {
        *tail = s;
        return 1U;
    }
    return (uint8_t)(*s == '\0');
}

static uint8_t YamlVal_Decimal(const char *s)
{
    const char *p = s;
    char *end;
    uint8_t digits = 0U;
    double v;
    if ((*p == '+') || (*p == '-'))
    {
        p++;
    }
    while (YamlVal_Digit(*p) != 0U)
    {
        digits = 1U;
        p++;
    }
    if (*p == '.')
    {
        p++;
        while (YamlVal_Digit(*p) != 0U)
        {
            digits = 1U;
            p++;
        }
    }
    if (digits == 0U)
    {
        return 0U;
    }
    if ((*p == 'e') || (*p == 'E'))
    {
        p++;
        if ((*p == '+') || (*p == '-'))
        {
            p++;
        }
        if (YamlVal_Digit(*p) == 0U)
        {
            return 0U;
        }
        while (YamlVal_Digit(*p) != 0U)
        {
            p++;
        }
    }
    if (*p != '\0')
    {
        return 0U;
    }
    errno = 0;
    v = strtod(s, &end);
    return (uint8_t)((*end == '\0') && (errno != ERANGE) && isfinite(v));
}

/* Addresses use the function-code prefix shown in the server YAML:
 * 45003 means function 4, one-based register 5003. Support 4- or 5-digit
 * address suffixes, with a Modbus one-based range of 1..65536. */
static uint8_t YamlVal_Address(const char *v, YamlVal_State_t *parser)
{
    size_t len = strlen(v);
    uint32_t address;
    if (((len != 5U) && (len != 6U)) ||
        (*v < '1') ||
        (*v > '4') ||
        (YamlVal_Uint(v + 1U, &address, NULL) == 0U) ||
        (address == 0U) ||
        (address > 65536U))
    {
        return 0U;
    }
    parser->function_code = (uint8_t)(*v - '0');
    parser->address = address;
    return 1U;
}

static uint8_t YamlVal_Registers(const char *v)
{
    if (!strcmp(v, "bool") || !strcmp(v, "int16") || !strcmp(v, "uint16") || !strcmp(v, "float16"))
    {
        return 1U;
    }
    if (!strcmp(v, "int32") || !strcmp(v, "uint32") || !strcmp(v, "float32"))
    {
        return 2U;
    }
    if (!strcmp(v, "int64") || !strcmp(v, "uint64") || !strcmp(v, "float64"))
    {
        return 4U;
    }
    return 0U;
}

static YamlApp_CheckError_t YamlVal_Once(uint32_t *fields, uint32_t bit)
{
    if ((*fields & bit) != 0U)
    {
        return YAML_CHECK_DUPLICATE_KEY;
    }
    *fields |= bit;
    return YAML_CHECK_NONE;
}

static YamlApp_CheckError_t YamlVal_EndMetric(YamlVal_State_t *parser, YamlApp_ValidationReport_t *report)
{
    const uint32_t required = YV_METRIC_NAME | YV_ADDRESS | YV_DATATYPE | YV_METRICTYPE;
    if (parser->in_metric == 0U)
    {
        return YAML_CHECK_NONE;
    }
    if ((parser->metric_fields & required) != required)
    {
        return YAML_CHECK_MISSING_FIELD;
    }
    if ((parser->function_code >= 3U) && (parser->address > (65537U - parser->register_count)))
    {
        return YAML_CHECK_ADDRESS_RANGE;
    }
    if ((report->metric_count == UINT32_MAX) || (parser->module_metrics == UINT32_MAX))
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    report->metric_count++;
    parser->module_metrics++;
    parser->in_metric = 0U;
    return YAML_CHECK_NONE;
}

static YamlApp_CheckError_t YamlVal_EndModule(YamlVal_State_t *parser, YamlApp_ValidationReport_t *report)
{
    /* Every module must describe all four USART parameters and at least
     * one valid metric, even when the server labels the protocol tcp/ip. */
    const uint32_t required = YV_MODULE_NAME | YV_PROTOCOL | YV_DATABITS |
                              YV_STOPBITS | YV_PARITY | YV_BAUDRATE | YV_METRICS;
    YamlApp_CheckError_t error = YamlVal_EndMetric(parser, report);
    if (error != YAML_CHECK_NONE)
    {
        return error;
    }
    if (parser->in_module == 0U)
    {
        return YAML_CHECK_NONE;
    }
    if (((parser->module_fields & required) != required) || (parser->module_metrics == 0U))
    {
        return YAML_CHECK_MISSING_FIELD;
    }
    if (report->module_count == UINT32_MAX)
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    report->module_count++;
    parser->in_module = 0U;
    return YAML_CHECK_NONE;
}

/* Module fields, workarounds, metrics and labels. */
static YamlApp_CheckError_t YamlVal_ModuleField(YamlVal_State_t *parser, char *key, char *value)
{
    uint32_t n, bit = 0U;
    uint8_t valid = 0U;
    /* Containers must be block mappings/sequences with no inline value. */
    if (!strcmp(key, "metrics") || !strcmp(key, "workarounds"))
    {
        if (*value != '\0')
        {
            return YAML_CHECK_SYNTAX;
        }
        bit = (!strcmp(key, "metrics")) ? YV_METRICS : YV_WORKAROUNDS;
        return YamlVal_Once(&parser->module_fields, bit);
    }
    if (YamlVal_Scalar(&value, 0U) == 0U)
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    if (!strcmp(key, "protocol"))
    {
        bit = YV_PROTOCOL;
        valid = (uint8_t)(!strcmp(value, "tcp/ip"));
    }
    else if (!strcmp(key, "databits"))
    {
        bit = YV_DATABITS;
        /* Payload width; parity is additional when configuring STM32. */
        valid = (uint8_t)((YamlVal_Uint(value, &n, NULL) != 0U) && ((n == 7U) || (n == 8U)));
    }
    else if (!strcmp(key, "stopbits"))
    {
        bit = YV_STOPBITS;
        valid = (uint8_t)((YamlVal_Uint(value, &n, NULL) != 0U) && ((n == 1U) || (n == 2U)));
    }
    else if (!strcmp(key, "parity"))
    {
        bit = YV_PARITY;
        valid = (uint8_t)((strlen(value) == 1U) && (strchr("NEO", *value) != NULL));
    }
    else if (!strcmp(key, "baudrate"))
    {
        bit = YV_BAUDRATE;
        valid = (uint8_t)((YamlVal_Uint(value, &n, NULL) != 0U) &&
                          (n >= YAML_VALIDATION_MIN_BAUDRATE) &&
                          (n <= YAML_VALIDATION_MAX_BAUDRATE));
    }
    else if (!strcmp(key, "timeout"))
    {
        bit = YV_TIMEOUT;
        valid = (uint8_t)((YamlVal_Uint(value, &n, NULL) != 0U) && (n > 0U));
    }
    else
    {
        return YAML_CHECK_UNKNOWN_KEY;
    }
    if (valid == 0U)
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    return YamlVal_Once(&parser->module_fields, bit);
}

static YamlApp_CheckError_t YamlVal_Workaround(YamlVal_State_t *parser, char *key, char *value)
{
    uint32_t n, bit;
    const char *tail;
    if (!strcmp(key, "sleepAfterConnect"))
    {
        bit = 1U;
    }
    else if (!strcmp(key, "scrapeErrorRetryCount"))
    {
        bit = 2U;
    }
    else if (!strcmp(key, "sleepAfterScrape"))
    {
        bit = 4U;
    }
    else if (!strcmp(key, "scrapeErrorWait"))
    {
        bit = 8U;
    }
    else
    {
        return YAML_CHECK_UNKNOWN_KEY;
    }
    if ((YamlVal_Scalar(&value, 0U) == 0U) || (YamlVal_Uint(value, &n, &tail) == 0U))
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    if ((*tail != '\0') && ((bit == 2U) || (strcmp(tail, "ms") && strcmp(tail, "s"))))
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    if ((!strcmp(tail, "s")) && (n > UINT32_MAX / 1000U))
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    return YamlVal_Once(&parser->workaround_fields, bit);
}

static YamlApp_CheckError_t YamlVal_MetricField(YamlVal_State_t *parser, char *key, char *value)
{
    uint32_t bit;
    uint8_t valid = 0U;
    if (!strcmp(key, "labels"))
    {
        if (*value != '\0')
        {
            return YAML_CHECK_SYNTAX;
        }
        return YamlVal_Once(&parser->metric_fields, YV_LABELS);
    }
    if ((*value == '\0') || (YamlVal_Scalar(&value, (uint8_t)(!strcmp(key, "help"))) == 0U))
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    if (!strcmp(key, "help"))
    {
        bit = YV_HELP;
        valid = 1U;
    }
    else if (!strcmp(key, "address"))
    {
        if (YamlVal_Address(value, parser) == 0U)
        {
            return YAML_CHECK_ADDRESS_RANGE;
        }
        bit = YV_ADDRESS; valid = 1U;
    }
    else if (!strcmp(key, "dataType"))
    {
        bit = YV_DATATYPE;
        parser->register_count = YamlVal_Registers(value);
        valid = (uint8_t)(parser->register_count != 0U);
    }
    else if (!strcmp(key, "endianness"))
    {
        bit = YV_ENDIANNESS;
        valid = (uint8_t)(!strcmp(value, "big") || !strcmp(value, "little") || !strcmp(value, "mixed") || !strcmp(value, "yolo"));
    }
    else if (!strcmp(key, "metricType"))
    {
        bit = YV_METRICTYPE;
        valid = (uint8_t)(!strcmp(value, "gauge") || !strcmp(value, "counter"));
    }
    else if (!strcmp(key, "factor"))
    {
        bit = YV_FACTOR;
        valid = YamlVal_Decimal(value);
    }
    else
    {
        return YAML_CHECK_UNKNOWN_KEY;
    }
    if (valid == 0U)
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    return YamlVal_Once(&parser->metric_fields, bit);
}

static YamlApp_CheckError_t YamlVal_Label(YamlVal_State_t *parser, char *key, char *value)
{
    uint8_t i;
    if ((*value == '\0') || (YamlVal_Scalar(&value, 1U) == 0U))
    {
        return YAML_CHECK_INVALID_VALUE;
    }
    if ((strlen(key) >= YAML_VALIDATION_LABEL_KEY_BYTES) || (parser->label_count >= YAML_VALIDATION_MAX_LABELS))
    {
        return YAML_CHECK_LABEL_LIMIT;
    }
    for (i = 0U; i < parser->label_count; ++i)
    {
        if (!strcmp(key, parser->label_keys[i]))
        {
            return YAML_CHECK_DUPLICATE_KEY;
        }
    }
    strcpy(parser->label_keys[parser->label_count++], key);
    return YAML_CHECK_NONE;
}

/* Each frame describes one block collection. A child collection learns its
 * indentation from its first entry. Sequence item mappings learn theirs
 * from the column of the key after the dash.
 *
 * Maximum schema depth:
 * root -> modules -> module -> metrics -> metric -> labels.
 * Workarounds are a mapping directly inside a module.
 */
typedef enum
{
    YV_ROOT_MAP = 0,
    YV_MODULE_LIST,
    YV_MODULE_MAP,
    YV_WORKAROUND_MAP,
    YV_METRIC_LIST,
    YV_METRIC_MAP,
    YV_LABEL_MAP
} YamlVal_Block_t;

#define YV_MAX_DEPTH 6U
#define YV_INDENT_UNKNOWN UINT16_MAX

typedef struct
{
    YamlVal_Block_t block;
    uint16_t indent;
} YamlVal_Frame_t;

typedef struct
{
    YamlVal_Frame_t frames[YV_MAX_DEPTH];
    uint8_t depth;
} YamlVal_Layout_t;

static uint8_t YamlVal_IsSequence(YamlVal_Block_t block)
{
    return (uint8_t)((block == YV_MODULE_LIST) || (block == YV_METRIC_LIST));
}

static YamlApp_CheckError_t YamlVal_Push(YamlVal_Layout_t *layout, YamlVal_Block_t block, uint16_t indent)
{
    YamlVal_Frame_t *frame;

    if (layout->depth >= YV_MAX_DEPTH)
    {
        return YAML_CHECK_INDENTATION;
    }

    frame = &layout->frames[layout->depth++];
    frame->block = block;
    frame->indent = indent;
    return YAML_CHECK_NONE;
}

/* Closing an item validates all of its required fields before its parent
 * can accept another item. Empty optional labels/workarounds remain allowed
 * because the server's YAML uses comment-only labels sections. */
static YamlApp_CheckError_t YamlVal_Pop(YamlVal_Layout_t *layout, YamlVal_State_t *parser, YamlApp_ValidationReport_t *report)
{
    YamlVal_Block_t block = layout->frames[--layout->depth].block;

    if (block == YV_METRIC_MAP)
    {
        return YamlVal_EndMetric(parser, report);
    }

    if (block == YV_MODULE_MAP)
    {
        return YamlVal_EndModule(parser, report);
    }

    return YAML_CHECK_NONE;
}

/* Find the collection to which the current line belongs.
 * A mapping's children must be farther right than the parent key.
 * A block sequence may also align its dashes with its parent key.
 * Once the first entry fixes a column, siblings must match that column.
 */
static YamlApp_CheckError_t YamlVal_ResolveBlock(YamlVal_Layout_t *layout, YamlVal_State_t *parser, YamlApp_ValidationReport_t *report, uint16_t indent, uint8_t is_item)
{
    while (layout->depth != 0U)
    {
        YamlVal_Frame_t *frame = &layout->frames[layout->depth - 1U];
        uint8_t sequence = YamlVal_IsSequence(frame->block);
        uint16_t parent_indent = 0U;
        YamlApp_CheckError_t error;

        if (layout->depth > 1U)
        {
            parent_indent = layout->frames[layout->depth - 2U].indent;
        }

        if (frame->indent == YV_INDENT_UNKNOWN)
        {
            if ((layout->depth == 1U) || (indent > parent_indent) ||
                ((indent == parent_indent) && (sequence != 0U) && (is_item != 0U)))
            {
                frame->indent = indent;
            }
        }

        if (frame->indent != YV_INDENT_UNKNOWN)
        {
            if ((indent > frame->indent) ||
                ((indent < frame->indent) &&
                 ((layout->depth == 1U) || (indent > parent_indent))))
            {
                /* A dedent must land on an existing ancestor column. */
                return YAML_CHECK_INDENTATION;
            }

            if (indent == frame->indent)
            {
                if (sequence == is_item)
                {
                    return YAML_CHECK_NONE;
                }

                /* An indentless sequence can end at its parent's column
                 * when the next mapping key is encountered. */
                if ((sequence == 0U) || (layout->depth == 1U) || (indent != parent_indent))
                {
                    return YAML_CHECK_INDENTATION;
                }
            }
        }

        error = YamlVal_Pop(layout, parser, report);
        if (error != YAML_CHECK_NONE)
        {
            return error;
        }
    }

    return YAML_CHECK_INDENTATION;
}

/* A list item begins with the name key as in the existing server schema.
 * Reset only the current schema state; the layout stack is independent. */
static YamlApp_CheckError_t YamlVal_StartItem(YamlVal_Layout_t *layout, YamlVal_State_t *parser, YamlVal_Block_t block, char *key, char *value, uint16_t key_indent)
{
    if (strcmp(key, "name") || (YamlVal_Scalar(&value, 0U) == 0U))
    {
        return (block == YV_MODULE_LIST) ? YAML_CHECK_SYNTAX : YAML_CHECK_INVALID_VALUE;
    }

    if (block == YV_MODULE_LIST)
    {
        memset(parser, 0, sizeof(*parser));
        parser->root_seen = 1U;
        parser->in_module = 1U;
        parser->module_fields = YV_MODULE_NAME;
        return YamlVal_Push(layout, YV_MODULE_MAP, key_indent);
    }

    if (YamlVal_Name(value, 1U) == 0U)
    {
        return YAML_CHECK_INVALID_VALUE;
    }

    parser->in_metric = 1U;
    parser->metric_fields = YV_METRIC_NAME;
    parser->label_count = 0U;
    return YamlVal_Push(layout, YV_METRIC_MAP, key_indent);
}

static YamlApp_CheckError_t YamlVal_MappingField(YamlVal_Layout_t *layout, YamlVal_State_t *parser, YamlVal_Block_t block, char *key, char *value)
{
    YamlApp_CheckError_t error;

    switch (block)
    {
        case YV_ROOT_MAP:
            if (parser->root_seen != 0U)
            {
                return YAML_CHECK_DUPLICATE_KEY;
            }
            if (strcmp(key, "modules") || (*value != '\0'))
            {
                return YAML_CHECK_SYNTAX;
            }
            parser->root_seen = 1U;
            return YamlVal_Push(layout, YV_MODULE_LIST, YV_INDENT_UNKNOWN);

        case YV_MODULE_MAP:
            if (!strcmp(key, "name"))
            {
                return YAML_CHECK_DUPLICATE_KEY;
            }
            error = YamlVal_ModuleField(parser, key, value);
            if (error != YAML_CHECK_NONE)
            {
                return error;
            }
            if (!strcmp(key, "metrics"))
            {
                return YamlVal_Push(layout, YV_METRIC_LIST, YV_INDENT_UNKNOWN);
            }
            if (!strcmp(key, "workarounds"))
            {
                return YamlVal_Push(layout, YV_WORKAROUND_MAP, YV_INDENT_UNKNOWN);
            }
            return YAML_CHECK_NONE;

        case YV_METRIC_MAP:
            if (!strcmp(key, "name"))
            {
                return YAML_CHECK_DUPLICATE_KEY;
            }
            error = YamlVal_MetricField(parser, key, value);
            if (error != YAML_CHECK_NONE)
            {
                return error;
            }
            if (!strcmp(key, "labels"))
            {
                return YamlVal_Push(layout, YV_LABEL_MAP, YV_INDENT_UNKNOWN);
            }
            return YAML_CHECK_NONE;

        case YV_WORKAROUND_MAP:
            return YamlVal_Workaround(parser, key, value);

        case YV_LABEL_MAP:
            return YamlVal_Label(parser, key, value);

        default:
            return YAML_CHECK_INDENTATION;
    }
}

/* Tokenize one complete line, resolve its parent using the actual columns,
 * then dispatch the extracted key/value to the existing schema validators. */
static YamlApp_CheckError_t YamlVal_Line(YamlVal_Layout_t *layout, YamlVal_State_t *parser, YamlApp_ValidationReport_t *report, char *line)
{
    char *key, *value, *s = line;
    uint16_t indent;
    uint8_t is_item;
    YamlVal_Block_t block;
    YamlApp_CheckError_t error;

    YamlVal_Comment(line);
    while (*s == ' ')
    {
        s++;
    }

    if (*s == '\0')
    {
        return YAML_CHECK_NONE;
    }

    indent = (uint16_t)(s - line);
    is_item = (uint8_t)((s[0] == '-') && (s[1] == ' '));

    error = YamlVal_ResolveBlock(layout, parser, report, indent, is_item);
    if (error != YAML_CHECK_NONE)
    {
        return error;
    }

    block = layout->frames[layout->depth - 1U].block;

    if (is_item != 0U)
    {
        s++;
        while (*s == ' ')
        {
            s++;
        }
    }

    if (YamlVal_Split(s, &key, &value) == 0U)
    {
        return YAML_CHECK_SYNTAX;
    }

    if (is_item != 0U)
    {
        return YamlVal_StartItem(layout, parser, block, key, value, (uint16_t)(key - line));
    }

    return YamlVal_MappingField(layout, parser, block, key, value);
}

static YamlApp_CheckError_t YamlVal_Finish(YamlVal_Layout_t *layout, YamlVal_State_t *parser, YamlApp_ValidationReport_t *report)
{
    while (layout->depth != 0U)
    {
        YamlApp_CheckError_t error = YamlVal_Pop(layout, parser, report);
        if (error != YAML_CHECK_NONE)
        {
            return error;
        }
    }

    if ((parser->root_seen == 0U) || (report->module_count == 0U))
    {
        return YAML_CHECK_EMPTY;
    }

    return YAML_CHECK_NONE;
}

/* Never use FatFs directly in YmalTask. Read one sector at a time through the
 * SD service, process complete lines, then close the logical handle on every
 * exit. All workspaces are bounded, regardless of total YAML file length. */
YamlApp_Validation_t YamlApp_ValidateModbusFile(SdFile_Client_t *storage, const TCHAR *path, void *argument)
{
    YamlApp_ValidationReport_t *report = (YamlApp_ValidationReport_t *)argument;
    YamlVal_State_t parser = {0};
    YamlVal_Layout_t layout = {.frames = {{YV_ROOT_MAP, YV_INDENT_UNKNOWN}}, .depth = 1U};
    uint8_t block[SD_FILE_BLOCK_BYTES];
    char line[YAML_VALIDATION_LINE_BYTES];
    uint32_t file_id = 0U, count, i;
    size_t used = 0U;
    uint8_t pending_cr = 0U;
    FSIZE_t expected = 0U;
    BYTE attributes = 0U;
    FRESULT fr, close_fr;
    YamlApp_CheckError_t error = YAML_CHECK_NONE;
    if ((report == NULL) || (storage == NULL) || (path == NULL))
    {
        return YAML_VALIDATION_IO_ERROR;
    }
    memset(report, 0, sizeof(*report));
    report->line = 1U;
    fr = SdFile_Stat(storage, path, &expected, &attributes);
    if (fr != FR_OK)
    {
        report->error = YAML_CHECK_IO;
        report->fatfs_result = fr;
        return YAML_VALIDATION_IO_ERROR;
    }
    if ((expected == 0U) || ((attributes & AM_DIR) != 0U))
    {
        report->error = YAML_CHECK_EMPTY;
        return YAML_VALIDATION_INVALID;
    }
    if (expected > HTTP_FILE_MODBUS_MAX_BYTES)
    {
        report->error = YAML_CHECK_SIZE_MISMATCH;
        return YAML_VALIDATION_INVALID;
    }
    fr = SdFile_Open(storage, path, FA_READ, &file_id);
    if (fr != FR_OK)
    {
        report->error = YAML_CHECK_IO;
        report->fatfs_result = fr;
        return YAML_VALIDATION_IO_ERROR;
    }
    for (;;)
    {
        count = 0U;
        fr = SdFile_Read(storage, file_id, block, sizeof(block), &count);
        if (fr != FR_OK)
        {
            error = YAML_CHECK_IO;
            break;
        }
        if ((count > sizeof(block)) || (report->bytes_read > UINT32_MAX - count))
        {
            error = YAML_CHECK_SIZE_MISMATCH;
            break;
        }
        report->bytes_read += count;
        if (report->bytes_read > expected)
        {
            error = YAML_CHECK_SIZE_MISMATCH;
            break;
        }
        for (i = 0U; i < count; ++i)
        {
            uint8_t c = block[i];
            if (pending_cr != 0U)
            {
                if (c != '\n')
                {
                    error = YAML_CHECK_CHARACTER;
                    break;
                }
                pending_cr = 0U;
            }
            if (c == '\r')
            {
                pending_cr = 1U;
                continue;
            }
            if (c == '\n')
            {
                line[used] = '\0';
                error = YamlVal_Line(&layout, &parser, report, line);
                if (error != YAML_CHECK_NONE)
                {
                    break;
                }
                used = 0U;
                if (report->line == UINT32_MAX)
                {
                    error = YAML_CHECK_INVALID_VALUE;
                    break;
                }
                report->line++;
                continue;
            }
            /* Current schema is ASCII; reject tabs and control characters. */
            if ((c < 32U) || (c > 126U))
            {
                error = YAML_CHECK_CHARACTER;
                break;
            }
            if (used >= sizeof(line) - 1U)
            {
                error = YAML_CHECK_LINE_TOO_LONG;
                break;
            }
            line[used++] = (char)c;
        }
        if (error != YAML_CHECK_NONE)
        {
            break;
        }
        if (count < sizeof(block))
        {
            if (report->bytes_read != expected)
            {
                error = YAML_CHECK_SIZE_MISMATCH;
                break;
            }
            if (pending_cr != 0U)
            {
                error = YAML_CHECK_CHARACTER;
                break;
            }
            if (used != 0U)
            {
                line[used] = '\0';
                error = YamlVal_Line(&layout, &parser, report, line);
                if (error != YAML_CHECK_NONE)
                {
                    break;
                }
            }
            error = YamlVal_Finish(&layout, &parser, report);
            break;
        }
    }
    close_fr = SdFile_Close(storage, file_id);
    if ((fr != FR_OK) || (close_fr != FR_OK))
    {
        report->error = YAML_CHECK_IO;
        report->fatfs_result = (fr != FR_OK) ? fr : close_fr;
        return YAML_VALIDATION_IO_ERROR;
    }
    report->error = error;
    return (error == YAML_CHECK_NONE) ? YAML_VALIDATION_VALID : YAML_VALIDATION_INVALID;
}

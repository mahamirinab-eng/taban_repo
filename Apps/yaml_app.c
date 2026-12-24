#include "yaml_app.h"
#include <string.h>
#include "FreeRTOS.h"
#include <stdlib.h>
#include <errno.h>
#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>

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

/* Signal a valid committed file. Runtime publication remains optional. */
static void YamlApp_Publish(YamlApp_Context_t *ctx)
{
    /* A valid file may exist without a registered runtime publisher. */
    ctx->configuration_valid = 1U;
    if (ctx->publish != NULL)
    {
        ctx->publish(ctx->parser_argument);
        ctx->publication_count++;
    }
}

/* Own the entire download cycle here. Local validation and downloaded-file
 * validation use the same callback. No SD handle survives a validation call. */
void YamlApp_Run(YamlApp_Context_t *ctx, osEventFlagsId_t events)
{
    /* Prevent a busy loop if task initialization failed. */
    if (!ctx || !events || !ctx->storage.replies)
    {
        for (;;) osDelay(pdMS_TO_TICKS(1000U));
    }

    for (;;)
    {
        FSIZE_t size = 0;           /* Size of the local or staged file on SD. */
        BYTE attributes = 0;        /* Reject directories before parsing. */
        FRESULT fr;                 /* Result of the latest SD operation. */
        HttpFile_Result_t result;   /* Server version check result. */

        /* 1. Recover interrupted SD operations before inspecting the active file. */
        ctx->state = YAML_APP_WAIT_SD;
        YamlApp_WaitReady(events, TABAN_EVENT_SD_READY);
        if (!ctx->local_checked || ctx->http.RecoveryRequired)
        {
            ctx->state = YAML_APP_RECOVER;
            if (HttpFile_RecoverModbusYml(&ctx->http) != FR_OK) goto storage_failure;
            ctx->local_checked = 0U;
        }
        if (ctx->http.CleanupPending && HttpFile_DiscardStaged(&ctx->http) != FR_OK)
        {
            goto storage_failure;
        }

        /* 2. Allow offline startup. A missing or invalid file requires a GET
         * even when the server reports an unchanged version. */
        if (!ctx->local_checked)
        {
            ctx->state = YAML_APP_LOAD_LOCAL;
            fr = SdFile_Stat(&ctx->storage, HTTP_FILE_MODBUS_SD_PATH, &size, &attributes);
            if (fr != FR_OK && fr != FR_NO_FILE) goto storage_failure;

            if (fr == FR_NO_FILE || !size || size > HTTP_FILE_MODBUS_MAX_BYTES ||
                (attributes & AM_DIR))
            {
                ctx->local_validation = YAML_VALIDATION_INVALID;
            }
            else
            {
                ctx->local_validation = ctx->validate
                ? ctx->validate(&ctx->storage, HTTP_FILE_MODBUS_SD_PATH, ctx->parser_argument)
                : YAML_VALIDATION_UNAVAILABLE;
                if (ctx->local_validation == YAML_VALIDATION_IO_ERROR) goto storage_failure;
                if (ctx->local_validation == YAML_VALIDATION_VALID) YamlApp_Publish(ctx);
            }
            ctx->local_checked = 1U;
        }

        /* 3. Reuse an existing staged file after a transient SD or heap failure. */
        if (!ctx->http.Staged)
        {
            ctx->state = YAML_APP_WAIT_NETWORK;
            YamlApp_WaitReady(events, TABAN_EVENT_SD_READY | TABAN_EVENT_NETWORK_READY);

            /* HEAD compares server metadata without transferring the body. */
            ctx->state = YAML_APP_HEAD;
            result = HttpFile_CheckModbusYml(&ctx->http);
            ctx->head_count++;
            if (result == HTTP_FILE_RESULT_FAILED) goto download_failure;
            if (result == HTTP_FILE_RESULT_UNCHANGED && !ctx->force_download &&
                ctx->local_validation != YAML_VALIDATION_INVALID)
            {
                ctx->state = YAML_APP_UNCHANGED;
                goto next_check;
            }

            /* GET writes only to the temporary path. */
            ctx->state = YAML_APP_GET;
            if (HttpFile_DownloadModbusYml(&ctx->http) != HTTP_FILE_RESULT_SUCCESS)
            {
                goto download_failure;
            }
            ctx->download_count++;
            ctx->force_download = 0U;
        }

        /* 4. Detect a removed card or an incomplete transfer before parsing. */
        fr = SdFile_Stat(&ctx->storage, HTTP_FILE_MODBUS_TEMP_PATH, &size, &attributes);
        if (fr == FR_NO_FILE || (fr == FR_OK && !(attributes & AM_DIR) &&
                                 size != ctx->http.BytesReceived))
        {
            ctx->local_checked = 0U;
            ctx->force_download = 1U;
            goto reject_file;
        }
        if (fr != FR_OK || (attributes & AM_DIR)) goto storage_failure;

        /* 5. Only an explicit VALID result authorizes replacement. */
        ctx->state = YAML_APP_VALIDATE;
        ctx->staged_validation = ctx->validate
                ? ctx->validate(&ctx->storage, HTTP_FILE_MODBUS_TEMP_PATH, ctx->parser_argument)
                : YAML_VALIDATION_UNAVAILABLE;
        switch (ctx->staged_validation)
        {
            case YAML_VALIDATION_VALID:
                break;
            case YAML_VALIDATION_UNAVAILABLE:
                ctx->state = YAML_APP_STAGED_VALIDATOR_MISSING;
                goto next_check;
            case YAML_VALIDATION_IO_ERROR:
                goto storage_failure;
            default:
                goto reject_file;
        }

        /* 6. Publish only after the active file and its metadata are committed. */
        ctx->state = YAML_APP_COMMIT;
        if (HttpFile_CommitModbusYml(&ctx->http, 1U) != HTTP_FILE_RESULT_SUCCESS)
        {
            ctx->state = YAML_APP_COMMIT_ERROR;
            ctx->local_checked = 0U;
            goto retry;
        }
        ctx->commit_count++;
        ctx->local_validation = YAML_VALIDATION_VALID;
        YamlApp_Publish(ctx);
        ctx->state = YAML_APP_UPDATED;

    next_check:
        osDelay(pdMS_TO_TICKS(YAML_APP_CHECK_INTERVAL_MS));
        continue;

    reject_file:
        /* Invalid contents are discarded. Keep the active file untouched. */
        ctx->state = YAML_APP_REJECTED;
        (void)HttpFile_DiscardStaged(&ctx->http);
        goto retry;

    download_failure:
        ctx->state = YAML_APP_DOWNLOAD_ERROR;
        goto retry;

    storage_failure:
        /* Preserve staged bytes for a retry when storage becomes available. */
        ctx->state = YAML_APP_STORAGE_ERROR;

    retry:
        ctx->failure_count++;
        osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
    }
}

/* Schema 1 validator. The reader retains one logical entry and only the
 * metadata required to resolve device names and register ranges. All scratch
 * memory belongs to a single call, including on an early error return. */

/* A digit may follow the first character. Only metric names allow colons. */
static bool YamlVal_Name(const char *name, bool metric)
{
    if (!*name) return false;
    for (const char *p = name; *p; ++p)
    {
        if (isalpha((unsigned char)*p) || *p == '_') continue;
        if (p != name && isdigit((unsigned char)*p)) continue;
        if (metric && *p == ':') continue;
        return false;
    }
    return true;
}

/* Strip separator whitespace without modifying quoted content. */
static void YamlVal_RTrim(char *s)
{
    size_t n = strlen(s);
    while ((n > 0U) && (s[n - 1U] == ' '))
    {
        s[--n] = '\0';
    }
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

/* Reject nonnumeric suffixes, nonfinite factors and conversion overflow. */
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
    while (isdigit((unsigned char)*p) != 0U)
    {
        digits = 1U;
        p++;
    }
    if (*p == '.')
    {
        p++;
        while (isdigit((unsigned char)*p) != 0U)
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
        if (isdigit((unsigned char)*p) == 0U)
        {
            return 0U;
        }
        while (isdigit((unsigned char)*p) != 0U)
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

/* Each scope represents a mapping or sequence in reference.yml. The order
 * matches the names used in the debugger. No recursive parsing on the task stack. */
typedef enum
{
    YV_ROOT, YV_SITE, YV_NETWORK, YV_PUSH, YV_PORTS, YV_PORT, YV_DEVICES, YV_MAPS, YV_MAP_FIELDS,
    YV_READS, YV_REGISTERS, YV_INVALID_VALUES, YV_MPPT, YV_STRINGS, YV_WORK_STATE, YV_STATES,
    YV_FAULTS, YV_FAULT_CODES, YV_DEVICE, YV_SERIAL, YV_PHASE_LOSS, YV_LABELS
} Scope;

static const char *const sectionNames[] =
{
    "root", "site", "network", "push", "rs485", "port", "devices", "maps", "map",
    "reads", "registers", "invalid", "mppt", "strings", "work_state", "work_state.map",
    "fault", "fault.map", "device", "serial", "phase_loss", "labels"
};

/* Required keys come first. The leading count indicates how many must
 * have been seen when the parser leaves this scope. */
static const struct
{
    unsigned required;
    const char *keys[15];
} rules[] =
{
    [YV_ROOT] = {3, {"schema","rs485","maps","site","network","push"}},
    [YV_SITE] = {0, {"plant_id","case_id","plant_name","labels","poll_interval_s"}},
    [YV_NETWORK] = {0, {"dhcp","ntp"}},
    [YV_PUSH] = {0, {"url","token","timeout_ms","backoff_ms"}},
    [YV_PORT] = {6, {"port","baudrate","data_bits","parity","stop_bits","devices",
                  "name","timeout_ms","attempts","retry_ms","frame_gap_ms"}},
    [YV_DEVICE] = {2, {"slave","map","model","zone","device_no"}},
    [YV_MAP_FIELDS] = {5, {"fc","base","word_order","reads","registers","brand",
                        "device_type","serial","invalid","mppt","strings","work_state","fault","phase_loss"}},
    [YV_MPPT] = {5, {"type","voltage_scale","current_scale","voltage","current"}},
    [YV_STRINGS] = {4, {"type","scale","first","per_mppt"}},
    [YV_WORK_STATE] = {2, {"register","map"}},
    [YV_FAULTS] = {2, {"register","map","only_in_states"}},
    [YV_SERIAL] = {3, {"register","count","type"}},
    [YV_PHASE_LOSS] = {2, {"low_v","high_v"}},
    [YV_LABELS] = {0, {NULL}}
};

/* Keep source coordinates with deferred checks so map order is irrelevant. */
typedef struct
{
    uint32_t line, column;       /* Entry position in the source file. */
    Scope scope;
} Location;

typedef struct Span
{
    struct Span *next;
    Location at;
    uint32_t first, width;      /* Documented address and full register count. */
    bool bit;                   /* A coil or discrete input is one bit. */
} Span;

typedef struct MapInfo
{
    struct MapInfo *next;
    char *name;                  /* Points to the key owned by the map table. */
    uint32_t fc, base;           /* Function code and documented address origin. */
    Span *reads, *values;       /* Requests and the values they must cover. */
    uint32_t volts, amps;       /* Channel counts in the two MPPT lists. */
    Location mpptLocation;        /* Locate mismatched channel counts. */
    uint32_t stringsPerMppt;
    Span *strings;              /* Extended after the MPPT count is known. */
} MapInfo;

typedef struct Name
{
    struct Name *next;
    Location at;
    char text[];
} Name;

typedef struct
{
    Scope scope;
    unsigned indent;            /* Set by the first child, independent of spacing style. */
    uint32_t seen;              /* Fields already encountered in this mapping. */
    Name *keys;                 /* Variable names in labels, state or fault tables. */
    Location start;
} Frame;

/* Small heap pages amortize allocations for register spans and names. */
typedef struct Page
{
    struct Page *next;
    size_t used;
    uint8_t data[1024];
} Page;

typedef struct
{
    YamlApp_ValidationReport_t *report;
    char entry[YAML_ENTRY_BYTES]; /* Reused as soon as an entry has been checked. */
    uint8_t block[SD_FILE_BLOCK_BYTES];
    Frame frames[8];              /* Schema depth is bounded even for large files. */
    unsigned depth;
    uint32_t ports;               /* Port uniqueness mask. */
    uint8_t slaves[31];           /* Per-port bitmap for addresses 1..247. */
    MapInfo *maps;               /* Most recently opened map at the head. */
    Name *references;             /* Map names referenced by devices. */
    Page *pages;                 /* Released before returning to YamlApp_Run. */
    char *parts[128];             /* Temporary view of one inline collection. */
} Validator;

/* Allocate zeroed, pointer-aligned metadata. Only pointers and 32-bit
 * integers are stored in pages. The caller frees the page chain once. */
static void *Reserve(Validator *v, size_t bytes)
{
    size_t alignment = sizeof(void *);
    bytes = (bytes + alignment - 1U) / alignment * alignment;
    Page *page = v->pages;
    if (bytes > sizeof(page->data))
    {
        return NULL;
    }
    if (!page || bytes > sizeof(page->data) - page->used)
    {
        page = pvPortMalloc(sizeof(*page));
        if (!page)
        {
            return NULL;
        }
        memset(page, 0, sizeof(*page));
        page->next = v->pages;
        v->pages = page;
    }
    void *result = page->data + page->used;
    page->used += bytes;
    return result;
}

/* A report contains copies, never pointers into the temporary line buffer. */
static void Locate(Validator *v, Location at, const char *key)
{
    YamlApp_ValidationReport_t *r = v->report;
    r->line = at.line;
    r->column = at.column;
    strcpy(r->section, sectionNames[at.scope]);
    size_t length = strlen(key);
    if (length >= sizeof(r->key))
    {
        length = sizeof(r->key) - 1U;
    }
    memcpy(r->key, key, length);
    r->key[length] = 0;
}

/* Parse a complete unsigned token. Hex is reserved for device state codes. */
static bool Number(const char *s, uint32_t limit, bool hexAllowed, uint32_t *out)
{
    unsigned base = 10U;
    if (hexAllowed && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        s += 2;
        base = 16U;
    }
    if (!*s)
    {
        return false;
    }
    uint32_t value = 0;
    for (; *s; ++s)
    {
        unsigned digit;
        if (*s >= '0' && *s <= '9') digit = *s - '0';
        else if (*s >= 'a' && *s <= 'f') digit = *s - 'a' + 10U;
        else if (*s >= 'A' && *s <= 'F') digit = *s - 'A' + 10U;
        else return false;

        /* Reject overflow before multiplying. */
        if (digit >= base || digit > limit || value > (limit - digit) / base)
        {
            return false;
        }
        value = value * base + digit;
    }
    *out = value;
    return true;
}

/* Split the outer collection in place. Keep quoted commas and nested
 * fault ranges intact. The SD reader has already balanced the brackets. */
static unsigned SplitFlow(char *text, char open, char **items, unsigned capacity)
{
    size_t length = strlen(text);
    char close = open == '[' ? ']' : '}';
    if (length < 3 || text[0] != open || text[length - 1] != close)
    {
        return 0;
    }
    text[length - 1] = 0;
    char *start = text + 1;
    unsigned count = 0, depth = 0;
    char quote = 0;
    for (char *p = start; ; ++p)
    {
        char c = *p;
        if (!c || (c == ',' && !quote && !depth))
        {
            *p = 0;
            while (*start == ' ') ++start;
            YamlVal_RTrim(start);
            if (!*start || count == capacity || depth || quote) return 0;
            items[count++] = start;
            if (!c) return count;
            start = p + 1;
        }
        else if (quote)
        {
            if (c == quote) quote = 0;
        }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '[' || c == '{') ++depth;
        else if (c == ']' || c == '}')
        {
            if (!depth) return 0;
            --depth;
        }
    }
}

/* The address base and read groups can follow the metrics in the file.
 * Defer coverage checks until the complete map is available. */
static Span *RememberSpan(Validator *v, Location at, uint32_t first, uint32_t width)
{
    Span *span = Reserve(v, sizeof(*span));
    if (span)
    {
        Span **list = at.scope == YV_READS ? &v->maps->reads : &v->maps->values;
        span->first = first;
        span->width = width;
        span->at = at;
        span->next = *list;
        *list = span;
    }
    return span;
}

/* Identify fields in fixed mappings by their bit position. For open-ended
 * mappings compare actual keys so duplicate names cannot hide an entry. */
static YamlApp_CheckError_t CheckKey(Validator *v, Frame *frame, char *key, Location at)
{
    Scope scope = frame->scope;
    Locate(v, at, key);
    if (scope == YV_MAPS || scope == YV_FAULT_CODES || scope == YV_STATES ||
        scope == YV_INVALID_VALUES || scope == YV_LABELS)
    {
        if (!*key || strlen(key) > 127U) return YAML_CHECK_INVALID_VALUE;
        for (Name *old = frame->keys; old; old = old->next)
        {
            if (!strcmp(old->text, key)) return YAML_CHECK_DUPLICATE_KEY;
        }
        Name *name = Reserve(v, sizeof(Name) + strlen(key) + 1U);
        if (!name) return YAML_CHECK_MEMORY;
        strcpy(name->text, key);
        name->next = frame->keys;
        frame->keys = name;
        frame->seen = 1U;
        return YAML_CHECK_NONE;
    }

    /* Each field must belong to this particular section. */
    for (unsigned i = 0; rules[scope].keys[i]; ++i)
    {
        if (!strcmp(key, rules[scope].keys[i]))
        {
            uint32_t mask = 1UL << i;
            if (frame->seen & mask) return YAML_CHECK_DUPLICATE_KEY;
            frame->seen |= mask;
            return YAML_CHECK_NONE;
        }
    }
    return YAML_CHECK_UNKNOWN_KEY;
}

/* Validate inline records such as devices, serial metadata and thresholds.
 * Each record uses a private field mask, independent of previous records. */
static YamlApp_CheckError_t CheckRecord(Validator *v, Location at, char *text)
{
    Frame record = {.scope = at.scope};
    unsigned count = SplitFlow(text, '{', v->parts, 128U);
    if (!count) return YAML_CHECK_SYNTAX;

    uint32_t address = 0, words = 0;
    double low = 0, high = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        char *key = v->parts[i];
        char *value = strchr(key, ':');
        if (!value || value[1] != ' ') return YAML_CHECK_SYNTAX;
        *value++ = 0;
        YamlVal_RTrim(key);
        while (*value == ' ') ++value;
        YamlApp_CheckError_t error = CheckKey(v, &record, key, at);
        if (error) return error;
        if (!YamlVal_Scalar(&value, 0U)) return YAML_CHECK_INVALID_VALUE;

        if (at.scope == YV_DEVICE)
        {
            if (!strcmp(key, "slave"))
            {
                /* Address uniqueness is local to this bus. */
                uint32_t slave;
                if (!Number(value, 247U, false, &slave) || !slave) return YAML_CHECK_SLAVE;
                uint8_t mask = (uint8_t)(1U << (slave % 8U));
                if (v->slaves[slave / 8U] & mask) return YAML_CHECK_DUPLICATE_SLAVE;
                v->slaves[slave / 8U] |= mask;
            }
            else if (!strcmp(key, "map"))
            {
                /* Resolve this reference after reading all map definitions. */
                if (strlen(value) > 127U) return YAML_CHECK_INVALID_VALUE;
                Name *ref = Reserve(v, sizeof(Name) + strlen(value) + 1U);
                if (!ref) return YAML_CHECK_MEMORY;
                strcpy(ref->text, value);
                ref->at = at;
                ref->next = v->references;
                v->references = ref;
            }
        }
        else if (at.scope == YV_SERIAL)
        {
            if (!strcmp(key, "register"))
            {
                if (!Number(value, 65536U, false, &address)) return YAML_CHECK_ADDRESS_RANGE;
            }
            else if (!strcmp(key, "count"))
            {
                if (!Number(value, 125U, false, &words) || !words) return YAML_CHECK_READ_RANGE;
            }
            else if (strcmp(value, "ascii")) return YAML_CHECK_DATA_TYPE;
        }
        else if (at.scope == YV_PHASE_LOSS)
        {
            if (!YamlVal_Decimal(value)) return YAML_CHECK_INVALID_VALUE;
            if (!strcmp(key, "low_v")) low = strtod(value, NULL);
            else high = strtod(value, NULL);
        }
        else if (!YamlVal_Name(key, 0U)) return YAML_CHECK_INVALID_VALUE;
    }

    /* A record is counted only after all required members are present. */
    uint32_t required = (1UL << rules[at.scope].required) - 1U;
    if ((record.seen & required) != required) return YAML_CHECK_MISSING_FIELD;
    if (at.scope == YV_DEVICE) v->report->device_count++;
    if (at.scope == YV_SERIAL && !RememberSpan(v, at, address, words)) return YAML_CHECK_MEMORY;
    if (at.scope == YV_PHASE_LOSS && (low < 0 || high <= low)) return YAML_CHECK_INVALID_VALUE;
    return YAML_CHECK_NONE;
}

/* Validate a sequence row or a list-valued field. All list lengths are
 * independent of the number of devices, maps and metrics in the document. */
static YamlApp_CheckError_t CheckList(Validator *v, Location at, char *key, char *text)
{
    char **items = v->parts;
    unsigned count = SplitFlow(text, '[', items, 128U);
    if (!count) return YAML_CHECK_SYNTAX;
    uint32_t first = 0, width = 0;
    if (at.scope == YV_READS || at.scope == YV_REGISTERS)
    {
        /* Rows use [start, count] or [address, type, scale, name, ...]. */
        if (!Number(items[0], 65536U, false, &first)) return YAML_CHECK_ADDRESS_RANGE;
        if (at.scope == YV_READS)
        {
            if (count != 2 || !Number(items[1], 2000U, false, &width) || !width)
                return YAML_CHECK_READ_RANGE;
            if (!RememberSpan(v, at, first, width)) return YAML_CHECK_MEMORY;
            v->report->read_group_count++;
            return YAML_CHECK_NONE;
        }

        /* Additional metric fields must form complete label/value pairs. */
        if (count < 4 || (count % 2U)) return YAML_CHECK_SYNTAX;
        if (!YamlVal_Scalar(&items[1], 0U)) return YAML_CHECK_DATA_TYPE;
        /* Derive the register span here, where the metric row is decoded. */
        static const struct
        {
            const char *name;
            unsigned words;
        } types[] =
        {
            {"bool", 1}, {"u16", 1}, {"uint16", 1}, {"s16", 1}, {"int16", 1},
            {"u32", 2}, {"uint32", 2}, {"s32", 2}, {"int32", 2},
            {"u64", 4}, {"uint64", 4}, {"s64", 4}, {"int64", 4},
            {"f16", 1}, {"float16", 1}, {"f32", 2}, {"float32", 2},
            {"f64", 4}, {"float64", 4}
        };
        for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
        {
            if (!strcmp(items[1], types[i].name))
            {
                width = types[i].words;
                break;
            }
        }
        if (!width) return YAML_CHECK_DATA_TYPE;
        if (!YamlVal_Decimal(items[2])) return YAML_CHECK_SCALE;
        if (!YamlVal_Scalar(&items[3], 0U) || !YamlVal_Name(items[3], 1U))
            return YAML_CHECK_METRIC_NAME;
        for (unsigned i = 4; i < count; i += 2)
        {
            if (!YamlVal_Scalar(&items[i], 0U) || !YamlVal_Name(items[i], 0U) ||
                !YamlVal_Scalar(&items[i + 1], 0U)) return YAML_CHECK_INVALID_VALUE;
            for (unsigned j = 4; j < i; j += 2)
            {
                if (!strcmp(items[i], items[j])) return YAML_CHECK_DUPLICATE_KEY;
            }
        }
        Span *span = RememberSpan(v, at, first, width);
        if (!span) return YAML_CHECK_MEMORY;
        span->bit = !strcmp(items[1], "bool");
        v->report->register_count++;
        v->report->metric_count++;
        return YAML_CHECK_NONE;
    }

    /* Invalid-value tables refer to real registers too. */
    if (at.scope == YV_INVALID_VALUES)
    {
        if (!Number(key, 65536U, false, &first)) return YAML_CHECK_ADDRESS_RANGE;
        if (!RememberSpan(v, at, first, 1U)) return YAML_CHECK_MEMORY;
    }
    if (at.scope == YV_PUSH && count != 2) return YAML_CHECK_INVALID_VALUE;
    for (unsigned i = 0; i < count; ++i)
    {
        uint32_t n;
        if (at.scope == YV_FAULT_CODES && items[i][0] == '[')
        {
            /* Fault definitions accept individual codes and inclusive ranges. */
            char *bounds[2];
            uint32_t low, high;
            if (SplitFlow(items[i], '[', bounds, 2U) != 2 ||
                !Number(bounds[0], 65535U, true, &low) ||
                !Number(bounds[1], 65535U, true, &high) || low > high)
                return YAML_CHECK_INVALID_VALUE;
            continue;
        }
        if (at.scope == YV_MPPT)
        {
            if (!Number(items[i], 65536U, false, &n)) return YAML_CHECK_ADDRESS_RANGE;
            if (!RememberSpan(v, at, n, 1U)) return YAML_CHECK_MEMORY;
        }
        else if (at.scope == YV_PORT || at.scope == YV_PUSH)
        {
            /* Collect no retry policy here. Only validate delay values. */
            if (!Number(items[i], UINT32_MAX, false, &n)) return YAML_CHECK_INVALID_VALUE;
            if (i == 0) first = n;
            if (at.scope == YV_PUSH && n < first) return YAML_CHECK_INVALID_VALUE;
        }
        else if (!Number(items[i], 65535U, true, &n)) return YAML_CHECK_INVALID_VALUE;
    }
    if (at.scope == YV_MPPT)
    {
        v->maps->mpptLocation = at;
        if (!strcmp(key, "voltage")) v->maps->volts = count;
        else v->maps->amps = count;
        v->report->metric_count += count;
    }
    return YAML_CHECK_NONE;
}

/* Consume one logical line. A NULL entry closes all open blocks at EOF.
 * Indentation is learned from the first child, never hardcoded to 2/4/6. */
static YamlApp_CheckError_t CheckEntry(Validator *v, char *entry, uint32_t line)
{
    char *text = entry;
    while (text && *text == ' ') ++text;
    if (text) YamlVal_RTrim(text);
    if (text && !*text) return YAML_CHECK_NONE;
    unsigned indent = text ? (unsigned)(text - entry) : 0U;
    Location at = {line, indent + 1U, v->frames[v->depth].scope};
    Locate(v, at, "");

    /* A dedent must land on an existing scope. Reject missing children
     * even if the following sibling would otherwise look valid. */
    while (true)
    {
        Frame *top = &v->frames[v->depth];
        if (top->indent == UINT32_MAX && text && indent >= top->start.column)
            top->indent = indent;
        if (text && indent >= top->indent) break;

        uint32_t required = (1UL << rules[top->scope].required) - 1U;
        if (!top->seen || (top->seen & required) != required)
        {
            unsigned i = 0;
            while (i < rules[top->scope].required && (top->seen & (1UL << i))) ++i;
            Locate(v, top->start, i < rules[top->scope].required ? rules[top->scope].keys[i] : "");
            return YAML_CHECK_MISSING_FIELD;
        }
        if (!v->depth) return YAML_CHECK_NONE;
        --v->depth;
    }

    Frame *frame = &v->frames[v->depth];
    if (indent != frame->indent) return YAML_CHECK_INDENTATION;
    at.scope = frame->scope;
    Locate(v, at, "");

    if (at.scope == YV_PORTS || at.scope == YV_DEVICES || at.scope == YV_READS || at.scope == YV_REGISTERS)
    {
        /* Sequence markers belong to the parent list. A port starts its
         * own block mapping immediately after the dash. */
        if (*text != '-' || text[1] != ' ') return YAML_CHECK_SYNTAX;
        do { ++text; } while (*text == ' ');
        frame->seen = 1U;
        if (at.scope == YV_DEVICES)
        {
            at.scope = YV_DEVICE;
            return CheckRecord(v, at, text);
        }
        if (at.scope != YV_PORTS) return CheckList(v, at, "", text);

        memset(v->slaves, 0, sizeof(v->slaves));
        at.scope = YV_PORT;
        at.column = (uint32_t)(text - entry) + 1U;
        frame = &v->frames[++v->depth];
        *frame = (Frame){.scope = YV_PORT, .indent = at.column - 1U, .start = at};
    }

    /* Block keys end at a colon followed by space or end-of-line. */
    char *key = text;
    char *value = strchr(text, ':');
    if (!value || (value[1] && value[1] != ' ')) return YAML_CHECK_SYNTAX;
    *value++ = 0;
    while (*value == ' ') ++value;
    YamlVal_RTrim(key);
    if (!YamlVal_Scalar(&key, 0U)) return YAML_CHECK_SYNTAX;
    if (at.scope == YV_FAULT_CODES && !YamlVal_Name(key, 0U)) return YAML_CHECK_INVALID_VALUE;
    YamlApp_CheckError_t error = CheckKey(v, frame, key, at);
    if (error) return error;

    /* Only these fields can introduce a nested block. */
    Scope child = YV_ROOT;
    switch (at.scope)
    {
        case YV_ROOT:
            if (!strcmp(key, "rs485")) child = YV_PORTS;
            if (!strcmp(key, "maps")) child = YV_MAPS;
            if (!strcmp(key, "site")) child = YV_SITE;
            if (!strcmp(key, "network")) child = YV_NETWORK;
            if (!strcmp(key, "push")) child = YV_PUSH;
            break;
        case YV_PORT:
            if (!strcmp(key, "devices")) child = YV_DEVICES;
            break;
        case YV_MAPS:
        {
            /* The name copied by CheckKey survives entry buffer reuse. */
            MapInfo *map = Reserve(v, sizeof(MapInfo));
            if (!map) return YAML_CHECK_MEMORY;
            map->name = frame->keys->text;
            map->next = v->maps;
            v->maps = map;
            v->report->map_count++;
            v->report->module_count = v->report->map_count;
            child = YV_MAP_FIELDS;
            break;
        }
        case YV_MAP_FIELDS:
            if (!strcmp(key, "reads")) child = YV_READS;
            if (!strcmp(key, "registers")) child = YV_REGISTERS;
            if (!strcmp(key, "invalid")) child = YV_INVALID_VALUES;
            if (!strcmp(key, "mppt")) child = YV_MPPT;
            if (!strcmp(key, "strings")) child = YV_STRINGS;
            if (!strcmp(key, "work_state")) child = YV_WORK_STATE;
            if (!strcmp(key, "fault")) child = YV_FAULTS;
            break;
        case YV_WORK_STATE:
            if (!strcmp(key, "map")) child = YV_STATES;
            break;
        case YV_FAULTS:
            if (!strcmp(key, "map")) child = YV_FAULT_CODES;
            break;
        default:
            break;
    }
    /* A container opens a child scope. All other fields are checked below. */
    if (child != YV_ROOT)
    {
        if (*value || v->depth + 1U >= sizeof(v->frames) / sizeof(v->frames[0]))
        {
            return YAML_CHECK_SYNTAX;
        }
        at.scope = child;
        v->frames[++v->depth] = (Frame){.scope = child, .indent = UINT32_MAX, .start = at};
        return YAML_CHECK_NONE;
    }

    MapInfo *map = v->maps;
    uint32_t n = 0;
    /* Dispatch collections before applying scalar rules. */
    if (at.scope == YV_INVALID_VALUES || at.scope == YV_FAULT_CODES ||
        !strcmp(key, "voltage") || !strcmp(key, "current") ||
        !strcmp(key, "only_in_states") || !strcmp(key, "backoff_ms") ||
        !strcmp(key, "retry_ms"))
    {
        return CheckList(v, at, key, value);
    }
    if (at.scope == YV_MAP_FIELDS && !strcmp(key, "serial")) at.scope = YV_SERIAL;
    if (at.scope == YV_MAP_FIELDS && !strcmp(key, "phase_loss")) at.scope = YV_PHASE_LOSS;
    if (at.scope == YV_SITE && !strcmp(key, "labels")) at.scope = YV_LABELS;
    if (at.scope == YV_SERIAL || at.scope == YV_PHASE_LOSS || at.scope == YV_LABELS)
        return CheckRecord(v, at, value);

    /* A blank quoted push token is allowed for commissioning. */
    if (!*value || !YamlVal_Scalar(&value, !strcmp(key, "token"))) return YAML_CHECK_INVALID_VALUE;
    /* Retain conversion success separately because zero can be a valid base. */
    bool integer = Number(value, UINT32_MAX, false, &n);
    switch (at.scope)
    {
        case YV_ROOT:
            if (!integer || n != 1U) return YAML_CHECK_SCHEMA;
            break;
        case YV_PORT:
            /* Check the physical bus number independently of the UART instance. */
            if (!strcmp(key, "port"))
            {
                if (!integer || !n || n > 6U) return YAML_CHECK_PORT;
                if (v->ports & (1UL << n)) return YAML_CHECK_DUPLICATE_PORT;
                v->ports |= 1UL << n;
                v->report->port_count++;
            }
            else if (!strcmp(key, "baudrate"))
            {
                if (!integer || n < YAML_VALIDATION_MIN_BAUDRATE ||
                    n > YAML_VALIDATION_MAX_BAUDRATE) return YAML_CHECK_BAUDRATE;
            }
            else if (!strcmp(key, "data_bits"))
            {
                if (!integer || n != 8U) return YAML_CHECK_DATA_BITS;
            }
            else if (!strcmp(key, "stop_bits"))
            {
                if (!integer || (n != 1U && n != 2U)) return YAML_CHECK_STOP_BITS;
            }
            else if (!strcmp(key, "parity"))
            {
                if (strcmp(value, "none") && strcmp(value, "even") && strcmp(value, "odd"))
                    return YAML_CHECK_PARITY;
            }
            else if (strcmp(key, "name") && (!integer || !n)) return YAML_CHECK_INVALID_VALUE;
            break;
        case YV_MAP_FIELDS:
            /* Schema 1 declares FC and address base separately. */
            if (!strcmp(key, "fc"))
            {
                if (!integer || !n || n > 4U) return YAML_CHECK_FUNCTION_CODE;
                map->fc = n;
            }
            else if (!strcmp(key, "base"))
            {
                if (!integer || n > 1U) return YAML_CHECK_BASE;
                map->base = n;
            }
            else if (!strcmp(key, "word_order") && strcmp(value, "little") && strcmp(value, "big"))
                return YAML_CHECK_WORD_ORDER;
            break;
        case YV_STRINGS:
        case YV_MPPT:
            /* Schema 1 uses one unsigned word per string/MPPT channel. */
            if (!strcmp(key, "type"))
            {
                if (strcmp(value, "u16") && strcmp(value, "uint16")) return YAML_CHECK_DATA_TYPE;
            }
            else if (!strcmp(key, "first"))
            {
                if (!integer || n > 65536U) return YAML_CHECK_ADDRESS_RANGE;
                map->strings = RememberSpan(v, at, n, 1U);
                if (!map->strings) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "per_mppt"))
            {
                if (!integer || !n || n > 65536U) return YAML_CHECK_INVALID_VALUE;
                map->stringsPerMppt = n;
            }
            else if (!YamlVal_Decimal(value)) return YAML_CHECK_SCALE;
            break;
        /* Both optional diagnostic registers require a mapped word. */
        case YV_WORK_STATE:
        case YV_FAULTS:
            if (!integer || n > 65536U) return YAML_CHECK_ADDRESS_RANGE;
            if (!RememberSpan(v, at, n, 1U)) return YAML_CHECK_MEMORY;
            break;
        case YV_STATES:
            if (!integer || n > 65535U || !Number(key, 65535U, true, &n))
                return YAML_CHECK_INVALID_VALUE;
            break;
        case YV_NETWORK:
            if (!strcmp(key, "dhcp") && strcmp(value, "true") && strcmp(value, "false"))
                return YAML_CHECK_INVALID_VALUE;
            break;
        case YV_SITE:
        case YV_PUSH:
            if ((!strcmp(key, "poll_interval_s") || !strcmp(key, "timeout_ms")) &&
                (!integer || n == 0U)) return YAML_CHECK_INVALID_VALUE;
            break;
        default:
            return YAML_CHECK_SYNTAX;
    }
    return YAML_CHECK_NONE;
}

/* Validate either the active file or DOWNLOAD.TMP using the same callback.
 * storage owns the SD reply queue. argument points to the caller's report.
 * Keep the large buffers off the 1024-word YAML task stack. */
YamlApp_Validation_t YamlApp_ValidateModbusFile(SdFile_Client_t *storage, const TCHAR *path, void *argument)
{
    YamlApp_ValidationReport_t *report = argument;
    /* Reject invalid caller arguments before opening a file. */
    if (!report || !storage || !path) return YAML_VALIDATION_IO_ERROR;
    memset(report, 0, sizeof(*report));
    report->line = report->column = 1U;

    FSIZE_t expected = 0;          /* Compare the byte count against the initial stat. */
    BYTE attributes = 0;
    FRESULT fr = SdFile_Stat(storage, path, &expected, &attributes);
    if (fr != FR_OK)
    {
        report->fatfs_result = fr;
        report->error = YAML_CHECK_IO;
        return YAML_VALIDATION_IO_ERROR;
    }
    if (!expected || (attributes & AM_DIR) || expected > HTTP_FILE_MODBUS_MAX_BYTES)
    {
        report->error = expected ? YAML_CHECK_SIZE_MISMATCH : YAML_CHECK_EMPTY;
        return YAML_VALIDATION_INVALID;
    }

    /* The workspace is needed only for this file, never between cycles. */
    Validator *v = pvPortMalloc(sizeof(*v));
    if (!v)
    {
        report->error = YAML_CHECK_MEMORY;
        return YAML_VALIDATION_IO_ERROR;
    }
    memset(v, 0, sizeof(*v));
    v->report = report;
    v->frames[0].start = (Location){1U, 1U, YV_ROOT};

    /* Keep the logical handle until the common cleanup path. */
    uint32_t fileId = 0;
    fr = SdFile_Open(storage, path, FA_READ, &fileId);
    bool opened = fr == FR_OK;   /* Close only handles successfully returned by SdTask. */
    YamlApp_CheckError_t error = YAML_CHECK_NONE;
    uint32_t line = 1, start = 1;    /* Physical line and start of logical entry. */
    size_t used = 0;
    char closing[8], quote = 0;      /* Expected closing delimiters and open quote. */
    unsigned nesting = 0;
    bool comment = false, cr = false;

    /* Retain parser state across short reads, quotes, comments and CRLF. */
    while (fr == FR_OK && !error)
    {
        uint32_t count = 0;
        fr = SdFile_Read(storage, fileId, v->block, sizeof(v->block), &count);
        if (fr != FR_OK) break;
        if (count > sizeof(v->block) || count > expected - report->bytes_read)
        {
            error = YAML_CHECK_SIZE_MISMATCH;
            break;
        }
        report->bytes_read += count;
        if (!count)
        {
            /* Accept a final record without a newline, but never a partial list. */
            if (report->bytes_read != expected) error = YAML_CHECK_SIZE_MISMATCH;
            else if (quote || nesting || cr) error = YAML_CHECK_SYNTAX;
            else if (used) error = CheckEntry(v, v->entry, start);
            if (!error) error = CheckEntry(v, NULL, line);
            break;
        }
        for (uint32_t i = 0; i < count && !error; ++i)
        {
            char c = (char)v->block[i];
            report->line = line;
            report->column = (uint32_t)used + 1U;
            if (cr && c != '\n')
            {
                error = YAML_CHECK_CHARACTER;
                break;
            }
            cr = c == '\r';
            if (cr) continue;
            if (c == '\n')
            {
                comment = false;
                if (quote || line == UINT32_MAX)
                {
                    error = YAML_CHECK_SYNTAX;
                    break;
                }
                line++;
                if (!nesting)
                {
                    /* Parse complete entries immediately, freeing the line for reuse. */
                    error = CheckEntry(v, v->entry, start);
                    start = line;
                    used = 0;
                    v->entry[0] = 0;
                    continue;
                }
                c = ' '; /* Join continuation lines inside a flow collection. */
            }
            if ((unsigned char)c < 32U || (unsigned char)c > 126U)
            {
                error = YAML_CHECK_CHARACTER;
                break;
            }
            if (comment) continue;

            /* Recognize comments only outside quotes and after whitespace. */
            if (quote)
            {
                if (c == quote) quote = 0;
            }
            else if (c == '#' && (!used || v->entry[used - 1] == ' '))
            {
                comment = true;
                continue;
            }
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '[' || c == '{')
            {
                if (nesting == sizeof(closing))
                {
                    error = YAML_CHECK_SYNTAX;
                    break;
                }
                closing[nesting++] = c == '[' ? ']' : '}';
            }
            else if (c == ']' || c == '}')
            {
                if (!nesting || closing[--nesting] != c)
                {
                    error = YAML_CHECK_SYNTAX;
                    break;
                }
            }
            if (used + 1U >= sizeof(v->entry))
            {
                error = YAML_CHECK_LINE_TOO_LONG;
                break;
            }
            v->entry[used++] = c;
            v->entry[used] = 0;
        }
    }

    /* The complete stream must be valid before resolving cross-references. */
    if (fr != FR_OK || error) goto cleanup;

    /* A declaration may appear before or after its device entries. */
    for (Name *ref = v->references; ref; ref = ref->next)
    {
        MapInfo *map = v->maps;
        while (map && strcmp(map->name, ref->text)) map = map->next;
        if (!map)
        {
            Locate(v, ref->at, "map");
            error = YAML_CHECK_MAP_NOT_FOUND;
            goto cleanup;
        }
    }
    for (MapInfo *map = v->maps; map; map = map->next)
    {
        /* Normalize the configured base only for validating the wire range. */
        for (Span *read = map->reads; read; read = read->next)
        {
            if (read->first < map->base || read->first - map->base + read->width > 65536U ||
                read->width > (map->fc <= 2U ? 2000U : 125U))
            {
                Locate(v, read->at, "reads");
                error = YAML_CHECK_READ_RANGE;
                goto cleanup;
            }
        }
        if (map->volts != map->amps)
        {
            Locate(v, map->mpptLocation, "mppt");
            error = YAML_CHECK_INVALID_VALUE;
            goto cleanup;
        }
        if (map->strings)
        {
            /* String channels are consecutive and can cross read boundaries. */
            if (!map->volts || map->stringsPerMppt > 65536U / map->volts)
            {
                Locate(v, map->strings->at, "per_mppt");
                error = YAML_CHECK_INVALID_VALUE;
                goto cleanup;
            }
            map->strings->width = map->volts * map->stringsPerMppt;
            v->report->metric_count += map->strings->width;
        }

        for (Span *value = map->values; value; value = value->next)
        {
            if (map->fc <= 2 && !value->bit)
            {
                Locate(v, value->at, "type");
                error = YAML_CHECK_DATA_TYPE;
                goto cleanup;
            }
            uint32_t end = value->first + value->width;
            uint32_t step = value == map->strings ? 1U : value->width;
            for (uint32_t address = value->first; address < end; address += step)
            {
                Span *read = map->reads;
                while (read && (address < read->first || address + step > read->first + read->width))
                    read = read->next;
                if (!read)
                {
                    Locate(v, value->at, "register");
                    error = YAML_CHECK_REGISTER_COVERAGE;
                    goto cleanup;
                }
            }
        }
    }
    /* A successful report has no failing field. */
    Locate(v, (Location){line, 1U, YV_ROOT}, "");

cleanup:
    /* Close exactly once after every successful open, even on a syntax error.
     * An I/O or heap failure is retryable. Never discard a potentially valid
     * staged download just because the validator ran out of resources. */
    if (opened)
    {
        FRESULT closeResult = SdFile_Close(storage, fileId);
        if (fr == FR_OK) fr = closeResult;
    }
    while (v->pages)
    {
        Page *old = v->pages;
        v->pages = old->next;
        vPortFree(old);
    }
    vPortFree(v);
    report->fatfs_result = fr;
    report->error = fr == FR_OK ? error : YAML_CHECK_IO;
    if (fr != FR_OK || error == YAML_CHECK_MEMORY) return YAML_VALIDATION_IO_ERROR;
    return error ? YAML_VALIDATION_INVALID : YAML_VALIDATION_VALID;
}

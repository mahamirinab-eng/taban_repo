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
    ctx->extracted = NULL;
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
    /* Adopt any extraction produced by the validator. */
    if (ctx->validation_report.extracted != NULL)
    {
        if (ctx->extracted != NULL) YamlApp_ExtractedFree(ctx->extracted);
        ctx->extracted = ctx->validation_report.extracted;
        ctx->validation_report.extracted = NULL;
    }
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

/* Forward declaration for register labels (defined below). */
struct RegLabelNode;

typedef struct Span
{
    struct Span *next;
    Location at;
    uint32_t first, width;
    bool bit;
    uint32_t ordinal;           /* Sequence number within its kind. */
    /* Register metadata, populated only for YV_REGISTERS spans. */
    const char *metric_name;
    const char *data_type;
    double scale;
    uint32_t label_count;
    struct RegLabelNode *labels;
} Span;

typedef struct MapInfo
{
    struct MapInfo *next;
    char *name;
    uint32_t fc, base;
    Span *reads, *values;
    uint32_t volts, amps;
    Location mpptLocation;
    uint32_t stringsPerMppt;
    Span *strings;

    /* Extracted map metadata. */
    uint32_t map_ordinal;
    const char *word_order;
    uint8_t has_serial;
    uint32_t serial_register;
    uint32_t serial_count;
    const char *serial_type;
    uint8_t has_work_state;
    uint32_t work_state_register;
    uint8_t has_fault;
    uint32_t fault_register;
    uint32_t fault_only_in_states_count;
    const uint32_t *fault_only_in_states;
    uint8_t has_phase_loss;
    double phase_low_v;
    double phase_high_v;
    uint8_t has_mppt;
    const char *mppt_type;
    double mppt_voltage_scale;
    double mppt_current_scale;
    uint32_t mppt_volts_count;
    const uint32_t *mppt_volts;
    uint32_t mppt_amps_count;
    const uint32_t *mppt_amps;
    uint8_t has_strings;
    const char *strings_type;
    double strings_scale;
    uint32_t strings_first;

    /* Collector lists scoped to this map. */
    struct StateNode *states;
    struct FaultNode *faults;
    struct InvalidNode *invalid;
} MapInfo;

/* -------------------------------------------------------------------------
 *  Collector nodes. Populated during parsing in the same pass; consumed
 *  by Extract_Materialize() on VALID. All allocations live in the page
 *  chain and disappear with the Validator.
 * ------------------------------------------------------------------------- */

typedef struct PortNode
{
    struct PortNode *next;
    uint32_t port_ordinal;      /* Index in output ports[]. */
    uint32_t port;
    uint32_t baudrate;
    uint32_t data_bits;
    uint32_t stop_bits;
    const char *parity;
    const char *name;
    uint32_t timeout_ms;
    uint32_t attempts;
    uint32_t frame_gap_ms;
    uint32_t retry_ms_count;
    const uint32_t *retry_ms;
} PortNode;

typedef struct DeviceNode
{
    struct DeviceNode *next;
    uint32_t device_ordinal;    /* Index in output devices[]. */
    uint32_t port_ordinal;      /* Index in output ports[]. */
    uint32_t slave;
    const char *map;
    const char *model;
    const char *zone;
    const char *device_no;
} DeviceNode;

typedef struct StateNode
{
    struct StateNode *next;
    uint32_t state_ordinal;     /* Index in output states[]. */
    uint32_t map_ordinal;
    uint32_t state_code;
    uint32_t label_code;
} StateNode;

typedef struct FaultNode
{
    struct FaultNode *next;
    uint32_t fault_ordinal;     /* Index in output faults[]. */
    uint32_t map_ordinal;
    const char *name;
    uint32_t range_count;
    const uint32_t *ranges_flat; /* [lo0,hi0,lo1,hi1,...]. */
} FaultNode;

typedef struct InvalidNode
{
    struct InvalidNode *next;
    uint32_t invalid_ordinal;   /* Index in output invalid[]. */
    uint32_t map_ordinal;
    uint32_t address;
    uint32_t value_count;
    const uint32_t *values;
} InvalidNode;

struct RegLabelNode
{
    struct RegLabelNode *next;
    const char *key;
    const char *value;
};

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
    char entry[YAML_ENTRY_BYTES];
    uint8_t block[SD_FILE_BLOCK_BYTES];
    Frame frames[8];
    unsigned depth;
    uint32_t ports;
    uint8_t slaves[31];
    MapInfo *maps;
    Name *references;
    Page *pages;
    char *parts[128];

    /* Collector state (materialized on VALID). */
    PortNode *col_ports;
    PortNode *current_port;
    DeviceNode *col_devices;
    uint32_t port_counter;
    uint32_t device_counter;
    uint32_t state_counter;
    uint32_t fault_counter;
    uint32_t invalid_counter;
    uint32_t read_counter;
    uint32_t register_counter;
    uint32_t map_ordinal_counter;

    /* Site metadata. */
    const char *site_plant_id;
    const char *site_case_id;
    const char *site_plant_name;
    uint32_t site_poll_interval_s;
    struct RegLabelNode *site_labels;
    uint32_t site_label_count;

    /* Network metadata. */
    const char *net_dhcp;
    const char *net_ntp;

    /* Push metadata. */
    const char *push_url;
    const char *push_token;
    uint32_t push_timeout_ms;
    uint32_t push_backoff_ms_count;
    const uint32_t *push_backoff_ms;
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

/* Copy s into the validator's page chain. Returns NULL when allocation
 * fails or s is NULL. The returned pointer is valid until the workspace
 * is freed, which is exactly what collector nodes need. */
static const char *PageStr(Validator *v, const char *s)
{
    if (s == NULL) return NULL;
    size_t len = strlen(s) + 1U;
    char *buf = Reserve(v, len);
    if (!buf) return NULL;
    memcpy(buf, s, len);
    return buf;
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
    DeviceNode *dn = NULL;
    if (at.scope == YV_DEVICE)
    {
        dn = Reserve(v, sizeof(*dn));
        if (!dn) return YAML_CHECK_MEMORY;
        dn->device_ordinal = v->device_counter++;
        dn->port_ordinal = v->current_port ? v->current_port->port_ordinal : 0;
        dn->next = v->col_devices;
        v->col_devices = dn;
    }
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
                uint32_t slave;
                if (!Number(value, 247U, false, &slave) || !slave) return YAML_CHECK_SLAVE;
                uint8_t mask = (uint8_t)(1U << (slave % 8U));
                if (v->slaves[slave / 8U] & mask) return YAML_CHECK_DUPLICATE_SLAVE;
                v->slaves[slave / 8U] |= mask;
                dn->slave = slave;
            }
            else if (!strcmp(key, "map"))
            {
                if (strlen(value) > 127U) return YAML_CHECK_INVALID_VALUE;
                Name *ref = Reserve(v, sizeof(Name) + strlen(value) + 1U);
                if (!ref) return YAML_CHECK_MEMORY;
                strcpy(ref->text, value);
                ref->at = at;
                ref->next = v->references;
                v->references = ref;
                dn->map = PageStr(v, value);
                if (!dn->map) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "model"))
            {
                dn->model = PageStr(v, value);
                if (!dn->model) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "zone"))
            {
                dn->zone = PageStr(v, value);
                if (!dn->zone) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "device_no"))
            {
                dn->device_no = PageStr(v, value);
                if (!dn->device_no) return YAML_CHECK_MEMORY;
            }
        }
               else if (at.scope == YV_SERIAL)
        {
            if (!strcmp(key, "register"))
            {
                if (!Number(value, 65536U, false, &address)) return YAML_CHECK_ADDRESS_RANGE;
                v->maps->has_serial = 1;
                v->maps->serial_register = address;
            }
            else if (!strcmp(key, "count"))
            {
                if (!Number(value, 125U, false, &words) || !words) return YAML_CHECK_READ_RANGE;
                v->maps->serial_count = words;
            }
            else
            {
                if (strcmp(value, "ascii")) return YAML_CHECK_DATA_TYPE;
                v->maps->serial_type = PageStr(v, value);
                if (!v->maps->serial_type) return YAML_CHECK_MEMORY;
            }
        }
        else if (at.scope == YV_PHASE_LOSS)
        {
            if (!YamlVal_Decimal(value)) return YAML_CHECK_INVALID_VALUE;
            if (!strcmp(key, "low_v")) low = strtod(value, NULL);
            else high = strtod(value, NULL);
        }
        else if (at.scope == YV_LABELS)
        {
            if (!YamlVal_Name(key, 0U)) return YAML_CHECK_INVALID_VALUE;
            struct RegLabelNode *ln = Reserve(v, sizeof(*ln));
            if (!ln) return YAML_CHECK_MEMORY;
            ln->key = PageStr(v, key);
            ln->value = PageStr(v, value);
            if (!ln->key || !ln->value) return YAML_CHECK_MEMORY;
            ln->next = v->site_labels;
            v->site_labels = ln;
            v->site_label_count++;
        }
        else if (!YamlVal_Name(key, 0U)) return YAML_CHECK_INVALID_VALUE;    }

    /* A record is counted only after all required members are present. */
    uint32_t required = (1UL << rules[at.scope].required) - 1U;
    if ((record.seen & required) != required) return YAML_CHECK_MISSING_FIELD;
    if (at.scope == YV_DEVICE) v->report->device_count++;
    if (at.scope == YV_SERIAL && !RememberSpan(v, at, address, words)) return YAML_CHECK_MEMORY;
    if (at.scope == YV_PHASE_LOSS && (low < 0 || high <= low)) return YAML_CHECK_INVALID_VALUE;
    if (at.scope == YV_PHASE_LOSS)
    {
        v->maps->has_phase_loss = 1;
        v->maps->phase_low_v = low;
        v->maps->phase_high_v = high;
    }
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
        /* YV_FAULT_CODES: one entry per named fault (key) with one or more
     * code ranges. Rewriting here so the flat range array can be built
     * alongside the existing validation. */
    if (at.scope == YV_FAULT_CODES)
    {
        FaultNode *fn = Reserve(v, sizeof(*fn));
        if (!fn) return YAML_CHECK_MEMORY;
        fn->fault_ordinal = v->fault_counter++;
        fn->map_ordinal = v->maps->map_ordinal;
        fn->name = PageStr(v, key);
        if (!fn->name) return YAML_CHECK_MEMORY;
        uint32_t *ranges = Reserve(v, count * 2U * sizeof(uint32_t));
        if (!ranges) return YAML_CHECK_MEMORY;
        uint32_t range_count = 0;
        for (unsigned i = 0; i < count; ++i)
        {
            if (items[i][0] == '[')
            {
                char *bounds[2];
                uint32_t lo, hi;
                if (SplitFlow(items[i], '[', bounds, 2U) != 2 ||
                    !Number(bounds[0], 65535U, true, &lo) ||
                    !Number(bounds[1], 65535U, true, &hi) || lo > hi)
                    return YAML_CHECK_INVALID_VALUE;
                ranges[range_count * 2U] = lo;
                ranges[range_count * 2U + 1U] = hi;
            }
            else
            {
                uint32_t n;
                if (!Number(items[i], 65535U, true, &n)) return YAML_CHECK_INVALID_VALUE;
                ranges[range_count * 2U] = n;
                ranges[range_count * 2U + 1U] = n;
            }
            range_count++;
        }
        fn->range_count = range_count;
        fn->ranges_flat = ranges;
        fn->next = v->maps->faults;
        v->maps->faults = fn;
        return YAML_CHECK_NONE;
    }

    /* YV_PORT retry_ms and YV_PUSH backoff_ms: keep the parsed values. */
    if (!strcmp(key, "retry_ms") && at.scope == YV_PORT)
    {
        uint32_t *retry = Reserve(v, count * sizeof(uint32_t));
        if (!retry) return YAML_CHECK_MEMORY;
        for (unsigned i = 0; i < count; ++i)
        {
            if (!Number(items[i], UINT32_MAX, false, &retry[i]))
                return YAML_CHECK_INVALID_VALUE;
        }
        v->current_port->retry_ms = retry;
        v->current_port->retry_ms_count = count;
        return YAML_CHECK_NONE;
    }
    if (!strcmp(key, "backoff_ms") && at.scope == YV_PUSH)
    {
        uint32_t *backoff = Reserve(v, count * sizeof(uint32_t));
        if (!backoff) return YAML_CHECK_MEMORY;
        for (unsigned i = 0; i < count; ++i)
        {
            if (!Number(items[i], UINT32_MAX, false, &backoff[i]))
                return YAML_CHECK_INVALID_VALUE;
            if (i > 0 && backoff[i] < backoff[i - 1])
                return YAML_CHECK_INVALID_VALUE;
        }
        v->push_backoff_ms = backoff;
        v->push_backoff_ms_count = count;
        return YAML_CHECK_NONE;
    }

    /* YV_FAULTS only_in_states. */
    if (!strcmp(key, "only_in_states") && at.scope == YV_FAULTS)
    {
        uint32_t *st = Reserve(v, count * sizeof(uint32_t));
        if (!st) return YAML_CHECK_MEMORY;
        for (unsigned i = 0; i < count; ++i)
        {
            if (!Number(items[i], 65535U, true, &st[i]))
                return YAML_CHECK_INVALID_VALUE;
        }
        v->maps->fault_only_in_states = st;
        v->maps->fault_only_in_states_count = count;
        return YAML_CHECK_NONE;
    }

    /* YV_MPPT voltage / current: keep the channel list, still create
     * the coverage span for each entry. */
    if (at.scope == YV_MPPT &&
        (!strcmp(key, "voltage") || !strcmp(key, "current")))
    {
        uint32_t *list = Reserve(v, count * sizeof(uint32_t));
        if (!list) return YAML_CHECK_MEMORY;
        for (unsigned i = 0; i < count; ++i)
        {
            uint32_t n;
            if (!Number(items[i], 65536U, false, &n)) return YAML_CHECK_ADDRESS_RANGE;
            list[i] = n;
            if (!RememberSpan(v, at, n, 1U)) return YAML_CHECK_MEMORY;
        }
        if (!strcmp(key, "voltage"))
        {
            v->maps->mppt_volts = list;
            v->maps->mppt_volts_count = count;
            v->maps->volts = count;
        }
        else
        {
            v->maps->mppt_amps = list;
            v->maps->mppt_amps_count = count;
            v->maps->amps = count;
        }
        v->maps->mpptLocation = at;
        v->report->metric_count += count;
        return YAML_CHECK_NONE;
    }

    if (at.scope == YV_READS || at.scope == YV_REGISTERS)
    {
        /* Rows use [start, count] or [address, type, scale, name, ...]. */
        if (!Number(items[0], 65536U, false, &first)) return YAML_CHECK_ADDRESS_RANGE;
        if (at.scope == YV_READS)
        {
            if (count != 2 || !Number(items[1], 2000U, false, &width) || !width)
                return YAML_CHECK_READ_RANGE;
                    Span *span = RememberSpan(v, at, first, width);
            if (!span) return YAML_CHECK_MEMORY;
            span->ordinal = v->read_counter++;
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
        Span *span = RememberSpan(v, at, first, width);
        if (!span) return YAML_CHECK_MEMORY;
        span->bit = !strcmp(items[1], "bool");
        span->ordinal = v->register_counter++;
        span->data_type = PageStr(v, items[1]);
        span->metric_name = PageStr(v, items[3]);
        span->scale = strtod(items[2], NULL);
        if (!span->data_type || !span->metric_name) return YAML_CHECK_MEMORY;
        for (unsigned i = 4; i < count; i += 2)
        {
            if (!YamlVal_Scalar(&items[i], 0U) || !YamlVal_Name(items[i], 0U) ||
                !YamlVal_Scalar(&items[i + 1], 0U)) return YAML_CHECK_INVALID_VALUE;
            for (unsigned j = 4; j < i; j += 2)
            {
                if (!strcmp(items[i], items[j])) return YAML_CHECK_DUPLICATE_KEY;
            }
            struct RegLabelNode *ln = Reserve(v, sizeof(*ln));
            if (!ln) return YAML_CHECK_MEMORY;
            ln->key = PageStr(v, items[i]);
            ln->value = PageStr(v, items[i + 1]);
            if (!ln->key || !ln->value) return YAML_CHECK_MEMORY;
            ln->next = span->labels;
            span->labels = ln;
            span->label_count++;
        }
        v->report->register_count++;
        v->report->metric_count++;
        return YAML_CHECK_NONE;
    }

    /* Invalid-value tables refer to real registers too. */
    InvalidNode *inode = NULL;
    if (at.scope == YV_INVALID_VALUES)
    {
        if (!Number(key, 65536U, false, &first)) return YAML_CHECK_ADDRESS_RANGE;
        if (!RememberSpan(v, at, first, 1U)) return YAML_CHECK_MEMORY;
        inode = Reserve(v, sizeof(*inode));
        if (!inode) return YAML_CHECK_MEMORY;
        inode->invalid_ordinal = v->invalid_counter++;
        inode->map_ordinal = v->maps->map_ordinal;
        inode->address = first;
        inode->value_count = count;
        if (count)
        {
            uint32_t *vals = Reserve(v, count * sizeof(uint32_t));
            if (!vals) return YAML_CHECK_MEMORY;
            inode->values = vals;
        }
        inode->next = v->maps->invalid;
        v->maps->invalid = inode;
    }
    if (at.scope == YV_PUSH && count != 2) return YAML_CHECK_INVALID_VALUE;
    for (unsigned i = 0; i < count; ++i)
    {
        uint32_t n;
        if (at.scope == YV_PORT || at.scope == YV_PUSH)
        {
            /* Collect no retry policy here. Only validate delay values. */
            if (!Number(items[i], UINT32_MAX, false, &n)) return YAML_CHECK_INVALID_VALUE;
            if (i == 0) first = n;
            if (at.scope == YV_PUSH && n < first) return YAML_CHECK_INVALID_VALUE;
        }
        else if (!Number(items[i], 65535U, true, &n)) return YAML_CHECK_INVALID_VALUE;
        
        if (at.scope == YV_INVALID_VALUES && inode)
        {
            ((uint32_t *)inode->values)[i] = n;
        }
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

        /* C8a: begin a new port record for the collector. */
        PortNode *pn = Reserve(v, sizeof(*pn));
        if (!pn) return YAML_CHECK_MEMORY;
        pn->port_ordinal = v->port_counter++;
        pn->next = v->col_ports;
        v->col_ports = pn;
        v->current_port = pn;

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
            /* C8b: record ordinal for output placement. */
            map->map_ordinal = v->map_ordinal_counter++;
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
            /* Check the physical bus number independently of the UART instance.
             * C8c: also capture every port scalar into the collector. */
            if (!strcmp(key, "port"))
            {
                if (!integer || !n || n > 6U) return YAML_CHECK_PORT;
                if (v->ports & (1UL << n)) return YAML_CHECK_DUPLICATE_PORT;
                v->ports |= 1UL << n;
                v->report->port_count++;
                v->current_port->port = n;
            }
            else if (!strcmp(key, "baudrate"))
            {
                if (!integer || n < YAML_VALIDATION_MIN_BAUDRATE ||
                    n > YAML_VALIDATION_MAX_BAUDRATE) return YAML_CHECK_BAUDRATE;
                v->current_port->baudrate = n;
            }
            else if (!strcmp(key, "data_bits"))
            {
                if (!integer || n != 8U) return YAML_CHECK_DATA_BITS;
                v->current_port->data_bits = n;
            }
            else if (!strcmp(key, "stop_bits"))
            {
                if (!integer || (n != 1U && n != 2U)) return YAML_CHECK_STOP_BITS;
                v->current_port->stop_bits = n;
            }
            else if (!strcmp(key, "parity"))
            {
                if (strcmp(value, "none") && strcmp(value, "even") && strcmp(value, "odd"))
                    return YAML_CHECK_PARITY;
                v->current_port->parity = PageStr(v, value);
                if (!v->current_port->parity) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "name"))
            {
                v->current_port->name = PageStr(v, value);
                if (!v->current_port->name) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "timeout_ms"))
            {
                if (!integer || !n) return YAML_CHECK_INVALID_VALUE;
                v->current_port->timeout_ms = n;
            }
            else if (!strcmp(key, "attempts"))
            {
                if (!integer || !n) return YAML_CHECK_INVALID_VALUE;
                v->current_port->attempts = n;
            }
            else if (!strcmp(key, "frame_gap_ms"))
            {
                if (!integer || !n) return YAML_CHECK_INVALID_VALUE;
                v->current_port->frame_gap_ms = n;
            }
            else if (!integer || !n) return YAML_CHECK_INVALID_VALUE;
            break;
        case YV_MAP_FIELDS:
            /* Schema 1 declares FC and address base separately.
             * C8d: capture word_order into the map. */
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
            else if (!strcmp(key, "word_order"))
            {
                if (strcmp(value, "little") && strcmp(value, "big"))
                    return YAML_CHECK_WORD_ORDER;
                map->word_order = PageStr(v, value);
                if (!map->word_order) return YAML_CHECK_MEMORY;
            }
            break;
        case YV_STRINGS:
            /* C8e: split YV_STRINGS from YV_MPPT so each captures its own fields. */
            if (!strcmp(key, "type"))
            {
                if (strcmp(value, "u16") && strcmp(value, "uint16")) return YAML_CHECK_DATA_TYPE;
                map->has_strings = 1;
                map->strings_type = PageStr(v, value);
                if (!map->strings_type) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "first"))
            {
                if (!integer || n > 65536U) return YAML_CHECK_ADDRESS_RANGE;
                map->strings = RememberSpan(v, at, n, 1U);
                if (!map->strings) return YAML_CHECK_MEMORY;
                map->strings_first = n;
            }
            else if (!strcmp(key, "per_mppt"))
            {
                if (!integer || !n || n > 65536U) return YAML_CHECK_INVALID_VALUE;
                map->stringsPerMppt = n;
            }
            else if (!strcmp(key, "scale"))
            {
                if (!YamlVal_Decimal(value)) return YAML_CHECK_SCALE;
                map->strings_scale = strtod(value, NULL);
            }
            else
            {
                return YAML_CHECK_INVALID_VALUE;
            }
            break;
        case YV_MPPT:
            /* C8e: separate branch; type + scales captured. The voltage /
             * current lists are dispatched via CheckList (the "voltage" /
             * "current" keys above) and land in the collector there. */
            if (!strcmp(key, "type"))
            {
                if (strcmp(value, "u16") && strcmp(value, "uint16")) return YAML_CHECK_DATA_TYPE;
                map->has_mppt = 1;
                map->mppt_type = PageStr(v, value);
                if (!map->mppt_type) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "voltage_scale"))
            {
                if (!YamlVal_Decimal(value)) return YAML_CHECK_SCALE;
                map->mppt_voltage_scale = strtod(value, NULL);
            }
            else if (!strcmp(key, "current_scale"))
            {
                if (!YamlVal_Decimal(value)) return YAML_CHECK_SCALE;
                map->mppt_current_scale = strtod(value, NULL);
            }
            else
            {
                return YAML_CHECK_INVALID_VALUE;
            }
            break;
        /* Both optional diagnostic registers require a mapped word.
         * C8f: split the two cases so each records its presence flag. */
        case YV_WORK_STATE:
            if (!integer || n > 65536U) return YAML_CHECK_ADDRESS_RANGE;
            if (!RememberSpan(v, at, n, 1U)) return YAML_CHECK_MEMORY;
            map->has_work_state = 1;
            map->work_state_register = n;
            break;
        case YV_FAULTS:
            if (!integer || n > 65536U) return YAML_CHECK_ADDRESS_RANGE;
            if (!RememberSpan(v, at, n, 1U)) return YAML_CHECK_MEMORY;
            map->has_fault = 1;
            map->fault_register = n;
            break;
        case YV_STATES:
        {
            /* C8g: capture the state-code -> numeric-label pair into the
             * per-map collector. Schema 1 still requires a numeric value. */
            uint32_t label_code = n;
            uint32_t state_code;
            if (!integer || n > 65535U) return YAML_CHECK_INVALID_VALUE;
            if (!Number(key, 65535U, true, &state_code)) return YAML_CHECK_INVALID_VALUE;
            StateNode *sn = Reserve(v, sizeof(*sn));
            if (!sn) return YAML_CHECK_MEMORY;
            sn->state_ordinal = v->state_counter++;
            sn->map_ordinal = map->map_ordinal;
            sn->state_code = state_code;
            sn->label_code = label_code;
            sn->next = map->states;
            map->states = sn;
            break;
        }
        case YV_NETWORK:
            /* C8h: capture dhcp / ntp scalars. */
            if (!strcmp(key, "dhcp"))
            {
                if (strcmp(value, "true") && strcmp(value, "false"))
                    return YAML_CHECK_INVALID_VALUE;
                v->net_dhcp = PageStr(v, value);
                if (!v->net_dhcp) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "ntp"))
            {
                v->net_ntp = PageStr(v, value);
                if (!v->net_ntp) return YAML_CHECK_MEMORY;
            }
            break;
        case YV_SITE:
            /* C8i: split YV_SITE from YV_PUSH and capture each side. */
            if (!strcmp(key, "poll_interval_s"))
            {
                if (!integer || n == 0U) return YAML_CHECK_INVALID_VALUE;
                v->site_poll_interval_s = n;
            }
            else if (!strcmp(key, "plant_id"))
            {
                v->site_plant_id = PageStr(v, value);
                if (!v->site_plant_id) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "case_id"))
            {
                v->site_case_id = PageStr(v, value);
                if (!v->site_case_id) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "plant_name"))
            {
                v->site_plant_name = PageStr(v, value);
                if (!v->site_plant_name) return YAML_CHECK_MEMORY;
            }
            break;
        case YV_PUSH:
            if (!strcmp(key, "timeout_ms"))
            {
                if (!integer || n == 0U) return YAML_CHECK_INVALID_VALUE;
                v->push_timeout_ms = n;
            }
            else if (!strcmp(key, "url"))
            {
                v->push_url = PageStr(v, value);
                if (!v->push_url) return YAML_CHECK_MEMORY;
            }
            else if (!strcmp(key, "token"))
            {
                v->push_token = PageStr(v, value);
                if (!v->push_token) return YAML_CHECK_MEMORY;
            }
            break;
        default:
            return YAML_CHECK_SYNTAX;
    }  return YAML_CHECK_NONE;
}

/* -------------------------------------------------------------------------
 *  Materialize collector lists into flat heap arrays. Called once per
 *  accepted file. Returns NULL on allocation failure; the validation
 *  result is still VALID (report->extracted == NULL).
 * ------------------------------------------------------------------------- */
void YamlApp_ExtractedFree(YamlApp_Extracted_t *ex);   /* fwd decl */

static YamlApp_Extracted_t *Extract_Materialize(Validator *v)
{
    YamlApp_Extracted_t *ex = pvPortMalloc(sizeof(*ex));
    if (!ex) return NULL;
    memset(ex, 0, sizeof(*ex));

    /* Count everything we will emit. */
    uint32_t port_count = 0, device_count = 0;
    for (PortNode *p = v->col_ports; p; p = p->next) port_count++;
    for (DeviceNode *d = v->col_devices; d; d = d->next) device_count++;

    uint32_t map_count = v->map_ordinal_counter;
    uint32_t read_count = v->read_counter;
    uint32_t register_count = v->register_counter;
    uint32_t state_count = v->state_counter;
    uint32_t fault_count = v->fault_counter;
    uint32_t invalid_count = v->invalid_counter;
    uint32_t mppt_count = 0, strings_count = 0;
    for (MapInfo *m = v->maps; m; m = m->next)
    {
        if (m->has_mppt) mppt_count++;
        if (m->has_strings) strings_count++;
    }

    /* Allocate each array. Counts are zero for absent sections. */
    if (port_count)     { ex->ports     = pvPortMalloc(port_count     * sizeof(YamlApp_PortCfg_t));     if (!ex->ports)     goto fail; }
    if (device_count)   { ex->devices   = pvPortMalloc(device_count   * sizeof(YamlApp_DeviceCfg_t));   if (!ex->devices)   goto fail; }
    if (map_count)      { ex->maps      = pvPortMalloc(map_count      * sizeof(YamlApp_MapCfg_t));      if (!ex->maps)      goto fail; }
    if (read_count)     { ex->reads     = pvPortMalloc(read_count     * sizeof(YamlApp_ReadGroup_t));   if (!ex->reads)     goto fail; }
    if (register_count) { ex->registers = pvPortMalloc(register_count * sizeof(YamlApp_RegisterDef_t)); if (!ex->registers) goto fail; }
    if (mppt_count)     { ex->mppt      = pvPortMalloc(mppt_count     * sizeof(YamlApp_MpptCfg_t));     if (!ex->mppt)      goto fail; }
    if (strings_count)  { ex->strings   = pvPortMalloc(strings_count  * sizeof(YamlApp_StringsCfg_t));  if (!ex->strings)   goto fail; }
    if (state_count)    { ex->states    = pvPortMalloc(state_count    * sizeof(YamlApp_StateEntry_t));  if (!ex->states)    goto fail; }
    if (fault_count)    { ex->faults    = pvPortMalloc(fault_count    * sizeof(YamlApp_FaultEntry_t));  if (!ex->faults)    goto fail; }
    if (invalid_count)  { ex->invalid   = pvPortMalloc(invalid_count  * sizeof(YamlApp_InvalidEntry_t));if (!ex->invalid)   goto fail; }

    ex->port_count = port_count;
    ex->device_count = device_count;
    ex->map_count = map_count;
    ex->read_count = read_count;
    ex->register_count = register_count;
    ex->mppt_count = mppt_count;
    ex->strings_count = strings_count;
    ex->state_count = state_count;
    ex->fault_count = fault_count;
    ex->invalid_count = invalid_count;

    /* Ports: place by ordinal. */
    for (PortNode *p = v->col_ports; p; p = p->next)
    {
        YamlApp_PortCfg_t *dst = &ex->ports[p->port_ordinal];
        dst->port = p->port;
        dst->baudrate = p->baudrate;
        dst->data_bits = p->data_bits;
        dst->stop_bits = p->stop_bits;
        if (p->parity) { dst->parity = pvPortMalloc(strlen(p->parity) + 1); if (!dst->parity) goto fail; strcpy(dst->parity, p->parity); }
        if (p->name)   { dst->name   = pvPortMalloc(strlen(p->name)   + 1); if (!dst->name)   goto fail; strcpy(dst->name,   p->name);   }
        dst->timeout_ms = p->timeout_ms;
        dst->attempts = p->attempts;
        dst->frame_gap_ms = p->frame_gap_ms;
        dst->retry_ms_count = p->retry_ms_count;
        if (p->retry_ms_count)
        {
            dst->retry_ms = pvPortMalloc(p->retry_ms_count * sizeof(uint32_t));
            if (!dst->retry_ms) goto fail;
            memcpy(dst->retry_ms, p->retry_ms, p->retry_ms_count * sizeof(uint32_t));
        }
    }

    /* Devices: place by ordinal. */
    for (DeviceNode *d = v->col_devices; d; d = d->next)
    {
        YamlApp_DeviceCfg_t *dst = &ex->devices[d->device_ordinal];
        dst->port_index = d->port_ordinal;
        dst->slave = d->slave;
        if (d->map)       { dst->map       = pvPortMalloc(strlen(d->map)       + 1); if (!dst->map)       goto fail; strcpy(dst->map,       d->map);       }
        if (d->model)     { dst->model     = pvPortMalloc(strlen(d->model)     + 1); if (!dst->model)     goto fail; strcpy(dst->model,     d->model);     }
        if (d->zone)      { dst->zone      = pvPortMalloc(strlen(d->zone)      + 1); if (!dst->zone)      goto fail; strcpy(dst->zone,      d->zone);      }
        if (d->device_no) { dst->device_no = pvPortMalloc(strlen(d->device_no) + 1); if (!dst->device_no) goto fail; strcpy(dst->device_no, d->device_no); }
    }

    /* Maps plus per-map sub-arrays. Walk maps by ordinal. */
    uint32_t read_pos = 0, reg_pos = 0, mppt_pos = 0, strings_pos = 0;
    for (MapInfo *m = v->maps; m; m = m->next)
    {
        uint32_t mo = m->map_ordinal;
        YamlApp_MapCfg_t *dst = &ex->maps[mo];
        if (m->name)       { dst->name       = pvPortMalloc(strlen(m->name)       + 1); if (!dst->name)       goto fail; strcpy(dst->name,       m->name);       }
        if (m->word_order) { dst->word_order = pvPortMalloc(strlen(m->word_order) + 1); if (!dst->word_order) goto fail; strcpy(dst->word_order, m->word_order); }
        dst->fc = m->fc;
        dst->base = m->base;
        dst->has_serial = m->has_serial;
        dst->serial_register = m->serial_register;
        dst->serial_count = m->serial_count;
        if (m->serial_type) { dst->serial_type = pvPortMalloc(strlen(m->serial_type) + 1); if (!dst->serial_type) goto fail; strcpy(dst->serial_type, m->serial_type); }
        dst->has_work_state = m->has_work_state;
        dst->work_state_register = m->work_state_register;
        dst->has_fault = m->has_fault;
        dst->fault_register = m->fault_register;
        dst->fault_only_in_states_count = m->fault_only_in_states_count;
        if (m->fault_only_in_states_count)
        {
            dst->fault_only_in_states = pvPortMalloc(m->fault_only_in_states_count * sizeof(uint32_t));
            if (!dst->fault_only_in_states) goto fail;
            memcpy(dst->fault_only_in_states, m->fault_only_in_states, m->fault_only_in_states_count * sizeof(uint32_t));
        }
        dst->has_phase_loss = m->has_phase_loss;
        dst->phase_low_v = m->phase_low_v;
        dst->phase_high_v = m->phase_high_v;
        dst->has_mppt = m->has_mppt;
        if (m->mppt_type) { dst->mppt_type = pvPortMalloc(strlen(m->mppt_type) + 1); if (!dst->mppt_type) goto fail; strcpy(dst->mppt_type, m->mppt_type); }
        dst->mppt_voltage_scale = m->mppt_voltage_scale;
        dst->mppt_current_scale = m->mppt_current_scale;
        dst->has_strings = m->has_strings;
        if (m->strings_type) { dst->strings_type = pvPortMalloc(strlen(m->strings_type) + 1); if (!dst->strings_type) goto fail; strcpy(dst->strings_type, m->strings_type); }
        dst->strings_scale = m->strings_scale;
        dst->strings_first = m->strings_first;
        dst->strings_per_mppt = m->stringsPerMppt;

        /* Reads: place at ordinal; also record map index. */
        for (Span *sp = m->reads; sp; sp = sp->next)
        {
            YamlApp_ReadGroup_t *rd = &ex->reads[sp->ordinal];
            rd->map_index = mo;
            rd->start = sp->first;
            rd->count = sp->width;
            read_pos++;
        }
        (void)read_pos;

        /* Registers: only spans with metric metadata came from YV_REGISTERS. */
        for (Span *sp = m->values; sp; sp = sp->next)
        {
            if (sp->metric_name == NULL) continue;
            YamlApp_RegisterDef_t *rd = &ex->registers[sp->ordinal];
            rd->map_index = mo;
            rd->address = sp->first;
            rd->scale = sp->scale;
            if (sp->data_type)   { rd->data_type   = pvPortMalloc(strlen(sp->data_type)   + 1); if (!rd->data_type)   goto fail; strcpy(rd->data_type,   sp->data_type);   }
            if (sp->metric_name) { rd->metric_name = pvPortMalloc(strlen(sp->metric_name) + 1); if (!rd->metric_name) goto fail; strcpy(rd->metric_name, sp->metric_name); }
            rd->label_count = sp->label_count;
            if (sp->label_count)
            {
                rd->labels = pvPortMalloc(sp->label_count * sizeof(YamlApp_Label_t));
                if (!rd->labels) goto fail;
                uint32_t li = sp->label_count;
                for (struct RegLabelNode *ln = sp->labels; ln; ln = ln->next)
                {
                    li--;
                    rd->labels[li].key   = pvPortMalloc(strlen(ln->key)   + 1); if (!rd->labels[li].key)   goto fail; strcpy(rd->labels[li].key,   ln->key);
                    rd->labels[li].value = pvPortMalloc(strlen(ln->value) + 1); if (!rd->labels[li].value) goto fail; strcpy(rd->labels[li].value, ln->value);
                }
            }
            reg_pos++;
        }
        (void)reg_pos;

        /* MPPT: one entry per map that had a block. */
        if (m->has_mppt)
        {
            YamlApp_MpptCfg_t *md = &ex->mppt[mppt_pos++];
            md->map_index = mo;
            if (m->mppt_type) { md->type = pvPortMalloc(strlen(m->mppt_type) + 1); if (!md->type) goto fail; strcpy(md->type, m->mppt_type); }
            md->voltage_scale = m->mppt_voltage_scale;
            md->current_scale = m->mppt_current_scale;
            md->volts_count = m->mppt_volts_count;
            if (m->mppt_volts_count)
            {
                md->volts = pvPortMalloc(m->mppt_volts_count * sizeof(uint32_t));
                if (!md->volts) goto fail;
                memcpy(md->volts, m->mppt_volts, m->mppt_volts_count * sizeof(uint32_t));
            }
            md->amps_count = m->mppt_amps_count;
            if (m->mppt_amps_count)
            {
                md->amps = pvPortMalloc(m->mppt_amps_count * sizeof(uint32_t));
                if (!md->amps) goto fail;
                memcpy(md->amps, m->mppt_amps, m->mppt_amps_count * sizeof(uint32_t));
            }
        }

        /* Strings: one entry per map that had a block. */
        if (m->has_strings)
        {
            YamlApp_StringsCfg_t *sd = &ex->strings[strings_pos++];
            sd->map_index = mo;
            if (m->strings_type) { sd->type = pvPortMalloc(strlen(m->strings_type) + 1); if (!sd->type) goto fail; strcpy(sd->type, m->strings_type); }
            sd->scale = m->strings_scale;
            sd->first = m->strings_first;
            sd->per_mppt = m->stringsPerMppt;
        }
    }

    /* States: place by ordinal. */
    for (MapInfo *m = v->maps; m; m = m->next)
    {
        for (StateNode *sn = m->states; sn; sn = sn->next)
        {
            YamlApp_StateEntry_t *sd = &ex->states[sn->state_ordinal];
            sd->map_index = sn->map_ordinal;
            sd->state_code = sn->state_code;
            sd->label_code = sn->label_code;
        }
    }

    /* Faults: place by ordinal. */
    for (MapInfo *m = v->maps; m; m = m->next)
    {
        for (FaultNode *fn = m->faults; fn; fn = fn->next)
        {
            YamlApp_FaultEntry_t *fd = &ex->faults[fn->fault_ordinal];
            fd->map_index = fn->map_ordinal;
            if (fn->name) { fd->name = pvPortMalloc(strlen(fn->name) + 1); if (!fd->name) goto fail; strcpy(fd->name, fn->name); }
            fd->range_count = fn->range_count;
            if (fn->range_count)
            {
                fd->ranges = pvPortMalloc(fn->range_count * sizeof(YamlApp_CodeRange_t));
                if (!fd->ranges) goto fail;
                for (uint32_t ri = 0; ri < fn->range_count; ++ri)
                {
                    fd->ranges[ri].code_lo = fn->ranges_flat[ri * 2];
                    fd->ranges[ri].code_hi = fn->ranges_flat[ri * 2 + 1];
                }
            }
        }
    }

    /* Invalid values: place by ordinal. */
    for (MapInfo *m = v->maps; m; m = m->next)
    {
        for (InvalidNode *in = m->invalid; in; in = in->next)
        {
            YamlApp_InvalidEntry_t *dst = &ex->invalid[in->invalid_ordinal];
            dst->map_index = in->map_ordinal;
            dst->address = in->address;
            dst->value_count = in->value_count;
            if (in->value_count)
            {
                dst->values = pvPortMalloc(in->value_count * sizeof(uint32_t));
                if (!dst->values) goto fail;
                memcpy(dst->values, in->values, in->value_count * sizeof(uint32_t));
            }
        }
    }

    /* Site scalars. */
    if (v->site_plant_id)   { ex->site_plant_id   = pvPortMalloc(strlen(v->site_plant_id)   + 1); if (!ex->site_plant_id)   goto fail; strcpy(ex->site_plant_id,   v->site_plant_id);   }
    if (v->site_case_id)    { ex->site_case_id    = pvPortMalloc(strlen(v->site_case_id)    + 1); if (!ex->site_case_id)    goto fail; strcpy(ex->site_case_id,    v->site_case_id);    }
    if (v->site_plant_name) { ex->site_plant_name = pvPortMalloc(strlen(v->site_plant_name) + 1); if (!ex->site_plant_name) goto fail; strcpy(ex->site_plant_name, v->site_plant_name); }
    ex->site_poll_interval_s = v->site_poll_interval_s;
    ex->site_label_count = v->site_label_count;
    if (v->site_label_count)
    {
        ex->site_labels = pvPortMalloc(v->site_label_count * sizeof(YamlApp_Label_t));
        if (!ex->site_labels) goto fail;
        uint32_t li = v->site_label_count;
        for (struct RegLabelNode *ln = v->site_labels; ln; ln = ln->next)
        {
            li--;
            ex->site_labels[li].key   = pvPortMalloc(strlen(ln->key)   + 1); if (!ex->site_labels[li].key)   goto fail; strcpy(ex->site_labels[li].key,   ln->key);
            ex->site_labels[li].value = pvPortMalloc(strlen(ln->value) + 1); if (!ex->site_labels[li].value) goto fail; strcpy(ex->site_labels[li].value, ln->value);
        }
    }

    /* Network scalars. */
    if (v->net_dhcp) { ex->net_dhcp = pvPortMalloc(strlen(v->net_dhcp) + 1); if (!ex->net_dhcp) goto fail; strcpy(ex->net_dhcp, v->net_dhcp); }
    if (v->net_ntp)  { ex->net_ntp  = pvPortMalloc(strlen(v->net_ntp)  + 1); if (!ex->net_ntp)  goto fail; strcpy(ex->net_ntp,  v->net_ntp);  }

    /* Push scalars. */
    if (v->push_url)   { ex->push_url   = pvPortMalloc(strlen(v->push_url)   + 1); if (!ex->push_url)   goto fail; strcpy(ex->push_url,   v->push_url);   }
    if (v->push_token) { ex->push_token = pvPortMalloc(strlen(v->push_token) + 1); if (!ex->push_token) goto fail; strcpy(ex->push_token, v->push_token); }
    ex->push_timeout_ms = v->push_timeout_ms;
    ex->push_backoff_ms_count = v->push_backoff_ms_count;
    if (v->push_backoff_ms_count)
    {
        ex->push_backoff_ms = pvPortMalloc(v->push_backoff_ms_count * sizeof(uint32_t));
        if (!ex->push_backoff_ms) goto fail;
        memcpy(ex->push_backoff_ms, v->push_backoff_ms, v->push_backoff_ms_count * sizeof(uint32_t));
    }

    return ex;

fail:
    YamlApp_ExtractedFree(ex);
    return NULL;
}

/* Release an extracted configuration. Safe on partially-built structures
 * because every array and string is NULL-initialized and only freed if
 * non-NULL. */
void YamlApp_ExtractedFree(YamlApp_Extracted_t *ex)
{
    if (!ex) return;

    for (uint32_t i = 0; i < ex->port_count; ++i)
    {
        vPortFree(ex->ports[i].parity);
        vPortFree(ex->ports[i].name);
        vPortFree(ex->ports[i].retry_ms);
    }
    vPortFree(ex->ports);

    for (uint32_t i = 0; i < ex->device_count; ++i)
    {
        vPortFree(ex->devices[i].map);
        vPortFree(ex->devices[i].model);
        vPortFree(ex->devices[i].zone);
        vPortFree(ex->devices[i].device_no);
    }
    vPortFree(ex->devices);

    for (uint32_t i = 0; i < ex->map_count; ++i)
    {
        vPortFree(ex->maps[i].name);
        vPortFree(ex->maps[i].word_order);
        vPortFree(ex->maps[i].serial_type);
        vPortFree(ex->maps[i].fault_only_in_states);
        vPortFree(ex->maps[i].mppt_type);
        vPortFree(ex->maps[i].strings_type);
    }
    vPortFree(ex->maps);

    vPortFree(ex->reads);

    for (uint32_t i = 0; i < ex->register_count; ++i)
    {
        vPortFree(ex->registers[i].data_type);
        vPortFree(ex->registers[i].metric_name);
        for (uint32_t li = 0; li < ex->registers[i].label_count; ++li)
        {
            vPortFree(ex->registers[i].labels[li].key);
            vPortFree(ex->registers[i].labels[li].value);
        }
        vPortFree(ex->registers[i].labels);
    }
    vPortFree(ex->registers);

    for (uint32_t i = 0; i < ex->mppt_count; ++i)
    {
        vPortFree(ex->mppt[i].type);
        vPortFree(ex->mppt[i].volts);
        vPortFree(ex->mppt[i].amps);
    }
    vPortFree(ex->mppt);

    for (uint32_t i = 0; i < ex->strings_count; ++i)
        vPortFree(ex->strings[i].type);
    vPortFree(ex->strings);

    vPortFree(ex->states);

    for (uint32_t i = 0; i < ex->fault_count; ++i)
    {
        vPortFree(ex->faults[i].name);
        vPortFree(ex->faults[i].ranges);
    }
    vPortFree(ex->faults);

    for (uint32_t i = 0; i < ex->invalid_count; ++i)
        vPortFree(ex->invalid[i].values);
    vPortFree(ex->invalid);

    vPortFree(ex->site_plant_id);
    vPortFree(ex->site_case_id);
    vPortFree(ex->site_plant_name);
    for (uint32_t i = 0; i < ex->site_label_count; ++i)
    {
        vPortFree(ex->site_labels[i].key);
        vPortFree(ex->site_labels[i].value);
    }
    vPortFree(ex->site_labels);

    vPortFree(ex->net_dhcp);
    vPortFree(ex->net_ntp);
    vPortFree(ex->push_url);
    vPortFree(ex->push_token);
    vPortFree(ex->push_backoff_ms);

    vPortFree(ex);
}


/* Validate either the active file or DOWNLOAD.TMP using the same callback.
 * storage owns the SD reply queue. argument points to the caller's report.
 * Keep the large buffers off the 1024-word YAML task stack. */
YamlApp_Validation_t YamlApp_ValidateModbusFile(SdFile_Client_t *storage, const TCHAR *path, void *argument)
{
    YamlApp_ValidationReport_t *report = argument;
    /* Reject invalid caller arguments before opening a file. */
    if (!report || !storage || !path) return YAML_VALIDATION_IO_ERROR;
    /* Drop any extraction left over from a previous call. */
    if (report->extracted != NULL)
    {
        YamlApp_ExtractedFree(report->extracted);
        report->extracted = NULL;
    }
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
        /* All semantic checks passed — materialize the extraction. */
    report->extracted = Extract_Materialize(v);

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

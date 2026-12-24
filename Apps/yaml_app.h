/* Independent blocking YAML application for Taban. */
#ifndef TABAN_YAML_APP_H
#define TABAN_YAML_APP_H
#include "http_file_download.h"

#ifdef __cplusplus
extern "C" {
#endif

/* BRING-UP defaults, not a finalized production update schedule.
 * Override only after deciding the desired update/retry intervals. */
#ifndef YAML_APP_CHECK_INTERVAL_MS
#define YAML_APP_CHECK_INTERVAL_MS 60000U
#endif
#ifndef YAML_APP_RETRY_INTERVAL_MS
#define YAML_APP_RETRY_INTERVAL_MS 30000U
#endif

typedef enum
{
    YAML_APP_IDLE = 0,
    YAML_APP_WAIT_SD,
    YAML_APP_RECOVER,
    YAML_APP_LOAD_LOCAL,
    YAML_APP_WAIT_NETWORK,
    YAML_APP_HEAD,
    YAML_APP_GET,
    YAML_APP_VALIDATE,
    YAML_APP_COMMIT,
    YAML_APP_UNCHANGED,
    YAML_APP_UPDATED,
    YAML_APP_STAGED_VALIDATOR_MISSING,
    YAML_APP_REJECTED,
    YAML_APP_STORAGE_ERROR,
    YAML_APP_DOWNLOAD_ERROR,
    YAML_APP_COMMIT_ERROR
} YamlApp_State_t;

typedef enum
{
    YAML_VALIDATION_UNAVAILABLE = 0,
    YAML_VALIDATION_VALID,
    YAML_VALIDATION_INVALID,
    YAML_VALIDATION_IO_ERROR /* Retryable SD or workspace failure. See report.error. */
} YamlApp_Validation_t;

/* Supported format: ASCII block sections with inline device mappings,
 * register tuples, lists and fault ranges as in reference.yml. The parser
 * accepts LF and CRLF, 128 items per inline collection, eight flow nesting
 * levels and map identifiers up to 127 bytes. No aliases, block scalars or
 * escape sequences. No fixed manufacturer, device count or metric count.
 *
 * Schema 1 uses flow lists that can span SD blocks and physical lines.
 * This limit covers one logical entry, including the terminating NUL. */
#ifndef YAML_ENTRY_BYTES
#define YAML_ENTRY_BYTES 2048U
#endif
/* Retained for source compatibility with the earlier validator. */
#define YAML_VALIDATION_LINE_BYTES 512U
#define YAML_VALIDATION_MAX_LABELS 16U
#define YAML_VALIDATION_LABEL_KEY_BYTES 32U

/* Project baud-rate policy; the actual selected UART clock and BRR must
 * still be checked when applying the runtime configuration. */
#ifndef YAML_VALIDATION_MIN_BAUDRATE
#define YAML_VALIDATION_MIN_BAUDRATE 300U
#endif
#ifndef YAML_VALIDATION_MAX_BAUDRATE
#define YAML_VALIDATION_MAX_BAUDRATE 115200U
#endif
#if (YAML_VALIDATION_MIN_BAUDRATE == 0U) || (YAML_VALIDATION_MIN_BAUDRATE > YAML_VALIDATION_MAX_BAUDRATE)
#error "Invalid YAML baud-rate validation limits"
#endif

typedef enum
{
    YAML_CHECK_NONE = 0,
    YAML_CHECK_IO,
    YAML_CHECK_EMPTY,
    YAML_CHECK_LINE_TOO_LONG,
    YAML_CHECK_CHARACTER,
    YAML_CHECK_SYNTAX,
    YAML_CHECK_INDENTATION,
    YAML_CHECK_UNKNOWN_KEY,
    YAML_CHECK_DUPLICATE_KEY,
    YAML_CHECK_MISSING_FIELD,
    YAML_CHECK_INVALID_VALUE,
    YAML_CHECK_ADDRESS_RANGE,
    YAML_CHECK_LABEL_LIMIT,
    YAML_CHECK_SIZE_MISMATCH,
    YAML_CHECK_SCHEMA,             /* Missing support for this schema version. */
    YAML_CHECK_PORT,               /* Logical port outside RS1 through RS6. */
    YAML_CHECK_DUPLICATE_PORT,     /* Two entries address the same bus. */
    YAML_CHECK_BAUDRATE,           /* Outside the configured UART limits. */
    YAML_CHECK_DATA_BITS,          /* RTU requires eight payload bits. */
    YAML_CHECK_STOP_BITS,          /* Only one or two stop bits are supported. */
    YAML_CHECK_PARITY,             /* Expected none, even or odd. */
    YAML_CHECK_SLAVE,              /* Slave must be in the range 1..247. */
    YAML_CHECK_DUPLICATE_SLAVE,    /* Duplicate address on the same bus. */
    YAML_CHECK_MAP_NOT_FOUND,      /* A device references an undefined map. */
    YAML_CHECK_FUNCTION_CODE,      /* Only Modbus read functions 1..4. */
    YAML_CHECK_BASE,               /* Address numbering starts at 0 or 1. */
    YAML_CHECK_WORD_ORDER,         /* Expected big or little. */
    YAML_CHECK_READ_RANGE,         /* Invalid quantity or address overflow. */
    YAML_CHECK_DATA_TYPE,          /* Unknown type or incompatible function. */
    YAML_CHECK_SCALE,              /* Scale is not a finite decimal. */
    YAML_CHECK_METRIC_NAME,        /* Unsupported metric identifier. */
    YAML_CHECK_REGISTER_COVERAGE,  /* No single request covers the entire value. */
    YAML_CHECK_MEMORY              /* Validation workspace could not be allocated. */
} YamlApp_CheckError_t;

typedef struct
{
    volatile YamlApp_CheckError_t error; /* First failed check. */
    volatile uint32_t line;              /* 1-based start line of the failing entry. */
    volatile uint32_t bytes_read;        /* SD bytes fetched, including read-ahead. */
    volatile uint32_t module_count;      /* Legacy alias of map_count. */
    volatile uint32_t metric_count;      /* Register rows plus MPPT and string values, per map. */
    volatile FRESULT fatfs_result;       /* Last filesystem error, or FR_OK. */
    volatile uint32_t column;            /* 1-based entry column, not a byte offset in the file. */
    volatile uint32_t port_count;        /* Valid logical port identifiers. */
    volatile uint32_t device_count;      /* Valid device entries across all ports. */
    volatile uint32_t map_count;         /* Named inverter maps. */
    volatile uint32_t read_group_count;  /* Declared Modbus transactions across maps. */
    volatile uint32_t register_count;    /* Explicit rows under registers, excluding derived rows. */
    char section[24];                    /* Schema section for the current entry. */
    char key[48];                        /* Current field, truncated for display. */
} YamlApp_ValidationReport_t;

/* Optional runtime parser: read via SdFile_*, build a candidate without
 * mutating the published config, and close every logical handle before return.
 * The built-in validator only validates the on-card file. */
typedef YamlApp_Validation_t (*YamlApp_ValidateFn)(SdFile_Client_t *storage, const TCHAR *path, void *argument);
/* Publish/swap the validated candidate only after successful local loading or
 * a successful commit. The callback owns any Modbus synchronization needed. */
typedef void (*YamlApp_PublishFn)(void *argument);

typedef struct
{
    /* Task resources and parser callbacks. */
    SdFile_Client_t storage; /* File client with its dedicated reply queue. */
    HttpFile_Context_t http; /* Per-task downloader and staging state. */
    YamlApp_ValidateFn validate; /* Validator called before any commit. */
    YamlApp_PublishFn publish; /* Optional callback for a validated file. */
    void *parser_argument;

    /* Update state and debugger counters. */
    volatile YamlApp_State_t state; /* Current update phase. */
    volatile YamlApp_Validation_t local_validation; /* Result for the active file. */
    volatile YamlApp_Validation_t staged_validation; /* Result for the downloaded candidate. */
    volatile uint8_t configuration_valid; /* Active on-card file validated; not proof of runtime publication. */
    volatile uint8_t force_download; /* Debugger/operator: one fresh GET. */
    uint8_t local_checked; /* Skip redundant local reads until recovery. */
    volatile uint32_t head_count; /* Completed server metadata checks. */
    volatile uint32_t download_count; /* Completed downloads. */
    volatile uint32_t commit_count; /* Successful on-card replacements. */
    volatile uint32_t publication_count; /* Invocations of the optional publisher. */
    volatile uint32_t failure_count; /* Failed update attempts. */
    YamlApp_ValidationReport_t validation_report; /* Last validation details for Live Expressions. */
} YamlApp_Context_t;

/* Call before the scheduler; allocation of the depth-one reply queue only. */
BaseType_t YamlApp_Init(YamlApp_Context_t *ctx, SdService_Context_t *service);
/* Override before starting the task. NULL explicitly disables validation. */
void YamlApp_SetParser(YamlApp_Context_t *ctx, YamlApp_ValidateFn validate, YamlApp_PublishFn publish, void *argument);
/* Default streaming schema validator; argument points to a report owned by
 * the caller. This is not a general-purpose YAML parser. */
YamlApp_Validation_t YamlApp_ValidateModbusFile(SdFile_Client_t *storage, const TCHAR *path, void *argument);
/* The CubeMX task entry calls this blocking, never-returning application. */
void YamlApp_Run(YamlApp_Context_t *ctx, osEventFlagsId_t events);

#ifdef __cplusplus
}
#endif
#endif

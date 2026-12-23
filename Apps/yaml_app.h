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
    YAML_VALIDATION_IO_ERROR
} YamlApp_Validation_t;

/* Streaming schema validator for the supported modbus.yml block format.
 * These are line/label limits, not limits on YAML file size or metric count. */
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
    YAML_CHECK_SIZE_MISMATCH
} YamlApp_CheckError_t;

typedef struct
{
    volatile YamlApp_CheckError_t error;
    volatile uint32_t line;
    volatile uint32_t bytes_read;
    volatile uint32_t module_count;
    volatile uint32_t metric_count;
    volatile FRESULT fatfs_result;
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
    SdFile_Client_t storage;
    HttpFile_Context_t http;
    YamlApp_ValidateFn validate;
    YamlApp_PublishFn publish;
    void *parser_argument;

    /* Update state and debugger counters. */
    volatile YamlApp_State_t state;
    volatile YamlApp_Validation_t local_validation;
    volatile YamlApp_Validation_t staged_validation;
    volatile uint8_t configuration_valid; /* Active on-card file validated; not proof of runtime publication. */
    volatile uint8_t force_download; /* Debugger/operator: one fresh GET. */
    uint8_t local_checked;
    volatile uint32_t head_count;
    volatile uint32_t download_count;
    volatile uint32_t commit_count;
    volatile uint32_t publication_count;
    volatile uint32_t failure_count;
    YamlApp_ValidationReport_t validation_report;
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

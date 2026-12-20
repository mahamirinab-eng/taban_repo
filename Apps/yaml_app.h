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

/* The real verified parser must be connected by this adapter. It reads via
 * SdFile_* and builds a candidate without mutating the currently published
 * config. Close all logical file handles before returning. */
typedef YamlApp_Validation_t (*YamlApp_ValidateFn)(SdFile_Client_t *storage, const TCHAR *path, void *argument);
/* Publish/swap the validated candidate only after successful local loading or
 * a successful commit. The callback owns any Modbus synchronization needed. */
typedef void (*YamlApp_PublishFn)(void *argument);

typedef struct
{
    SdFile_Client_t storage;
    HttpFile_Context_t http;
    YamlApp_ValidateFn validate;
    YamlApp_PublishFn publish;
    void *parser_argument;
    volatile YamlApp_State_t state;
    volatile YamlApp_Validation_t local_validation;
    volatile YamlApp_Validation_t staged_validation;
    volatile uint8_t configuration_valid;
    volatile uint8_t force_download; /* Debugger/operator: one fresh GET. */
    uint8_t local_checked;
    volatile uint32_t head_count;
    volatile uint32_t download_count;
    volatile uint32_t commit_count;
    volatile uint32_t publication_count;
    volatile uint32_t failure_count;
} YamlApp_Context_t;

/* Call before the scheduler; allocation of the depth-one reply queue only. */
BaseType_t YamlApp_Init(YamlApp_Context_t *ctx, SdService_Context_t *service);
/* Register only before starting the task. No fake/default validator exists. */
void YamlApp_SetParser(YamlApp_Context_t *ctx, YamlApp_ValidateFn validate, YamlApp_PublishFn publish, void *argument);
/* The CubeMX task entry calls this blocking, never-returning application. */
void YamlApp_Run(YamlApp_Context_t *ctx, osEventFlagsId_t events);

#ifdef __cplusplus
}
#endif
#endif

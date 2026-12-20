#include "yaml_app.h"
#include <string.h>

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
    return pdPASS;
}

/* The standalone C parser is not part of this source delivery. Register the
 * existing verified parser after adapting its FatFs input to SdFile_Read. */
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

/* Only a real parser's successful validation authorizes publication. */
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

/* Dedicated task: ordinary blocking function flow, no changes to the existing
 * Prometheus FSM. A staged file is deliberately left on SD if the validator
 * is unavailable, making download/SD integration independently testable. */
void YamlApp_Run(YamlApp_Context_t *ctx, osEventFlagsId_t events)
{
    HttpFile_Result_t result;
    FRESULT fr;
    FSIZE_t staged_size;
    BYTE staged_attributes;
    if ((ctx == NULL) || (events == NULL) || (ctx->storage.replies == NULL))
    {
        /* Initialization failure must not spin at this task's priority. */
        for (;;) { osDelay(pdMS_TO_TICKS(1000U)); }
    }
    for (;;)
    {
        ctx->state = YAML_APP_WAIT_SD;
        YamlApp_WaitReady(events, TABAN_EVENT_SD_READY);

        if ((ctx->local_checked == 0U) || (ctx->http.RecoveryRequired != 0U))
        {
            ctx->state = YAML_APP_RECOVER;
            fr = HttpFile_RecoverModbusYml(&ctx->http);
            if (fr != FR_OK)
            {
                ctx->state = YAML_APP_STORAGE_ERROR;
                ctx->failure_count++;
                osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
                continue;
            }
            /* Recovery may have restored a prior active configuration. */
            ctx->local_checked = 0U;
        }
        if (ctx->http.CleanupPending != 0U)
        {
            fr = HttpFile_DiscardStaged(&ctx->http);
            if (fr != FR_OK)
            {
                ctx->state = YAML_APP_STORAGE_ERROR;
                ctx->failure_count++;
                osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
                continue;
            }
        }
        if ((ctx->local_checked == 0U) && (YamlApp_LoadLocal(ctx) != FR_OK))
        {
            ctx->state = YAML_APP_STORAGE_ERROR;
            ctx->failure_count++;
            osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
            continue;
        }

        if (ctx->http.Staged == 0U)
        {
            ctx->state = YAML_APP_WAIT_NETWORK;
            YamlApp_WaitReady(events, TABAN_EVENT_SD_READY | TABAN_EVENT_NETWORK_READY);
            ctx->state = YAML_APP_HEAD;
            result = HttpFile_CheckModbusYml(&ctx->http);
            ctx->head_count++;
            if (result == HTTP_FILE_RESULT_FAILED)
            {
                ctx->state = YAML_APP_DOWNLOAD_ERROR;
                ctx->failure_count++;
                osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
                continue;
            }
            if ((result == HTTP_FILE_RESULT_UNCHANGED) && (ctx->force_download == 0U) && (ctx->local_validation != YAML_VALIDATION_INVALID))
            {
                ctx->state = YAML_APP_UNCHANGED;
                osDelay(pdMS_TO_TICKS(YAML_APP_CHECK_INTERVAL_MS));
                continue;
            }
            ctx->state = YAML_APP_GET;
            result = HttpFile_DownloadModbusYml(&ctx->http);
            if (result != HTTP_FILE_RESULT_SUCCESS)
            {
                ctx->state = YAML_APP_DOWNLOAD_ERROR;
                ctx->failure_count++;
                osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
                continue;
            }
            ctx->download_count++;
            ctx->force_download = 0U;
        }

        /* A card may have been removed or replaced while this task slept.
         * Do not keep retrying validation against a missing or incomplete
         * staged file. Force a fresh local check and download instead. */
        fr = SdFile_Stat(&ctx->storage, HTTP_FILE_MODBUS_TEMP_PATH,
                         &staged_size, &staged_attributes);
        if ((fr == FR_OK) && ((staged_attributes & AM_DIR) != 0U))
        {
            ctx->state = YAML_APP_STORAGE_ERROR;
            ctx->failure_count++;
            osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
            continue;
        }
        if ((fr == FR_NO_FILE) ||
            ((fr == FR_OK) && (staged_size != ctx->http.BytesReceived)))
        {
            ctx->state = YAML_APP_REJECTED;
            ctx->failure_count++;
            (void)HttpFile_DiscardStaged(&ctx->http);
            ctx->local_checked = 0U;
            ctx->force_download = 1U;
            osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
            continue;
        }
        if (fr != FR_OK)
        {
            ctx->state = YAML_APP_STORAGE_ERROR;
            ctx->failure_count++;
            osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
            continue;
        }

        ctx->state = YAML_APP_VALIDATE;
        ctx->staged_validation = YamlApp_Validate(ctx, HTTP_FILE_MODBUS_TEMP_PATH);
        if (ctx->staged_validation == YAML_VALIDATION_UNAVAILABLE)
        {
            /* Bring-up: keep DOWNLOAD.TMP for inspection, never install it.
             * No additional HEAD/GET while this candidate remains staged. */
            ctx->state = YAML_APP_STAGED_VALIDATOR_MISSING;
            osDelay(pdMS_TO_TICKS(YAML_APP_CHECK_INTERVAL_MS));
            continue;
        }
        if (ctx->staged_validation == YAML_VALIDATION_IO_ERROR)
        {
            ctx->state = YAML_APP_STORAGE_ERROR;
            ctx->failure_count++;
            osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
            continue;
        }
        if (ctx->staged_validation != YAML_VALIDATION_VALID)
        {
            ctx->state = YAML_APP_REJECTED;
            ctx->failure_count++;
            (void)HttpFile_DiscardStaged(&ctx->http);
            osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
            continue;
        }

        ctx->state = YAML_APP_COMMIT;
        result = HttpFile_CommitModbusYml(&ctx->http, 1U);
        if (result != HTTP_FILE_RESULT_SUCCESS)
        {
            ctx->state = YAML_APP_COMMIT_ERROR;
            ctx->local_checked = 0U;
            ctx->failure_count++;
            osDelay(pdMS_TO_TICKS(YAML_APP_RETRY_INTERVAL_MS));
            continue;
        }
        ctx->commit_count++;
        ctx->local_validation = YAML_VALIDATION_VALID;
        YamlApp_Publish(ctx);
        ctx->state = YAML_APP_UPDATED;
        osDelay(pdMS_TO_TICKS(YAML_APP_CHECK_INTERVAL_MS));
    }
}

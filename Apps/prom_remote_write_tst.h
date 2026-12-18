/*
 * prom_remote_write.h
 *
 * Prometheus Remote Write sender for STM32 + LwIP raw TCP API.
 * Supports individual metric requests and one batched 27-metric request.
 */

#ifndef PROM_REMOTE_WRITE_H
#define PROM_REMOTE_WRITE_H

#ifdef __cplusplus
extern "C"
{
#endif

#include <stdint.h>
#include "lwip/err.h"

typedef enum
{
    PROM_RW_RESULT_IDLE = 0,
    PROM_RW_RESULT_IN_PROGRESS,
    PROM_RW_RESULT_SUCCESS,
    PROM_RW_RESULT_DROP,
    PROM_RW_RESULT_RETRY
} PromRW_Result_t;

/* Error-policy actions used by the application. */
typedef enum
{
    PROM_RW_ACTION_NONE = 0,
    PROM_RW_ACTION_FATAL,
    PROM_RW_ACTION_RETRY_LATER,
    PROM_RW_ACTION_SKIP_CURRENT
} PromRW_Action_t;

/* Specific cause retained for debugger inspection. */
typedef enum
{
    PROM_RW_CAUSE_NONE = 0,
    PROM_RW_CAUSE_TRANSPORT,
    PROM_RW_CAUSE_HTTP_MALFORMED,
    PROM_RW_CAUSE_DUPLICATE_SAMPLE,
    PROM_RW_CAUSE_OUT_OF_ORDER,
    PROM_RW_CAUSE_OUT_OF_BOUNDS,
    PROM_RW_CAUSE_TOO_OLD,
    PROM_RW_CAUSE_HTTP_400_OTHER,
    PROM_RW_CAUSE_RATE_LIMITED,
    PROM_RW_CAUSE_SERVER_5XX,
    PROM_RW_CAUSE_UNAUTHORIZED,
    PROM_RW_CAUSE_FORBIDDEN,
    PROM_RW_CAUSE_NOT_FOUND,
    PROM_RW_CAUSE_UNSUPPORTED_MEDIA,
    PROM_RW_CAUSE_HTTP_4XX_OTHER,
    PROM_RW_CAUSE_HTTP_OTHER
} PromRW_FailureCause_t;

#define PROM_RW_RESPONSE_BODY_SIZE       256U

#define PROM_RW_DEBUG_OFF                 0U
#define PROM_RW_DEBUG_LEVEL1              1U
#define PROM_RW_DEBUG_LEVEL2              2U

#if 0 /* Previous retry and acquisition intervals retained. */
#define PROM_RETRY_DELAY_MS               3000U
#define PROM_LOG_INTERVAL_MS              5000U
#endif
#define PROM_RETRY_DELAY_MS               10000U
#define PROM_LOG_INTERVAL_MS              10000U
#define PROM_SD_RETRY_MS                  1000U

typedef struct
{
    double total_power_yield;
    double daily_power_yield;
    double total_active_power;
    double grid_frequency;
    double internal_temperature;
    double total_apparent_power;
    double total_dc_power;
    double work_state;
    double mppt_v[9];
    double mppt_a[9];
    double total_reactive_power;
} PromRW_SungrowMetrics_t;

/* Maximum number of stored timestamps sent in one history POST. */
#define PROM_RW_HISTORY_MAX_ROWS        480U

/* One historical timestamp and its complete 27-metric snapshot. */
typedef struct
{
    uint64_t timestamp_ms;
    PromRW_SungrowMetrics_t metrics;
} PromRW_SungrowSample_t;

err_t PromRW_SendMetric(const char *metric_name, const char *device_name, const char *label_name, const char *label_value, double value, uint64_t timestamp_ms);

err_t PromRW_SendSungrowMetrics(const char *device_name, const PromRW_SungrowMetrics_t *metrics, uint64_t timestamp_ms);
err_t PromRW_SendSungrowHistory(const char *device_name, const PromRW_SungrowSample_t *rows, uint32_t row_count);

err_t PromRW_SendTotalPowerYield(const char *device_name, double value, uint64_t timestamp_ms);
err_t PromRW_SendDailyPowerYield(const char *device_name, double value, uint64_t timestamp_ms);
err_t PromRW_SendTotalActivePower(const char *device_name, double value, uint64_t timestamp_ms);
err_t PromRW_SendGridFrequency(const char *device_name, double value, uint64_t timestamp_ms);
err_t PromRW_SendInternalTemperature(const char *device_name, double value, uint64_t timestamp_ms);
err_t PromRW_SendTotalApparentPower(const char *device_name, double value, uint64_t timestamp_ms);
err_t PromRW_SendTotalDcPower(const char *device_name, double value, uint64_t timestamp_ms);
err_t PromRW_SendWorkState(const char *device_name, double value, uint64_t timestamp_ms);

err_t PromRW_SendMpptVoltage(const char *device_name, uint8_t input, double value, uint64_t timestamp_ms);
err_t PromRW_SendMpptCurrent(const char *device_name, uint8_t input, double value, uint64_t timestamp_ms);

err_t PromRW_SendTotalReactivePower(const char *device_name, double value, uint64_t timestamp_ms);

err_t PromRW_RetryLast(void);

uint8_t PromRW_IsBusy(void);
PromRW_Result_t PromRW_GetResult(void);

PromRW_Action_t PromRW_InspectResponse(void);
PromRW_Action_t PromRW_GetRecommendedAction(void);

uint8_t PromRW_GetSentSample(PromRW_SungrowSample_t *sample);

extern volatile err_t PromRW_LastConnectResult;
extern volatile err_t PromRW_LastWriteResult;
extern volatile err_t PromRW_LastTcpError;
extern volatile uint8_t PromRW_ResponseReceived;
extern volatile uint8_t PromRW_ResponseComplete;
extern volatile uint16_t PromRW_LastHttpStatus;
extern volatile char PromRW_ResponseBody[PROM_RW_RESPONSE_BODY_SIZE];
extern volatile uint16_t PromRW_ResponseBodyLength;
extern volatile PromRW_Result_t PromRW_Result;
extern volatile PromRW_FailureCause_t PromRW_LastFailureCause;
extern volatile PromRW_Action_t PromRW_LastAction;

/* Runtime debug level: 0=off, 1=status/state, 2=level1+buffer dumps. */
extern volatile uint8_t PromRW_DebugLevel;
extern volatile uint32_t PromRW_DebugDroppedBytes;

/* Shared CDC debug printer used by Remote Write and PromApp_Process(). */
void PromRW_DebugPrintf(uint8_t level, const char *format, ...);

/* TEST: FreeRTOS-safe, one-shot 27-metric batch in a single HTTP POST. */
err_t PromRW_TestSendOnce(uint64_t unix_timestamp_ms);
extern volatile uint8_t PromRW_TestScheduled;
extern volatile err_t PromRW_TestQueueResult;
extern volatile err_t PromRW_TestSendResult;
extern volatile uint64_t PromRW_TestTimestampMs;


/* Caller-owned request mailbox. Only the TCP/IP thread touches the raw TCP
 * sender; task-side code reads the result after the phase becomes DONE. */
typedef enum
{
    PROM_RW_ASYNC_IDLE = 0,
    PROM_RW_ASYNC_START_QUEUED,
    PROM_RW_ASYNC_WAITING,
    PROM_RW_ASYNC_POLL_QUEUED,
    PROM_RW_ASYNC_DONE
} PromRW_AsyncPhase_t;

typedef struct
{
    PromRW_SungrowSample_t sample;
    const char *device_name;
    volatile PromRW_AsyncPhase_t phase;
    PromRW_Result_t result;
    PromRW_Action_t action;
    PromRW_FailureCause_t cause;
    uint16_t http_status;
    uint8_t http_complete; /* Valid final HTTP status and completed headers/close. */
    err_t start_error;
} PromRW_AsyncRequest_t;

/* NetAppTask is the sole caller. Keep request and device_name alive until DONE. */
err_t PromRW_AsyncStart(PromRW_AsyncRequest_t *request, const char *device_name, const PromRW_SungrowSample_t *sample);
void PromRW_AsyncPoll(PromRW_AsyncRequest_t *request);
/* Copies the existing synthetic 27-metric test values without transmitting. */
uint8_t PromRW_TestAcquire(PromRW_SungrowSample_t *sample, uint64_t timestamp_ms);

#ifdef __cplusplus
}
#endif

#endif

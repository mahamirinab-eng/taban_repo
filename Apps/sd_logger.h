/*
 * sd_logger.h
 *
 * Persistent ASCII time-series logger for STM32 + FatFS.
 *
 * One timestamp = one fixed-size SD slot:
 * sequence,timestamp,metric0,...,metric26,CRC32\r\n
 *
 * SD TEST: based on the existing sd_logger implementation. The test controller
 * writes/reads 27 synthetic metrics every 10 seconds; existing logger APIs
 * are retained for the later offline-retransmission stage.
 */

#ifndef SD_LOGGER_H
#define SD_LOGGER_H

#ifdef __cplusplus
extern "C"
{
#endif

#include <stdint.h>
#include "ff.h"
#include "stm32h7xx_hal.h"

/* SD TEST: replace the old prom_remote_write.h dependency with the working
 * 27-series Remote Write test header. */
#include "prom_remote_write_tst.h"

/* Original storage capacity; do not silently change the log format or size. */
#define PROM_LOG_CAPACITY_ROWS          4000000U
#define PROM_LOG_SLOT_SIZE              1024U

/* One complete 27-metric snapshot every ten seconds during this test. */
#define PROM_LOG_TEST_INTERVAL_MS       10000U

/* Public result codes returned by the original logger API. */
typedef enum
{
    PROM_LOG_OK = 0,                /* Operation completed successfully. */
    PROM_LOG_ARGUMENT_ERROR,        /* A required argument or state is invalid. */
    PROM_LOG_FS_ERROR,              /* FatFS mount, seek, read or write failed. */
    PROM_LOG_CRC_ERROR,             /* Stored record checksum does not match. */
    PROM_LOG_PARSE_ERROR,           /* CSV fields are invalid, truncated or inconsistent. */
    PROM_LOG_ROW_NOT_FOUND,         /* The expected sequence is not in this slot. */
    PROM_LOG_ROW_TOO_LONG           /* Serialized record exceeds its allocated slot. */
} PromLog_Result_t;

/* Same 32-byte Backup SRAM layout as the original logger. */
typedef struct
{
    uint32_t magic;                  /* Validity marker written last after updating backup state. */
    uint32_t write_sequence;         /* Logical sequence allocated to the next SD record. */
    uint32_t unsent_sequence;        /* First record not yet confirmed delivered. */
    uint32_t write_sequence_inv;     /* Inverse check detects partial writes in Backup SRAM. */
    uint32_t unsent_sequence_inv;    /* Inverse check detects pending-pointer corruption. */
    uint32_t reserved[3];            /* Maintains the original 32-byte state structure. */
} PromLog_BackupState_t;

/* Invalidate all persistent queue pointers in Backup SRAM. */
void PromLog_ClearBackupState(volatile PromLog_BackupState_t *backup);
/* Mount FatFS, create log if missing and recover persistent queue positions. */
PromLog_Result_t PromLog_Init(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup);
/* Serialize, CRC-protect, sync and commit one complete 27-metric snapshot. */
PromLog_Result_t PromLog_Append(CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup, uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics, uint32_t *sequence_written);
/* Fetch one expected sequence and verify its stored CRC before parsing. */
PromLog_Result_t PromLog_Read(CRC_HandleTypeDef *hcrc, uint32_t sequence, uint64_t *timestamp_ms, PromRW_SungrowMetrics_t *metrics);
/* Load several pending records while keeping their original timestamps. */
PromLog_Result_t PromLog_ReadPendingChunk(CRC_HandleTypeDef *hcrc, const volatile PromLog_BackupState_t *backup, PromRW_SungrowSample_t *rows, uint32_t max_rows, uint32_t *start_sequence, uint32_t *rows_read);
/* Report whether any saved records still need network delivery. */
uint8_t PromLog_HasPending(const volatile PromLog_BackupState_t *backup);
/* Return the sequence number of the oldest unacknowledged record. */
uint32_t PromLog_GetUnsentSequence(const volatile PromLog_BackupState_t *backup);
/* Advance the persistent delivery pointer after successful HTTP acknowledgment. */
PromLog_Result_t PromLog_MarkSentCount(volatile PromLog_BackupState_t *backup, uint32_t start_sequence, uint32_t count);
/* Acknowledge one previously sent sequence. */
PromLog_Result_t PromLog_MarkSent(volatile PromLog_BackupState_t *backup, uint32_t sequence);
/* Skip an unrecoverable record only when explicitly directed. */
PromLog_Result_t PromLog_SkipPending(volatile PromLog_BackupState_t *backup);
/* Destructive reset API retained but disabled for this SD hardware test. */
PromLog_Result_t PromLog_ResetStorage(volatile PromLog_BackupState_t *backup);

/* SD TEST: call periodically from the existing SD task, NOT tcpip_thread.
 * The function runs initialization once and appends one verified 27-metric
 * snapshot every 10 seconds. It never formats or deletes the SD card. */
/* Poll the nonblocking test controller from the existing SD task. */
void PromLog_TestProcess(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup, uint64_t timestamp_ms);

/* Debug these in ordinary Expressions with the MCU halted. */
typedef enum
{
    PROM_LOG_TEST_NOT_STARTED = 0,
    PROM_LOG_TEST_RUNNING = 1,
    PROM_LOG_TEST_WRITE_VERIFIED = 2,
    PROM_LOG_TEST_ERROR = 3
} PromLog_TestState_t;

/* Tracks whether the current SD test is idle, active, verified or failed. */
extern volatile PromLog_TestState_t PromLog_TestState;
/* Last status returned by filesystem mount and log recovery. */
extern volatile PromLog_Result_t PromLog_TestInitResult;
/* Last result of serializing and syncing one SD snapshot. */
extern volatile PromLog_Result_t PromLog_TestWriteResult;
/* Last result of re-reading and CRC-checking one stored snapshot. */
extern volatile PromLog_Result_t PromLog_TestReadResult;
/* Last underlying FatFS result, useful when storage access fails. */
extern volatile FRESULT PromLog_TestFatFsResult;
/* Counts completed SD writes since this MCU startup. */
extern volatile uint32_t PromLog_TestWrittenCount;
/* Counts records whose timestamp and all metrics were read back correctly. */
extern volatile uint32_t PromLog_TestVerifiedCount;
/* Logical sequence number of the latest record examined. */
extern volatile uint32_t PromLog_TestLastSequence;
/* Next write sequence recovered when initializing the logger. */
extern volatile uint32_t PromLog_TestRecoveredRows;
/* Becomes one when the previous boot's final record validates. */
extern volatile uint8_t PromLog_TestRestartVerified;
/* One means all 27 metrics and the timestamp matched after readback. */
extern volatile uint8_t PromLog_TestValuesMatch;
/* Actual Unix UTC millisecond timestamp stored in the latest record. */
extern volatile uint64_t PromLog_TestLastTimestampMs;

#ifdef __cplusplus
}
#endif

#endif /* SD_LOGGER_H */

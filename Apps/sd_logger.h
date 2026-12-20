/*
 * sd_logger.h
 *
 * Persistent ASCII time-series logger for STM32 + FatFS.
 *
 * One timestamp = one fixed-size SD slot:
 * sequence,timestamp,metric0,...,metric26,CRC32\r\n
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
#include "prom_remote_write_tst.h"
#include "cmsis_os2.h"

/* NEW: 0 = post-transmission logger; 1 = original retained-history logger. */
#ifndef PROM_LOG_ENABLE_LEGACY
#define PROM_LOG_ENABLE_LEGACY 0
#endif
/* Maximum number of transmitted snapshots waiting for the SD task. */
#ifndef PROM_LOG_QUEUE_DEPTH
#define PROM_LOG_QUEUE_DEPTH 8U
#endif
#if !PROM_LOG_ENABLE_LEGACY
#include "FreeRTOS.h"
#endif
/* 10 hours of history at one complete snapshot every 5 seconds. */
#define PROM_LOG_CAPACITY_ROWS       4000000U

/* Every physical SD record occupies a fixed slot for direct random access. */
#define PROM_LOG_SLOT_SIZE           1024U

/* Public result codes returned by the logger API. */
typedef enum
{
    PROM_LOG_OK = 0,
    PROM_LOG_ARGUMENT_ERROR,
    PROM_LOG_FS_ERROR,
    PROM_LOG_CRC_ERROR,
    PROM_LOG_PARSE_ERROR,
    PROM_LOG_ROW_NOT_FOUND,
    PROM_LOG_ROW_TOO_LONG
#if 1 /* Persistent history also uses the queue results. */
    /* Additional results used only by the post-transmission logger. */
    , PROM_LOG_QUEUE_FULL
    , PROM_LOG_QUEUE_EMPTY
    , PROM_LOG_STORAGE_FULL
    , PROM_LOG_NOT_DRAINED
#endif
} PromLog_Result_t;

#if 0 /* Original logger declarations retained for reference. */
/*
 * Small persistent queue state stored in STM32 Backup SRAM.
 * The inverse values help detect incomplete/corrupted retained writes.
 */
typedef struct
{
    uint32_t magic;                  /* Identifies an initialized logger state. */
    uint32_t write_sequence;         /* Next logical row sequence to write. */
    uint32_t unsent_sequence;        /* Oldest logical row still waiting to send. */
    uint32_t write_sequence_inv;     /* Bitwise inverse used for integrity checking. */
    uint32_t unsent_sequence_inv;    /* Bitwise inverse used for integrity checking. */
    uint32_t reserved[3];            /* Keeps the retained state at a cache-line-friendly size. */
} PromLog_BackupState_t;

#if PROM_LOG_ENABLE_LEGACY
/* Clear retained Backup SRAM logger state and leave it invalid. */
void PromLog_ClearBackupState(volatile PromLog_BackupState_t *backup);

/* Mount/prepare the SD log and restore queue state. */
PromLog_Result_t PromLog_Init(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup);
/* Append one complete timestamp + 27-metric snapshot to the ring. */
PromLog_Result_t PromLog_Append(CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup, uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics, uint32_t *sequence_written);
/* Read and CRC-validate one logical row for transmission/retry. */
PromLog_Result_t PromLog_Read(CRC_HandleTypeDef *hcrc, uint32_t sequence, uint64_t *timestamp_ms, PromRW_SungrowMetrics_t *metrics);
/* Read the oldest pending rows with one file-open operation. */
PromLog_Result_t PromLog_ReadPendingChunk(CRC_HandleTypeDef *hcrc, const volatile PromLog_BackupState_t *backup, PromRW_SungrowSample_t *rows, uint32_t max_rows, uint32_t *start_sequence, uint32_t *rows_read);

/* Returns nonzero while at least one row is still unsent. */
uint8_t PromLog_HasPending(const volatile PromLog_BackupState_t *backup);
/* Returns the oldest unsent logical sequence number. */
uint32_t PromLog_GetUnsentSequence(const volatile PromLog_BackupState_t *backup);

/* Confirms a complete history chunk and advances the persistent retry pointer once. */
PromLog_Result_t PromLog_MarkSentCount(volatile PromLog_BackupState_t *backup, uint32_t start_sequence, uint32_t count);
/* Confirms one complete row and advances the persistent retry pointer. */
PromLog_Result_t PromLog_MarkSent(volatile PromLog_BackupState_t *backup, uint32_t sequence);
/* Skips one corrupt/unrecoverable pending row. */
PromLog_Result_t PromLog_SkipPending(volatile PromLog_BackupState_t *backup);
/* Clear the history in case of any error found */
PromLog_Result_t PromLog_ResetStorage(volatile PromLog_BackupState_t *backup);

#else
#if 0 /* Previous context-free API retained for reference. */
/* NEW: initialize once before starting producer tasks (no SD I/O here).
 * fs, drive_path and hcrc must remain valid for the lifetime of the logger.
 * Existing log paths are on drive 0:, as in the original implementation.
 */
PromLog_Result_t PromLog_TxInit(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc);
/* Nonblocking task-context submission; copies the transmitted snapshot. */
PromLog_Result_t PromLog_TxSubmit(uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics);
/* SD task only. Wait for one queued snapshot and write it. */
PromLog_Result_t PromLog_TxProcess(TickType_t wait_ticks);
#endif

/* Caller-owned persistent context. Initialize to zero before first use.
 * Only the SD task changes mounted; the queue handle and peripheral references
 * remain unchanged after initialization. The context must outlive both tasks.
 * No module-global or function-local static data is allocated in this mode.
 */
#include "queue.h"
typedef struct
{
    QueueHandle_t queue;
    FATFS *fs;
    const TCHAR *drive_path;
    CRC_HandleTypeDef *hcrc;
    uint8_t mounted;
} PromLog_Context_t;

/* Temporary SD task workspace; declare locally in the SD task, not globally.
 * Word alignment preserves the original hardware CRC buffer requirement.
 * SD driver DMA/cache requirements must also be satisfied by the caller.
 */
typedef struct
{
    PromRW_SungrowSample_t sample;
    uint32_t row_words[PROM_LOG_SLOT_SIZE / sizeof(uint32_t)];
} PromLog_Workspace_t;

/* Initialize a zeroed caller-owned context before starting the tasks.
 * Allocates one FreeRTOS queue; does not mount or access the card.
 */
PromLog_Result_t PromLog_TxInit(PromLog_Context_t *ctx, FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc);
/* Submit an existing complete snapshot by pointer; the queue copies it.
 * Task context only, nonblocking. No extra sample is allocated here.
 */
PromLog_Result_t PromLog_TxSubmit(const PromLog_Context_t *ctx, const PromRW_SungrowSample_t *sample);
/* SD task only. Receive and write one snapshot using caller-owned workspace. */
PromLog_Result_t PromLog_TxProcess(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace, TickType_t wait_ticks);
#endif /* PROM_LOG_ENABLE_LEGACY */
#endif


/* Persistent history implementation. The old circular and post-success modes
 * above are retained but are no longer selectable in this build. */
#include "FreeRTOS.h"
#include "queue.h"

/* One retained 32-byte state. Invalid counters are rebuilt from LOG.CSV.
 * Reserved words preserve the existing retained counter layout. */
typedef struct
{
    uint32_t magic;
    uint32_t write_sequence;
    uint32_t sent_sequence;
    uint32_t write_sequence_inv;
    uint32_t sent_sequence_inv;
    uint32_t reserved[3];
} PromLog_BackupState_t;

typedef enum
{
    PROM_LOG_CMD_APPEND = 0,
    PROM_LOG_CMD_READ,
    PROM_LOG_CMD_MARK_SENT,
    PROM_LOG_CMD_MARK_SKIPPED,
    PROM_LOG_CMD_CLEAR
} PromLog_CommandType_t;

/* A single FIFO serializes all FatFs and retained-counter operations. */
typedef struct
{
    PromLog_CommandType_t type;
    uint32_t sequence;
    PromRW_SungrowSample_t sample;
} PromLog_Command_t;

typedef struct
{
    PromLog_CommandType_t type;
    PromLog_Result_t result;
    uint32_t sequence;
    PromRW_SungrowSample_t sample;
} PromLog_Reply_t;

/* Caller-owned context. Only SdTask updates the committed counters and SD
 * status; NetAppTask alone submits commands and receives control replies. */
typedef struct
{
    QueueHandle_t queue;
    QueueHandle_t replies;
    FATFS *fs;
    const TCHAR *drive_path;
    CRC_HandleTypeDef *hcrc;
    volatile PromLog_BackupState_t *backup;
    volatile uint32_t write_sequence;
    volatile uint32_t sent_sequence;
    volatile uint8_t mounted;
    volatile uint8_t ready;
    volatile uint8_t active_command;
    volatile PromLog_Result_t last_sd_result;
    volatile uint32_t queued_count;
    volatile uint32_t dequeued_count;
    volatile uint32_t written_count;
    volatile uint32_t queue_full_count;
    volatile uint32_t write_error_count;
    volatile uint32_t history_sent_count;
    volatile uint32_t history_skipped_count;
    volatile uint32_t dropped_append_count;
    volatile uint32_t storage_clear_count;
} PromLog_Context_t;

/* SD task owns the current command. Failed storage commands are released
 * so a missing card cannot prevent a READ failure reply. */
typedef struct
{
    PromLog_Command_t command;
    PromLog_Reply_t reply;
    uint32_t row_words[PROM_LOG_SLOT_SIZE / sizeof(uint32_t)];
    uint8_t command_pending;
} PromLog_Workspace_t;

typedef enum
{
    TRANSMIT_STATE = 0,
    TRANSMIT_HISTORY_AND_RECORD_CURRENT_STATE
} PromLog_TransmitState_t;

typedef enum
{
    PROM_LOG_APP_IDLE = 0,
    PROM_LOG_APP_LIVE_WAIT,
    PROM_LOG_APP_READ_WAIT,
    PROM_LOG_APP_HISTORY_READY,
    PROM_LOG_APP_HISTORY_WAIT,
    PROM_LOG_APP_MARK_READY,
    PROM_LOG_APP_MARK_WAIT,
    PROM_LOG_APP_CLEAR_WAIT
} PromLog_AppPhase_t;

/* The acquisition callback must fill the timestamp and all 27 metrics.
 * Return nonzero on success; use the synthetic test data until Modbus is wired. */
typedef uint8_t (*PromLog_AcquireFn)(PromRW_SungrowSample_t *sample, void *argument);

/* NetAppTask-local state; no module-global application buffers are needed. */
typedef struct
{
    PromLog_TransmitState_t state;
    PromLog_AppPhase_t phase;
    PromRW_AsyncRequest_t request;
    PromRW_SungrowSample_t current;
    PromLog_Reply_t reply;
    TickType_t next_acquisition;
    TickType_t retry_at;
    uint32_t history_sequence;
    uint8_t current_pending;
    uint8_t failed_live_pending;
    uint8_t mark_pending; /* Nonzero when the current history row was skipped. */
    uint8_t fatal;
    uint8_t retry_wait;
    uint32_t acquired_count;
    uint32_t acquisition_error_count;
    uint32_t missed_interval_count;
    uint32_t live_success_count;
    uint32_t history_success_count;
    uint32_t retry_count;
    uint32_t skip_count;
    uint32_t fatal_count;
    uint32_t sd_row_skip_count;
    uint32_t sd_state_skip_count;
} PromLog_App_t;

/* Initialize once before starting tasks; no filesystem operations here. */
PromLog_Result_t PromLog_TxInit(PromLog_Context_t *ctx, FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup);
/* Nonblocking append request; the FIFO copies the complete sample. */
PromLog_Result_t PromLog_TxSubmit(PromLog_Context_t *ctx, const PromRW_SungrowSample_t *sample);
/* SdTask only; workspace must be zero-initialized once before the loop. */
PromLog_Result_t PromLog_TxProcess(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace, TickType_t wait_ticks);
/* SdTask only: proactively mount and recover history using its existing algorithm. */
PromLog_Result_t PromLog_StoragePrepare(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace);
/* NetAppTask only; initialize and service the nonblocking state machine. */
void PromLog_AppInit(PromLog_App_t *app);
void PromLog_AppStep(PromLog_Context_t *ctx, PromLog_App_t *app, const char *device_name, uint8_t network_ready, PromLog_AcquireFn acquire, void *argument);
/* Explicit operator action after correcting a fatal server/configuration error. */
void PromLog_AppResume(PromLog_App_t *app);


/* ========================================================================== */
/* SdTask: general file queue processing and shared SD ownership.              */
/* ========================================================================== */

/* Reuse the existing systemEventsHandle; reserve two persistent bits.
 * Do not auto-clear these bits in any receiving task. */
#define TABAN_EVENT_SD_READY       (1UL << 0)
#define TABAN_EVENT_NETWORK_READY  (1UL << 1)
#define SD_FILE_QUEUE_DEPTH        1U
#define SD_FILE_REPLY_DEPTH        1U
#define SD_FILE_BLOCK_BYTES        512U
#define SD_SERVICE_MOUNT_RETRY_MS  1000U
#define SD_FILE_ENQUEUE_TIMEOUT_MS 5000U

/* Keep these file commands independent of the existing history protocol. */
typedef enum
{
    SD_FILE_OPEN = 0,
    SD_FILE_WRITE,
    SD_FILE_READ,
    SD_FILE_SEEK,
    SD_FILE_STAT,
    SD_FILE_SYNC,
    SD_FILE_CLOSE,
    SD_FILE_RENAME,
    SD_FILE_DELETE
} SdFile_CommandType_t;

/* The queue copies only the descriptor, not the pointed-to data or paths.
 * The submitting task MUST keep all referenced objects valid until the reply.
 * Each client owns one depth-one reply queue and one in-flight request. */
typedef struct
{
    SdFile_CommandType_t type;
    QueueHandle_t reply_queue;
    uint32_t request_id;
    uint32_t file_id;
    void *buffer;
    uint32_t length;
    const TCHAR *path;
    const TCHAR *path2;
    FSIZE_t offset;
    BYTE mode;
} SdFile_Command_t;

typedef struct
{
    uint32_t request_id;
    FRESULT result;
    uint32_t file_id;
    uint32_t transferred_bytes;
    FSIZE_t size;
    BYTE attributes;
} SdFile_Reply_t;

/* A single general-purpose file slot preserves the current _FS_LOCK=2 budget:
 * one general file + one temporary history file. A later multi-file service
 * can extend this table, subject to FatFs configuration and RAM. */
typedef struct
{
    QueueHandle_t queue;
    FIL file;
    QueueHandle_t file_owner;
    uint32_t file_id;
    uint32_t next_file_id;
    uint8_t open;
    uint8_t ready_published;
    uint8_t mount_attempted;
    TickType_t last_mount_attempt;
    /* The current generated SD DMA driver does not enable its scratch path.
     * Do not pass an arbitrary, possibly unaligned Ethernet pointer to DMA.
     * This single aligned sector is shared by all general READ/WRITE commands. */
    uint8_t dma_buffer[SD_FILE_BLOCK_BYTES] __attribute__((aligned(32)));
} SdService_Context_t;

typedef struct
{
    QueueHandle_t commands;
    QueueHandle_t replies;
    uint32_t next_request_id;
} SdFile_Client_t;

/* Call once before osKernelStart. Zero-initialize both contexts. */
BaseType_t SdService_Init(SdService_Context_t *service);
BaseType_t SdFile_ClientInit(SdFile_Client_t *client, QueueHandle_t commands);

/* SdTask only: process at most one history and one generic file command.
 * This function does not delay or wait for command queues. FatFs I/O itself
 * remains synchronous. Mount/recovery is serialized with all file operations. */
void SdService_Step(SdService_Context_t *service, PromLog_Context_t *history, PromLog_Workspace_t *workspace, osEventFlagsId_t events);

/* Application-task API. Once enqueued, wait for the definitive reply; a caller
 * cannot return on a timeout while SdTask might still dereference its buffer.
 * Queue admission is bounded. Client objects may not be shared concurrently. */
FRESULT SdFile_Open(SdFile_Client_t *client, const TCHAR *path, BYTE mode, uint32_t *file_id);
FRESULT SdFile_Write(SdFile_Client_t *client, uint32_t file_id, const void *buffer, uint32_t length, uint32_t *written);
FRESULT SdFile_Read(SdFile_Client_t *client, uint32_t file_id, void *buffer, uint32_t length, uint32_t *read_count);
FRESULT SdFile_Seek(SdFile_Client_t *client, uint32_t file_id, FSIZE_t offset);
FRESULT SdFile_Stat(SdFile_Client_t *client, const TCHAR *path, FSIZE_t *size, BYTE *attributes);
FRESULT SdFile_Sync(SdFile_Client_t *client, uint32_t file_id);
FRESULT SdFile_Close(SdFile_Client_t *client, uint32_t file_id);
FRESULT SdFile_Rename(SdFile_Client_t *client, const TCHAR *old_path, const TCHAR *new_path);
FRESULT SdFile_Delete(SdFile_Client_t *client, const TCHAR *path);

#ifdef __cplusplus
}
#endif

#endif

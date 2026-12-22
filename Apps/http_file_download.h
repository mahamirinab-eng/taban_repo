/* Blocking, per-client HTTP/1.x file downloader for Taban STM32H723.
 * Call only from an application task. The TCP/IP thread and SdTask must
 * never call these blocking application functions. */
#ifndef HTTP_FILE_DOWNLOAD_H
#define HTTP_FILE_DOWNLOAD_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "lwip/err.h"
#include "sd_logger.h"

#define HTTP_FILE_HEADER_BUFFER_SIZE        2048U
#define HTTP_FILE_REQUEST_BUFFER_SIZE        384U
#define HTTP_FILE_SERVER_IP_SIZE              16U
#define HTTP_FILE_REMOTE_PATH_SIZE           160U
#define HTTP_FILE_SD_PATH_SIZE                96U
#define HTTP_FILE_DEBUG_PREVIEW_SIZE         256U
#define HTTP_FILE_CHUNK_LINE_SIZE              32U
#define HTTP_FILE_ETAG_SIZE                    96U
#define HTTP_FILE_DATE_SIZE                    40U
#define HTTP_FILE_VERSION_BUFFER_SIZE         320U
#define HTTP_FILE_TIMEOUT_MS                30000U
/* Maximum on-card file length, NOT a RAM allocation. Override with a
 * deployment-specific limit if desired. The HTTP counters and current FAT32
 * filesystem use 32-bit file lengths; disk-full/short-write errors are checked. */
#ifndef HTTP_FILE_MODBUS_MAX_BYTES
#define HTTP_FILE_MODBUS_MAX_BYTES UINT32_MAX
#endif

#define HTTP_FILE_MODBUS_IP "77.74.202.230"
#define HTTP_FILE_MODBUS_PORT 8081U
#define HTTP_FILE_MODBUS_PATH "/modbus.yml"
#define HTTP_FILE_MODBUS_SD_PATH "0:/modbus.yml"
#define HTTP_FILE_MODBUS_TEMP_PATH "0:/DOWNLOAD.TMP"
#define HTTP_FILE_MODBUS_VER_PATH "0:/modbus.ver"
#define HTTP_FILE_MODBUS_BAK_PATH "0:/MODBUS.BAK"
#define HTTP_FILE_VERSION_TMP_PATH "0:/MODBUS.VTP"
#define HTTP_FILE_VERSION_BAK_PATH "0:/MODBUS.VBK"

typedef enum
{
    HTTP_FILE_RESULT_IDLE = 0,
    HTTP_FILE_RESULT_IN_PROGRESS,
    HTTP_FILE_RESULT_SUCCESS,
    HTTP_FILE_RESULT_UNCHANGED,
    HTTP_FILE_RESULT_UPDATE_REQUIRED,
    HTTP_FILE_RESULT_FAILED
} HttpFile_Result_t;

typedef enum
{
    HTTP_FILE_ERROR_NONE = 0,
    HTTP_FILE_ERROR_BUSY,
    HTTP_FILE_ERROR_ARGUMENT,
    HTTP_FILE_ERROR_BAD_IP,
    HTTP_FILE_ERROR_FILE_OPEN,
    HTTP_FILE_ERROR_TCP_NEW,
    HTTP_FILE_ERROR_TCP_CONNECT,
    HTTP_FILE_ERROR_TCP_WRITE,
    HTTP_FILE_ERROR_TCP,
    HTTP_FILE_ERROR_TIMEOUT,
    HTTP_FILE_ERROR_HEADER_TOO_LARGE,
    HTTP_FILE_ERROR_BAD_HTTP,
    HTTP_FILE_ERROR_HTTP_STATUS,
    HTTP_FILE_ERROR_CONTENT_LENGTH,
    HTTP_FILE_ERROR_CHUNKED,
    HTTP_FILE_ERROR_FILE_WRITE,
    HTTP_FILE_ERROR_FILE_SYNC,
    HTTP_FILE_ERROR_FILE_CLOSE,
    HTTP_FILE_ERROR_FILE_REPLACE,
    HTTP_FILE_ERROR_FILE_TOO_LARGE,
    HTTP_FILE_ERROR_INVALID_CONTENT,
    HTTP_FILE_ERROR_VERSION_WRITE,
    HTTP_FILE_ERROR_TRUNCATED,
    HTTP_FILE_ERROR_ABORTED,
    HTTP_FILE_ERROR_RECOVERY,
    HTTP_FILE_ERROR_VALIDATION_REQUIRED
} HttpFile_Error_t;

typedef enum
{
    HTTP_FILE_BODY_IDENTITY = 0,
    HTTP_FILE_BODY_CONTENT_LENGTH,
    HTTP_FILE_BODY_CHUNKED
} HttpFile_BodyMode_t;

typedef enum
{
    HTTP_FILE_CHUNK_SIZE_LINE = 0,
    HTTP_FILE_CHUNK_DATA,
    HTTP_FILE_CHUNK_DATA_CR,
    HTTP_FILE_CHUNK_DATA_LF,
    HTTP_FILE_CHUNK_TRAILER_LINE,
    HTTP_FILE_CHUNK_DONE
} HttpFile_ChunkState_t;

typedef enum
{
    HTTP_FILE_OPERATION_DOWNLOAD = 0,
    HTTP_FILE_OPERATION_DOWNLOAD_MODBUS,
    HTTP_FILE_OPERATION_CHECK_MODBUS
} HttpFile_Operation_t;

struct netconn;

/* Each downloader has its own persistent context, including its parser state.
 * Allocate in caller-owned static storage rather than on a 4 KiB task stack.
 * There is no full-body buffer. No field may be shared by active callers. */
typedef struct
{
    /* Per-task resources and staging transaction. */
    SdFile_Client_t *storage;
    struct netconn *connection;
    uint32_t File;
    uint8_t FileOpen;
    uint8_t Staged;
    uint8_t CleanupPending;
    uint8_t RecoveryRequired;
    char ServerIp[HTTP_FILE_SERVER_IP_SIZE];
    char RemotePath[HTTP_FILE_REMOTE_PATH_SIZE];
    char TempPath[HTTP_FILE_SD_PATH_SIZE];

    /* Incremental HTTP framing. */
    char Header[HTTP_FILE_HEADER_BUFFER_SIZE];
    uint16_t HeaderLength;
    uint8_t HeaderComplete;
    uint8_t HeaderEndState;
    HttpFile_BodyMode_t BodyMode;
    HttpFile_ChunkState_t ChunkState;
    uint32_t ChunkRemaining;
    char ChunkLine[HTTP_FILE_CHUNK_LINE_SIZE];
    uint8_t ChunkLineLength;
    uint8_t TransferComplete;
    uint8_t DebugPreview[HTTP_FILE_DEBUG_PREVIEW_SIZE];
    uint16_t DebugPreviewLength;

    /* Request parameters and server metadata. */
    uint16_t Port;
    uint32_t MaxBytes;
    HttpFile_Operation_t Operation;
    char ServerETag[HTTP_FILE_ETAG_SIZE];
    char ServerDate[HTTP_FILE_DATE_SIZE];
    uint32_t ServerUnix;
    uint8_t ServerETagValid;
    uint8_t ServerDateValid;
    uint8_t ServerLengthValid;

    /* Live debugger status and counters. */
    volatile uint8_t Busy;
    volatile HttpFile_Result_t Result;
    volatile HttpFile_Error_t LastError;
    volatile uint16_t LastHttpStatus;
    volatile uint32_t BytesReceived;
    volatile uint32_t ExpectedBytes;
    volatile FRESULT LastFatFsResult;
    volatile err_t LastTcpError;
} HttpFile_Context_t;

/* Public application interface. */

/* Initialize once with an initialized SD client (one owner task only). */
void HttpFile_Init(HttpFile_Context_t *ctx, SdFile_Client_t *storage);
/* HEAD compares local metadata with the server; no YAML body is downloaded. */
HttpFile_Result_t HttpFile_CheckModbusYml(HttpFile_Context_t *ctx);
/* GET writes only DOWNLOAD.TMP. SUCCESS means staged, NOT activated. */
HttpFile_Result_t HttpFile_DownloadModbusYml(HttpFile_Context_t *ctx);
/* Generic GET writes a caller-reserved, non-active staging path. max_bytes
 * must be nonzero. No firmware verification/installation is implemented. */
HttpFile_Result_t HttpFile_DownloadToSD(HttpFile_Context_t *ctx, const char *server_ip, uint16_t port, const char *remote_path, const char *staging_path, uint32_t max_bytes);
/* Commit only after the standalone YAML parser has explicitly validated the
 * staged file. Uses existing VTP/BAK/VBK paths; returns failure on rollback. */
HttpFile_Result_t HttpFile_CommitModbusYml(HttpFile_Context_t *ctx, uint8_t validated);
/* Close/release failed resources and discard the current staged file. Never
 * deletes an active YAML. Retry if storage is unavailable. */
FRESULT HttpFile_DiscardStaged(HttpFile_Context_t *ctx);
/* Recover interrupted commit artifacts before a new update. Does not parse
 * or publish configuration. Returns FR_OK when storage is reconciled. */
FRESULT HttpFile_RecoverModbusYml(HttpFile_Context_t *ctx);

#ifdef __cplusplus
}
#endif
#endif

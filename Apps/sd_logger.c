/*
 * sd_logger.c
 *
 * 10-hour circular ASCII logger for STM32H750 + FatFS.
 *
 * 7200 slots x 1024 bytes = 7,372,800 bytes.
 * At one snapshot every 5 seconds, 7200 rows = 10 hours.
 *
 * Row format:
 * sequence,timestamp,27 metric values,CRC32\r\n
 *
 * CRC32 covers the ASCII bytes before the final ",CRC32".
 */

#include "sd_logger.h"
#include "main.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROM_LOG_MAGIC               0x504C4F47UL
#define PROM_LOG_DIRECTORY           "0:/DATA"
#define PROM_LOG_FILE                "0:/DATA/LOG.CSV"
#define PROM_LOG_CRC_TEXT_LENGTH     8U
#define PROM_LOG_BACKUP_CACHE_SIZE   32U

/*
 * Calculates CRC-32 over the supplied ASCII payload using the STM32 CRC peripheral.
 */
static uint32_t PromLog_CalculateCRC32(CRC_HandleTypeDef *hcrc, const uint8_t *data, uint32_t length)
{
    uint32_t crc;

    /* Feed the row bytes to the hardware CRC unit. */
    crc = HAL_CRC_Calculate(hcrc, (uint32_t *)data, length);

    /* Apply the final XOR used by the selected CRC-32 convention. */
    return crc ^ 0xFFFFFFFFU;
}

#if PROM_LOG_ENABLE_LEGACY
/*
 * Invalidates the cached copy of the backup-state area before reading Backup SRAM.
 */
static void PromLog_BackupInvalidateCache(const volatile PromLog_BackupState_t *backup)
{
#if (__DCACHE_PRESENT == 1U)
    /* Discard any cached backup-state copy so the next read comes from SRAM. */
    SCB_InvalidateDCache_by_Addr((uint32_t *)(uintptr_t)backup, PROM_LOG_BACKUP_CACHE_SIZE);
#else
    (void)backup;
#endif
}

/*
 * Cleans the backup-state cache line after updates so the values reach Backup SRAM.
 */
static void PromLog_BackupCleanCache(volatile PromLog_BackupState_t *backup)
{
#if (__DCACHE_PRESENT == 1U)
    /* Push modified backup-state bytes from DCache to physical Backup SRAM. */
    SCB_CleanDCache_by_Addr((uint32_t *)(uintptr_t)backup, PROM_LOG_BACKUP_CACHE_SIZE);
#else
    (void)backup;
#endif
}

/*
 * Clears the retained logger queue state in Backup SRAM.
 *
 * This intentionally leaves the state invalid (all zeros). If a later reset
 * starts with an SD card present, PromLog_Init() will rebuild queue state from
 * the SD contents instead of trusting stale retained indexes.
 */
void PromLog_ClearBackupState(volatile PromLog_BackupState_t *backup)
{
    if (backup == NULL)
    {
        return;
    }

    memset((void *)backup, 0, sizeof(PromLog_BackupState_t));

    __DMB();

    PromLog_BackupCleanCache(backup);

    __DSB();
}

/*
 * Verifies that the retained backup state is internally consistent and initialized.
 */
static uint8_t PromLog_BackupIsValid(const volatile PromLog_BackupState_t *backup)
{
    if (backup == NULL)
    {
        return 0U;
    }

    /* Check that this memory contains a logger state created by us. */
    if (backup->magic != PROM_LOG_MAGIC)
    {
        return 0U;
    }

    /* Check the inverse copy of the write sequence for corruption/partial writes. */
    if (backup->write_sequence_inv != ~backup->write_sequence)
    {
        return 0U;
    }

    /* Check the inverse copy of the unsent sequence as well. */
    if (backup->unsent_sequence_inv != ~backup->unsent_sequence)
    {
        return 0U;
    }

    /* The oldest unsent row can never be ahead of the next write sequence. */
    if (backup->unsent_sequence > backup->write_sequence)
    {
        return 0U;
    }

    return 1U;
}

/*
 * Stores the current write and unsent sequence numbers in Backup SRAM.
 */
static void PromLog_BackupStore(volatile PromLog_BackupState_t *backup, uint32_t write_sequence, uint32_t unsent_sequence)
{
    if (backup == NULL)
    {
        return;
    }

    /* Mark the state invalid before changing any retained fields. */
    backup->magic = 0U;
    __DMB();

    /* Store both queue positions and inverse copies for integrity checking. */
    backup->write_sequence = write_sequence;
    backup->unsent_sequence = unsent_sequence;
    backup->write_sequence_inv = ~write_sequence;
    backup->unsent_sequence_inv = ~unsent_sequence;
    backup->reserved[0] = 0U;
    backup->reserved[1] = 0U;
    backup->reserved[2] = 0U;

    __DMB();

    /* Commit the update only after all state fields are complete. */
    backup->magic = PROM_LOG_MAGIC;

    __DMB();

    /* Ensure the committed state is physically stored in Backup SRAM. */
    PromLog_BackupCleanCache(backup);
}

#endif /* PROM_LOG_ENABLE_LEGACY */
/*
 * Appends one floating-point metric to the current CSV row.
 */
static int PromLog_AppendDouble(char *row, size_t row_size, size_t *length, double value)
{
    int count;

    if ((row == NULL) || (length == NULL) || (*length >= row_size))
    {
        return -1;
    }

    /* Convert the metric to text and append it after a comma. */
    count = snprintf(&row[*length], row_size - *length, ",%.17g", value);

    if ((count < 0) || ((size_t)count >= (row_size - *length)))
    {
        return -1;
    }

    /* Move the active row length to the next free character. */
    *length += (size_t)count;

    return 0;
}

/*
 * Builds one complete fixed-format ASCII log row and appends its CRC32.
 */
static PromLog_Result_t PromLog_BuildRow(CRC_HandleTypeDef *hcrc, char *row, size_t row_size, uint32_t sequence, uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics)
{
    size_t length;
    uint32_t crc;
    uint32_t i;
    int count;

    if ((hcrc == NULL) || (row == NULL) || (metrics == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Clear the whole fixed-size slot so stale bytes cannot remain after a shorter row. */
    memset(row, 0, row_size);

    /* Start the row with its logical sequence number and shared timestamp. */
    count = snprintf(row, row_size, "%lu,%llu", (unsigned long)sequence, (unsigned long long)timestamp_ms);

    if ((count < 0) || ((size_t)count >= row_size))
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    length = (size_t)count;

    /* Append the fixed-order scalar metrics. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_power_yield) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->daily_power_yield) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_active_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->grid_frequency) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->internal_temperature) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_apparent_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_dc_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->work_state) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    /* Append the nine MPPT voltage/current pairs in input-number order. */
    /* Parse the nine MPPT voltage/current pairs in their fixed order. */
    for (i = 0U; i < 9U; i++)
    {
        if (PromLog_AppendDouble(row, row_size, &length, metrics->mppt_v[i]) != 0)
        {
            return PROM_LOG_ROW_TOO_LONG;
        }

        if (PromLog_AppendDouble(row, row_size, &length, metrics->mppt_a[i]) != 0)
        {
            return PROM_LOG_ROW_TOO_LONG;
        }
    }

    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_reactive_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    /* Calculate CRC over sequence, timestamp and all 27 metric fields only. */
    crc = PromLog_CalculateCRC32(hcrc, (const uint8_t *)row, (uint32_t)length);

    /* Append the fixed-width hexadecimal CRC followed by the line terminator. */
    count = snprintf(&row[length], row_size - length, ",%08lX\r\n", (unsigned long)crc);

    if ((count < 0) || ((size_t)count >= (row_size - length)))
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    return PROM_LOG_OK;
}

#if PROM_LOG_ENABLE_LEGACY
/*
 * Splits the next comma-separated field from a mutable CSV row.
 */
static char *PromLog_TakeField(char **cursor)
{
    char *field;
    char *comma;

    if ((cursor == NULL) || (*cursor == NULL))
    {
        return NULL;
    }

    /* The current cursor is the start of this field; locate its delimiter. */
    field = *cursor;
    comma = strchr(field, ',');

    if (comma != NULL)
    {
        /* Terminate this field and advance the cursor to the next one. */
        *comma = '\0';
        *cursor = comma + 1;
    }
    else
    {
        *cursor = NULL;
    }

    return field;
}

/*
 * Converts one decimal ASCII field to uint32_t and validates the full field.
 */
static uint8_t PromLog_ParseUint32(char *field, uint32_t *value)
{
    char *end;
    unsigned long parsed;

    if ((field == NULL) || (value == NULL) || (*field == '\0'))
    {
        return 0U;
    }

    /* Convert the complete decimal field. */
    parsed = strtoul(field, &end, 10);

    if (*end != '\0')
    {
        return 0U;
    }

    *value = (uint32_t)parsed;

    return 1U;
}

/*
 * Converts one decimal ASCII field to uint64_t and validates the full field.
 */
static uint8_t PromLog_ParseUint64(char *field, uint64_t *value)
{
    char *end;
    unsigned long long parsed;

    if ((field == NULL) || (value == NULL) || (*field == '\0'))
    {
        return 0U;
    }

    /* Convert the complete decimal timestamp field. */
    parsed = strtoull(field, &end, 10);

    if (*end != '\0')
    {
        return 0U;
    }

    *value = (uint64_t)parsed;

    return 1U;
}

/*
 * Extracts and converts the next CSV field to double.
 */
static uint8_t PromLog_ParseDouble(char **cursor, double *value)
{
    char *field;
    char *end;
    double parsed;

    /* Extract the next comma-separated metric field. */
    field = PromLog_TakeField(cursor);

    if ((field == NULL) || (value == NULL) || (*field == '\0'))
    {
        return 0U;
    }

    /* Convert the metric text to double. */
    parsed = strtod(field, &end);

    if (*end != '\0')
    {
        return 0U;
    }

    *value = parsed;

    return 1U;
}

/*
 * Verifies one stored row, checks its CRC, then parses timestamp and 27 metrics.
 */
static PromLog_Result_t PromLog_DecodeRow(CRC_HandleTypeDef *hcrc, char *row, uint32_t expected_sequence, uint8_t enforce_sequence, uint32_t *decoded_sequence, uint64_t *timestamp_ms, PromRW_SungrowMetrics_t *metrics)
{
    char *line_end;
    char *crc_separator;
    char *crc_text;
    char *cursor;
    char *field;
    char *end;
    uint32_t stored_crc;
    uint32_t calculated_crc;
    uint32_t sequence;
    uint64_t timestamp;
    uint32_t i;
    size_t payload_length;

    if ((hcrc == NULL) || (row == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    if (row[0] == '\0')
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Locate and remove the stored row terminator. */
    line_end = strpbrk(row, "\r\n");

    if (line_end == NULL)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    *line_end = '\0';

    /* The final comma separates the payload from the stored CRC text. */
    crc_separator = strrchr(row, ',');

    if (crc_separator == NULL)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    crc_text = crc_separator + 1;

    if (strlen(crc_text) != PROM_LOG_CRC_TEXT_LENGTH)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Convert the eight hexadecimal CRC characters back to a number. */
    stored_crc = (uint32_t)strtoul(crc_text, &end, 16);

    if (*end != '\0')
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Temporarily terminate the string at the same byte boundary used during writing. */
    payload_length = (size_t)(crc_separator - row);
    *crc_separator = '\0';

    /* Recalculate CRC before trusting or parsing any stored metric data. */
    calculated_crc = PromLog_CalculateCRC32(hcrc, (const uint8_t *)row, (uint32_t)payload_length);

    if (calculated_crc != stored_crc)
    {
        return PROM_LOG_CRC_ERROR;
    }

    cursor = row;

    /* Parse the logical sequence stored at the start of the row. */
    field = PromLog_TakeField(&cursor);

    if (PromLog_ParseUint32(field, &sequence) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Reject a stale slot that belongs to another pass around the ring. */
    if ((enforce_sequence != 0U) && (sequence != expected_sequence))
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    if (decoded_sequence != NULL)
    {
        *decoded_sequence = sequence;
    }

    /* Startup scans can stop after CRC and sequence validation. */
    if ((timestamp_ms == NULL) && (metrics == NULL))
    {
        return PROM_LOG_OK;
    }

    if ((timestamp_ms == NULL) || (metrics == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Parse the timestamp shared by all metrics in this row. */
    field = PromLog_TakeField(&cursor);

    if (PromLog_ParseUint64(field, &timestamp) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    *timestamp_ms = timestamp;

    /* Parse the scalar metrics in exactly the same order used when writing. */
    if (PromLog_ParseDouble(&cursor, &metrics->total_power_yield) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    if (PromLog_ParseDouble(&cursor, &metrics->daily_power_yield) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    if (PromLog_ParseDouble(&cursor, &metrics->total_active_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    if (PromLog_ParseDouble(&cursor, &metrics->grid_frequency) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    if (PromLog_ParseDouble(&cursor, &metrics->internal_temperature) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    if (PromLog_ParseDouble(&cursor, &metrics->total_apparent_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    if (PromLog_ParseDouble(&cursor, &metrics->total_dc_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    if (PromLog_ParseDouble(&cursor, &metrics->work_state) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    for (i = 0U; i < 9U; i++)
    {
        if (PromLog_ParseDouble(&cursor, &metrics->mppt_v[i]) == 0U)
        {
            return PROM_LOG_PARSE_ERROR;
        }

        if (PromLog_ParseDouble(&cursor, &metrics->mppt_a[i]) == 0U)
        {
            return PROM_LOG_PARSE_ERROR;
        }
    }

    if (PromLog_ParseDouble(&cursor, &metrics->total_reactive_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Any extra field means the stored row does not match the expected format. */
    if (cursor != NULL)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    return PROM_LOG_OK;
}

/*
 * Reads one fixed-size physical slot from LOG.CSV and decodes the stored row.
 */
static /*
 * Loads the requested logical sequence from the circular SD buffer after CRC validation.
 */
PromLog_Result_t PromLog_ReadSlot(FIL *file, CRC_HandleTypeDef *hcrc, uint32_t slot, uint32_t expected_sequence, uint8_t enforce_sequence, uint32_t *decoded_sequence, uint64_t *timestamp_ms, PromRW_SungrowMetrics_t *metrics)
{
    static uint32_t row_words[PROM_LOG_SLOT_SIZE / sizeof(uint32_t)];

    char *row;
    FRESULT fs_result;
    UINT bytes_read;
    FSIZE_t offset;

    if ((file == NULL) || (hcrc == NULL) || (slot >= PROM_LOG_CAPACITY_ROWS))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Reuse an aligned static slot buffer and clear it before the read. */
    /* Use the aligned static memory as the fixed-size SD write buffer. */
    row = (char *)row_words;
    memset(row, 0, PROM_LOG_SLOT_SIZE);

    /* Convert the physical ring slot number to a byte offset in LOG.CSV. */
    /* Calculate where this fixed-size slot begins in the file. */
    offset = (FSIZE_t)slot * (FSIZE_t)PROM_LOG_SLOT_SIZE;

    /* Seek directly to this fixed-size slot. */
    fs_result = f_lseek(file, offset);

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Read the complete slot so parsing never depends on variable file positions. */
    fs_result = f_read(file, row, PROM_LOG_SLOT_SIZE, &bytes_read);

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    if ((bytes_read == 0U) || (row[0] == '\0'))
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Force a safe terminator even if the SD contents are damaged. */
    row[PROM_LOG_SLOT_SIZE - 1U] = '\0';

    return PromLog_DecodeRow(hcrc, row, expected_sequence, enforce_sequence, decoded_sequence, timestamp_ms, metrics);
}

/*
 * Rebuilds queue state from valid SD rows when retained Backup SRAM state is unavailable.
 */
static PromLog_Result_t PromLog_RecoverBackupFromSD(CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup)
{
    FIL file;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint32_t slot;
    uint32_t slot_count;
    uint32_t sequence;
    uint32_t min_sequence = 0U;
    uint32_t max_sequence = 0U;
    uint8_t found = 0U;

    /* Open the existing circular log for a recovery scan. */
    /* Open the log read-only for retry/recovery access. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);

    if (fs_result != FR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT recover f_open failed fat=%u\r\n", (unsigned int)fs_result);
        return PROM_LOG_FS_ERROR;
    }

    /* Scan only slots that currently exist in the file. */
    slot_count = (uint32_t)(f_size(&file) / PROM_LOG_SLOT_SIZE);

    if (slot_count > PROM_LOG_CAPACITY_ROWS)
    {
        slot_count = PROM_LOG_CAPACITY_ROWS;
    }

    /* Examine every retained slot and keep only CRC-valid sequence numbers. */
    for (slot = 0U; slot < slot_count; slot++)
    {
        result = PromLog_ReadSlot(&file, hcrc, slot, 0U, 0U, &sequence, NULL, NULL);

        if (result == PROM_LOG_OK)
        {
            /* No valid row means this is a new/empty log. */
    if (found == 0U)
            {
                min_sequence = sequence;
                max_sequence = sequence;
                found = 1U;
            }
            else
            {
                if (sequence < min_sequence)
                {
                    min_sequence = sequence;
                }

                if (sequence > max_sequence)
                {
                    max_sequence = sequence;
                }
            }
        }
    }

    f_close(&file);

    if (found == 0U)
    {
        PromLog_BackupStore(backup, 0U, 0U);
    }
    else
    {
        /* Rebuild queue bounds and conservatively resend all retained rows. */
        PromLog_BackupStore(backup, max_sequence + 1U, min_sequence);
    }

    return PROM_LOG_OK;
}

/*
 * Recovers a row that reached the SD card just before a reset but before state was updated.
 */
static PromLog_Result_t PromLog_ReconcileWriteSequence(CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup)
{
    FIL file;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint32_t write_sequence;
    uint32_t unsent_sequence;
    uint32_t slot;
    uint32_t count;

    /* Start reconciliation from the last retained queue positions. */
    write_sequence = backup->write_sequence;
    unsent_sequence = backup->unsent_sequence;

    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);

    if (fs_result != FR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT reconcile f_open failed fat=%u\r\n", (unsigned int)fs_result);
        return PROM_LOG_FS_ERROR;
    }

    /* Look forward for already-written rows that backup state did not record before reset. */
    for (count = 0U; count < PROM_LOG_CAPACITY_ROWS; count++)
    {
        /* Map the next logical sequence onto its physical ring slot. */
        slot = write_sequence % PROM_LOG_CAPACITY_ROWS;

        result = PromLog_ReadSlot(&file, hcrc, slot, write_sequence, 1U, NULL, NULL, NULL);

        if (result != PROM_LOG_OK)
        {
            break;
        }

        /* A matching CRC-valid row proves this sequence was already committed to SD. */
        write_sequence++;

        if ((write_sequence - unsent_sequence) > PROM_LOG_CAPACITY_ROWS)
        {
            /* Keep the pending pointer inside the 10-hour retention window. */
            unsent_sequence = write_sequence - PROM_LOG_CAPACITY_ROWS;
        }
    }

    f_close(&file);

    if ((write_sequence != backup->write_sequence) || (unsent_sequence != backup->unsent_sequence))
    {
        /* Persist the reconciled queue position. */
        PromLog_BackupStore(backup, write_sequence, unsent_sequence);
    }

    return PROM_LOG_OK;
}

/*
 * Mounts/prepares the filesystem and restores the logger queue state.
 */
PromLog_Result_t PromLog_Init(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup)
{
    static uint8_t work_buffer[_MAX_SS];

    FIL file;
    FILINFO info;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint8_t history_empty = 0U;

    if ((fs == NULL) || (drive_path == NULL) || (hcrc == NULL) || (backup == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Mount the card on every startup. */
    fs_result = f_mount(fs, drive_path, 1U);

    /* Format only a card that truly has no FAT filesystem. */
    if (fs_result == FR_NO_FILESYSTEM)
    {
        /* Create a FAT filesystem using FatFS automatic format/cluster selection. */
        fs_result = f_mkfs(drive_path, FM_FAT32, 0U, work_buffer, sizeof(work_buffer));

        if (fs_result != FR_OK)
        {
            PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT f_mkfs failed fat=%u\r\n", (unsigned int)fs_result);
            return PROM_LOG_FS_ERROR;
        }

        /* Mount the newly created filesystem before using it. */
        fs_result = f_mount(fs, drive_path, 1U);
    }

    if (fs_result != FR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT f_mount failed fat=%u\r\n", (unsigned int)fs_result);
        return PROM_LOG_FS_ERROR;
    }

    /* Check whether the DATA directory already exists. */
    fs_result = f_stat(PROM_LOG_DIRECTORY, &info);

    if (fs_result == FR_NO_FILE)
    {
        /* Create the log directory only when it is missing. */
        fs_result = f_mkdir(PROM_LOG_DIRECTORY);

        if (fs_result != FR_OK)
        {
            PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT f_mkdir failed fat=%u\r\n", (unsigned int)fs_result);
            return PROM_LOG_FS_ERROR;
        }
    }
    else if (fs_result != FR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT f_stat failed fat=%u\r\n", (unsigned int)fs_result);
        return PROM_LOG_FS_ERROR;
    }
    else if ((info.fattrib & AM_DIR) == 0U)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT DATA path is not a directory\r\n");
        return PROM_LOG_FS_ERROR;
    }

    /* Open the history file without clearing existing records. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);

    if (fs_result != FR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT f_open LOG.CSV failed fat=%u\r\n", (unsigned int)fs_result);
        return PROM_LOG_FS_ERROR;
    }

    /* Check whether the history file is empty. */
    if (f_size(&file) == 0U)
    {
        history_empty = 1U;
    }

    fs_result = f_close(&file);

    if (fs_result != FR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT f_close LOG.CSV failed fat=%u\r\n", (unsigned int)fs_result);
        return PROM_LOG_FS_ERROR;
    }

    /* Refresh retained queue state. */
    PromLog_BackupInvalidateCache(backup);

    /*
     * An empty history file must always start at sequence 0.
     * This also handles a reset during the 4 GB clearing operation.
     */
    if (history_empty != 0U)
    {
        PromLog_BackupStore(backup, 0U, 0U);
        return PROM_LOG_OK;
    }

    /* Restore sequence counters if Backup SRAM is invalid. */
    if (PromLog_BackupIsValid(backup) == 0U)
    {
        result = PromLog_RecoverBackupFromSD(hcrc, backup);

        if (result != PROM_LOG_OK)
        {
            PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT backup recovery failed result=%u\r\n", (unsigned int)result);
        }

        return result;
    }

    /* Recover a possible SD write that completed immediately before reset. */
    result = PromLog_ReconcileWriteSequence(hcrc, backup);

    if (result != PROM_LOG_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1, "[SD][L1] INIT write reconciliation failed result=%u\r\n", (unsigned int)result);
    }

    return result;
}

/*
 * Stores one timestamp and its complete 27-metric snapshot in the circular SD buffer.
 */
PromLog_Result_t PromLog_Append(CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup, uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics, uint32_t *sequence_written)
{
    static uint32_t row_words[PROM_LOG_SLOT_SIZE / sizeof(uint32_t)];

    char *row;
    FIL file;
    FRESULT fs_result;
    FRESULT fs_close_result;
    UINT bytes_written;
    FSIZE_t offset;
    PromLog_Result_t result;
    uint32_t sequence;
    uint32_t slot;
    uint32_t next_write_sequence;
    uint32_t next_unsent_sequence;

    if ((hcrc == NULL) || (backup == NULL) || (metrics == NULL) || (timestamp_ms == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    if (PromLog_BackupIsValid(backup) == 0U)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    if (backup->write_sequence >= PROM_LOG_CAPACITY_ROWS)
    {
        /* Clear the history file */
        fs_result = f_open(&file, PROM_LOG_FILE, FA_CREATE_ALWAYS | FA_WRITE);

        if (fs_result != FR_OK)
        {
            return PROM_LOG_FS_ERROR;
        }

        fs_result = f_sync(&file);
        fs_close_result = f_close(&file);

        if ((fs_result != FR_OK) || (fs_close_result != FR_OK))
        {
            return PROM_LOG_FS_ERROR;
        }

        /* Restart history counters */
        PromLog_BackupStore(backup, 0U, 0U);
    }


    /* Allocate the next logical sequence and map it into the circular slot range. */
    sequence = backup->write_sequence;
    /* Map the requested logical sequence to its current physical slot. */
    slot = sequence % PROM_LOG_CAPACITY_ROWS;

    row = (char *)row_words;

    /* Serialize the timestamp, all metrics and CRC into the slot buffer. */
    result = PromLog_BuildRow(hcrc, row, PROM_LOG_SLOT_SIZE, sequence, timestamp_ms, metrics);

    if (result != PROM_LOG_OK)
    {
        return result;
    }

    fs_result = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    offset = (FSIZE_t)slot * (FSIZE_t)PROM_LOG_SLOT_SIZE;

    fs_result = f_lseek(&file, offset);

    if (fs_result == FR_OK)
    {
        /* Write the entire 1024-byte slot in one operation. */
        fs_result = f_write(&file, row, PROM_LOG_SLOT_SIZE, &bytes_written);
    }
    else
    {
        bytes_written = 0U;
    }

    if ((fs_result == FR_OK) && (bytes_written == PROM_LOG_SLOT_SIZE))
    {
        /* Commit FatFS buffers to the SD before advancing persistent indexes. */
        fs_result = f_sync(&file);
    }

    f_close(&file);

    if ((fs_result != FR_OK) || (bytes_written != PROM_LOG_SLOT_SIZE))
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Prepare the next logical write position while preserving the current pending pointer. */
    next_write_sequence = sequence + 1U;
    next_unsent_sequence = backup->unsent_sequence;

    if ((next_write_sequence - next_unsent_sequence) > PROM_LOG_CAPACITY_ROWS)
    {
        /* If the ring is full, the oldest unsent row has just been overwritten. */
        next_unsent_sequence = next_write_sequence - PROM_LOG_CAPACITY_ROWS;
    }

    /* Advance retained queue state only after the SD write has succeeded. */
    PromLog_BackupStore(backup, next_write_sequence, next_unsent_sequence);

    if (sequence_written != NULL)
    {
        *sequence_written = sequence;
    }

    return PROM_LOG_OK;
}

PromLog_Result_t PromLog_Read(CRC_HandleTypeDef *hcrc, uint32_t sequence, uint64_t *timestamp_ms, PromRW_SungrowMetrics_t *metrics)
{
    FIL file;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint32_t slot;

    if ((hcrc == NULL) || (timestamp_ms == NULL) || (metrics == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    slot = sequence % PROM_LOG_CAPACITY_ROWS;

    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Read, CRC-check and parse only the requested sequence. */
    result = PromLog_ReadSlot(&file, hcrc, slot, sequence, 1U, NULL, timestamp_ms, metrics);

    f_close(&file);

    return result;
}

/*
 * Reads the oldest pending rows in one file-open operation for bulk recovery.
 */
PromLog_Result_t PromLog_ReadPendingChunk(CRC_HandleTypeDef *hcrc, const volatile PromLog_BackupState_t *backup, PromRW_SungrowSample_t *rows, uint32_t max_rows, uint32_t *start_sequence, uint32_t *rows_read)
{
    FIL file;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint32_t pending_count;
    uint32_t requested_count;
    uint32_t sequence;
    uint32_t slot;
    uint32_t i;

    if ((hcrc == NULL) || (backup == NULL) || (rows == NULL) || (start_sequence == NULL) || (rows_read == NULL) || (max_rows == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    *rows_read = 0U;
    *start_sequence = backup->unsent_sequence;

    if (PromLog_BackupIsValid(backup) == 0U)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    pending_count = backup->write_sequence - backup->unsent_sequence;

    if (pending_count == 0U)
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    requested_count = pending_count;

    if (requested_count > max_rows)
    {
        requested_count = max_rows;
    }

    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    sequence = backup->unsent_sequence;

    for (i = 0U; i < requested_count; i++)
    {
        slot = sequence % PROM_LOG_CAPACITY_ROWS;

        result = PromLog_ReadSlot(&file, hcrc, slot, sequence, 1U, NULL, &rows[i].timestamp_ms, &rows[i].metrics);

        if (result != PROM_LOG_OK)
        {
            f_close(&file);

            /*
             * Keep any valid rows already collected. The next chunk begins at
             * the first row that was not confirmed by PromLog_MarkSentCount().
             */
            if (i > 0U)
            {
                *rows_read = i;

                return PROM_LOG_OK;
            }

            return result;
        }

        sequence++;
    }

    f_close(&file);

    *rows_read = requested_count;

    return PROM_LOG_OK;
}

/*
 * Reports whether at least one stored row still needs to be transmitted.
 */
uint8_t PromLog_HasPending(const volatile PromLog_BackupState_t *backup)
{
    if (backup == NULL)
    {
        return 0U;
    }

    /* Pending data exists while the oldest unsent sequence trails the next write. */
    return (backup->unsent_sequence != backup->write_sequence) ? 1U : 0U;
}

/*
 * Returns the oldest sequence that has not yet been confirmed as sent.
 */
uint32_t PromLog_GetUnsentSequence(const volatile PromLog_BackupState_t *backup)
{
    if (backup == NULL)
    {
        return 0U;
    }

    /* The stored pointer always identifies the oldest row to retry. */
    return backup->unsent_sequence;
}

/*
 * Advances the persistent unsent sequence after a complete history chunk succeeds.
 */
PromLog_Result_t PromLog_MarkSentCount(volatile PromLog_BackupState_t *backup, uint32_t start_sequence, uint32_t count)
{
    uint32_t pending_count;
    uint32_t next_unsent_sequence;

    if ((backup == NULL) || (count == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    if (PromLog_BackupIsValid(backup) == 0U)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    if (start_sequence != backup->unsent_sequence)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    pending_count = backup->write_sequence - backup->unsent_sequence;

    if (count > pending_count)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Advance the retained retry pointer once for the complete confirmed chunk. */
    next_unsent_sequence = backup->unsent_sequence + count;
    PromLog_BackupStore(backup, backup->write_sequence, next_unsent_sequence);

    return PROM_LOG_OK;
}


/*
 * Advances the persistent unsent sequence after one complete row is transmitted successfully.
 */
PromLog_Result_t PromLog_MarkSent(volatile PromLog_BackupState_t *backup, uint32_t sequence)
{
    return PromLog_MarkSentCount(backup, sequence, 1U);
}

/*
 * Drops one unrecoverable pending row so later rows are not blocked forever.
 */
PromLog_Result_t PromLog_SkipPending(volatile PromLog_BackupState_t *backup)
{
    uint32_t sequence;

    if (backup == NULL)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    if (backup->unsent_sequence == backup->write_sequence)
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Reuse the normal MarkSent path to discard exactly one bad pending row. */
    sequence = backup->unsent_sequence;

    return PromLog_MarkSent(backup, sequence);
}

PromLog_Result_t PromLog_ResetStorage(volatile PromLog_BackupState_t *backup)
{
    FRESULT fs_result;

    if (backup == NULL)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    fs_result = f_unlink(PROM_LOG_FILE);

    if ((fs_result != FR_OK) &&
        (fs_result != FR_NO_FILE))
    {
        return PROM_LOG_FS_ERROR;
    }

    PromLog_BackupStore(backup, 0U, 0U);

    return PROM_LOG_OK;
}


#else /* NEW: post-transmission logging without retained memory. */
#include "queue.h"

#if 0 /* Previous static-state implementation retained, not compiled. */
/* Queue owns a copy of each successfully transmitted metric snapshot. */
static QueueHandle_t prom_log_tx_queue;
/* CubeMX filesystem object and persistent drive-path reference. */
static FATFS *prom_log_tx_fs;
static const TCHAR *prom_log_tx_drive;
/* Reuse the existing hardware CRC peripheral from the SD task. */
static CRC_HandleTypeDef *prom_log_tx_crc;
/* Clear on filesystem errors so the next snapshot retries mounting. */
static uint8_t prom_log_tx_mounted;

/*
 * Creates the snapshot queue and stores the existing peripheral references.
 * Call once before starting producer tasks. No filesystem I/O occurs here.
 */
PromLog_Result_t PromLog_TxInit(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc)
{
    if ((fs == NULL) || (drive_path == NULL) || (hcrc == NULL) ||
        (drive_path[0] != '0') || (drive_path[1] != ':'))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Reject repeated initialization to avoid leaking the queue. */
    if (prom_log_tx_queue != NULL)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Allocate queue entries sized for complete metric snapshots. */
    prom_log_tx_queue = xQueueCreate(PROM_LOG_QUEUE_DEPTH, sizeof(PromRW_SungrowSample_t));
    if (prom_log_tx_queue == NULL)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Retain references; caller must keep these objects valid. */
    prom_log_tx_fs = fs;
    prom_log_tx_drive = drive_path;
    prom_log_tx_crc = hcrc;
    return PROM_LOG_OK;
}

/*
 * Copies the timestamp and metrics used in a successful transmission.
 * Called by the producer task; never waits for SD operations or queue space.
 */
PromLog_Result_t PromLog_TxSubmit(uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics)
{
    PromRW_SungrowSample_t sample = {0};
    if ((prom_log_tx_queue == NULL) || (metrics == NULL) || (timestamp_ms == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Capture the transmitted snapshot before the producer reuses its data. */
    sample.timestamp_ms = timestamp_ms;
    sample.metrics = *metrics;
    /* A full queue rejects the new snapshot without blocking the producer. */
    if (xQueueSend(prom_log_tx_queue, &sample, 0U) != pdPASS)
    {
        return PROM_LOG_QUEUE_FULL;
    }
    return PROM_LOG_OK;
}

/* Mount and prepare the original directory; never format or erase a card. */
static PromLog_Result_t PromLog_TxPrepare(void)
{
    FRESULT fr;
    FILINFO info;
    /* Mount only from the SD task, using the existing FatFs object. */
    fr = f_mount(prom_log_tx_fs, prom_log_tx_drive, 1U);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Reuse DATA if it exists; create it only when missing. */
    fr = f_stat(PROM_LOG_DIRECTORY, &info);
    if (fr == FR_NO_FILE)
    {
        fr = f_mkdir(PROM_LOG_DIRECTORY);
    }
    else if ((fr == FR_OK) && ((info.fattrib & AM_DIR) == 0U))
    {
        return PROM_LOG_FS_ERROR;
    }
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Mark the volume ready only after the directory check succeeds. */
    prom_log_tx_mounted = 1U;
    return PROM_LOG_OK;
}

/* Keep the original fixed-size CSV slots and hardware CRC.
 * Derive sequence from EOF, not retained RAM. Existing files are not erased.
 * A partial trailing slot is rejected rather than silently overwritten.
 */
static PromLog_Result_t PromLog_TxWrite(const PromRW_SungrowSample_t *sample)
{
    static uint32_t row_words[PROM_LOG_SLOT_SIZE / sizeof(uint32_t)];
    FIL file;
    FRESULT fr, close_fr;
    FSIZE_t offset;
    UINT written = 0U;
    PromLog_Result_t result;

    /* Preserve all existing records when opening the history file. */
    fr = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Derive the next sequence from the physical end of the fixed-slot file. */
    offset = f_size(&file);
    /* Refuse incomplete trailing slots instead of silently losing data. */
    if ((offset % PROM_LOG_SLOT_SIZE) != 0U)
    {
        result = PROM_LOG_PARSE_ERROR;
    }
    /* Stop at the original configured capacity; do not erase history. */
    else if ((offset / PROM_LOG_SLOT_SIZE) >= PROM_LOG_CAPACITY_ROWS)
    {
        result = PROM_LOG_STORAGE_FULL;
    }
    else
    {
        /* Reuse the original 27-metric serializer and CRC calculation. */
        result = PromLog_BuildRow(prom_log_tx_crc, (char *)row_words, PROM_LOG_SLOT_SIZE, (uint32_t)(offset / PROM_LOG_SLOT_SIZE), sample->timestamp_ms, &sample->metrics);
        if (result == PROM_LOG_OK)
        {
            /* Seek to EOF and append one complete fixed-size slot. */
            fr = f_lseek(&file, offset);
            if (fr == FR_OK)
            {
                fr = f_write(&file, row_words, PROM_LOG_SLOT_SIZE, &written);
            }
            if ((fr == FR_OK) && (written == PROM_LOG_SLOT_SIZE))
            {
                /* Flush the FatFs buffers after a complete slot write. */
                fr = f_sync(&file);
            }
            if ((fr != FR_OK) || (written != PROM_LOG_SLOT_SIZE))
            {
                result = PROM_LOG_FS_ERROR;
            }
        }
    }
    /* Close on every path following a successful open; check close errors. */
    close_fr = f_close(&file);
    if (close_fr != FR_OK)
    {
        result = PROM_LOG_FS_ERROR;
    }
    return result;
}

/*
 * Waits for and processes one snapshot in the dedicated SD task.
 * No Backup SRAM access or retransmission is performed in this mode.
 */
PromLog_Result_t PromLog_TxProcess(TickType_t wait_ticks)
{
    static PromRW_SungrowSample_t sample;
    PromLog_Result_t result;
    if (prom_log_tx_queue == NULL)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Sleep while the queue is empty, according to the requested timeout. */
    if (xQueueReceive(prom_log_tx_queue, &sample, wait_ticks) != pdPASS)
    {
        return PROM_LOG_QUEUE_EMPTY;
    }
    /* Prepare the card on the first write or following a filesystem error. */
    if (prom_log_tx_mounted == 0U)
    {
        result = PromLog_TxPrepare();
        if (result != PROM_LOG_OK)
        {
            return result;
        }
    }
    /* Write the dequeued snapshot using the existing fixed-slot format. */
    result = PromLog_TxWrite(&sample);
    if (result == PROM_LOG_FS_ERROR)
    {
        /* Force a mount attempt on the next queued snapshot. */
        prom_log_tx_mounted = 0U;
    }
    /* One attempt per dequeued snapshot; caller can count failed writes. */
    return result;
}
#endif

/* Active context-based implementation: no static data. */
/*
 * Creates the snapshot queue and stores the existing peripheral references.
 * Call once before starting producer tasks. No filesystem I/O occurs here.
 */
PromLog_Result_t PromLog_TxInit(PromLog_Context_t *ctx, FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc)
{
    if ((ctx == NULL) || (fs == NULL) || (drive_path == NULL) || (hcrc == NULL) ||
        (drive_path[0] != '0') || (drive_path[1] != ':'))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Reject repeated initialization to avoid leaking the queue. */
    if (ctx->queue != NULL)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Allocate queue entries sized for complete metric snapshots. */
    ctx->queue = xQueueCreate(PROM_LOG_QUEUE_DEPTH, sizeof(PromRW_SungrowSample_t));
    if (ctx->queue == NULL)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Retain references; caller must keep these objects valid. */
    ctx->fs = fs;
    ctx->drive_path = drive_path;
    ctx->hcrc = hcrc;
    ctx->mounted = 0U;
    return PROM_LOG_OK;
}

/*
 * Copies the timestamp and metrics used in a successful transmission.
 * Called by the producer task; never waits for SD operations or queue space.
 */
PromLog_Result_t PromLog_TxSubmit(const PromLog_Context_t *ctx, const PromRW_SungrowSample_t *sample)
{
    if ((ctx == NULL) || (ctx->queue == NULL) || (sample == NULL) || (sample->timestamp_ms == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Capture the transmitted snapshot before the producer reuses its data. */
    /* A full queue rejects the new snapshot without blocking the producer. */
    if (xQueueSend(ctx->queue, sample, 0U) != pdPASS)
    {
        return PROM_LOG_QUEUE_FULL;
    }
    return PROM_LOG_OK;
}

/* Mount and prepare the original directory; never format or erase a card. */
static PromLog_Result_t PromLog_TxPrepare(PromLog_Context_t *ctx)
{
    FRESULT fr;
    FILINFO info;
    /* Mount only from the SD task, using the existing FatFs object. */
    fr = f_mount(ctx->fs, ctx->drive_path, 1U);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Reuse DATA if it exists; create it only when missing. */
    fr = f_stat(PROM_LOG_DIRECTORY, &info);
    if (fr == FR_NO_FILE)
    {
        fr = f_mkdir(PROM_LOG_DIRECTORY);
    }
    else if ((fr == FR_OK) && ((info.fattrib & AM_DIR) == 0U))
    {
        return PROM_LOG_FS_ERROR;
    }
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Mark the volume ready only after the directory check succeeds. */
    ctx->mounted = 1U;
    return PROM_LOG_OK;
}

/* Keep the original fixed-size CSV slots and hardware CRC.
 * Derive sequence from EOF, not retained RAM. Existing files are not erased.
 * A partial trailing slot is rejected rather than silently overwritten.
 */
static PromLog_Result_t PromLog_TxWrite(const PromLog_Context_t *ctx, PromLog_Workspace_t *workspace)
{
    /* Use the caller-owned word-aligned buffer; no static allocation. */
    uint32_t *row_words = workspace->row_words;
    const PromRW_SungrowSample_t *sample = &workspace->sample;
    FIL file;
    FRESULT fr, close_fr;
    FSIZE_t offset;
    UINT written = 0U;
    PromLog_Result_t result;

    /* Preserve all existing records when opening the history file. */
    fr = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    /* Derive the next sequence from the physical end of the fixed-slot file. */
    offset = f_size(&file);
    /* Refuse incomplete trailing slots instead of silently losing data. */
    if ((offset % PROM_LOG_SLOT_SIZE) != 0U)
    {
        result = PROM_LOG_PARSE_ERROR;
    }
    /* Stop at the original configured capacity; do not erase history. */
    else if ((offset / PROM_LOG_SLOT_SIZE) >= PROM_LOG_CAPACITY_ROWS)
    {
        result = PROM_LOG_STORAGE_FULL;
    }
    else
    {
        /* Reuse the original 27-metric serializer and CRC calculation. */
        result = PromLog_BuildRow(ctx->hcrc, (char *)row_words, PROM_LOG_SLOT_SIZE, (uint32_t)(offset / PROM_LOG_SLOT_SIZE), sample->timestamp_ms, &sample->metrics);
        if (result == PROM_LOG_OK)
        {
            /* Seek to EOF and append one complete fixed-size slot. */
            fr = f_lseek(&file, offset);
            if (fr == FR_OK)
            {
                fr = f_write(&file, row_words, PROM_LOG_SLOT_SIZE, &written);
            }
            if ((fr == FR_OK) && (written == PROM_LOG_SLOT_SIZE))
            {
                /* Flush the FatFs buffers after a complete slot write. */
                fr = f_sync(&file);
            }
            if ((fr != FR_OK) || (written != PROM_LOG_SLOT_SIZE))
            {
                result = PROM_LOG_FS_ERROR;
            }
        }
    }
    /* Close on every path following a successful open; check close errors. */
    close_fr = f_close(&file);
    if (close_fr != FR_OK)
    {
        result = PROM_LOG_FS_ERROR;
    }
    return result;
}

/*
 * Waits for and processes one snapshot in the dedicated SD task.
 * No Backup SRAM access or retransmission is performed in this mode.
 */
PromLog_Result_t PromLog_TxProcess(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace, TickType_t wait_ticks)
{
    PromLog_Result_t result;
    if ((ctx == NULL) || (workspace == NULL) || (ctx->queue == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    /* Sleep while the queue is empty, according to the requested timeout. */
    if (xQueueReceive(ctx->queue, &workspace->sample, wait_ticks) != pdPASS)
    {
        return PROM_LOG_QUEUE_EMPTY;
    }
    /* Prepare the card on the first write or following a filesystem error. */
    if (ctx->mounted == 0U)
    {
        result = PromLog_TxPrepare(ctx);
        if (result != PROM_LOG_OK)
        {
            return result;
        }
    }
    /* Write the dequeued snapshot using the existing fixed-slot format. */
    result = PromLog_TxWrite(ctx, workspace);
    if (result == PROM_LOG_FS_ERROR)
    {
        /* Force a mount attempt on the next queued snapshot. */
        ctx->mounted = 0U;
    }
    /* One attempt per dequeued snapshot; caller can count failed writes. */
    return result;
}
#endif /* PROM_LOG_ENABLE_LEGACY */

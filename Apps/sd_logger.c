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
#include "task.h"
#include "bsp_driver_sd.h"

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

#if 0 /* Original single-record Backup SRAM helpers retained. */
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

#if 1 /* Shared CSV decoder is required by persistent history. */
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

#if 0 /* Original circular history implementation retained. */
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


#endif /* Original circular history implementation. */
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

/* ========================================================================== */
/* Persistent, append-only SD history. All filesystem and CRC operations     */
/* below execute in SdTask; NetAppTask communicates through copied commands.   */
/* ========================================================================== */

/* Distinguish this single retained record from the previous layouts. */
#define PROM_LOG_HISTORY_MAGIC 0x504C4833UL
#define PROM_LOG_NO_SEQUENCE   UINT32_MAX

typedef char PromLog_BackupStateSizeCheck[(sizeof(PromLog_BackupState_t) == 32U) ? 1 : -1];

/* Flush the single retained cache line before publishing counter updates. */
static void PromLog_HistoryClean(volatile PromLog_BackupState_t *record)
{
    __DMB();
#if (__DCACHE_PRESENT == 1U)
    if ((SCB->CCR & SCB_CCR_DC_Msk) != 0U)
    {
        SCB_CleanDCache_by_Addr((uint32_t *)(uintptr_t)record, 32);
    }
#endif
    __DSB();
    (void)record;
}

/* Restore valid counters; otherwise start at zero and reconstruct the write
 * boundary from SD. No alternate retained record or generation is needed. */
static uint8_t PromLog_HistoryRestore(PromLog_Context_t *ctx)
{
    const volatile PromLog_BackupState_t *record = ctx->backup;
#if (__DCACHE_PRESENT == 1U)
    if ((SCB->CCR & SCB_CCR_DC_Msk) != 0U)
    {
        SCB_InvalidateDCache_by_Addr((uint32_t *)(uintptr_t)record, 32);
    }
#endif
    __DSB();
    if ((record->magic != PROM_LOG_HISTORY_MAGIC) || (record->write_sequence_inv != ~record->write_sequence) || (record->sent_sequence_inv != ~record->sent_sequence) || (record->sent_sequence > record->write_sequence) || (record->write_sequence > PROM_LOG_CAPACITY_ROWS))
    {
        ctx->write_sequence = 0U;
        ctx->sent_sequence = 0U;
        return 0U;
    }
    ctx->write_sequence = record->write_sequence;
    ctx->sent_sequence = record->sent_sequence;
    return 1U;
}

/* Invalidate, update and publish the single retained state. If interrupted,
 * the next startup reconstructs the file and replays from its oldest row. */
static void PromLog_HistoryCommit(PromLog_Context_t *ctx, uint32_t write_sequence, uint32_t sent_sequence)
{
    volatile PromLog_BackupState_t *record = ctx->backup;
    record->magic = 0U;
    PromLog_HistoryClean(record);
    record->write_sequence = write_sequence;
    record->sent_sequence = sent_sequence;
    record->write_sequence_inv = ~write_sequence;
    record->sent_sequence_inv = ~sent_sequence;
    record->reserved[0] = 0U;
    record->reserved[1] = 0U;
    record->reserved[2] = 0U;
    PromLog_HistoryClean(record);
    record->magic = PROM_LOG_HISTORY_MAGIC;
    PromLog_HistoryClean(record);
    ctx->write_sequence = write_sequence;
    ctx->sent_sequence = sent_sequence;
}

/* Read exactly one physical slot. Reject short reads, malformed records and
 * CRC mismatches. The application explicitly skips unreadable rows. */
static PromLog_Result_t PromLog_HistoryReadSlot(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace, FIL *file, uint32_t sequence, PromRW_SungrowSample_t *sample)
{
    FRESULT fr;
    UINT bytes = 0U;
    char *row = (char *)workspace->row_words;
    FSIZE_t offset = (FSIZE_t)sequence * PROM_LOG_SLOT_SIZE;
    if (sequence >= PROM_LOG_CAPACITY_ROWS)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    fr = f_lseek(file, offset);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    fr = f_read(file, row, PROM_LOG_SLOT_SIZE, &bytes);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    if ((bytes != PROM_LOG_SLOT_SIZE) || (row[PROM_LOG_SLOT_SIZE - 1U] != '\0'))
    {
        return PROM_LOG_PARSE_ERROR;
    }
    if (sample == NULL)
    {
        return PromLog_DecodeRow(ctx->hcrc, row, sequence, 1U, NULL, NULL, NULL);
    }
    return PromLog_DecodeRow(ctx->hcrc, row, sequence, 1U, NULL, &sample->timestamp_ms, &sample->metrics);
}

/* Mount and reconcile the physical slot count with retained state. Full
 * damaged slots remain addressable and are skipped individually during replay.
 * A partial uncommitted tail is truncated; an unexpectedly short committed
 * file is a storage-level failure and must not erase retained counters. */
static PromLog_Result_t PromLog_HistoryPrepare(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace)
{
    FIL file;
    FILINFO info;
    FRESULT fr, close_fr;
    PromLog_Result_t result = PROM_LOG_OK;
    FSIZE_t size;
    uint32_t rows, committed, sent;
    uint8_t valid;
    (void)workspace;
    fr = f_mount(ctx->fs, ctx->drive_path, 1U);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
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
    valid = PromLog_HistoryRestore(ctx);
    committed = ctx->write_sequence;
    sent = ctx->sent_sequence;
    fr = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    size = f_size(&file);
    rows = (uint32_t)(size / PROM_LOG_SLOT_SIZE);
    if ((rows > PROM_LOG_CAPACITY_ROWS) || ((rows == PROM_LOG_CAPACITY_ROWS) && ((size % PROM_LOG_SLOT_SIZE) != 0U)))
    {
        result = PROM_LOG_STORAGE_FULL;
    }
    else if ((size == 0U) && ((valid == 0U) || (sent == committed)))
    {
        /* Cleanup may have completed before the zero-counter commit. */
        committed = 0U;
        sent = 0U;
    }
    else if ((valid != 0U) && (rows < committed))
    {
        /* Never reset a retained pending range merely because the file is short. */
        result = PROM_LOG_PARSE_ERROR;
    }
    else
    {
        /* Physical full slots define the replay boundary. CRC and parsing
         * are checked per row at READ time, not as a startup prerequisite. */
        if (result == PROM_LOG_OK)
        {
            committed = rows;
            if (size != ((FSIZE_t)rows * PROM_LOG_SLOT_SIZE))
            {
                /* Remove only an incomplete trailing slot. */
                fr = f_lseek(&file, (FSIZE_t)rows * PROM_LOG_SLOT_SIZE);
                if (fr == FR_OK)
                {
                    fr = f_truncate(&file);
                }
                if (fr != FR_OK)
                {
                    result = PROM_LOG_FS_ERROR;
                }
            }
        }
    }
    /* Synchronize before publishing any newly reconciled counter. */
    if ((result == PROM_LOG_OK) && (f_sync(&file) != FR_OK))
    {
        result = PROM_LOG_FS_ERROR;
    }
    close_fr = f_close(&file);
    if (close_fr != FR_OK)
    {
        result = PROM_LOG_FS_ERROR;
    }
    if (result == PROM_LOG_OK)
    {
        /* Invalid Backup SRAM starts from row zero; normal HTTP policy
         * applies to every row, including previously transmitted rows. */
        if ((valid == 0U) || (committed != ctx->write_sequence) || (sent != ctx->sent_sequence))
        {
            PromLog_HistoryCommit(ctx, committed, sent);
        }
        ctx->mounted = 1U;
        __DMB();
        ctx->ready = 1U;
    }
    return result;
}

/* SD service only: proactively mount/recover history without manufacturing
 * a metric or a control command. Reuse the same verified prepare algorithm.
 * The caller must invalidate all general file handles before this remount. */
PromLog_Result_t PromLog_StoragePrepare(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace)
{
    PromLog_Result_t result;
    if ((ctx == NULL) || (workspace == NULL) || (ctx->fs == NULL) || (ctx->drive_path == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    if (ctx->ready != 0U)
    {
        return PROM_LOG_OK;
    }
    result = PromLog_HistoryPrepare(ctx, workspace);
    ctx->last_sd_result = result;
    if (result != PROM_LOG_OK)
    {
        ctx->mounted = 0U;
        ctx->ready = 0U;
    }
    return result;
}

/* Append one command at the committed boundary. A later mount reconciles
 * any full slot that reached the card before an SD operation failed. */
static PromLog_Result_t PromLog_HistoryAppend(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace)
{
    PromLog_Command_t *command = &workspace->command;
    FIL file;
    FRESULT fr, close_fr;
    FSIZE_t offset;
    UINT written = 0U;
    PromLog_Result_t result;
    if (command->sequence == PROM_LOG_NO_SEQUENCE)
    {
        command->sequence = ctx->write_sequence;
    }
    if (command->sequence < ctx->write_sequence)
    {
        /* Reconciliation already committed this exact append position. */
        return ((command->sequence + 1U) == ctx->write_sequence) ? PROM_LOG_OK : PROM_LOG_PARSE_ERROR;
    }
    if (command->sequence != ctx->write_sequence)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    if (ctx->write_sequence >= PROM_LOG_CAPACITY_ROWS)
    {
        /* No circular overwrite and no deletion of unsent history. */
        return PROM_LOG_STORAGE_FULL;
    }
    offset = (FSIZE_t)command->sequence * PROM_LOG_SLOT_SIZE;
    result = PromLog_BuildRow(ctx->hcrc, (char *)workspace->row_words, PROM_LOG_SLOT_SIZE, command->sequence, command->sample.timestamp_ms, &command->sample.metrics);
    if (result != PROM_LOG_OK)
    {
        return result;
    }
    fr = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    if (f_size(&file) != offset)
    {
        result = PROM_LOG_PARSE_ERROR;
    }
    else
    {
        fr = f_lseek(&file, offset);
        if (fr == FR_OK)
        {
            fr = f_write(&file, workspace->row_words, PROM_LOG_SLOT_SIZE, &written);
        }
        if ((fr == FR_OK) && (written == PROM_LOG_SLOT_SIZE))
        {
            fr = f_sync(&file);
        }
        if ((fr != FR_OK) || (written != PROM_LOG_SLOT_SIZE))
        {
            result = PROM_LOG_FS_ERROR;
        }
    }
    close_fr = f_close(&file);
    if (close_fr != FR_OK)
    {
        result = PROM_LOG_FS_ERROR;
    }
    if (result == PROM_LOG_OK)
    {
        PromLog_HistoryCommit(ctx, command->sequence + 1U, ctx->sent_sequence);
    }
    return result;
}

/* Retrieve the oldest unhandled packet, leaving both counters unchanged.
 * The response is copied to NetAppTask; the row buffer remains SD-local. */
static PromLog_Result_t PromLog_HistoryRead(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace)
{
    FIL file;
    PromLog_Result_t result;
    if (ctx->sent_sequence == ctx->write_sequence)
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }
    workspace->reply.sequence = ctx->sent_sequence;
    if (f_open(&file, PROM_LOG_FILE, FA_READ) != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    result = PromLog_HistoryReadSlot(ctx, workspace, &file, ctx->sent_sequence, &workspace->reply.sample);
    if (f_close(&file) != FR_OK)
    {
        result = PROM_LOG_FS_ERROR;
    }
    /* ROW_NOT_FOUND is reserved for an actually empty backlog. A zero
     * timestamp cannot form a valid Remote Write request either. */
    if ((result == PROM_LOG_ROW_NOT_FOUND) || ((result == PROM_LOG_OK) && (workspace->reply.sample.timestamp_ms == 0U)))
    {
        return PROM_LOG_PARSE_ERROR;
    }
    return result;
}

/* Advance exactly one sequence following HTTP success or an approved skip.
 * NetAppTask supplies the sequence of the packet it actually handled. */
static PromLog_Result_t PromLog_HistoryMark(PromLog_Context_t *ctx, uint32_t sequence, uint8_t skipped)
{
    if ((sequence != ctx->sent_sequence) || (ctx->sent_sequence >= ctx->write_sequence))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    PromLog_HistoryCommit(ctx, ctx->write_sequence, sequence + 1U);
    if (skipped != 0U)
    {
        ctx->history_skipped_count++;
    }
    else
    {
        ctx->history_sent_count++;
    }
    return PROM_LOG_OK;
}

/* Clear LOG.CSV only after all preceding commands have completed and both
 * committed counters match. NetAppTask holds any new acquisition while the
 * clear request is outstanding, so no later append can race this cleanup. */
static PromLog_Result_t PromLog_HistoryClear(PromLog_Context_t *ctx)
{
    FIL file;
    FRESULT fr, close_fr;
    if (ctx->sent_sequence != ctx->write_sequence)
    {
        return PROM_LOG_NOT_DRAINED;
    }
    fr = f_open(&file, PROM_LOG_FILE, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }
    fr = f_sync(&file);
    close_fr = f_close(&file);
    if ((fr != FR_OK) || (close_fr != FR_OK))
    {
        return PROM_LOG_FS_ERROR;
    }
    /* A reset between truncation and this commit is reconciled at startup. */
    PromLog_HistoryCommit(ctx, 0U, 0U);
    ctx->storage_clear_count++;
    return PROM_LOG_OK;
}

/* Initialize caller-owned state and allocate the command/reply queues before
 * tasks are started. Backup SRAM power, clock and alignment are prerequisites. */
PromLog_Result_t PromLog_TxInit(PromLog_Context_t *ctx, FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup)
{
    if ((ctx == NULL) || (fs == NULL) || (drive_path == NULL) || (hcrc == NULL) || (backup == NULL) || (((uintptr_t)backup & 31U) != 0U) || (drive_path[0] != '0') || (drive_path[1] != ':') || (ctx->queue != NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    ctx->queue = xQueueCreate(PROM_LOG_QUEUE_DEPTH, sizeof(PromLog_Command_t));
    if (ctx->queue == NULL)
    {
        return PROM_LOG_FS_ERROR;
    }
    ctx->replies = xQueueCreate(1U, sizeof(PromLog_Reply_t));
    if (ctx->replies == NULL)
    {
        vQueueDelete(ctx->queue);
        ctx->queue = NULL;
        return PROM_LOG_FS_ERROR;
    }
    ctx->fs = fs;
    ctx->drive_path = drive_path;
    ctx->hcrc = hcrc;
    ctx->backup = backup;
    return PROM_LOG_OK;
}

/* Copy a complete timestamp and metric snapshot into the command FIFO.
 * A rejected new sample remains the producer's responsibility. */
PromLog_Result_t PromLog_TxSubmit(PromLog_Context_t *ctx, const PromRW_SungrowSample_t *sample)
{
    PromLog_Command_t command = {0};
    if ((ctx == NULL) || (ctx->queue == NULL) || (sample == NULL) || (sample->timestamp_ms == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    command.type = PROM_LOG_CMD_APPEND;
    command.sequence = PROM_LOG_NO_SEQUENCE;
    command.sample = *sample;
    if (xQueueSend(ctx->queue, &command, 0U) != pdPASS)
    {
        ctx->queue_full_count++;
        return PROM_LOG_QUEUE_FULL;
    }
    ctx->queued_count++;
    return PROM_LOG_OK;
}

/* Process one command exclusively from SdTask. Always complete control
 * requests, including mount failures. Release failed append commands so
 * storage faults cannot indefinitely block history reads or live operation. */
PromLog_Result_t PromLog_TxProcess(PromLog_Context_t *ctx, PromLog_Workspace_t *workspace, TickType_t wait_ticks)
{
    PromLog_Result_t result;
    if ((ctx == NULL) || (workspace == NULL) || (ctx->queue == NULL) || (ctx->replies == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }
    if (workspace->command_pending == 0U)
    {
        if (xQueueReceive(ctx->queue, &workspace->command, wait_ticks) != pdPASS)
        {
            return PROM_LOG_QUEUE_EMPTY;
        }
        workspace->command_pending = 1U;
        ctx->active_command = 1U;
        if (workspace->command.type == PROM_LOG_CMD_APPEND)
        {
            ctx->dequeued_count++;
        }
    }
    /* A failed mount must still produce a reply for the waiting NetAppTask. */
    result = (ctx->ready == 0U) ? PromLog_HistoryPrepare(ctx, workspace) : PROM_LOG_OK;
    if (workspace->command.type == PROM_LOG_CMD_APPEND)
    {
        if (result == PROM_LOG_OK)
        {
            result = PromLog_HistoryAppend(ctx, workspace);
        }
        if (result == PROM_LOG_OK)
        {
            ctx->written_count++;
        }
        else
        {
            /* Do not overwrite retained history or block the command FIFO. */
            ctx->write_error_count++;
            ctx->dropped_append_count++;
            ctx->mounted = 0U;
            ctx->ready = 0U;
        }
    }
    else
    {
        memset(&workspace->reply, 0, sizeof(workspace->reply));
        workspace->reply.type = workspace->command.type;
        if (result == PROM_LOG_OK)
        {
            switch (workspace->command.type)
            {
                case PROM_LOG_CMD_READ:
                    result = PromLog_HistoryRead(ctx, workspace);
                    break;
                case PROM_LOG_CMD_MARK_SENT:
                    result = PromLog_HistoryMark(ctx, workspace->command.sequence, 0U);
                    break;
                case PROM_LOG_CMD_MARK_SKIPPED:
                    result = PromLog_HistoryMark(ctx, workspace->command.sequence, 1U);
                    break;
                case PROM_LOG_CMD_CLEAR:
                    result = PromLog_HistoryClear(ctx);
                    break;
                default:
                    result = PROM_LOG_ARGUMENT_ERROR;
                    break;
            }
        }
        /* Preparation errors refer to the whole file, not an individual row. */
        if ((ctx->ready == 0U) && (result != PROM_LOG_OK))
        {
            result = PROM_LOG_FS_ERROR;
        }
        workspace->reply.result = result;
        /* Exactly one outstanding control command is permitted by NetAppTask. */
        (void)xQueueSend(ctx->replies, &workspace->reply, portMAX_DELAY);
    }
    if (result == PROM_LOG_FS_ERROR)
    {
        ctx->mounted = 0U;
        ctx->ready = 0U;
    }
    ctx->last_sd_result = result;
    workspace->command_pending = 0U;
    ctx->active_command = 0U;
    return result;
}

/* ========================================================================== */
/* NetAppTask: fixed-period acquisition and asynchronous HTTP state machine.  */
/* ========================================================================== */

/* Compare 32-bit FreeRTOS tick deadlines safely across wraparound. The
 * configured acquisition and retry periods are far below half a tick wrap. */
static uint8_t PromLog_AppDue(TickType_t now, TickType_t deadline)
{
    return ((int32_t)(now - deadline) >= 0) ? 1U : 0U;
}

/* Queue one control operation without blocking. The app changes phase only
 * after enqueue succeeds, and allows exactly one outstanding control reply. */
static uint8_t PromLog_AppCommand(PromLog_Context_t *ctx, PromLog_CommandType_t type, uint32_t sequence)
{
    PromLog_Command_t command = {0};
    command.type = type;
    command.sequence = sequence;
    return (xQueueSend(ctx->queue, &command, 0U) == pdPASS) ? 1U : 0U;
}

/* Arm the retry delay after a failed network attempt, without changing the
 * acquisition deadline. Successful history packets have no artificial delay. */
static void PromLog_AppRetry(PromLog_App_t *app, TickType_t now)
{
    app->retry_count++;
    app->retry_wait = 1U;
    app->retry_at = now + pdMS_TO_TICKS(PROM_RETRY_DELAY_MS);
}

/* Latch an unrecoverable server or storage policy error. Continue recording;
 * do not acknowledge the failed history packet or repeatedly send it. */
static void PromLog_AppFatal(PromLog_App_t *app)
{
    app->fatal = 1U;
    app->fatal_count++;
    app->state = TRANSMIT_HISTORY_AND_RECORD_CURRENT_STATE;
}

/* Initialize in recovery mode, not live mode, so a reboot can never send a
 * newer sample ahead of previously retained history. SdTask will report an
 * empty history if this is a clean startup. The first sample is due in 10 s. */
void PromLog_AppInit(PromLog_App_t *app)
{
    if (app == NULL)
    {
        return;
    }
    memset(app, 0, sizeof(*app));
    app->state = TRANSMIT_HISTORY_AND_RECORD_CURRENT_STATE;
    app->next_acquisition = xTaskGetTickCount() + pdMS_TO_TICKS(PROM_LOG_INTERVAL_MS);
}

/* Resume only after the operator has corrected the fatal cause. The retained
 * SD counters still identify the oldest unhandled packet. NetAppTask only. */
void PromLog_AppResume(PromLog_App_t *app)
{
    if (app != NULL)
    {
        app->fatal = 0U;
        app->retry_wait = 0U;
    }
}

/* Handle the result of the single asynchronous HTTP request. A failed live
 * sample remains in request.sample until successfully copied into the SD
 * command FIFO. A failed history sample already exists on SD. */
static void PromLog_AppHttpResult(PromLog_App_t *app, TickType_t now)
{
    uint8_t live = (app->phase == PROM_LOG_APP_LIVE_WAIT) ? 1U : 0U;
    if (app->request.phase != PROM_RW_ASYNC_DONE)
    {
        return;
    }
    /* The TCP/IP thread publishes all result fields before setting DONE. */
    __DMB();
    app->phase = PROM_LOG_APP_IDLE;
    if ((app->request.action == PROM_RW_ACTION_NONE) && (app->request.result == PROM_RW_RESULT_SUCCESS))
    {
        if (live != 0U)
        {
            app->live_success_count++;
        }
        else
        {
            app->history_success_count++;
            app->mark_pending = 0U;
            app->phase = PROM_LOG_APP_MARK_READY;
        }
    }
    else if (app->request.action == PROM_RW_ACTION_SKIP_CURRENT)
    {
        /* The same HTTP policy applies even after retained counter loss. */
        app->skip_count++;
        if (live == 0U)
        {
            app->mark_pending = 1U;
            app->phase = PROM_LOG_APP_MARK_READY;
        }
    }
    else
    {
        app->state = TRANSMIT_HISTORY_AND_RECORD_CURRENT_STATE;
        if (live != 0U)
        {
            app->failed_live_pending = 1U;
        }
        if (app->request.action == PROM_RW_ACTION_FATAL)
        {
            PromLog_AppFatal(app);
        }
        else
        {
            PromLog_AppRetry(app, now);
        }
    }
}

/* A storage-level failure prevents replay, not live transmission. Preserve
 * retained counters and the file; the next failed live send or reboot can
 * attempt history recovery again. Do not clear an inaccessible backlog. */
static void PromLog_AppSkipStorage(PromLog_App_t *app)
{
    app->sd_state_skip_count++;
    app->state = TRANSMIT_STATE;
    app->retry_wait = 0U;
    app->phase = PROM_LOG_APP_IDLE;
}

/* Consume a serialized SD control reply. A successful read does not advance
 * the pointer; MARK_SENT or MARK_SKIPPED commits exactly one handled row.
 * An empty read requests a check whether clearing is now safe. */
static void PromLog_AppSdReply(PromLog_Context_t *ctx, PromLog_App_t *app)
{
    PromLog_AppPhase_t phase = app->phase;
    if (xQueueReceive(ctx->replies, &app->reply, 0U) != pdPASS)
    {
        return;
    }
    app->phase = PROM_LOG_APP_IDLE;
    if ((phase == PROM_LOG_APP_READ_WAIT) && (app->reply.type == PROM_LOG_CMD_READ))
    {
        if (app->reply.result == PROM_LOG_OK)
        {
            app->history_sequence = app->reply.sequence;
            app->phase = PROM_LOG_APP_HISTORY_READY;
        }
        else if (app->reply.result == PROM_LOG_ROW_NOT_FOUND)
        {
            /* Enqueue CLEAR after all earlier appends. The SD task checks
             * the counters again, so an append after READ cannot be erased. */
            if ((app->current_pending == 0U) && (app->failed_live_pending == 0U) && (PromLog_AppCommand(ctx, PROM_LOG_CMD_CLEAR, 0U) != 0U))
            {
                app->phase = PROM_LOG_APP_CLEAR_WAIT;
            }
        }
        else if ((app->reply.result == PROM_LOG_CRC_ERROR) || (app->reply.result == PROM_LOG_PARSE_ERROR) || (app->reply.result == PROM_LOG_ROW_TOO_LONG))
        {
            /* Skip exactly the unreadable row via the normal retained ACK. */
            app->history_sequence = app->reply.sequence;
            app->sd_row_skip_count++;
            app->mark_pending = 1U;
            app->phase = PROM_LOG_APP_MARK_READY;
        }
        else
        {
            PromLog_AppSkipStorage(app);
        }
    }
    else if ((phase == PROM_LOG_APP_MARK_WAIT) && ((app->reply.type == PROM_LOG_CMD_MARK_SENT) || (app->reply.type == PROM_LOG_CMD_MARK_SKIPPED)))
    {
        if (app->reply.result != PROM_LOG_OK)
        {
            /* Preserve the retained pointer if acknowledgment failed. */
            PromLog_AppSkipStorage(app);
        }
    }
    else if ((phase == PROM_LOG_APP_CLEAR_WAIT) && (app->reply.type == PROM_LOG_CMD_CLEAR))
    {
        if (app->reply.result == PROM_LOG_OK)
        {
            app->state = TRANSMIT_STATE;
            app->retry_wait = 0U;
        }
        else if (app->reply.result != PROM_LOG_NOT_DRAINED)
        {
            PromLog_AppSkipStorage(app);
        }
        /* NOT_DRAINED: new rows arrived before CLEAR; resume FIFO recovery. */
    }
    else
    {
        PromLog_AppFatal(app);
    }
}

/* Route the held acquisition without changing its original RTC timestamp.
 * In recovery, new measurements are always appended, never sent ahead of
 * history. During CLEAR, retain the acquisition until the reply establishes
 * which state owns it. In live mode, a disconnected network is a retry case. */
static void PromLog_AppRouteCurrent(PromLog_Context_t *ctx, PromLog_App_t *app, const char *device_name, uint8_t network_ready, TickType_t now)
{
    err_t err;
    if ((app->current_pending == 0U) || (app->failed_live_pending != 0U) || (app->phase == PROM_LOG_APP_CLEAR_WAIT))
    {
        return;
    }
    if (app->state == TRANSMIT_STATE)
    {
        if (app->phase != PROM_LOG_APP_IDLE)
        {
            return;
        }
        if (network_ready != 0U)
        {
            err = PromRW_AsyncStart(&app->request, device_name, &app->current);
            if (err == ERR_OK)
            {
                app->current_pending = 0U;
                app->phase = PROM_LOG_APP_LIVE_WAIT;
                return;
            }
            if ((err == ERR_ARG) || (err == ERR_VAL))
            {
                PromLog_AppFatal(app);
            }
            else
            {
                PromLog_AppRetry(app, now);
            }
        }
        else
        {
            PromLog_AppRetry(app, now);
        }
        /* The current sample is the first failed packet of the new history. */
        app->state = TRANSMIT_HISTORY_AND_RECORD_CURRENT_STATE;
    }
    if (PromLog_TxSubmit(ctx, &app->current) == PROM_LOG_OK)
    {
        app->current_pending = 0U;
    }
}

/* Service the app frequently (e.g. every 10 ms) from NetAppTask. Do not sleep
 * for 10 seconds here: both acquisition and history retransmission use their
 * own tick deadlines. No FatFs access or raw TCP calls occur in this task.
 * One producer and one HTTP request at a time are required by this design. */
void PromLog_AppStep(PromLog_Context_t *ctx, PromLog_App_t *app, const char *device_name, uint8_t network_ready, PromLog_AcquireFn acquire, void *argument)
{
    TickType_t now, interval;
    err_t err;
    if ((ctx == NULL) || (app == NULL) || (device_name == NULL) || (acquire == NULL) || (ctx->queue == NULL) || (ctx->replies == NULL))
    {
        return;
    }
    now = xTaskGetTickCount();
    interval = pdMS_TO_TICKS(PROM_LOG_INTERVAL_MS);

    /* First finish the outstanding asynchronous operation, if any. */
    if ((app->phase == PROM_LOG_APP_LIVE_WAIT) || (app->phase == PROM_LOG_APP_HISTORY_WAIT))
    {
        PromRW_AsyncPoll(&app->request);
        PromLog_AppHttpResult(app, now);
    }
    else if ((app->phase == PROM_LOG_APP_READ_WAIT) || (app->phase == PROM_LOG_APP_MARK_WAIT) || (app->phase == PROM_LOG_APP_CLEAR_WAIT))
    {
        PromLog_AppSdReply(ctx, app);
    }

    /* Preserve chronological order: a failed live sample must reach the
     * FIFO before any later acquired sample. A full queue rejects, not drops. */
    if ((app->failed_live_pending != 0U) && (PromLog_TxSubmit(ctx, &app->request.sample) == PROM_LOG_OK))
    {
        app->failed_live_pending = 0U;
    }
    PromLog_AppRouteCurrent(ctx, app, device_name, network_ready, now);

    /* Fixed-period acquisition continues regardless of HTTP or SD state.
     * If all RAM staging is occupied, preserve the older sample and count
     * the missed interval explicitly. Finite RAM cannot absorb an endless
     * SD failure; the count exposes this rather than silently overwriting. */
    if (PromLog_AppDue(now, app->next_acquisition) != 0U)
    {
        TickType_t periods = ((TickType_t)(now - app->next_acquisition) / interval) + 1U;
        app->next_acquisition += periods * interval;
        app->missed_interval_count += (uint32_t)(periods - 1U);
        if (app->current_pending != 0U)
        {
            app->missed_interval_count++;
        }
        else if ((acquire(&app->current, argument) != 0U) && (app->current.timestamp_ms != 0U))
        {
            app->current_pending = 1U;
            app->acquired_count++;
        }
        else
        {
            app->acquisition_error_count++;
        }
    }
    PromLog_AppRouteCurrent(ctx, app, device_name, network_ready, now);

    /* No history operations are needed during normal live transmission. */
    if ((app->state != TRANSMIT_HISTORY_AND_RECORD_CURRENT_STATE) || (app->fatal != 0U) || (app->failed_live_pending != 0U))
    {
        return;
    }
    /* Confirm an accepted/approved-skipped history packet before reading
     * another. A temporarily full command FIFO delays but cannot lose this ACK. */
    if (app->phase == PROM_LOG_APP_MARK_READY)
    {
        if (PromLog_AppCommand(ctx, (app->mark_pending != 0U) ? PROM_LOG_CMD_MARK_SKIPPED : PROM_LOG_CMD_MARK_SENT, app->history_sequence) != 0U)
        {
            app->phase = PROM_LOG_APP_MARK_WAIT;
        }
        return;
    }
    if (app->retry_wait != 0U)
    {
        if (PromLog_AppDue(now, app->retry_at) == 0U)
        {
            return;
        }
        app->retry_wait = 0U;
    }
    if (app->phase == PROM_LOG_APP_HISTORY_READY)
    {
        if (network_ready == 0U)
        {
            /* Keep the read packet on SD and retry on the next retry deadline. */
            PromLog_AppRetry(app, now);
            return;
        }
        err = PromRW_AsyncStart(&app->request, device_name, &app->reply.sample);
        if (err == ERR_OK)
        {
            app->phase = PROM_LOG_APP_HISTORY_WAIT;
        }
        else if ((err == ERR_ARG) || (err == ERR_VAL))
        {
            app->phase = PROM_LOG_APP_IDLE;
            PromLog_AppFatal(app);
        }
        else
        {
            PromLog_AppRetry(app, now);
        }
    }
    else if (app->phase == PROM_LOG_APP_IDLE)
    {
        /* Even offline, probe SD history on startup so an empty file can
         * enter TRANSMIT_STATE. The history-ready branch gates HTTP on link. */
        if (PromLog_AppCommand(ctx, PROM_LOG_CMD_READ, 0U) != 0U)
        {
            app->phase = PROM_LOG_APP_READ_WAIT;
        }
    }
}

/* ========================================================================== */
/* SdTask: general file queue processing and shared SD ownership.              */
/* ========================================================================== */

/* Create the single generic command queue. The original logger creates its
 * own history queues, whose types, sizes and behavior remain unchanged. */
BaseType_t SdService_Init(SdService_Context_t *service)
{
    if ((service == NULL) || (service->queue != NULL))
    {
        return pdFAIL;
    }
    service->queue = xQueueCreate(SD_FILE_QUEUE_DEPTH, sizeof(SdFile_Command_t));
    return (service->queue != NULL) ? pdPASS : pdFAIL;
}

/* Every peer has its own reply queue, so no peer can consume another peer's
 * result. Exactly one synchronous request per client is supported. */
BaseType_t SdFile_ClientInit(SdFile_Client_t *client, QueueHandle_t commands)
{
    if ((client == NULL) || (commands == NULL) || (client->replies != NULL))
    {
        return pdFAIL;
    }
    client->replies = xQueueCreate(SD_FILE_REPLY_DEPTH, sizeof(SdFile_Reply_t));
    if (client->replies == NULL)
    {
        return pdFAIL;
    }
    client->commands = commands;
    client->next_request_id = 0U;
    return pdPASS;
}

/* Clear the persistent readiness bit only on a transition. A successful mount
 * can awaken any number of clients waiting with osFlagsNoClear. */
static void SdService_Publish(SdService_Context_t *service, osEventFlagsId_t events, uint8_t ready)
{
    if ((events == NULL) || (ready == service->ready_published))
    {
        return;
    }
    if (ready != 0U)
    {
        (void)osEventFlagsSet(events, TABAN_EVENT_SD_READY);
    }
    else
    {
        (void)osEventFlagsClear(events, TABAN_EVENT_SD_READY);
    }
    service->ready_published = ready;
}

/* Drop the logical handle before any remount. A failed close on a removed
 * card is tolerated: a later f_mount invalidates old FatFs object/lock IDs.
 * File IDs are generation tokens, never raw FIL pointers. */
static void SdService_Invalidate(SdService_Context_t *service)
{
    if (service->open != 0U)
    {
        (void)f_close(&service->file);
    }
    service->open = 0U;
    service->file_owner = NULL;
    service->file_id = 0U;
    memset(&service->file, 0, sizeof(service->file));
}

/* A genuine media/filesystem failure invalidates both users of the mount.
 * Missing files, access denied and stale logical handles are not media faults. */
static uint8_t SdService_IsMediaError(FRESULT result)
{
    return (uint8_t)((result == FR_DISK_ERR) || (result == FR_INT_ERR) || (result == FR_NOT_READY) || (result == FR_TIMEOUT) || (result == FR_NO_FILESYSTEM));
}

static void SdService_MediaLost(SdService_Context_t *service, PromLog_Context_t *history, osEventFlagsId_t events)
{
    SdService_Publish(service, events, 0U);
    SdService_Invalidate(service);
    history->ready = 0U;
    history->mounted = 0U;
    service->mount_attempted = 1U;
    service->last_mount_attempt = xTaskGetTickCount();
}

/* Verify both owner and generation. A delayed request from before a card
 * failure cannot accidentally operate on a newly opened file. */
static uint8_t SdService_OwnsFile(const SdService_Context_t *service, const SdFile_Command_t *command)
{
    return (uint8_t)((service->open != 0U) && (service->file_owner == command->reply_queue) && (service->file_id == command->file_id));
}

/* Execute exactly one bounded general file command. Network buffers can have
 * arbitrary alignment: copying one sector via this shared DMA-safe buffer
 * avoids handing their raw addresses to the current SDMMC driver. */
static FRESULT SdService_Execute(SdService_Context_t *service, const SdFile_Command_t *command, SdFile_Reply_t *reply)
{
    FRESULT fr;
    FILINFO info;
    UINT bytes = 0U;

    switch (command->type)
    {
        case SD_FILE_OPEN:
            if (command->path == NULL)
            {
                return FR_INVALID_PARAMETER;
            }
            if (service->open != 0U)
            {
                return FR_LOCKED;
            }
            fr = f_open(&service->file, command->path, command->mode);
            if (fr == FR_OK)
            {
                if (++service->next_file_id == 0U)
                {
                    ++service->next_file_id;
                }
                service->file_id = service->next_file_id;
                service->file_owner = command->reply_queue;
                service->open = 1U;
                reply->file_id = service->file_id;
                reply->size = f_size(&service->file);
            }
            return fr;

        case SD_FILE_STAT:
            if (command->path == NULL)
            {
                return FR_INVALID_PARAMETER;
            }
            fr = f_stat(command->path, &info);
            if (fr == FR_OK)
            {
                reply->size = info.fsize;
                reply->attributes = info.fattrib;
            }
            return fr;

        case SD_FILE_RENAME:
            if ((command->path == NULL) || (command->path2 == NULL))
            {
                return FR_INVALID_PARAMETER;
            }
            return f_rename(command->path, command->path2);

        case SD_FILE_DELETE:
            return (command->path != NULL) ? f_unlink(command->path) : FR_INVALID_PARAMETER;

        default:
            break;
    }

    if (SdService_OwnsFile(service, command) == 0U)
    {
        return FR_INVALID_OBJECT;
    }

    switch (command->type)
    {
        case SD_FILE_WRITE:
            if ((command->length > SD_FILE_BLOCK_BYTES) || ((command->length != 0U) && (command->buffer == NULL)))
            {
                return FR_INVALID_PARAMETER;
            }
            if (command->length == 0U)
            {
                return FR_OK;
            }
            memcpy(service->dma_buffer, command->buffer, command->length);
            fr = f_write(&service->file, service->dma_buffer, (UINT)command->length, &bytes);
            reply->transferred_bytes = (uint32_t)bytes;
            /* FatFs can return FR_OK with fewer bytes written (disk full). */
            return ((fr == FR_OK) && (bytes != (UINT)command->length)) ? FR_DENIED : fr;

        case SD_FILE_READ:
            if ((command->length > SD_FILE_BLOCK_BYTES) || ((command->length != 0U) && (command->buffer == NULL)))
            {
                return FR_INVALID_PARAMETER;
            }
            if (command->length == 0U)
            {
                return FR_OK;
            }
            fr = f_read(&service->file, service->dma_buffer, (UINT)command->length, &bytes);
            if ((fr == FR_OK) && (bytes != 0U))
            {
                memcpy(command->buffer, service->dma_buffer, bytes);
                reply->transferred_bytes = (uint32_t)bytes;
            }
            return fr;

        case SD_FILE_SEEK:
            return f_lseek(&service->file, command->offset);

        case SD_FILE_SYNC:
            return f_sync(&service->file);

        case SD_FILE_CLOSE:
            fr = f_close(&service->file);
            if (fr == FR_OK)
            {
                service->open = 0U;
                service->file_id = 0U;
                service->file_owner = NULL;
            }
            /* A failed close may leave a FatFs lock allocated. Force mount
             * recovery instead of allowing an old file object to survive. */
            return (fr == FR_OK) ? FR_OK : FR_DISK_ERR;

        default:
            return FR_INVALID_PARAMETER;
    }
}

/* Process one descriptor, even if the card is unavailable; always return a
 * result so a blocked peer can release its buffers and recover. The single
 * in-flight request contract makes overwrite safe for depth-one replies. */
static void SdService_ProcessFile(SdService_Context_t *service, PromLog_Context_t *history, osEventFlagsId_t events)
{
    SdFile_Command_t command;
    SdFile_Reply_t reply = {0};

    if (xQueueReceive(service->queue, &command, 0U) != pdPASS)
    {
        return;
    }
    reply.request_id = command.request_id;
    reply.result = (history->ready != 0U) ? SdService_Execute(service, &command, &reply) : FR_NOT_READY;
    if ((history->ready != 0U) && (SdService_IsMediaError(reply.result) != 0U))
    {
        SdService_MediaLost(service, history, events);
    }
    if (command.reply_queue != NULL)
    {
        (void)xQueueOverwrite(command.reply_queue, &reply);
    }
}

/* One polling iteration: preserve the logger's entire existing command
 * handler, but do not wait on its FIFO. Proactively mount at startup (YAML
 * may need local configuration before the first metric). Never remount with
 * an open general file. Card detection is owned here, not by each client. */
void SdService_Step(SdService_Context_t *service, PromLog_Context_t *history, PromLog_Workspace_t *workspace, osEventFlagsId_t events)
{
    TickType_t now;
    PromLog_Result_t result;

    if ((service == NULL) || (history == NULL) || (workspace == NULL) || (service->queue == NULL))
    {
        return;
    }
    now = xTaskGetTickCount();
    if ((history->ready != 0U) && (BSP_SD_IsDetected() != SD_PRESENT))
    {
        SdService_MediaLost(service, history, events);
    }
    if (history->ready == 0U)
    {
        SdService_Publish(service, events, 0U);
        if (service->open != 0U)
        {
            SdService_Invalidate(service);
        }
        /* Existing queued history operations may initiate their own mount.
         * Otherwise retry in the background without repeatedly mounting at 1 kHz. */
        if ((uxQueueMessagesWaiting(history->queue) == 0U) && ((service->mount_attempted == 0U) || ((TickType_t)(now - service->last_mount_attempt) >= pdMS_TO_TICKS(SD_SERVICE_MOUNT_RETRY_MS))))
        {
            service->mount_attempted = 1U;
            service->last_mount_attempt = now;
            (void)PromLog_StoragePrepare(history, workspace);
        }
    }

    /* History always receives first service in each iteration. */
    result = PromLog_TxProcess(history, workspace, 0U);
    if (history->ready == 0U)
    {
        SdService_Publish(service, events, 0U);
        if (service->open != 0U)
        {
            SdService_Invalidate(service);
        }
        if (result != PROM_LOG_QUEUE_EMPTY)
        {
            service->mount_attempted = 1U;
            service->last_mount_attempt = xTaskGetTickCount();
        }
    }
    else
    {
        SdService_Publish(service, events, 1U);
    }

    /* Service at most one file operation even during a history backlog. */
    SdService_ProcessFile(service, history, events);
}

/* Copy a descriptor into the shared command queue. Once accepted, an
 * indefinite RTOS wait is deliberate: freeing caller-owned memory before a
 * definitive reply would cause use-after-free. All FatFs operations retain
 * their driver timeouts. Do not delete a task with a submitted command. */
static FRESULT SdFile_Request(SdFile_Client_t *client, SdFile_Command_t *command, SdFile_Reply_t *reply)
{
    memset(reply, 0, sizeof(*reply));
    if ((client == NULL) || (client->commands == NULL) || (client->replies == NULL))
    {
        return FR_INVALID_PARAMETER;
    }
    if (++client->next_request_id == 0U)
    {
        ++client->next_request_id;
    }
    command->request_id = client->next_request_id;
    command->reply_queue = client->replies;
    if (xQueueSend(client->commands, command, pdMS_TO_TICKS(SD_FILE_ENQUEUE_TIMEOUT_MS)) != pdPASS)
    {
        return FR_TIMEOUT;
    }
    do
    {
        if (xQueueReceive(client->replies, reply, portMAX_DELAY) != pdPASS)
        {
            continue;
        }
    } while (reply->request_id != command->request_id);
    return reply->result;
}

/* Open a logical handle; no application owns or sees the actual FIL. */
FRESULT SdFile_Open(SdFile_Client_t *client, const TCHAR *path, BYTE mode, uint32_t *file_id)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    FRESULT fr;
    if (file_id == NULL)
    {
        return FR_INVALID_PARAMETER;
    }
    *file_id = 0U;
    command.type = SD_FILE_OPEN;
    command.path = path;
    command.mode = mode;
    fr = SdFile_Request(client, &command, &reply);
    if (fr == FR_OK)
    {
        *file_id = reply.file_id;
    }
    return fr;
}

/* Split arbitrary received data into bounded sector-sized commands. No data
 * is copied into a queue. Between pieces SdTask can record a metric row. */
FRESULT SdFile_Write(SdFile_Client_t *client, uint32_t file_id, const void *buffer, uint32_t length, uint32_t *written)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    FRESULT fr;
    uint32_t count = 0U;
    if ((written == NULL) || ((buffer == NULL) && (length != 0U)))
    {
        return FR_INVALID_PARAMETER;
    }
    *written = 0U;
    command.type = SD_FILE_WRITE;
    command.file_id = file_id;
    while (count < length)
    {
        command.buffer = (void *)((const uint8_t *)buffer + count);
        command.length = length - count;
        if (command.length > SD_FILE_BLOCK_BYTES)
        {
            command.length = SD_FILE_BLOCK_BYTES;
        }
        fr = SdFile_Request(client, &command, &reply);
        count += reply.transferred_bytes;
        *written = count;
        if ((fr != FR_OK) || (reply.transferred_bytes != command.length))
        {
            return (fr != FR_OK) ? fr : FR_DENIED;
        }
    }
    return FR_OK;
}

/* Read at most the requested bytes; a short successful read is EOF. */
FRESULT SdFile_Read(SdFile_Client_t *client, uint32_t file_id, void *buffer, uint32_t length, uint32_t *read_count)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    FRESULT fr;
    uint32_t count = 0U;
    if ((read_count == NULL) || ((buffer == NULL) && (length != 0U)))
    {
        return FR_INVALID_PARAMETER;
    }
    *read_count = 0U;
    command.type = SD_FILE_READ;
    command.file_id = file_id;
    while (count < length)
    {
        command.buffer = (uint8_t *)buffer + count;
        command.length = length - count;
        if (command.length > SD_FILE_BLOCK_BYTES)
        {
            command.length = SD_FILE_BLOCK_BYTES;
        }
        fr = SdFile_Request(client, &command, &reply);
        count += reply.transferred_bytes;
        *read_count = count;
        if ((fr != FR_OK) || (reply.transferred_bytes < command.length))
        {
            return fr;
        }
    }
    return FR_OK;
}

/* Simple request/reply wrappers. The path or offset remains valid during the
 * wait; these functions do not directly access the filesystem. */
FRESULT SdFile_Seek(SdFile_Client_t *client, uint32_t file_id, FSIZE_t offset)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    command.type = SD_FILE_SEEK;
    command.file_id = file_id;
    command.offset = offset;
    return SdFile_Request(client, &command, &reply);
}

FRESULT SdFile_Stat(SdFile_Client_t *client, const TCHAR *path, FSIZE_t *size, BYTE *attributes)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    FRESULT fr;
    command.type = SD_FILE_STAT;
    command.path = path;
    fr = SdFile_Request(client, &command, &reply);
    if (fr == FR_OK)
    {
        if (size != NULL) { *size = reply.size; }
        if (attributes != NULL) { *attributes = reply.attributes; }
    }
    return fr;
}

static FRESULT SdFile_HandleCommand(SdFile_Client_t *client, uint32_t file_id, SdFile_CommandType_t type)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    command.type = type;
    command.file_id = file_id;
    return SdFile_Request(client, &command, &reply);
}

FRESULT SdFile_Sync(SdFile_Client_t *client, uint32_t file_id)
{
    return SdFile_HandleCommand(client, file_id, SD_FILE_SYNC);
}

FRESULT SdFile_Close(SdFile_Client_t *client, uint32_t file_id)
{
    return SdFile_HandleCommand(client, file_id, SD_FILE_CLOSE);
}

FRESULT SdFile_Rename(SdFile_Client_t *client, const TCHAR *old_path, const TCHAR *new_path)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    command.type = SD_FILE_RENAME;
    command.path = old_path;
    command.path2 = new_path;
    return SdFile_Request(client, &command, &reply);
}

FRESULT SdFile_Delete(SdFile_Client_t *client, const TCHAR *path)
{
    SdFile_Command_t command = {0};
    SdFile_Reply_t reply;
    command.type = SD_FILE_DELETE;
    command.path = path;
    return SdFile_Request(client, &command, &reply);
}

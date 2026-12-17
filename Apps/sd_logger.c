/*
 * sd_logger.c
 *
 * Original logger design retained:
 *  - FatFS LOG.CSV in 1024-byte fixed records.
 *  - One sequence, one UTC Unix timestamp, 27 Sungrow metric values and CRC32.
 *  - Backup SRAM queue pointers, CRC-validated reads, pending history functions.
 *
 * SD TEST CHANGES:
 *  - The original automatic f_mkfs() block is commented out.
 *  - The original destructive file clearing/reset blocks are commented out.
 *  - Adds a 10-second synthetic write/read/CRC verification controller.
 *  - Preserves the 4,000,000-record capacity defined in the source header.
 *
 * Only call FatFS routines from a task that owns the SD filesystem.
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

/* SD TEST diagnostic values: inspect using normal Expressions, not Live Expressions. */
/* Tracks whether the current SD test is idle, active, verified or failed. */
volatile PromLog_TestState_t PromLog_TestState = PROM_LOG_TEST_NOT_STARTED;
/* Last status returned by filesystem mount and log recovery. */
volatile PromLog_Result_t PromLog_TestInitResult = PROM_LOG_ARGUMENT_ERROR;
/* Last result of serializing and syncing one SD snapshot. */
volatile PromLog_Result_t PromLog_TestWriteResult = PROM_LOG_ARGUMENT_ERROR;
/* Last result of re-reading and CRC-checking one stored snapshot. */
volatile PromLog_Result_t PromLog_TestReadResult = PROM_LOG_ARGUMENT_ERROR;
/* Last underlying FatFS result, useful when storage access fails. */
volatile FRESULT PromLog_TestFatFsResult = FR_OK;
/* Counts completed SD writes since this MCU startup. */
volatile uint32_t PromLog_TestWrittenCount = 0U;
/* Counts records whose timestamp and all metrics were read back correctly. */
volatile uint32_t PromLog_TestVerifiedCount = 0U;
/* Logical sequence number of the latest record examined. */
volatile uint32_t PromLog_TestLastSequence = 0U;
/* Next write sequence recovered when initializing the logger. */
volatile uint32_t PromLog_TestRecoveredRows = 0U;
/* Becomes one when the previous boot's final record validates. */
volatile uint8_t PromLog_TestRestartVerified = 0U;
/* One means all 27 metrics and the timestamp matched after readback. */
volatile uint8_t PromLog_TestValuesMatch = 0U;
/* Actual Unix UTC millisecond timestamp stored in the latest record. */
volatile uint64_t PromLog_TestLastTimestampMs = 0ULL;

/* -------------------------------------------------------------------------- */
/* Original CRC32 logic. Important: HAL_CRC_Calculate's length unit depends   */
/* on InputDataFormat. This test configures BYTES before doing any CRC work.   */
/* -------------------------------------------------------------------------- */
/* Calculate the CRC used both when writing and when validating a saved record. */
static uint32_t PromLog_CalculateCRC32(CRC_HandleTypeDef *hcrc, const uint8_t *data, uint32_t length)
{
    /* Hold the CRC returned by the STM32 hardware peripheral. */
    uint32_t crc;

    /* Original CRC32 routine, with the original final XOR retained. */
    /* Process the row bytes using the CRC input format selected during logger initialization. */
    crc = HAL_CRC_Calculate(hcrc, (uint32_t *)(void *)data, length);
    /* Apply the final XOR so the stored checksum matches the reader convention. */
    return crc ^ 0xFFFFFFFFU;
}

/* D-cache remains disabled in our working STM32H723 configuration.            */
/* Original cache maintenance is retained below, but disabled for this test.   */
#if 0 /* ORIGINAL CODE: enable only if D-cache is turned on and configured. */
static void PromLog_BackupInvalidateCache(const volatile PromLog_BackupState_t *backup)
{
#if (__DCACHE_PRESENT == 1U)
    SCB_InvalidateDCache_by_Addr((uint32_t *)(uintptr_t)backup, PROM_LOG_BACKUP_CACHE_SIZE);
#else
    (void)backup;
#endif
}

static void PromLog_BackupCleanCache(volatile PromLog_BackupState_t *backup)
{
#if (__DCACHE_PRESENT == 1U)
    SCB_CleanDCache_by_Addr((uint32_t *)(uintptr_t)backup, PROM_LOG_BACKUP_CACHE_SIZE);
#else
    (void)backup;
#endif
}
#endif

static void PromLog_BackupInvalidateCache(const volatile PromLog_BackupState_t *backup)
{
    (void)backup;
}

static void PromLog_BackupCleanCache(volatile PromLog_BackupState_t *backup)
{
    (void)backup;
}

/* Invalidate all retained metadata so it can be recovered from SD later. */
void PromLog_ClearBackupState(volatile PromLog_BackupState_t *backup)
{
    /* Do nothing when no Backup SRAM state pointer is available. */
    if (backup == NULL)
    {
        return;
    }

    /* Invalidate all retained sequence counters, magic and inverse fields. */
    memset((void *)backup, 0, sizeof(PromLog_BackupState_t));
    /* Finish memory writes before applying the platform cache-barrier hook. */
    __DMB();
    /* Keep the original cache-maintenance hook in the write sequence. */
    PromLog_BackupCleanCache(backup);
    /* Complete outstanding memory operations before returning. */
    __DSB();
}

/* Verify the Backup SRAM marker, inverse fields and ordering before using its pointers. */
static uint8_t PromLog_BackupIsValid(const volatile PromLog_BackupState_t *backup)
{
    /* A missing state pointer cannot describe a valid logger. */
    if (backup == NULL)
    {
        return 0U;
    }

    /* Check the initialization marker before trusting retained values. */
    if (backup->magic != PROM_LOG_MAGIC)
    {
        return 0U;
    }

    /* Use the inverse write sequence to detect partial or damaged updates. */
    if (backup->write_sequence_inv != ~backup->write_sequence)
    {
        return 0U;
    }

    /* Check that the pending-read pointer has the matching inverse copy. */
    if (backup->unsent_sequence_inv != ~backup->unsent_sequence)
    {
        return 0U;
    }

    /* The oldest unsent sequence must not be ahead of the next write. */
    if (backup->unsent_sequence > backup->write_sequence)
    {
        return 0U;
    }

    return 1U;
}

/* Update the two persistent queue pointers using a magic-last commit sequence. */
static void PromLog_BackupStore(volatile PromLog_BackupState_t *backup, uint32_t write_sequence, uint32_t unsent_sequence)
{
    /* A null backup pointer means there is nowhere to store persistent queue state. */
    if (backup == NULL)
    {
        return;
    }

    /* Temporarily mark the state invalid while the sequence counters are being updated. */
    backup->magic = 0U;
    __DMB();
    /* Record the next logical row number to allocate. */
    backup->write_sequence = write_sequence;
    /* Record the oldest row still awaiting acknowledgment by Prometheus. */
    backup->unsent_sequence = unsent_sequence;
    /* Store the inverse value to detect interrupted writes. */
    backup->write_sequence_inv = ~write_sequence;
    /* Store the inverse pending pointer for the same integrity check. */
    backup->unsent_sequence_inv = ~unsent_sequence;
    /* Clear the reserved fields so future state versions begin in a predictable condition. */
    backup->reserved[0] = 0U;
    backup->reserved[1] = 0U;
    backup->reserved[2] = 0U;
    __DMB();
    /* Mark the complete update valid only after all fields have been written. */
    backup->magic = PROM_LOG_MAGIC;
    __DMB();
    PromLog_BackupCleanCache(backup);
    __DSB();
}

/* Append one floating-point value to the CSV without overrunning the slot. */
static int PromLog_AppendDouble(char *row, size_t row_size, size_t *length, double value)
{
    int count;

    /* Reject a missing output buffer or an exhausted record before formatting. */
    if ((row == NULL) || (length == NULL) || (*length >= row_size))
    {
        return -1;
    }

    /* Format one floating-point value with enough significant digits to round-trip a double. */
    count = snprintf(&row[*length], row_size - *length, ",%.17g", value);

    /* Detect formatting errors or truncation before advancing the cursor. */
    if ((count < 0) || ((size_t)count >= (row_size - *length)))
    {
        return -1;
    }

    *length += (size_t)count;
    return 0;
}

/* Serialize one timestamp and all 27 measurements into a checksummed 1024-byte slot. */
static PromLog_Result_t PromLog_BuildRow(CRC_HandleTypeDef *hcrc, char *row, size_t row_size, uint32_t sequence, uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics)
{
    size_t length;
    uint32_t crc;
    uint32_t i;
    int count;

    /* A record can only be built with a CRC handle, output buffer and metric snapshot. */
    if ((hcrc == NULL) || (row == NULL) || (metrics == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Zero the entire physical slot so previous data cannot remain beyond the current CSV line. */
    memset(row, 0, row_size);

    /* Write the sequence number and shared Unix timestamp at the start of the row. */
    count = snprintf(row, row_size, "%lu,%llu", (unsigned long)sequence, (unsigned long long)timestamp_ms);

    /* Stop if the two leading fields cannot fit in the record. */
    if ((count < 0) || ((size_t)count >= row_size))
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    /* Track the end of the CSV text before appending each metric. */
    length = (size_t)count;

    /* Original 8 scalar fields. */
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize total_power_yield: Lifetime accumulated generated energy. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_power_yield) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize daily_power_yield: Energy generated during the current day. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->daily_power_yield) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize total_active_power: Current active output power. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_active_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize grid_frequency: Measured grid frequency. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->grid_frequency) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize internal_temperature: Internal inverter temperature. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->internal_temperature) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize total_apparent_power: Combined apparent output power. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_apparent_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize total_dc_power: Combined DC-side input power. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_dc_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize work_state: Numeric inverter operating state. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->work_state) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    /* Original 18 MPPT values: voltage then current for each input. */
    /* Each MPPT contributes two measurements, voltage and current. */
    for (i = 0U; i < 9U; i++)
    {
        /* This field must fit inside the fixed 1024-byte SD record. */
        if (PromLog_AppendDouble(row, row_size, &length, metrics->mppt_v[i]) != 0)
        {
            return PROM_LOG_ROW_TOO_LONG;
        }
        /* This field must fit inside the fixed 1024-byte SD record. */
        if (PromLog_AppendDouble(row, row_size, &length, metrics->mppt_a[i]) != 0)
        {
            return PROM_LOG_ROW_TOO_LONG;
        }
    }

    /* Original final scalar field, for a total of 27. */
    /* This field must fit inside the fixed 1024-byte SD record. */
    /* Serialize total_reactive_power: Current reactive power. */
    if (PromLog_AppendDouble(row, row_size, &length, metrics->total_reactive_power) != 0)
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    /* Calculate the checksum over only the sequence, timestamp and 27 metric values. */
    crc = PromLog_CalculateCRC32(hcrc, (const uint8_t *)row, (uint32_t)length);
    /* Append an eight-digit hexadecimal CRC and the CRLF record terminator. */
    count = snprintf(&row[length], row_size - length, ",%08lX\r\n", (unsigned long)crc);

    if ((count < 0) || ((size_t)count >= (row_size - length)))
    {
        return PROM_LOG_ROW_TOO_LONG;
    }

    return PROM_LOG_OK;
}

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

/* Parse a logical record number and reject malformed input. */
static uint8_t PromLog_ParseUint32(char *field, uint32_t *value)
{
    char *end;
    unsigned long parsed;

    /* Reject empty text and invalid output pointers. */
    if ((field == NULL) || (value == NULL) || (*field == '\0'))
    {
        return 0U;
    }

    /* Convert the entire decimal sequence field to an unsigned integer. */
    parsed = strtoul(field, &end, 10);

    /* Reject non-decimal suffixes and values outside the 32-bit range. */
    if ((*end != '\0') || (parsed > 0xFFFFFFFFUL))
    {
        return 0U;
    }

    *value = (uint32_t)parsed;
    return 1U;
}

/* Parse the original 64-bit Unix timestamp in milliseconds. */
static uint8_t PromLog_ParseUint64(char *field, uint64_t *value)
{
    char *end;
    unsigned long long parsed;

    /* Reject invalid pointers and a missing timestamp string. */
    if ((field == NULL) || (value == NULL) || (*field == '\0'))
    {
        return 0U;
    }

    /* Parse the Unix millisecond timestamp without losing 64-bit precision. */
    parsed = strtoull(field, &end, 10);

    /* Ensure the complete field was a valid decimal number. */
    if (*end != '\0')
    {
        return 0U;
    }

    *value = (uint64_t)parsed;
    return 1U;
}

/* Convert one metric field back into a double. */
static uint8_t PromLog_ParseDouble(char **cursor, double *value)
{
    char *field;
    char *end;
    double parsed;

    /* Extract exactly one comma-separated metric value. */
    field = PromLog_TakeField(cursor);

    /* Reject missing or empty metric data. */
    if ((field == NULL) || (value == NULL) || (*field == '\0'))
    {
        return 0U;
    }

    /* Decode the metric as a C double. */
    parsed = strtod(field, &end);

    /* Reject trailing characters in a numeric field. */
    if (*end != '\0')
    {
        return 0U;
    }

    *value = parsed;
    return 1U;
}

/* Validate the stored checksum, sequence and all 27 CSV measurements. */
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

    /* A CRC handle and input row are required to validate stored data. */
    if ((hcrc == NULL) || (row == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* An empty physical slot contains no saved record. */
    if (row[0] == '\0')
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Locate CR or LF to identify the end of the stored CSV line. */
    line_end = strpbrk(row, "\r\n");

    if (line_end == NULL)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    *line_end = '\0';
    /* The last comma separates the measured values from the stored CRC. */
    crc_separator = strrchr(row, ',');

    if (crc_separator == NULL)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Point to the eight-character hexadecimal CRC field. */
    crc_text = crc_separator + 1;

    /* Check the exact checksum width before converting it. */
    if (strlen(crc_text) != PROM_LOG_CRC_TEXT_LENGTH)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Parse the saved hexadecimal checksum. */
    stored_crc = (uint32_t)strtoul(crc_text, &end, 16);

    if (*end != '\0')
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Measure only the bytes that were originally checksummed. */
    payload_length = (size_t)(crc_separator - row);
    *crc_separator = '\0';
    /* Recalculate the checksum from the bytes read from the SD card. */
    calculated_crc = PromLog_CalculateCRC32(hcrc, (const uint8_t *)row, (uint32_t)payload_length);

    /* Reject the record if any checksummed byte differs. */
    if (calculated_crc != stored_crc)
    {
        return PROM_LOG_CRC_ERROR;
    }

    /* Start parsing the payload at its first field. */
    cursor = row;
    /* Read the sequence field before checking which logical record occupies this slot. */
    field = PromLog_TakeField(&cursor);

    if (PromLog_ParseUint32(field, &sequence) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Reject a valid but stale row from a previous pass around the circular log. */
    if ((enforce_sequence != 0U) && (sequence != expected_sequence))
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Return the sequence number when the caller requests it. */
    if (decoded_sequence != NULL)
    {
        *decoded_sequence = sequence;
    }

    /* Recovery scanning may need only the CRC and sequence, not the metrics. */
    if ((timestamp_ms == NULL) && (metrics == NULL))
    {
        return PROM_LOG_OK;
    }

    /* A full decode requires both the timestamp and metric output pointers. */
    if ((timestamp_ms == NULL) || (metrics == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    field = PromLog_TakeField(&cursor);

    if (PromLog_ParseUint64(field, &timestamp) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    *timestamp_ms = timestamp;

    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode total_power_yield: Lifetime accumulated generated energy. */
    if (PromLog_ParseDouble(&cursor, &metrics->total_power_yield) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode daily_power_yield: Energy generated during the current day. */
    if (PromLog_ParseDouble(&cursor, &metrics->daily_power_yield) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode total_active_power: Current active output power. */
    if (PromLog_ParseDouble(&cursor, &metrics->total_active_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode grid_frequency: Measured grid frequency. */
    if (PromLog_ParseDouble(&cursor, &metrics->grid_frequency) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode internal_temperature: Internal inverter temperature. */
    if (PromLog_ParseDouble(&cursor, &metrics->internal_temperature) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode total_apparent_power: Combined apparent output power. */
    if (PromLog_ParseDouble(&cursor, &metrics->total_apparent_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode total_dc_power: Combined DC-side input power. */
    if (PromLog_ParseDouble(&cursor, &metrics->total_dc_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }
    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode work_state: Numeric inverter operating state. */
    if (PromLog_ParseDouble(&cursor, &metrics->work_state) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Read the nine MPPT voltage/current pairs in the same order used for writing. */
    for (i = 0U; i < 9U; i++)
    {
        /* Reject a missing or invalid metric field instead of accepting a damaged row. */
        if (PromLog_ParseDouble(&cursor, &metrics->mppt_v[i]) == 0U)
        {
            return PROM_LOG_PARSE_ERROR;
        }
        /* Reject a missing or invalid metric field instead of accepting a damaged row. */
        if (PromLog_ParseDouble(&cursor, &metrics->mppt_a[i]) == 0U)
        {
            return PROM_LOG_PARSE_ERROR;
        }
    }

    /* Reject a missing or invalid metric field instead of accepting a damaged row. */
    /* Decode total_reactive_power: Current reactive power. */
    if (PromLog_ParseDouble(&cursor, &metrics->total_reactive_power) == 0U)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    /* Any additional CSV field indicates a format mismatch or corrupt data. */
    if (cursor != NULL)
    {
        return PROM_LOG_PARSE_ERROR;
    }

    return PROM_LOG_OK;
}

/* Original fixed-size record reader with CRC and logical sequence validation. */
/* Seek to a physical slot and decode the record using the CRC peripheral. */
static PromLog_Result_t PromLog_ReadSlot(FIL *file, CRC_HandleTypeDef *hcrc, uint32_t slot, uint32_t expected_sequence, uint8_t enforce_sequence, uint32_t *decoded_sequence, uint64_t *timestamp_ms, PromRW_SungrowMetrics_t *metrics)
{
    static uint32_t row_words[PROM_LOG_SLOT_SIZE / sizeof(uint32_t)];
    char *row = (char *)row_words;
    FRESULT fs_result;
    UINT bytes_read = 0U;
    FSIZE_t offset;

    /* Validate the requested physical slot and the file/CRC handles. */
    if ((file == NULL) || (hcrc == NULL) || (slot >= PROM_LOG_CAPACITY_ROWS))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Clear the aligned temporary buffer before reading into it. */
    memset(row, 0, PROM_LOG_SLOT_SIZE);
    /* Convert the ring slot number to the physical byte position in LOG.CSV. */
    offset = (FSIZE_t)slot * (FSIZE_t)PROM_LOG_SLOT_SIZE;
    /* Seek to the beginning of the fixed-size record. */
    fs_result = f_lseek(file, offset);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Read one complete 1024-byte slot from FatFS. */
    fs_result = f_read(file, row, PROM_LOG_SLOT_SIZE, &bytes_read);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* No content means this slot has not yet been populated. */
    if ((bytes_read == 0U) || (row[0] == '\0'))
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Ensure damaged or unterminated records cannot overrun the parser. */
    row[PROM_LOG_SLOT_SIZE - 1U] = '\0';

    /* Check the CRC, sequence, timestamp and stored metric fields. */
    return PromLog_DecodeRow(hcrc, row, expected_sequence, enforce_sequence, decoded_sequence, timestamp_ms, metrics);
}

/* Original recovery algorithm: scan only slots that physically exist. */
/* Rebuild the persistent queue indices after retained memory is lost. */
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

    /* Open the existing log read-only to recover sequence positions. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Count only the physical slots already present in the file. */
    slot_count = (uint32_t)(f_size(&file) / PROM_LOG_SLOT_SIZE);

    /* Never scan beyond the configured logical capacity. */
    if (slot_count > PROM_LOG_CAPACITY_ROWS)
    {
        slot_count = PROM_LOG_CAPACITY_ROWS;
    }

    /* Inspect every existing slot to find the valid sequence range. */
    for (slot = 0U; slot < slot_count; slot++)
    {
        /* Verify CRC before accepting a sequence number. */
        result = PromLog_ReadSlot(&file, hcrc, slot, 0U, 0U, &sequence, NULL, NULL);

        if (result == PROM_LOG_OK)
        {
            /* Initialize the observed range with the first valid sequence. */
            if (found == 0U)
            {
                min_sequence = sequence;
                max_sequence = sequence;
                found = 1U;
            }
            else
            {
                /* Keep the lowest valid sequence to recover the oldest retained row. */
                if (sequence < min_sequence)
                {
                    min_sequence = sequence;
                }
                /* Keep the highest valid sequence to recover the next write position. */
                if (sequence > max_sequence)
                {
                    max_sequence = sequence;
                }
            }
        }
    }

    /* Close the recovery file before updating retained state. */
    fs_result = f_close(&file);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* A file with no valid rows is treated as a fresh empty log. */
    if (found == 0U)
    {
        PromLog_BackupStore(backup, 0U, 0U);
    }
    else
    {
        /* Original recovery behavior: conservatively mark all rows unsent. */
        PromLog_BackupStore(backup, max_sequence + 1U, min_sequence);
    }

    return PROM_LOG_OK;
}

/* Check for records written immediately before a reset but not reflected in Backup SRAM. */
static PromLog_Result_t PromLog_ReconcileWriteSequence(CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup)
{
    FIL file;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint32_t write_sequence;
    uint32_t unsent_sequence;
    uint32_t slot;
    uint32_t count;

    /* Start from the last persisted next-write sequence. */
    write_sequence = backup->write_sequence;
    /* Preserve the oldest unacknowledged measurement. */
    unsent_sequence = backup->unsent_sequence;

    /* Open the log for reconciliation without changing it. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Search forward for records committed just before a reset. */
    for (count = 0U; count < PROM_LOG_CAPACITY_ROWS; count++)
    {
        /* Map the logical sequence onto its fixed-size physical slot. */
        slot = write_sequence % PROM_LOG_CAPACITY_ROWS;
        /* Accept the next sequence only when its saved row has a valid CRC. */
        result = PromLog_ReadSlot(&file, hcrc, slot, write_sequence, 1U, NULL, NULL, NULL);

        if (result != PROM_LOG_OK)
        {
            break;
        }

        /* Advance over the committed sequence discovered on SD. */
        write_sequence++;

        /* Keep the pending pointer within the maximum retained window. */
        if ((write_sequence - unsent_sequence) > PROM_LOG_CAPACITY_ROWS)
        {
            unsent_sequence = write_sequence - PROM_LOG_CAPACITY_ROWS;
        }
    }

    fs_result = f_close(&file);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Write the reconciled positions only if they actually changed. */
    if ((write_sequence != backup->write_sequence) ||
        (unsent_sequence != backup->unsent_sequence))
    {
        PromLog_BackupStore(backup, write_sequence, unsent_sequence);
    }

    return PROM_LOG_OK;
}

/* Mount FatFS, prepare the log path and restore the persistent queue. */
PromLog_Result_t PromLog_Init(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup)
{
    /* Original f_mkfs() work buffer is preserved inside the disabled block. */
    FIL file;
    FILINFO info;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint8_t history_empty = 0U;

    /* Require the filesystem, drive path, CRC peripheral and Backup SRAM pointer. */
    if ((fs == NULL) || (drive_path == NULL) || (hcrc == NULL) || (backup == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* SD TEST: HAL_CRC_Calculate() must interpret length as BYTE count. */
    /* Tell HAL_CRC_Calculate that its length argument is a byte count. */
    hcrc->InputDataFormat = CRC_INPUTDATA_FORMAT_BYTES;

    /* Mount the existing FAT filesystem immediately; never format automatically in this test. */
    fs_result = f_mount(fs, drive_path, 1U);
    PromLog_TestFatFsResult = fs_result;

    /* SD TEST: never format a card without an explicit user decision. */
#if 0 /* ORIGINAL AUTOMATIC-FORMAT BLOCK -- DISABLED FOR SD TEST */
    if (fs_result == FR_NO_FILESYSTEM)
    {
        static uint8_t work_buffer[_MAX_SS];
        fs_result = f_mkfs(drive_path, FM_FAT32, 0U, work_buffer, sizeof(work_buffer));
        if (fs_result != FR_OK)
        {
            return PROM_LOG_FS_ERROR;
        }
        fs_result = f_mount(fs, drive_path, 1U);
    }
#endif

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Check whether the expected DATA directory already exists. */
    fs_result = f_stat(PROM_LOG_DIRECTORY, &info);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result == FR_NO_FILE)
    {
        /* Create DATA only when it is missing; existing contents are left untouched. */
        fs_result = f_mkdir(PROM_LOG_DIRECTORY);
        PromLog_TestFatFsResult = fs_result;

        if (fs_result != FR_OK)
        {
            return PROM_LOG_FS_ERROR;
        }
    }
    else if ((fs_result != FR_OK) || ((info.fattrib & AM_DIR) == 0U))
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Open or create the log file without truncating older records. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Remember whether the log file contains no records yet. */
    if (f_size(&file) == 0U)
    {
        history_empty = 1U;
    }

    /* Release the FAT file handle after checking its length. */
    fs_result = f_close(&file);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Refresh the retained-state view through the original cache hook. */
    PromLog_BackupInvalidateCache(backup);

    /* Reset the sequence metadata only for a genuinely empty log file. */
    if (history_empty != 0U)
    {
        PromLog_BackupStore(backup, 0U, 0U);
        return PROM_LOG_OK;
    }

    /* Scan the SD file if Backup SRAM was lost or corrupted. */
    if (PromLog_BackupIsValid(backup) == 0U)
    {
        return PromLog_RecoverBackupFromSD(hcrc, backup);
    }

    /* Reconcile any write that reached SD just before a reset. */
    result = PromLog_ReconcileWriteSequence(hcrc, backup);
    return result;
}

/* Write, synchronize and commit a complete timestamped SD record. */
PromLog_Result_t PromLog_Append(CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup, uint64_t timestamp_ms, const PromRW_SungrowMetrics_t *metrics, uint32_t *sequence_written)
{
    static uint32_t row_words[PROM_LOG_SLOT_SIZE / sizeof(uint32_t)];
    char *row = (char *)row_words;
    FIL file;
    FRESULT fs_result;
    FRESULT fs_close_result;
    UINT bytes_written = 0U;
    FSIZE_t offset;
    PromLog_Result_t result;
    uint32_t sequence;
    uint32_t slot;
    uint32_t next_write_sequence;
    uint32_t next_unsent_sequence;

    /* Reject a null handle, missing metrics, or invalid timestamp. */
    if ((hcrc == NULL) || (backup == NULL) || (metrics == NULL) || (timestamp_ms == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Refuse writes if the persistent queue metadata is inconsistent. */
    if (PromLog_BackupIsValid(backup) == 0U)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* SD TEST: do not wipe existing history when the capacity is reached. */
#if 0 /* ORIGINAL DESTRUCTIVE CLEAR BLOCK -- DISABLED FOR SD TEST */
    if (backup->write_sequence >= PROM_LOG_CAPACITY_ROWS)
    {
        fs_result = f_open(&file, PROM_LOG_FILE, FA_CREATE_ALWAYS | FA_WRITE);
        if (fs_result != FR_OK)
        {
            return PROM_LOG_FS_ERROR;
        }
        /* Flush FatFS buffers before marking the record committed. */
        fs_result = f_sync(&file);
        fs_close_result = f_close(&file);
        if ((fs_result != FR_OK) || (fs_close_result != FR_OK))
        {
            return PROM_LOG_FS_ERROR;
        }
        PromLog_BackupStore(backup, 0U, 0U);
    }
#endif

    /* Get the next logical record index from Backup SRAM. */
    sequence = backup->write_sequence;
    /* Map logical sequence to a physical fixed-size slot in the circular file. */
    slot = sequence % PROM_LOG_CAPACITY_ROWS;

    /* Serialize the complete snapshot before touching the SD card. */
    result = PromLog_BuildRow(hcrc, row, PROM_LOG_SLOT_SIZE, sequence, timestamp_ms, metrics);

    if (result != PROM_LOG_OK)
    {
        return result;
    }

    /* Open the log for an in-place append without deleting existing records. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_OPEN_ALWAYS | FA_READ | FA_WRITE);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Calculate the byte offset of the physical slot. */
    offset = (FSIZE_t)slot * (FSIZE_t)PROM_LOG_SLOT_SIZE;
    /* Move the FAT file pointer to the target slot. */
    fs_result = f_lseek(&file, offset);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result == FR_OK)
    {
        /* Write the whole 1024-byte record in a single FatFS call. */
        fs_result = f_write(&file, row, PROM_LOG_SLOT_SIZE, &bytes_written);
        PromLog_TestFatFsResult = fs_result;
    }

    if ((fs_result == FR_OK) && (bytes_written == PROM_LOG_SLOT_SIZE))
    {
        fs_result = f_sync(&file);
        PromLog_TestFatFsResult = fs_result;
    }

    /* Close the file and capture any close failure. */
    fs_close_result = f_close(&file);

    /* Consider incomplete writes, sync failures and close failures unsuccessful. */
    if ((fs_result != FR_OK) ||
        (fs_close_result != FR_OK) ||
        (bytes_written != PROM_LOG_SLOT_SIZE))
    {
        PromLog_TestFatFsResult = (fs_result != FR_OK) ? fs_result : fs_close_result;
        return PROM_LOG_FS_ERROR;
    }

    /* Move the logical append pointer forward by one saved snapshot. */
    next_write_sequence = sequence + 1U;
    /* Keep the oldest pending row unchanged unless retention has been exceeded. */
    next_unsent_sequence = backup->unsent_sequence;

    /* Prevent the pending pointer from referencing overwritten physical slots. */
    if ((next_write_sequence - next_unsent_sequence) > PROM_LOG_CAPACITY_ROWS)
    {
        next_unsent_sequence = next_write_sequence - PROM_LOG_CAPACITY_ROWS;
    }

    /* Persist sequence positions after the SD write and synchronization succeed. */
    PromLog_BackupStore(backup, next_write_sequence, next_unsent_sequence);

    /* Return the sequence of the record just committed. */
    if (sequence_written != NULL)
    {
        *sequence_written = sequence;
    }

    return PROM_LOG_OK;
}

/* Load one logical record by sequence, checking its CRC. */
PromLog_Result_t PromLog_Read(CRC_HandleTypeDef *hcrc, uint32_t sequence, uint64_t *timestamp_ms, PromRW_SungrowMetrics_t *metrics)
{
    FIL file;
    FRESULT fs_result;
    PromLog_Result_t result;
    uint32_t slot;

    /* Reading needs a CRC handle and writable output buffers. */
    if ((hcrc == NULL) || (timestamp_ms == NULL) || (metrics == NULL))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Map the logical sequence onto a physical SD slot. */
    slot = sequence % PROM_LOG_CAPACITY_ROWS;
    /* Open the existing file read-only. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Validate the requested record and parse its 27 values. */
    result = PromLog_ReadSlot(&file, hcrc, slot, sequence, 1U, NULL, timestamp_ms, metrics);
    /* Close the SD file after the read operation. */
    fs_result = f_close(&file);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    return result;
}

/* Original history operations are retained, but NOT called by this SD test. */
/* Read a group of unacknowledged measurements without modifying the queue. */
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

    /* Require all handles and caller buffers before loading unsent records. */
    if ((hcrc == NULL) || (backup == NULL) || (rows == NULL) ||
        (start_sequence == NULL) || (rows_read == NULL) || (max_rows == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    *rows_read = 0U;
    *start_sequence = backup->unsent_sequence;

    /* Confirm the persistent queue pointers are still consistent. */
    if (PromLog_BackupIsValid(backup) == 0U)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Calculate how many snapshots are waiting for network delivery. */
    pending_count = backup->write_sequence - backup->unsent_sequence;

    /* An empty queue has no chunk to return. */
    if (pending_count == 0U)
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Begin with the total pending count and cap it to the caller capacity. */
    requested_count = pending_count;

    if (requested_count > max_rows)
    {
        requested_count = max_rows;
    }

    /* Open the log once for all records in this chunk. */
    fs_result = f_open(&file, PROM_LOG_FILE, FA_READ);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    /* Start at the oldest unacknowledged record. */
    sequence = backup->unsent_sequence;

    /* Collect pending records in increasing sequence order. */
    for (i = 0U; i < requested_count; i++)
    {
        /* Resolve the current logical row to its fixed-size physical location. */
        slot = sequence % PROM_LOG_CAPACITY_ROWS;
        /* Read and CRC-check the row into the caller-provided history array. */
        result = PromLog_ReadSlot(&file, hcrc, slot, sequence, 1U, NULL, &rows[i].timestamp_ms, &rows[i].metrics);

        /* Stop at the first unreadable record so later rows cannot be falsely acknowledged. */
        if (result != PROM_LOG_OK)
        {
            (void)f_close(&file);

            if (i > 0U)
            {
                *rows_read = i;
                return PROM_LOG_OK;
            }

            return result;
        }

        /* Advance to the following logical record. */
        sequence++;
    }

    fs_result = f_close(&file);
    PromLog_TestFatFsResult = fs_result;

    if (fs_result != FR_OK)
    {
        return PROM_LOG_FS_ERROR;
    }

    *rows_read = requested_count;
    return PROM_LOG_OK;
}

/* Check whether any persisted measurements remain to be sent. */
uint8_t PromLog_HasPending(const volatile PromLog_BackupState_t *backup)
{
    /* No retained state means no safe pending-count information. */
    if (backup == NULL)
    {
        return 0U;
    }

    /* A difference between pending and write sequence means rows remain unsent. */
    return (backup->unsent_sequence != backup->write_sequence) ? 1U : 0U;
}

/* Expose the first pending sequence to a future retransmission task. */
uint32_t PromLog_GetUnsentSequence(const volatile PromLog_BackupState_t *backup)
{
    /* Return zero when the caller supplies no state. */
    if (backup == NULL)
    {
        return 0U;
    }

    /* Expose the first pending sequence to the retry controller. */
    return backup->unsent_sequence;
}

/* Advance the persistent pending pointer only after successful network delivery. */
PromLog_Result_t PromLog_MarkSentCount(volatile PromLog_BackupState_t *backup, uint32_t start_sequence, uint32_t count)
{
    uint32_t pending_count;

    /* Reject a null backup pointer or a zero-length acknowledgment. */
    if ((backup == NULL) || (count == 0U))
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Only acknowledge rows using consistent saved queue state. */
    if (PromLog_BackupIsValid(backup) == 0U)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Acknowledge records only in order, starting at the oldest pending row. */
    if (start_sequence != backup->unsent_sequence)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Calculate the total number of rows currently awaiting acknowledgment. */
    pending_count = backup->write_sequence - backup->unsent_sequence;

    /* Never acknowledge more rows than were saved as pending. */
    if (count > pending_count)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* Advance the pending pointer only after successful network delivery. */
    PromLog_BackupStore(backup, backup->write_sequence, backup->unsent_sequence + count);
    return PROM_LOG_OK;
}

/* Mark one logical record delivered using the same ordered-acknowledgment logic. */
PromLog_Result_t PromLog_MarkSent(volatile PromLog_BackupState_t *backup, uint32_t sequence)
{
    /* Reuse the batch acknowledgment function for a single record. */
    return PromLog_MarkSentCount(backup, sequence, 1U);
}

/* Skip the current pending record when directed by error handling. */
PromLog_Result_t PromLog_SkipPending(volatile PromLog_BackupState_t *backup)
{
    uint32_t sequence;

    /* A missing backup pointer cannot be advanced. */
    if (backup == NULL)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    /* There is no record to skip when the pending and write pointers are equal. */
    if (backup->unsent_sequence == backup->write_sequence)
    {
        return PROM_LOG_ROW_NOT_FOUND;
    }

    /* Identify the oldest pending record to discard. */
    sequence = backup->unsent_sequence;
    /* Advance the pending pointer by precisely one row. */
    return PromLog_MarkSent(backup, sequence);
}

/* SD TEST: retain the original destructive reset implementation as a comment.
 * We refuse reset requests while verifying persistence of the log file. */
PromLog_Result_t PromLog_ResetStorage(volatile PromLog_BackupState_t *backup)
{
#if 0 /* ORIGINAL DESTRUCTIVE RESET -- DISABLED FOR SD TEST */
    FRESULT fs_result;

    if (backup == NULL)
    {
        return PROM_LOG_ARGUMENT_ERROR;
    }

    fs_result = f_unlink(PROM_LOG_FILE);

    if ((fs_result != FR_OK) && (fs_result != FR_NO_FILE))
    {
        return PROM_LOG_FS_ERROR;
    }

    PromLog_BackupStore(backup, 0U, 0U);
    return PROM_LOG_OK;
#endif
    /* The storage-only test refuses destructive resets and suppresses unused-argument warnings. */
    (void)backup;
    /* Tell the caller that resetting the log is disabled during this test. */
    return PROM_LOG_ARGUMENT_ERROR;
}

/* ========================================================================== */
/* SD TEST: 27 metric values, same baseline values as prom_remote_write_tst.c. */
/* No Modbus calls yet; this isolates SD/FatFS/CRC behavior from RS485.       */
/* ========================================================================== */
/* Build 27 deterministic synthetic Sungrow values without Modbus hardware. */
static void PromLog_TestFillMetrics(PromRW_SungrowMetrics_t *metrics, uint32_t sequence)
{
    uint32_t i;

    /* Initialize all scalar and MPPT fields to known values. */
    memset(metrics, 0, sizeof(*metrics));

    /* Simulated lifetime energy production in kWh. */
    metrics->total_power_yield = 12345.6;
    /* Change today's energy slightly each time to distinguish consecutive records. */
    metrics->daily_power_yield = 12.3 + (double)(sequence % 100U) * 0.1;
    /* Simulated inverter active output power in watts. */
    metrics->total_active_power = 1880.0;
    /* Simulated electrical grid frequency in hertz. */
    metrics->grid_frequency = 50.0;
    /* Simulated inverter internal temperature in degrees Celsius. */
    metrics->internal_temperature = 31.7;
    /* Simulated apparent power in volt-amperes. */
    metrics->total_apparent_power = 1975.0;
    /* Simulated incoming DC power in watts. */
    metrics->total_dc_power = 2020.0;
    /* Simulated device operating-state register. */
    metrics->work_state = 1.0;
    /* Simulated reactive output power in VAR. */
    metrics->total_reactive_power = 15.0;

    /* Generate nine distinct MPPT voltage/current test pairs. */
    for (i = 0U; i < 9U; i++)
    {
        /* Increase the voltage slightly for each MPPT input. */
        metrics->mppt_v[i] = 300.1 + (double)i * 1.1;
        /* Increase the current slightly for each MPPT input. */
        metrics->mppt_a[i] = 3.1 + (double)i * 0.1;
    }
}

/* Compare the actual 27 serialized metric doubles, not struct padding bytes. */
/* Compare the real numeric fields instead of using memcmp on a padded struct. */
static uint8_t PromLog_TestMetricsMatch(const PromRW_SungrowMetrics_t *a, const PromRW_SungrowMetrics_t *b)
{
    uint32_t i;

    /* Compare every scalar value after it has been serialized and parsed. */
    if ((a->total_power_yield != b->total_power_yield) ||
        (a->daily_power_yield != b->daily_power_yield) ||
        (a->total_active_power != b->total_active_power) ||
        (a->grid_frequency != b->grid_frequency) ||
        (a->internal_temperature != b->internal_temperature) ||
        (a->total_apparent_power != b->total_apparent_power) ||
        (a->total_dc_power != b->total_dc_power) ||
        (a->work_state != b->work_state) ||
        (a->total_reactive_power != b->total_reactive_power))
    {
        return 0U;
    }

    /* Also compare all eighteen MPPT readings, ignoring structure padding. */
    for (i = 0U; i < 9U; i++)
    {
        /* A mismatched voltage or current means the SD record was not recovered exactly. */
        if ((a->mppt_v[i] != b->mppt_v[i]) ||
            (a->mppt_a[i] != b->mppt_a[i]))
        {
            return 0U;
        }
    }

    return 1U;
}

/* Run nonblocking periodic SD append/read/CRC verification from the existing SD task. */
void PromLog_TestProcess(FATFS *fs, const TCHAR *drive_path, CRC_HandleTypeDef *hcrc, volatile PromLog_BackupState_t *backup, uint64_t timestamp_ms)
{
    static uint8_t initialized = 0U;
    static uint32_t next_tick = 0U;
    static uint32_t next_init_tick = 0U;
    static uint8_t init_attempted = 0U;
    static uint8_t fatal_restart_error = 0U;
    static PromRW_SungrowMetrics_t write_metrics;
    static PromRW_SungrowMetrics_t read_metrics;
    uint32_t now;
    uint32_t sequence;
    uint64_t read_timestamp;

    /* The test cannot run without filesystem, CRC and Backup SRAM resources. */
    if ((fs == NULL) || (drive_path == NULL) || (hcrc == NULL) || (backup == NULL))
    {
        PromLog_TestState = PROM_LOG_TEST_ERROR;
        /* Mount FatFS and validate persistent log metadata. */
        PromLog_TestInitResult = PROM_LOG_ARGUMENT_ERROR;
        return;
    }

    /* Read the RTOS tick once per invocation to schedule work without blocking. */
    now = HAL_GetTick();

    /* Stop writing after an unrecoverable reset-verification failure. */
    if (fatal_restart_error != 0U)
    {
        return;
    }

    /* Run filesystem initialization once after boot. */
    if (initialized == 0U)
    {
        /* Retry a missing/unformatted SD card no faster than once per second. */
        /* Throttle card initialization retries to one attempt per second. */
        if ((init_attempted != 0U) && ((int32_t)(now - next_init_tick) < 0))
        {
            return;
        }

        /* Remember that an initialization attempt has occurred. */
        init_attempted = 1U;
        /* Record the earliest permitted time for another attempt. */
        next_init_tick = now + 1000U;
        PromLog_TestState = PROM_LOG_TEST_RUNNING;
        PromLog_TestInitResult = PromLog_Init(fs, drive_path, hcrc, backup);

        /* Expose any mount or recovery failure to the debugger. */
        if (PromLog_TestInitResult != PROM_LOG_OK)
        {
            /* SD TEST: record error and retry next second; never format. */
            PromLog_TestState = PROM_LOG_TEST_ERROR;
            return;
        }

        /* Remember that initialization succeeded. */
        initialized = 1U;
        /* Allow the first synthetic sample immediately after successful initialization. */
        next_tick = now;
        /* Expose the recovered logical write pointer for reset testing. */
        PromLog_TestRecoveredRows = backup->write_sequence;

        /* Verify that the last record still exists after resetting the MCU. */
        /* An existing file should contain the last record saved before the reset. */
        if (backup->write_sequence != 0U)
        {
            /* Calculate the most recent committed sequence number. */
            sequence = backup->write_sequence - 1U;
            /* Verify the last persisted record against its CRC before appending more data. */
            PromLog_TestReadResult = PromLog_Read(hcrc, sequence, &read_timestamp, &read_metrics);

            /* Prevent any new writes when the recovered last record is corrupt. */
            if (PromLog_TestReadResult != PROM_LOG_OK)
            {
                /* Never overwrite or advance after failed reset recovery. */
                PromLog_TestState = PROM_LOG_TEST_ERROR;
                fatal_restart_error = 1U;
                return;
            }

            /* Expose successful restart verification in the debugger. */
            PromLog_TestRestartVerified = 1U;
            PromLog_TestLastSequence = sequence;
            PromLog_TestLastTimestampMs = read_timestamp;
        }
    }

    /* Sample the RTC only when it holds a plausible UTC Unix timestamp. */
    /* Reject timestamps that are clearly uninitialized or from a wrong RTC epoch. */
    if (timestamp_ms < 1704067200000ULL)
    {
        return;
    }

    /* Skip this iteration until the 10-second sampling interval expires. */
    if ((int32_t)(now - next_tick) < 0)
    {
        return;
    }

    /* Set the next nonblocking sample deadline in milliseconds. */
    next_tick = now + PROM_LOG_TEST_INTERVAL_MS;
    PromLog_TestState = PROM_LOG_TEST_RUNNING;
    /* Clear the previous verification flag before recording a new sample. */
    PromLog_TestValuesMatch = 0U;

    /* Use the current persistent next-write sequence to vary the test data. */
    sequence = backup->write_sequence;
    /* Populate a complete 27-metric synthetic snapshot. */
    PromLog_TestFillMetrics(&write_metrics, sequence);

    /* Append and sync a single timestamped snapshot to the SD card. */
    PromLog_TestWriteResult = PromLog_Append(hcrc, backup, timestamp_ms, &write_metrics, &sequence);

    /* Keep the pending record intact and report a failed SD write. */
    if (PromLog_TestWriteResult != PROM_LOG_OK)
    {
        PromLog_TestState = PROM_LOG_TEST_ERROR;
        return;
    }

    /* Increment the successful-write diagnostic counter. */
    PromLog_TestWrittenCount++;
    PromLog_TestLastSequence = sequence;
    PromLog_TestLastTimestampMs = timestamp_ms;

    /* Reset readback outputs to detect missing parser assignments. */
    read_timestamp = 0ULL;
    /* Clear the destination metric structure before reading back. */
    memset(&read_metrics, 0, sizeof(read_metrics));

    /* Load the same saved sequence and verify CRC plus CSV parsing. */
    PromLog_TestReadResult = PromLog_Read(hcrc, sequence, &read_timestamp, &read_metrics);

    /* Record the failed read and do not claim a verified write. */
    if (PromLog_TestReadResult != PROM_LOG_OK)
    {
        PromLog_TestState = PROM_LOG_TEST_ERROR;
        return;
    }

    /* Require both timestamp equality and exact equality for all 27 metric doubles. */
    PromLog_TestValuesMatch = ((read_timestamp == timestamp_ms) &&
                               (PromLog_TestMetricsMatch(&write_metrics, &read_metrics) != 0U)) ? 1U : 0U;

    /* Flag any content mismatch even when the record CRC is valid. */
    if (PromLog_TestValuesMatch == 0U)
    {
        PromLog_TestState = PROM_LOG_TEST_ERROR;
        PromLog_TestReadResult = PROM_LOG_PARSE_ERROR;
        return;
    }

    /* Count the snapshot only after the complete write/read verification succeeds. */
    PromLog_TestVerifiedCount++;
    /* Expose success to STM32CubeIDE Expressions. */
    PromLog_TestState = PROM_LOG_TEST_WRITE_VERIFIED;

    /* ORIGINAL OFFLINE-RETRANSMISSION FLOW -- intentionally not used yet:
     *   PromLog_ReadPendingChunk(...);
     *   PromRW_SendSungrowHistory(...);
     *   PromLog_MarkSentCount(...) ONLY AFTER HTTP 2xx.
     * Keep all 27-metric records pending during this storage-only test.
     */
}

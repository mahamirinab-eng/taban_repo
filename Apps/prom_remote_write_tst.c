/*
 * prom_remote_write.c
 *
 * Prometheus Remote Write sender for STM32 + LwIP raw TCP API.
 * Supports individual metric requests, one current 27-metric batch, and chunked history requests.
 *
 * Endpoint:
 *   http://77.74.202.230:9090/api/v1/write
 *
 * Fixes:
 * - protobuf Sample value is encoded as double.
 * - HTTP status is parsed before the request is considered complete.
 * - 2xx = success, 4xx except 429 = drop, 429/5xx = retry.
 * - tcp_poll watchdog prevents PromRW_Busy from remaining set forever.
 * - tcp_write is fed incrementally according to tcp_sndbuf().
 * - tcp_sent continues queueing data after ACKs free TCP send-buffer space.
 */

/* TEST ADAPTATION: Original header include retained but disabled because this test builds with a separate _tst.h. */
#if 0
#include "prom_remote_write.h"
#endif
#include "prom_remote_write_tst.h"

#include "main.h"
#include "usb_device.h"
#include "usbd_cdc_if.h"
#include "usbd_cdc.h"
#include "lwip/ip_addr.h"
#include "lwip/tcp.h"
/* TEST ADAPTATION: tcpip_callback executes the existing raw TCP sender in the lwIP TCP/IP thread. */
#include "lwip/tcpip.h"
#include "lwip.h"
#include "lan8742.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>


#define PROM_RW_SERVER_IP_A              77U
#define PROM_RW_SERVER_IP_B              74U
#define PROM_RW_SERVER_IP_C              202U
#define PROM_RW_SERVER_IP_D              230U

#define PROM_RW_SERVER_PORT              9090U

#define PROM_RW_HTTP_PATH                "/api/v1/write"
#define PROM_RW_HOST_HEADER              "77.74.202.230:9090"

/*
 * Base64 for:
 *   admin:JKLvnir-vre.v4
 */
#define PROM_RW_BASIC_AUTH               "YWRtaW46SktMdm5pci12cmUudjQ="

#define PROM_RW_MAX_METRIC_NAME_LENGTH   63U
#define PROM_RW_MAX_DEVICE_NAME_LENGTH   63U
#define PROM_RW_MAX_LABEL_NAME_LENGTH    31U
#define PROM_RW_MAX_LABEL_VALUE_LENGTH   31U

#define PROM_RW_PROTO_BUFFER_SIZE        4096U
/* TEST ADAPTATION: The original 256 KiB buffer does not fit alongside the H723 application RAM; one 27-metric test batch uses a reduced buffer. Original directive retained below. */
#if 0
#define PROM_RW_BODY_BUFFER_SIZE         (256U * 1024U)
#endif
#define PROM_RW_BODY_BUFFER_SIZE         (4U * 1024U)
#define PROM_RW_SNAPPY_PREFIX_RESERVE    8U
/* TEST ADAPTATION: The original 128 KiB compression workspace is for history; 4 KiB is sufficient for a small 27-metric batch. Original directive retained below. */
#if 0
#define PROM_RW_SNAPPY_WORK_SIZE         (128U * 1024U)
#endif
#define PROM_RW_SNAPPY_WORK_SIZE         (4U * 1024U)
/* TEST ADAPTATION: A smaller Snappy hash table uses 1 KiB rather than 16 KiB for the 27-metric batch test. Original directive retained below. */
#if 0
#define PROM_RW_SNAPPY_HASH_BITS         12U
#endif
#define PROM_RW_SNAPPY_HASH_BITS         8U
#define PROM_RW_SNAPPY_HASH_SIZE         (1U << PROM_RW_SNAPPY_HASH_BITS)
#define PROM_RW_HTTP_HEADER_SIZE         384U
#define PROM_RW_RESPONSE_LINE_SIZE       96U
#define PROM_RW_DEBUG_TEXT_SIZE           256U
#define PROM_RW_DEBUG_DUMP_MAX_BYTES      256U
#define PROM_RW_DEBUG_USB_TIMEOUT_MS       10U

/*
 * LwIP tcp_poll interval is expressed in TCP coarse-timer ticks.
 * The coarse timer normally runs every 500 ms.
 * Interval 2 therefore gives about one poll per second.
 */
#define PROM_RW_TCP_POLL_INTERVAL        2U
#define PROM_RW_TIMEOUT_MS               5000U
#define PROM_RW_HISTORY_TIMEOUT_MS       30000U


static uint8_t PromRW_Proto[PROM_RW_PROTO_BUFFER_SIZE];

static uint8_t PromRW_Body[PROM_RW_BODY_BUFFER_SIZE];
static size_t PromRW_BodyStart = 0U;
static size_t PromRW_BodyLength = 0U;

/*
 * Real Snappy compression workspace.
 * History protobuf is still built in PromRW_Body; compression is produced in
 * this separate buffer first so source and destination never overlap.
 * If a payload does not compress enough to fit here, the code safely falls
 * back to the old literal-only Snappy representation.
 */
static uint8_t PromRW_SnappyWork[PROM_RW_SNAPPY_WORK_SIZE];
static uint32_t PromRW_SnappyHash[PROM_RW_SNAPPY_HASH_SIZE];

static char PromRW_Header[PROM_RW_HTTP_HEADER_SIZE];
static size_t PromRW_HeaderLength = 0U;

static size_t PromRW_HeaderOffset = 0U;
static size_t PromRW_BodyOffset = 0U;

static uint32_t PromRW_RequestStartTick = 0U;
static uint32_t PromRW_ActiveTimeoutMs = PROM_RW_TIMEOUT_MS;
static volatile uint8_t PromRW_Busy = 0U;
static volatile uint8_t PromRW_TcpConnected = 0U;

static char PromRW_ResponseLine[PROM_RW_RESPONSE_LINE_SIZE];
static uint16_t PromRW_ResponseLineLength = 0U;
static uint8_t PromRW_ResponseHeadersComplete = 0U;
static uint8_t PromRW_HeaderEndState = 0U;
static uint8_t PromRW_ResponseMalformed = 0U;


volatile err_t PromRW_LastConnectResult = ERR_OK;
volatile err_t PromRW_LastWriteResult = ERR_OK;
volatile err_t PromRW_LastTcpError = ERR_OK;
volatile uint8_t PromRW_ResponseReceived = 0U;
volatile uint8_t PromRW_ResponseComplete = 0U;
volatile uint16_t PromRW_LastHttpStatus = 0U;
volatile char PromRW_ResponseBody[PROM_RW_RESPONSE_BODY_SIZE];
volatile uint16_t PromRW_ResponseBodyLength = 0U;
volatile PromRW_Result_t PromRW_Result = PROM_RW_RESULT_IDLE;
volatile PromRW_FailureCause_t PromRW_LastFailureCause = PROM_RW_CAUSE_NONE;
volatile PromRW_Action_t PromRW_LastAction = PROM_RW_ACTION_NONE;

/* TEST ADAPTATION: Original firmware uses the USB-FS debug handle. Our H723 target has a different USB instance.
 * Preserve the original declaration but disable the dependency for the network-only test.
 */
#if 0
extern USBD_HandleTypeDef hUsbDeviceFS;
#endif
extern lan8742_Object_t LAN8742;
extern struct netif gnetif;



/*
 * Runtime debug control:
 *   0 = off
 *   1 = states/status/errors
 *   2 = level 1 + bounded buffer hex dumps
 */
/* TEST ADAPTATION: Disable blocking CDC diagnostics in the TCP/IP thread for this first packet test.
 * Original verbose setting is preserved verbatim below.
 */
#if 0
volatile uint8_t PromRW_DebugLevel = PROM_RW_DEBUG_LEVEL2;
#endif
volatile uint8_t PromRW_DebugLevel = PROM_RW_DEBUG_OFF;
volatile uint32_t PromRW_DebugDroppedBytes = 0U;

static uint8_t PromRW_DebugHttpStatusPrinted = 0U;
static uint8_t PromRW_DebugTxQueuedPrinted = 0U;


/*
 * Send debug text directly from the Remote Write code path.
 * There is intentionally no separate debug-processing routine.
 *
 * Debug mode is allowed to wait briefly for the CDC endpoint because it is
 * diagnostic-only. If USB is not configured or remains busy, the message is
 * dropped rather than blocking the network code indefinitely.
 */
/* TEST ADAPTATION: Original USB-FS CDC transmitter is retained verbatim but disabled.
 * On the H723 USB-HS device build, hUsbDeviceFS/CDC_Transmit_FS may not exist;
 * debug output must not block the lwIP core thread during the first transmit.
 */
#if 0
static void PromRW_DebugTransmit(const uint8_t *data, size_t length)
{
    USBD_CDC_HandleTypeDef *hcdc;
    uint32_t start_tick;
    size_t offset = 0U;
    size_t chunk;

    if ((data == NULL) || (length == 0U))
    {
        return;
    }

    if ((hUsbDeviceFS.dev_state != USBD_STATE_CONFIGURED) ||
        (hUsbDeviceFS.pClassData == NULL))
    {
        PromRW_DebugDroppedBytes += (uint32_t)length;
        return;
    }

    hcdc = (USBD_CDC_HandleTypeDef *)hUsbDeviceFS.pClassData;

    while (offset < length)
    {
        start_tick = HAL_GetTick();

        while (hcdc->TxState != 0U)
        {
            if ((HAL_GetTick() - start_tick) >= PROM_RW_DEBUG_USB_TIMEOUT_MS)
            {
                PromRW_DebugDroppedBytes += (uint32_t)(length - offset);
                return;
            }
        }

        chunk = length - offset;
        if (chunk > 64U)
        {
            chunk = 64U;
        }

        if (CDC_Transmit_FS((uint8_t *)&data[offset], (uint16_t)chunk) != USBD_OK)
        {
            PromRW_DebugDroppedBytes += (uint32_t)(length - offset);
            return;
        }

        offset += chunk;
    }
}


#endif /* TEST ADAPTATION: preserved original USB-FS debug transmitter */

/* TEST ADAPTATION: nonblocking replacement for the disabled USB-FS transmitter. */
static void PromRW_DebugTransmit(const uint8_t *data, size_t length)
{
    (void)data;
    (void)length;
}

void PromRW_DebugPrintf(uint8_t level, const char *format, ...)
{
    char text[PROM_RW_DEBUG_TEXT_SIZE];
    int length;
    va_list args;

    if ((PromRW_DebugLevel < level) || (format == NULL))
    {
        return;
    }

    va_start(args, format);
    length = vsnprintf(text, sizeof(text), format, args);
    va_end(args);

    if (length <= 0)
    {
        return;
    }

    if ((size_t)length >= sizeof(text))
    {
        length = (int)(sizeof(text) - 1U);
    }

    PromRW_DebugTransmit((const uint8_t *)text, (size_t)length);
}


/* Verify the physical LAN8742 link before reporting an active TCP connection. */
static uint8_t PromRW_LinkReady(const char *stage)
{
    int32_t phy_state;
    uint8_t link_up;
    uint8_t netif_up;

    phy_state = LAN8742_GetLinkState(&LAN8742);
    link_up = (uint8_t)netif_is_link_up(&gnetif);
    netif_up = (uint8_t)netif_is_up(&gnetif);

    if ((phy_state > LAN8742_STATUS_LINK_DOWN) &&
        (link_up != 0U) &&
        (netif_up != 0U))
    {
        return 1U;
    }

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] LINK_DOWN stage=%s phy=%ld link=%u up=%u "
                       "MACCR=%08lX DMACTCR=%08lX DMACRCR=%08lX DMACSR=%08lX DMADSR=%08lX\r\n",
                       stage,
                       (long)phy_state,
                       (unsigned int)link_up,
                       (unsigned int)netif_up,
                       (unsigned long)ETH->MACCR,
                       (unsigned long)ETH->DMACTCR,
                       (unsigned long)ETH->DMACRCR,
                       (unsigned long)ETH->DMACSR,
                       (unsigned long)ETH->DMADSR);

    return 0U;
}


static void PromRW_DebugDump(const char *name, const uint8_t *data, size_t length)
{
    static const char hex[] = "0123456789ABCDEF";
    char line[96];
    size_t show;
    size_t offset;
    size_t n;
    size_t i;
    size_t pos;

    if ((PromRW_DebugLevel < PROM_RW_DEBUG_LEVEL2) ||
        (name == NULL) || (data == NULL))
    {
        return;
    }

    show = length;
    if (show > PROM_RW_DEBUG_DUMP_MAX_BYTES)
    {
        show = PROM_RW_DEBUG_DUMP_MAX_BYTES;
    }

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL2,
                       "[PRW][L2] %s len=%lu dump=%lu\r\n",
                       name,
                       (unsigned long)length,
                       (unsigned long)show);

    for (offset = 0U; offset < show; offset += 16U)
    {
        n = show - offset;
        if (n > 16U)
        {
            n = 16U;
        }

        pos = 0U;
        pos += (size_t)snprintf(&line[pos], sizeof(line) - pos,
                                "[PRW][L2] %04lX: ",
                                (unsigned long)offset);

        for (i = 0U; (i < n) && ((pos + 3U) < sizeof(line)); i++)
        {
            line[pos++] = hex[(data[offset + i] >> 4) & 0x0FU];
            line[pos++] = hex[data[offset + i] & 0x0FU];
            line[pos++] = ' ';
        }

        if ((pos + 2U) < sizeof(line))
        {
            line[pos++] = '\r';
            line[pos++] = '\n';
        }

        PromRW_DebugTransmit((const uint8_t *)line, pos);
    }

    if (show < length)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL2,
                           "[PRW][L2] ... %lu bytes not shown\r\n",
                           (unsigned long)(length - show));
    }
}


static size_t PB_PutVarint(uint8_t *dst, uint64_t value)
{
    size_t pos = 0U;

    while (value >= 0x80U)
    {
        dst[pos++] = (uint8_t)((value & 0x7FU) | 0x80U);
        value >>= 7U;
    }

    dst[pos++] = (uint8_t)value;

    return pos;
}


/* TEST ADAPTATION: Original varint/size helpers are used only by the disabled history builders.
 * Preserve their implementations below without compiling unused code.
 */
#if 0
static size_t PB_VarintSize(uint64_t value)
{
    size_t size = 1U;

    while (value >= 0x80U)
    {
        size++;
        value >>= 7U;
    }

    return size;
}


static size_t PB_MessageEncodedSize(uint32_t field_number, size_t message_length)
{
    uint64_t key;

    key = ((uint64_t)field_number << 3U) | 2U;

    return PB_VarintSize(key) + PB_VarintSize((uint64_t)message_length) + message_length;
}


#endif /* TEST ADAPTATION: original history-only sizing helpers preserved above */

static size_t PB_PutKey(uint8_t *dst, uint32_t field_number, uint8_t wire_type)
{
    uint64_t key;

    key = ((uint64_t)field_number << 3U) | wire_type;

    return PB_PutVarint(dst, key);
}


static size_t PB_PutString(uint8_t *dst, uint32_t field_number, const char *text)
{
    size_t pos = 0U;
    size_t length;

    length = strlen(text);

    pos += PB_PutKey(&dst[pos], field_number, 2U);
    pos += PB_PutVarint(&dst[pos], (uint64_t)length);

    memcpy(&dst[pos], text, length);
    pos += length;

    return pos;
}


static size_t PB_PutMessage(uint8_t *dst, uint32_t field_number, const uint8_t *message, size_t message_length)
{
    size_t pos = 0U;

    pos += PB_PutKey(&dst[pos], field_number, 2U);
    pos += PB_PutVarint(&dst[pos], (uint64_t)message_length);

    memcpy(&dst[pos], message, message_length);
    pos += message_length;

    return pos;
}


static size_t PB_BuildLabel(uint8_t *dst, const char *name, const char *value)
{
    size_t pos = 0U;

    pos += PB_PutString(&dst[pos], 1U, name);
    pos += PB_PutString(&dst[pos], 2U, value);

    return pos;
}


static size_t PB_BuildSample(uint8_t *dst, double value, uint64_t timestamp_ms)
{
    size_t pos = 0U;
    uint64_t bits;
    uint32_t i;

    /*
     * Prometheus Remote Write:
     *
     * message Sample
     * {
     *     double value = 1;
     *     int64 timestamp = 2;
     * }
     *
     * protobuf double uses wire type 1 and is serialized as
     * 64-bit little-endian IEEE-754 data.
     */
    memcpy(&bits, &value, sizeof(bits));

    pos += PB_PutKey(&dst[pos], 1U, 1U);

    for (i = 0U; i < 8U; i++)
    {
        dst[pos++] = (uint8_t)((bits >> (8U * i)) & 0xFFU);
    }

    /*
     * The timestamp is Unix epoch time in milliseconds.
     */
    pos += PB_PutKey(&dst[pos], 2U, 0U);
    pos += PB_PutVarint(&dst[pos], timestamp_ms);

    return pos;
}


static size_t PromRW_BuildProtobuf(uint8_t *dst, const char *metric_name, const char *device_name, const char *label_name, const char *label_value, double value, uint64_t timestamp_ms)
{
    uint8_t label_metric[144];
    uint8_t label_device[144];
    uint8_t label_extra[96];
    uint8_t sample[32];
    uint8_t timeseries[384];

    size_t label_metric_length;
    size_t label_device_length;
    size_t label_extra_length = 0U;
    size_t sample_length;
    size_t timeseries_length = 0U;
    size_t request_length = 0U;

    label_metric_length = PB_BuildLabel(label_metric, "__name__", metric_name);
    label_device_length = PB_BuildLabel(label_device, "device", device_name);

    if (label_name != NULL)
    {
        label_extra_length = PB_BuildLabel(label_extra, label_name, label_value);
    }

    sample_length = PB_BuildSample(sample, value, timestamp_ms);

    timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 1U, label_metric, label_metric_length);
    timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 1U, label_device, label_device_length);

    if (label_name != NULL)
    {
        timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 1U, label_extra, label_extra_length);
    }

    timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 2U, sample, sample_length);
    request_length += PB_PutMessage(&dst[request_length], 1U, timeseries, timeseries_length);

    return request_length;
}


/*
 * Appends one complete TimeSeries to an already-started WriteRequest buffer.
 * This is the protobuf equivalent of appending formatted text to an array.
 */
/* TEST ADAPTATION: Preserve the complete 27-metric and history builders below, disabled only for one-metric testing in the prior revision.
 * History code still needs the original larger buffers; keep its large-data paths disabled.
 */
/* STAGE 3: Re-enable only the original 27-metric protobuf encoder.
 * Previous one-metric test directive preserved for reference: #if 0
 */
#if 1
static size_t PromRW_AppendTimeSeries(uint8_t *dst, size_t dst_size, const char *metric_name, const char *device_name, const char *label_name, const char *label_value, double value, uint64_t timestamp_ms)
{
    uint8_t label_metric[144];
    uint8_t label_device[144];
    uint8_t label_extra[96];
    uint8_t sample[32];
    uint8_t timeseries[384];
    uint8_t wrapped[448];

    size_t label_metric_length;
    size_t label_device_length;
    size_t label_extra_length = 0U;
    size_t sample_length;
    size_t timeseries_length = 0U;
    size_t wrapped_length;

    /* Build the mandatory metric-name and device labels. */
    label_metric_length = PB_BuildLabel(label_metric, "__name__", metric_name);
    label_device_length = PB_BuildLabel(label_device, "device", device_name);

    /* MPPT metrics use one additional input label. */
    if (label_name != NULL)
    {
        label_extra_length = PB_BuildLabel(label_extra, label_name, label_value);
    }

    /* Build this metric sample with the shared row timestamp. */
    sample_length = PB_BuildSample(sample, value, timestamp_ms);

    /* Assemble one TimeSeries message. */
    timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 1U, label_metric, label_metric_length);
    timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 1U, label_device, label_device_length);

    if (label_name != NULL)
    {
        timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 1U, label_extra, label_extra_length);
    }

    timeseries_length += PB_PutMessage(&timeseries[timeseries_length], 2U, sample, sample_length);

    /* Wrap the TimeSeries as another field 1 entry in WriteRequest. */
    wrapped_length = PB_PutMessage(wrapped, 1U, timeseries, timeseries_length);

    if (wrapped_length > dst_size)
    {
        return 0U;
    }

    memcpy(dst, wrapped, wrapped_length);

    return wrapped_length;
}


/*
 * Builds one WriteRequest containing all 27 Sungrow time series.
 * Every series uses the same timestamp from the corresponding SD row.
 */
static size_t PromRW_BuildSungrowProtobuf(uint8_t *dst, size_t dst_size, const char *device_name, const PromRW_SungrowMetrics_t *metrics, uint64_t timestamp_ms)
{
    size_t request_length = 0U;
    size_t length;
    uint8_t i;
    char input_text[2];

#define PROM_RW_APPEND(metric_name_, label_name_, label_value_, value_)                                      \
    do                                                                                                        \
    {                                                                                                         \
        length = PromRW_AppendTimeSeries(&dst[request_length], dst_size - request_length, metric_name_,       \
                                         device_name, label_name_, label_value_, value_, timestamp_ms);        \
                                                                                                              \
        if (length == 0U)                                                                                     \
        {                                                                                                     \
            return 0U;                                                                                        \
        }                                                                                                     \
                                                                                                              \
        request_length += length;                                                                             \
    }                                                                                                         \
    while (0)

    /* Append the scalar metrics in the same logical order used by the logger. */
    PROM_RW_APPEND("total_power_yield", NULL, NULL, metrics->total_power_yield);
    PROM_RW_APPEND("daily_power_yield", NULL, NULL, metrics->daily_power_yield);
    PROM_RW_APPEND("total_active_power", NULL, NULL, metrics->total_active_power);
    PROM_RW_APPEND("grid_frequency", NULL, NULL, metrics->grid_frequency);
    PROM_RW_APPEND("internal_temperature", NULL, NULL, metrics->internal_temperature);
    PROM_RW_APPEND("total_apparent_power", NULL, NULL, metrics->total_apparent_power);
    PROM_RW_APPEND("total_dc_power", NULL, NULL, metrics->total_dc_power);
    PROM_RW_APPEND("work_state", NULL, NULL, metrics->work_state);

    /* Append MPPT voltage/current pairs with input="1" through input="9". */
    for (i = 0U; i < 9U; i++)
    {
        input_text[0] = (char)('1' + i);
        input_text[1] = '\0';

        PROM_RW_APPEND("mppt_v", "input", input_text, metrics->mppt_v[i]);
        PROM_RW_APPEND("mppt_a", "input", input_text, metrics->mppt_a[i]);
    }

    /* Append the final scalar metric. */
    PROM_RW_APPEND("total_reactive_power", NULL, NULL, metrics->total_reactive_power);

#undef PROM_RW_APPEND

    return request_length;
}


#endif /* STAGE 3: End of enabled 27-metric live protobuf builders. */

/* STAGE 3: History-only builders must remain disabled: 4 KiB test buffers
 * cannot support 480 timestamp rows. Original history code is preserved.
 */
#if 0
/*
 * Returns one metric value by the same fixed index order used by the logger.
 */
static double PromRW_GetMetricValue(const PromRW_SungrowMetrics_t *metrics, uint8_t metric_index)
{
    if (metric_index == 0U)
    {
        return metrics->total_power_yield;
    }

    if (metric_index == 1U)
    {
        return metrics->daily_power_yield;
    }

    if (metric_index == 2U)
    {
        return metrics->total_active_power;
    }

    if (metric_index == 3U)
    {
        return metrics->grid_frequency;
    }

    if (metric_index == 4U)
    {
        return metrics->internal_temperature;
    }

    if (metric_index == 5U)
    {
        return metrics->total_apparent_power;
    }

    if (metric_index == 6U)
    {
        return metrics->total_dc_power;
    }

    if (metric_index == 7U)
    {
        return metrics->work_state;
    }

    if ((metric_index >= 8U) && (metric_index <= 25U))
    {
        uint8_t mppt_index;

        mppt_index = (uint8_t)((metric_index - 8U) / 2U);

        if ((metric_index & 1U) == 0U)
        {
            return metrics->mppt_v[mppt_index];
        }

        return metrics->mppt_a[mppt_index];
    }

    return metrics->total_reactive_power;
}


/*
 * Appends one TimeSeries containing many chronological samples.
 * Labels are encoded once, then all row samples are appended to that series.
 */
static size_t PromRW_AppendHistoryTimeSeries(uint8_t *dst, size_t dst_size, const char *metric_name, const char *device_name, const char *label_name, const char *label_value, const PromRW_SungrowSample_t *rows, uint32_t row_count, uint8_t metric_index)
{
    uint8_t label_metric[144];
    uint8_t label_device[144];
    uint8_t label_extra[96];
    uint8_t sample[32];

    size_t label_metric_length;
    size_t label_device_length;
    size_t label_extra_length = 0U;
    size_t sample_length;
    size_t timeseries_length = 0U;
    size_t encoded_length;
    size_t pos = 0U;
    uint32_t i;

    label_metric_length = PB_BuildLabel(label_metric, "__name__", metric_name);
    label_device_length = PB_BuildLabel(label_device, "device", device_name);

    if (label_name != NULL)
    {
        label_extra_length = PB_BuildLabel(label_extra, label_name, label_value);
    }

    /* Calculate the TimeSeries length before writing its length-delimited wrapper. */
    timeseries_length += PB_MessageEncodedSize(1U, label_metric_length);
    timeseries_length += PB_MessageEncodedSize(1U, label_device_length);

    if (label_name != NULL)
    {
        timeseries_length += PB_MessageEncodedSize(1U, label_extra_length);
    }

    for (i = 0U; i < row_count; i++)
    {
        sample_length = 10U + PB_VarintSize(rows[i].timestamp_ms);
        timeseries_length += PB_MessageEncodedSize(2U, sample_length);
    }

    encoded_length = PB_MessageEncodedSize(1U, timeseries_length);

    if (encoded_length > dst_size)
    {
        return 0U;
    }

    /* WriteRequest.timeseries field wrapper. */
    pos += PB_PutKey(&dst[pos], 1U, 2U);
    pos += PB_PutVarint(&dst[pos], (uint64_t)timeseries_length);

    /* TimeSeries labels are written only once for the complete history chunk. */
    pos += PB_PutMessage(&dst[pos], 1U, label_metric, label_metric_length);
    pos += PB_PutMessage(&dst[pos], 1U, label_device, label_device_length);

    if (label_name != NULL)
    {
        pos += PB_PutMessage(&dst[pos], 1U, label_extra, label_extra_length);
    }

    /* Append all samples in ascending SD sequence/timestamp order. */
    for (i = 0U; i < row_count; i++)
    {
        sample_length = PB_BuildSample(sample, PromRW_GetMetricValue(&rows[i].metrics, metric_index), rows[i].timestamp_ms);
        pos += PB_PutMessage(&dst[pos], 2U, sample, sample_length);
    }

    return pos;
}


/*
 * Builds one WriteRequest for up to PROM_RW_HISTORY_MAX_ROWS stored timestamps.
 * The request contains 27 TimeSeries, each with row_count samples.
 */
static size_t PromRW_BuildSungrowHistoryProtobuf(uint8_t *dst, size_t dst_size, const char *device_name, const PromRW_SungrowSample_t *rows, uint32_t row_count)
{
    size_t request_length = 0U;
    size_t length;
    uint8_t i;
    char input_text[2];

#define PROM_RW_APPEND_HISTORY(metric_name_, label_name_, label_value_, metric_index_)                         \
    do                                                                                                          \
    {                                                                                                           \
        length = PromRW_AppendHistoryTimeSeries(&dst[request_length], dst_size - request_length, metric_name_,  \
                                                device_name, label_name_, label_value_, rows, row_count,         \
                                                metric_index_);                                                  \
                                                                                                                \
        if (length == 0U)                                                                                       \
        {                                                                                                       \
            return 0U;                                                                                          \
        }                                                                                                       \
                                                                                                                \
        request_length += length;                                                                               \
    }                                                                                                           \
    while (0)

    PROM_RW_APPEND_HISTORY("total_power_yield", NULL, NULL, 0U);
    PROM_RW_APPEND_HISTORY("daily_power_yield", NULL, NULL, 1U);
    PROM_RW_APPEND_HISTORY("total_active_power", NULL, NULL, 2U);
    PROM_RW_APPEND_HISTORY("grid_frequency", NULL, NULL, 3U);
    PROM_RW_APPEND_HISTORY("internal_temperature", NULL, NULL, 4U);
    PROM_RW_APPEND_HISTORY("total_apparent_power", NULL, NULL, 5U);
    PROM_RW_APPEND_HISTORY("total_dc_power", NULL, NULL, 6U);
    PROM_RW_APPEND_HISTORY("work_state", NULL, NULL, 7U);

    for (i = 0U; i < 9U; i++)
    {
        input_text[0] = (char)('1' + i);
        input_text[1] = '\0';

        PROM_RW_APPEND_HISTORY("mppt_v", "input", input_text, (uint8_t)(8U + (2U * i)));
        PROM_RW_APPEND_HISTORY("mppt_a", "input", input_text, (uint8_t)(9U + (2U * i)));
    }

    PROM_RW_APPEND_HISTORY("total_reactive_power", NULL, NULL, 26U);

#undef PROM_RW_APPEND_HISTORY

    return request_length;
}


/*
 * Builds only the Snappy block-literal prefix.
 * This remains as the safe fallback for history if real compression does not
 * fit in the Snappy workspace or does not make the request smaller.
 */
#endif /* TEST ADAPTATION: original 27-metric and history builders preserved above */

static size_t Snappy_BuildLiteralPrefix(size_t src_length, uint8_t *dst)
{
    size_t pos = 0U;
    size_t length_minus_one;
    size_t temp;
    uint8_t length_bytes;
    uint8_t i;

    if (src_length == 0U)
    {
        return 0U;
    }

    pos += PB_PutVarint(&dst[pos], (uint64_t)src_length);

    length_minus_one = src_length - 1U;

    if (src_length <= 60U)
    {
        dst[pos++] = (uint8_t)(length_minus_one << 2U);
    }
    else
    {
        temp = length_minus_one;
        length_bytes = 0U;

        do
        {
            length_bytes++;
            temp >>= 8U;
        }
        while (temp != 0U);

        if (length_bytes > 4U)
        {
            return 0U;
        }

        dst[pos++] = (uint8_t)((59U + length_bytes) << 2U);

        for (i = 0U; i < length_bytes; i++)
        {
            dst[pos++] = (uint8_t)((length_minus_one >> (8U * i)) & 0xFFU);
        }
    }

    return pos;
}


static size_t Snappy_EncodeLiteral(const uint8_t *src, size_t src_length, uint8_t *dst)
{
    size_t prefix_length;

    prefix_length = Snappy_BuildLiteralPrefix(src_length, dst);

    if (prefix_length == 0U)
    {
        return 0U;
    }

    memcpy(&dst[prefix_length], src, src_length);

    return prefix_length + src_length;
}


static uint32_t Snappy_Load32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8U) |
           ((uint32_t)p[2] << 16U) |
           ((uint32_t)p[3] << 24U);
}


static uint32_t Snappy_Hash32(uint32_t value)
{
    return (value * 0x1E35A7BDU) >> (32U - PROM_RW_SNAPPY_HASH_BITS);
}


static size_t Snappy_PutVarintBounded(uint8_t *dst, size_t cap, uint64_t value)
{
    size_t pos = 0U;

    do
    {
        uint8_t byte;

        if (pos >= cap)
        {
            return 0U;
        }

        byte = (uint8_t)(value & 0x7FU);
        value >>= 7U;

        if (value != 0U)
        {
            byte |= 0x80U;
        }

        dst[pos++] = byte;
    }
    while (value != 0U);

    return pos;
}


static size_t Snappy_EmitLiteral(uint8_t *dst,
                                 size_t cap,
                                 size_t pos,
                                 const uint8_t *src,
                                 size_t length)
{
    size_t length_minus_one;
    size_t temp;
    uint8_t length_bytes;
    uint8_t i;

    if (length == 0U)
    {
        return pos;
    }

    length_minus_one = length - 1U;

    if (length <= 60U)
    {
        if ((cap - pos) < (1U + length))
        {
            return SIZE_MAX;
        }

        dst[pos++] = (uint8_t)(length_minus_one << 2U);
    }
    else
    {
        temp = length_minus_one;
        length_bytes = 0U;

        do
        {
            length_bytes++;
            temp >>= 8U;
        }
        while (temp != 0U);

        if ((length_bytes > 4U) || ((cap - pos) < (size_t)(1U + length_bytes + length)))
        {
            return SIZE_MAX;
        }

        dst[pos++] = (uint8_t)((59U + length_bytes) << 2U);

        for (i = 0U; i < length_bytes; i++)
        {
            dst[pos++] = (uint8_t)((length_minus_one >> (8U * i)) & 0xFFU);
        }
    }

    memcpy(&dst[pos], src, length);

    return pos + length;
}


static size_t Snappy_EmitCopy2(uint8_t *dst,
                               size_t cap,
                               size_t pos,
                               size_t offset,
                               size_t length)
{
    size_t chunk;

    if ((offset == 0U) || (offset > 65535U))
    {
        return SIZE_MAX;
    }

    while (length > 0U)
    {
        chunk = (length > 64U) ? 64U : length;

        if ((cap - pos) < 3U)
        {
            return SIZE_MAX;
        }

        dst[pos++] = (uint8_t)(((chunk - 1U) << 2U) | 2U);
        dst[pos++] = (uint8_t)(offset & 0xFFU);
        dst[pos++] = (uint8_t)((offset >> 8U) & 0xFFU);

        length -= chunk;
    }

    return pos;
}


/*
 * Real Snappy block compression.
 *
 * Unlike the teammate version, the input is not limited to 64 KiB. The hash
 * table stores 32-bit positions, but matches farther than 65535 bytes back are
 * simply ignored so COPY_2 remains sufficient and the format stays simple.
 */
static size_t Snappy_Compress(const uint8_t *src,
                              size_t src_length,
                              uint8_t *dst,
                              size_t dst_capacity)
{
    size_t pos;
    size_t literal_start = 0U;
    size_t input_pos = 0U;
    size_t candidate;
    size_t match_length;
    size_t offset;
    uint32_t hash;
    uint32_t previous;
    size_t i;

    if ((src == NULL) || (dst == NULL) || (src_length == 0U) || (dst_capacity == 0U))
    {
        return 0U;
    }

    pos = Snappy_PutVarintBounded(dst, dst_capacity, (uint64_t)src_length);

    if (pos == 0U)
    {
        return 0U;
    }

    for (i = 0U; i < PROM_RW_SNAPPY_HASH_SIZE; i++)
    {
        PromRW_SnappyHash[i] = UINT32_MAX;
    }

    while ((input_pos + 4U) <= src_length)
    {
        hash = Snappy_Hash32(Snappy_Load32(&src[input_pos]));
        previous = PromRW_SnappyHash[hash];
        PromRW_SnappyHash[hash] = (uint32_t)input_pos;

        if (previous == UINT32_MAX)
        {
            input_pos++;
            continue;
        }

        candidate = (size_t)previous;

        if (candidate >= input_pos)
        {
            input_pos++;
            continue;
        }

        offset = input_pos - candidate;

        if ((offset == 0U) || (offset > 65535U) ||
            (Snappy_Load32(&src[candidate]) != Snappy_Load32(&src[input_pos])))
        {
            input_pos++;
            continue;
        }

        match_length = 4U;

        while (((input_pos + match_length) < src_length) &&
               (src[candidate + match_length] == src[input_pos + match_length]))
        {
            match_length++;
        }

        if (input_pos > literal_start)
        {
            pos = Snappy_EmitLiteral(dst,
                                     dst_capacity,
                                     pos,
                                     &src[literal_start],
                                     input_pos - literal_start);

            if (pos == SIZE_MAX)
            {
                return 0U;
            }
        }

        pos = Snappy_EmitCopy2(dst,
                               dst_capacity,
                               pos,
                               offset,
                               match_length);

        if (pos == SIZE_MAX)
        {
            return 0U;
        }

        input_pos += match_length;
        literal_start = input_pos;
    }

    if (src_length > literal_start)
    {
        pos = Snappy_EmitLiteral(dst,
                                 dst_capacity,
                                 pos,
                                 &src[literal_start],
                                 src_length - literal_start);

        if (pos == SIZE_MAX)
        {
            return 0U;
        }
    }

    return pos;
}


/*
 * Compress protobuf into the final HTTP body.
 *
 * If real compression is unavailable/not smaller, keep the old literal-only
 * Snappy encoding. This means compression can never make a request larger and
 * it cannot break history delivery merely because the work buffer is too small.
 *
 * source_is_history_body = 1 when src points at
 * &PromRW_Body[PROM_RW_SNAPPY_PREFIX_RESERVE]. In that case the fallback adds
 * the literal prefix immediately before the already-built protobuf, avoiding a
 * second 256-KiB uncompressed history buffer.
 */
static int PromRW_CompressBody(const uint8_t *src,
                               size_t src_length,
                               uint8_t source_is_history_body)
{
    uint8_t prefix[PROM_RW_SNAPPY_PREFIX_RESERVE];
    size_t prefix_length;
    size_t literal_length;
    size_t compressed_length;

    if ((src == NULL) || (src_length == 0U))
    {
        return 0;
    }

    prefix_length = Snappy_BuildLiteralPrefix(src_length, prefix);

    if ((prefix_length == 0U) || (prefix_length > PROM_RW_SNAPPY_PREFIX_RESERVE))
    {
        return 0;
    }

    literal_length = prefix_length + src_length;

    compressed_length = Snappy_Compress(src,
                                        src_length,
                                        PromRW_SnappyWork,
                                        sizeof(PromRW_SnappyWork));

    if ((compressed_length > 0U) &&
        (compressed_length < literal_length) &&
        (compressed_length <= sizeof(PromRW_Body)))
    {
        memcpy(PromRW_Body, PromRW_SnappyWork, compressed_length);
        PromRW_BodyStart = 0U;
        PromRW_BodyLength = compressed_length;

        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] SNAPPY real in=%lu out=%lu saved=%lu\r\n",
                           (unsigned long)src_length,
                           (unsigned long)compressed_length,
                           (unsigned long)(literal_length - compressed_length));

        return 1;
    }

    /* STAGE 3: The literal fallback must fit within our 4 KiB body.
     * Never write beyond the buffer if a batch is incompressible.
     */
    if (literal_length > sizeof(PromRW_Body))
    {
        return 0;
    }

    if (source_is_history_body != 0U)
    {
        PromRW_BodyStart = PROM_RW_SNAPPY_PREFIX_RESERVE - prefix_length;
        memcpy(&PromRW_Body[PromRW_BodyStart], prefix, prefix_length);
        PromRW_BodyLength = literal_length;

        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] SNAPPY literal-fallback in=%lu out=%lu\r\n",
                           (unsigned long)src_length,
                           (unsigned long)PromRW_BodyLength);

        return 1;
    }

    PromRW_BodyStart = 0U;
    PromRW_BodyLength = Snappy_EncodeLiteral(src, src_length, PromRW_Body);

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] SNAPPY literal-fallback in=%lu out=%lu\r\n",
                       (unsigned long)src_length,
                       (unsigned long)PromRW_BodyLength);

    return (PromRW_BodyLength != 0U) && (PromRW_BodyLength <= sizeof(PromRW_Body));
}


static size_t HTTP_AppendString(char *dst, size_t dst_size, size_t pos, const char *text)
{
    size_t length;

    length = strlen(text);

    if ((pos + length) > dst_size)
    {
        return dst_size + 1U;
    }

    memcpy(&dst[pos], text, length);

    return pos + length;
}


static size_t HTTP_AppendUInt(char *dst, size_t dst_size, size_t pos, size_t value)
{
    char digits[20];
    size_t count = 0U;
    size_t i;

    if (value == 0U)
    {
        if (pos >= dst_size)
        {
            return dst_size + 1U;
        }

        dst[pos++] = '0';

        return pos;
    }

    while ((value > 0U) && (count < sizeof(digits)))
    {
        digits[count++] = (char)('0' + (value % 10U));
        value /= 10U;
    }

    if ((pos + count) > dst_size)
    {
        return dst_size + 1U;
    }

    for (i = 0U; i < count; i++)
    {
        dst[pos++] = digits[count - 1U - i];
    }

    return pos;
}


static size_t PromRW_BuildHttpHeader(char *dst, size_t dst_size, size_t content_length)
{
    size_t pos = 0U;

    pos = HTTP_AppendString(dst, dst_size, pos, "POST " PROM_RW_HTTP_PATH " HTTP/1.1\r\n");
    pos = HTTP_AppendString(dst, dst_size, pos, "Host: " PROM_RW_HOST_HEADER "\r\n");
    pos = HTTP_AppendString(dst, dst_size, pos, "Authorization: Basic " PROM_RW_BASIC_AUTH "\r\n");
    pos = HTTP_AppendString(dst, dst_size, pos, "Content-Encoding: snappy\r\n");
    pos = HTTP_AppendString(dst, dst_size, pos, "Content-Type: application/x-protobuf\r\n");
    pos = HTTP_AppendString(dst, dst_size, pos, "User-Agent: stm32-promrw/0.3\r\n");
    pos = HTTP_AppendString(dst, dst_size, pos, "X-Prometheus-Remote-Write-Version: 0.1.0\r\n");
    pos = HTTP_AppendString(dst, dst_size, pos, "Content-Length: ");
    pos = HTTP_AppendUInt(dst, dst_size, pos, content_length);
    pos = HTTP_AppendString(dst, dst_size, pos, "\r\nConnection: close\r\n\r\n");

    if (pos > dst_size)
    {
        return 0U;
    }

    return pos;
}


static void PromRW_ResetResponseParser(void)
{
    PromRW_ResponseLineLength = 0U;
    PromRW_ResponseLine[0] = '\0';

    PromRW_ResponseHeadersComplete = 0U;
    PromRW_HeaderEndState = 0U;
    PromRW_ResponseMalformed = 0U;

    PromRW_LastHttpStatus = 0U;
    PromRW_ResponseReceived = 0U;
    PromRW_ResponseComplete = 0U;

    PromRW_ResponseBodyLength = 0U;
    PromRW_ResponseBody[0] = '\0';

    PromRW_LastFailureCause = PROM_RW_CAUSE_NONE;
    PromRW_LastAction = PROM_RW_ACTION_NONE;
}


static void PromRW_ClassifyHttpStatus(uint16_t status)
{
    if ((status >= 200U) && (status <= 299U))
    {
        PromRW_Result = PROM_RW_RESULT_SUCCESS;
    }
    else if (status == 429U)
    {
        PromRW_Result = PROM_RW_RESULT_RETRY;
    }
    else if ((status >= 500U) && (status <= 599U))
    {
        PromRW_Result = PROM_RW_RESULT_RETRY;
    }
    else
    {
        /*
         * 4xx other than 429 and unexpected status classes are not retried
         * unchanged. The response-policy function decides whether a known
         * Prometheus storage error may advance one pending row.
         */
        PromRW_Result = PROM_RW_RESULT_DROP;
    }
}


static uint8_t PromRW_ParseHttpStatusByte(uint8_t byte)
{
    uint16_t code;

    if (PromRW_LastHttpStatus != 0U)
    {
        return 1U;
    }

    if (PromRW_ResponseLineLength >= (PROM_RW_RESPONSE_LINE_SIZE - 1U))
    {
        PromRW_ResponseMalformed = 1U;
        PromRW_Result = PROM_RW_RESULT_DROP;
        return 0U;
    }

    PromRW_ResponseLine[PromRW_ResponseLineLength++] = (char)byte;
    PromRW_ResponseLine[PromRW_ResponseLineLength] = '\0';

    if (byte != '\n')
    {
        return 0U;
    }

    /* Expected first line: HTTP/1.1 204 No Content */
    if ((PromRW_ResponseLineLength >= 12U) &&
        (PromRW_ResponseLine[0] == 'H') &&
        (PromRW_ResponseLine[1] == 'T') &&
        (PromRW_ResponseLine[2] == 'T') &&
        (PromRW_ResponseLine[3] == 'P') &&
        (PromRW_ResponseLine[8] == ' ') &&
        (PromRW_ResponseLine[9] >= '0') &&
        (PromRW_ResponseLine[9] <= '9') &&
        (PromRW_ResponseLine[10] >= '0') &&
        (PromRW_ResponseLine[10] <= '9') &&
        (PromRW_ResponseLine[11] >= '0') &&
        (PromRW_ResponseLine[11] <= '9'))
    {
        code = (uint16_t)((PromRW_ResponseLine[9] - '0') * 100);
        code += (uint16_t)((PromRW_ResponseLine[10] - '0') * 10);
        code += (uint16_t)(PromRW_ResponseLine[11] - '0');

        PromRW_LastHttpStatus = code;
        PromRW_ResponseReceived = 1U;
        PromRW_ClassifyHttpStatus(code);

        return 1U;
    }

    /* Malformed HTTP status line is a fatal protocol/configuration condition. */
    PromRW_ResponseMalformed = 1U;
    PromRW_Result = PROM_RW_RESULT_DROP;

    return 0U;
}


static void PromRW_TrackHeaderEnd(uint8_t byte)
{
    if (PromRW_ResponseHeadersComplete != 0U)
    {
        return;
    }

    switch (PromRW_HeaderEndState)
    {
        case 0U:
            PromRW_HeaderEndState = (byte == '\r') ? 1U : 0U;
            break;

        case 1U:
            if (byte == '\n')
            {
                PromRW_HeaderEndState = 2U;
            }
            else
            {
                PromRW_HeaderEndState = (byte == '\r') ? 1U : 0U;
            }
            break;

        case 2U:
            PromRW_HeaderEndState = (byte == '\r') ? 3U : 0U;
            break;

        case 3U:
            if (byte == '\n')
            {
                PromRW_ResponseHeadersComplete = 1U;
                PromRW_HeaderEndState = 0U;
            }
            else
            {
                PromRW_HeaderEndState = 0U;
            }
            break;

        default:
            PromRW_HeaderEndState = 0U;
            break;
    }
}


static void PromRW_AppendResponseBodyByte(uint8_t byte)
{
    if (PromRW_ResponseBodyLength >= (PROM_RW_RESPONSE_BODY_SIZE - 1U))
    {
        return;
    }

    PromRW_ResponseBody[PromRW_ResponseBodyLength++] = (char)byte;
    PromRW_ResponseBody[PromRW_ResponseBodyLength] = '\0';
}


static void PromRW_ParseHttpResponse(struct pbuf *p)
{
    struct pbuf *q;
    uint16_t i;
    const uint8_t *data;
    uint8_t headers_were_complete;

    for (q = p; q != NULL; q = q->next)
    {
        data = (const uint8_t *)q->payload;

        for (i = 0U; i < q->len; i++)
        {
            if (PromRW_LastHttpStatus == 0U)
            {
                (void)PromRW_ParseHttpStatusByte(data[i]);
            }

            headers_were_complete = PromRW_ResponseHeadersComplete;
            PromRW_TrackHeaderEnd(data[i]);

            /* The byte that completes CRLFCRLF is still a header byte. */
            if ((headers_were_complete != 0U) &&
                (PromRW_ResponseHeadersComplete != 0U))
            {
                PromRW_AppendResponseBodyByte(data[i]);
            }
        }
    }
}


static uint8_t PromRW_ToLowerAscii(uint8_t value)
{
    if ((value >= (uint8_t)'A') && (value <= (uint8_t)'Z'))
    {
        return (uint8_t)(value + ((uint8_t)'a' - (uint8_t)'A'));
    }

    return value;
}


static uint8_t PromRW_BodyContains(const char *needle)
{
    uint16_t i;
    uint16_t j;
    uint16_t needle_length;

    if ((needle == NULL) || (needle[0] == '\0'))
    {
        return 0U;
    }

    needle_length = (uint16_t)strlen(needle);

    if ((needle_length == 0U) || (needle_length > PromRW_ResponseBodyLength))
    {
        return 0U;
    }

    for (i = 0U; i <= (uint16_t)(PromRW_ResponseBodyLength - needle_length); i++)
    {
        for (j = 0U; j < needle_length; j++)
        {
            if (PromRW_ToLowerAscii((uint8_t)PromRW_ResponseBody[i + j]) !=
                PromRW_ToLowerAscii((uint8_t)needle[j]))
            {
                break;
            }
        }

        if (j == needle_length)
        {
            return 1U;
        }
    }

    return 0U;
}


PromRW_Action_t PromRW_InspectResponse(void)
{
    uint16_t status;

    status = PromRW_LastHttpStatus;
    PromRW_LastFailureCause = PROM_RW_CAUSE_NONE;
    PromRW_LastAction = PROM_RW_ACTION_NONE;

    /* HISTORY: A status line alone does not confirm a complete response.
     * Malformed responses remain fatal; interrupted transport is retryable. */
    if (PromRW_ResponseMalformed != 0U)
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_HTTP_MALFORMED;
        PromRW_LastAction = PROM_RW_ACTION_FATAL;
        return PromRW_LastAction;
    }
    if ((PromRW_ResponseComplete == 0U) || (PromRW_ResponseHeadersComplete == 0U))
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_TRANSPORT;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        return PromRW_LastAction;
    }

    if ((status >= 200U) && (status <= 299U))
    {
        return PROM_RW_ACTION_NONE;
    }

    if (PromRW_ResponseMalformed != 0U)
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_HTTP_MALFORMED;
        PromRW_LastAction = PROM_RW_ACTION_FATAL;
        return PromRW_LastAction;
    }

    /* A transport failure before the complete HTTP response is retryable. */
    if ((PromRW_ResponseComplete == 0U) &&
        (PromRW_Result == PROM_RW_RESULT_RETRY))
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_TRANSPORT;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        return PromRW_LastAction;
    }

    /* No usable HTTP response means transport/network uncertainty. */
    if ((status == 0U) || (PromRW_ResponseReceived == 0U))
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_TRANSPORT;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        return PromRW_LastAction;
    }

    /* Prometheus v1 storage errors that can never succeed at the same row. */
    if (status == 400U)
    {
        if (PromRW_BodyContains("duplicate sample for timestamp") != 0U)
        {
            PromRW_LastFailureCause = PROM_RW_CAUSE_DUPLICATE_SAMPLE;
            PromRW_LastAction = PROM_RW_ACTION_SKIP_CURRENT;
            return PromRW_LastAction;
        }

        if (PromRW_BodyContains("out of order sample") != 0U)
        {
            PromRW_LastFailureCause = PROM_RW_CAUSE_OUT_OF_ORDER;
            PromRW_LastAction = PROM_RW_ACTION_SKIP_CURRENT;
            return PromRW_LastAction;
        }

        if (PromRW_BodyContains("out of bounds") != 0U)
        {
            PromRW_LastFailureCause = PROM_RW_CAUSE_OUT_OF_BOUNDS;
            PromRW_LastAction = PROM_RW_ACTION_SKIP_CURRENT;
            return PromRW_LastAction;
        }

        if (PromRW_BodyContains("too old sample") != 0U)
        {
            PromRW_LastFailureCause = PROM_RW_CAUSE_TOO_OLD;
            PromRW_LastAction = PROM_RW_ACTION_SKIP_CURRENT;
            return PromRW_LastAction;
        }

        /* Unknown 400 = bad request/build/data bug. Do not destroy history. */
        PromRW_LastFailureCause = PROM_RW_CAUSE_HTTP_400_OTHER;
        PromRW_LastAction = PROM_RW_ACTION_FATAL;
        return PromRW_LastAction;
    }

    if (status == 429U)
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_RATE_LIMITED;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        return PromRW_LastAction;
    }

    if ((status >= 500U) && (status <= 599U))
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_SERVER_5XX;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        return PromRW_LastAction;
    }

    /* Other 4xx replies indicate authentication/configuration/request bugs. */
    if (status == 401U)
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_UNAUTHORIZED;
    }
    else if (status == 403U)
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_FORBIDDEN;
    }
    else if (status == 404U)
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_NOT_FOUND;
    }
    else if (status == 415U)
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_UNSUPPORTED_MEDIA;
    }
    else if ((status >= 400U) && (status <= 499U))
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_HTTP_4XX_OTHER;
    }
    else
    {
        PromRW_LastFailureCause = PROM_RW_CAUSE_HTTP_OTHER;
    }

    PromRW_LastAction = PROM_RW_ACTION_FATAL;
    return PromRW_LastAction;
}


static err_t PromRW_QueueMore(struct tcp_pcb *tpcb)
{
    const uint8_t *src;
    size_t remaining;
    size_t chunk;
    u16_t sndbuf;
    u8_t flags;
    err_t err;
    uint8_t wrote_any = 0U;

    while (1)
    {
        if (PromRW_HeaderOffset < PromRW_HeaderLength)
        {
            src = (const uint8_t *)&PromRW_Header[PromRW_HeaderOffset];
            remaining = PromRW_HeaderLength - PromRW_HeaderOffset;
        }
        else if (PromRW_BodyOffset < PromRW_BodyLength)
        {
            src = &PromRW_Body[PromRW_BodyStart + PromRW_BodyOffset];
            remaining = PromRW_BodyLength - PromRW_BodyOffset;
        }
        else
        {
            break;
        }

        sndbuf = tcp_sndbuf(tpcb);

        if (sndbuf == 0U)
        {
            break;
        }

        chunk = remaining;

        if (chunk > (size_t)sndbuf)
        {
            chunk = (size_t)sndbuf;
        }

        if (chunk > 0xFFFFU)
        {
            chunk = 0xFFFFU;
        }

        if (chunk == 0U)
        {
            break;
        }

        flags = TCP_WRITE_FLAG_COPY;

        if ((PromRW_HeaderOffset < PromRW_HeaderLength) ||
            ((PromRW_HeaderOffset >= PromRW_HeaderLength) && ((PromRW_BodyOffset + chunk) < PromRW_BodyLength)))
        {
            flags |= TCP_WRITE_FLAG_MORE;
        }

        err = tcp_write(tpcb, src, (u16_t)chunk, flags);

        if (err == ERR_MEM)
        {
            /*
             * Send memory/queue is temporarily full.
             * tcp_sent() or tcp_poll() will continue later.
             */
            break;
        }

        if (err != ERR_OK)
        {
            PromRW_LastWriteResult = err;

            return err;
        }

        wrote_any = 1U;

        if (PromRW_HeaderOffset < PromRW_HeaderLength)
        {
            PromRW_HeaderOffset += chunk;
        }
        else
        {
            PromRW_BodyOffset += chunk;
        }
    }

    if ((PromRW_HeaderOffset >= PromRW_HeaderLength) &&
        (PromRW_BodyOffset >= PromRW_BodyLength) &&
        (PromRW_DebugTxQueuedPrinted == 0U))
    {
        PromRW_DebugTxQueuedPrinted = 1U;
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] TX queued header=%lu body=%lu\r\n",
                           (unsigned long)PromRW_HeaderLength,
                           (unsigned long)PromRW_BodyLength);
    }

    if (wrote_any != 0U)
    {
        err = tcp_output(tpcb);
        PromRW_LastWriteResult = err;

        if (err != ERR_OK)
        {
            return err;
        }
    }

    return ERR_OK;
}


static void PromRW_TimeoutAbort(struct tcp_pcb *tpcb)
{
    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] TIMEOUT after=%lu ms\r\n",
                       (unsigned long)(HAL_GetTick() - PromRW_RequestStartTick));

    PromRW_LastTcpError = ERR_TIMEOUT;
    PromRW_Result = PROM_RW_RESULT_RETRY;
    PromRW_TcpConnected = 0U;
    PromRW_Busy = 0U;

    tcp_abort(tpcb);
}


static void PromRW_TcpError(void *arg, err_t err)
{
    (void)arg;

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] TCP error=%d\r\n",
                       (int)err);

    PromRW_LastTcpError = err;
    PromRW_Result = PROM_RW_RESULT_RETRY;
    PromRW_TcpConnected = 0U;
    PromRW_Busy = 0U;
}


static err_t PromRW_Sent(void *arg, struct tcp_pcb *tpcb, u16_t len)
{
    err_t err;

    (void)arg;
    (void)len;

    if ((HAL_GetTick() - PromRW_RequestStartTick) >= PromRW_ActiveTimeoutMs)
    {
        PromRW_TimeoutAbort(tpcb);

        return ERR_ABRT;
    }

    err = PromRW_QueueMore(tpcb);

    if (err != ERR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] TX queue error=%d\r\n",
                           (int)err);

        PromRW_LastTcpError = err;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

        tcp_abort(tpcb);

        return ERR_ABRT;
    }

    return ERR_OK;
}


static err_t PromRW_Poll(void *arg, struct tcp_pcb *tpcb)
{
    err_t err;

    (void)arg;

    if (PromRW_LinkReady("TCP_POLL") == 0U)
    {
        PromRW_LastTcpError = ERR_RTE;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_LastFailureCause = PROM_RW_CAUSE_TRANSPORT;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

        tcp_abort(tpcb);

        return ERR_ABRT;
    }

    if ((HAL_GetTick() - PromRW_RequestStartTick) >= PromRW_ActiveTimeoutMs)
    {
        PromRW_TimeoutAbort(tpcb);

        return ERR_ABRT;
    }

    /*
     * Before TCP connect completes, polling is used only for timeout.
     */
    if (PromRW_TcpConnected == 0U)
    {
        return ERR_OK;
    }

    /*
     * If tcp_write() previously ran out of send-buffer/queue space,
     * polling gives us another chance to continue.
     */
    err = PromRW_QueueMore(tpcb);

    if (err != ERR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] POLL TX error=%d\r\n",
                           (int)err);

        PromRW_LastTcpError = err;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

        tcp_abort(tpcb);

        return ERR_ABRT;
    }

    return ERR_OK;
}


static err_t PromRW_Recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
{
    (void)arg;

    if (err != ERR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] RX error=%d\r\n",
                           (int)err);

        if (p != NULL)
        {
            pbuf_free(p);
        }

        PromRW_LastTcpError = err;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;
        PromRW_ResponseComplete = 0U;
        PromRW_LastFailureCause = PROM_RW_CAUSE_TRANSPORT;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;

#if 0 /* Original return retained; do not leave an old PCB active. */
        return err;
#endif
        tcp_err(tpcb, NULL);
        tcp_abort(tpcb);
        return ERR_ABRT;
    }

    if (p == NULL)
    {
        /*
         * The request asks for Connection: close. Therefore remote close is
         * the natural end-of-response marker and guarantees that the text
         * body has been collected before policy classification.
         */
        if (PromRW_ResponseReceived == 0U)
        {
            PromRW_Result = PROM_RW_RESULT_RETRY;
        }

#if 0 /* Original close handling accepted incomplete HTTP headers. */
        PromRW_ResponseComplete = 1U;
#endif
        PromRW_ResponseComplete = PromRW_ResponseHeadersComplete;
        if (PromRW_ResponseMalformed != 0U)
        {
            PromRW_Result = PROM_RW_RESULT_DROP;
        }
        else if (PromRW_ResponseComplete == 0U)
        {
            PromRW_Result = PROM_RW_RESULT_RETRY;
        }
        (void)PromRW_InspectResponse();

        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] HTTP done status=%u result=%u cause=%u action=%u body_len=%u\r\n",
                           (unsigned)PromRW_LastHttpStatus,
                           (unsigned)PromRW_Result,
                           (unsigned)PromRW_LastFailureCause,
                           (unsigned)PromRW_LastAction,
                           (unsigned)PromRW_ResponseBodyLength);

        if (PromRW_ResponseBodyLength > 0U)
        {
            PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                               "[PRW][L1] HTTP body: %.*s\r\n",
                               (int)PromRW_ResponseBodyLength,
                               (const char *)PromRW_ResponseBody);
            PromRW_DebugDump("response body",
                             (const uint8_t *)PromRW_ResponseBody,
                             PromRW_ResponseBodyLength);
        }

        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

        /* A close/abort after a completed response must not overwrite its result. */
        tcp_err(tpcb, NULL);
        tcp_recv(tpcb, NULL);
        tcp_sent(tpcb, NULL);
        tcp_poll(tpcb, NULL, 0U);
        if (tcp_close(tpcb) != ERR_OK)
        {
            tcp_abort(tpcb);
            return ERR_ABRT;
        }

        return ERR_OK;
    }

    PromRW_ParseHttpResponse(p);

    if ((PromRW_LastHttpStatus != 0U) &&
        (PromRW_DebugHttpStatusPrinted == 0U))
    {
        PromRW_DebugHttpStatusPrinted = 1U;
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] HTTP status=%u\r\n",
                           (unsigned)PromRW_LastHttpStatus);
    }

    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);

    /*
     * Do not close as soon as the status line arrives. Prometheus puts the
     * useful diagnostic (duplicate/out-of-order/out-of-bounds/etc.) in the
     * HTTP body. Wait for the server's Connection: close.
     */
    return ERR_OK;
}


static err_t PromRW_Connected(void *arg, struct tcp_pcb *tpcb, err_t err)
{
    (void)arg;

    if (err != ERR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] CONNECT callback error=%d\r\n",
                           (int)err);

        PromRW_LastTcpError = err;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

#if 0 /* Original callback return retained. */
        return err;
#endif
        tcp_err(tpcb, NULL);
        tcp_abort(tpcb);
        return ERR_ABRT;
    }

    if (PromRW_LinkReady("TCP_CONNECTED") == 0U)
    {
        PromRW_LastTcpError = ERR_RTE;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_LastFailureCause = PROM_RW_CAUSE_TRANSPORT;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

        tcp_abort(tpcb);

        return ERR_ABRT;
    }

    PromRW_TcpConnected = 1U;

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] TCP_CONNECTED (PHY verified; HTTP pending)\r\n");

    tcp_recv(tpcb, PromRW_Recv);
    tcp_sent(tpcb, PromRW_Sent);
    tcp_poll(tpcb, PromRW_Poll, PROM_RW_TCP_POLL_INTERVAL);
    tcp_err(tpcb, PromRW_TcpError);

    PromRW_LastWriteResult = PromRW_QueueMore(tpcb);

    if (PromRW_LastWriteResult != ERR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] initial TX error=%d\r\n",
                           (int)PromRW_LastWriteResult);

        PromRW_LastTcpError = PromRW_LastWriteResult;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

        tcp_abort(tpcb);

        return ERR_ABRT;
    }

    return ERR_OK;
}


static err_t PromRW_StartConnection(void)
{
    struct tcp_pcb *pcb;
    ip_addr_t server_ip;

    PromRW_HeaderOffset = 0U;
    PromRW_BodyOffset = 0U;
    PromRW_DebugHttpStatusPrinted = 0U;
    PromRW_DebugTxQueuedPrinted = 0U;

    PromRW_LastConnectResult = ERR_OK;
    PromRW_LastWriteResult = ERR_OK;
    PromRW_LastTcpError = ERR_OK;

    PromRW_ResetResponseParser();

    PromRW_Result = PROM_RW_RESULT_IN_PROGRESS;
    PromRW_TcpConnected = 0U;
    PromRW_Busy = 1U;
    PromRW_RequestStartTick = HAL_GetTick();

    if (PromRW_LinkReady("CONNECT_START") == 0U)
    {
        PromRW_LastConnectResult = ERR_RTE;
        PromRW_LastTcpError = ERR_RTE;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_LastFailureCause = PROM_RW_CAUSE_TRANSPORT;
        PromRW_LastAction = PROM_RW_ACTION_RETRY_LATER;
        PromRW_TcpConnected = 0U;
        PromRW_Busy = 0U;

        return ERR_RTE;
    }

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] CONNECT start %u.%u.%u.%u:%u header=%lu body=%lu timeout=%lu\r\n",
                       (unsigned)PROM_RW_SERVER_IP_A,
                       (unsigned)PROM_RW_SERVER_IP_B,
                       (unsigned)PROM_RW_SERVER_IP_C,
                       (unsigned)PROM_RW_SERVER_IP_D,
                       (unsigned)PROM_RW_SERVER_PORT,
                       (unsigned long)PromRW_HeaderLength,
                       (unsigned long)PromRW_BodyLength,
                       (unsigned long)PromRW_ActiveTimeoutMs);

    IP_ADDR4(&server_ip, PROM_RW_SERVER_IP_A, PROM_RW_SERVER_IP_B, PROM_RW_SERVER_IP_C, PROM_RW_SERVER_IP_D);

    pcb = tcp_new();

    if (pcb == NULL)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] tcp_new failed ERR_MEM\r\n");

        PromRW_LastConnectResult = ERR_MEM;
        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_Busy = 0U;

        return ERR_MEM;
    }

    tcp_err(pcb, PromRW_TcpError);
    tcp_poll(pcb, PromRW_Poll, PROM_RW_TCP_POLL_INTERVAL);

    PromRW_LastConnectResult = tcp_connect(pcb, &server_ip, PROM_RW_SERVER_PORT, PromRW_Connected);

    if (PromRW_LastConnectResult != ERR_OK)
    {
        PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                           "[PRW][L1] tcp_connect start error=%d\r\n",
                           (int)PromRW_LastConnectResult);

        PromRW_Result = PROM_RW_RESULT_RETRY;
        PromRW_Busy = 0U;

        tcp_abort(pcb);

        return PromRW_LastConnectResult;
    }

    return ERR_OK;
}


err_t PromRW_SendMetric(const char *metric_name, const char *device_name, const char *label_name, const char *label_value, double value, uint64_t timestamp_ms)
{
    size_t protobuf_length;

    if (PromRW_Busy != 0U)
    {
        return ERR_INPROGRESS;
    }

    if ((metric_name == NULL) || (device_name == NULL))
    {
        return ERR_ARG;
    }

    if ((metric_name[0] == '\0') || (device_name[0] == '\0'))
    {
        return ERR_ARG;
    }

    if (((label_name == NULL) && (label_value != NULL)) ||
        ((label_name != NULL) && (label_value == NULL)))
    {
        return ERR_ARG;
    }

    if ((strlen(metric_name) > PROM_RW_MAX_METRIC_NAME_LENGTH) ||
        (strlen(device_name) > PROM_RW_MAX_DEVICE_NAME_LENGTH))
    {
        return ERR_VAL;
    }

    if (label_name != NULL)
    {
        if ((label_name[0] == '\0') || (label_value[0] == '\0'))
        {
            return ERR_ARG;
        }

        if ((strlen(label_name) > PROM_RW_MAX_LABEL_NAME_LENGTH) ||
            (strlen(label_value) > PROM_RW_MAX_LABEL_VALUE_LENGTH))
        {
            return ERR_VAL;
        }
    }

    if (timestamp_ms == 0U)
    {
        return ERR_VAL;
    }

    PromRW_BodyStart = 0U;
    PromRW_ActiveTimeoutMs = PROM_RW_TIMEOUT_MS;

    protobuf_length = PromRW_BuildProtobuf(PromRW_Proto, metric_name, device_name, label_name, label_value, value, timestamp_ms);

    if ((protobuf_length == 0U) || (protobuf_length > sizeof(PromRW_Proto)))
    {
        return ERR_VAL;
    }

    if (!PromRW_CompressBody(PromRW_Proto, protobuf_length, 0U))
    {
        return ERR_VAL;
    }

    PromRW_HeaderLength = PromRW_BuildHttpHeader(PromRW_Header, sizeof(PromRW_Header), PromRW_BodyLength);

    if (PromRW_HeaderLength == 0U)
    {
        return ERR_VAL;
    }

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] SEND metric=%s ts=%llu proto=%lu body=%lu\r\n",
                       metric_name,
                       (unsigned long long)timestamp_ms,
                       (unsigned long)protobuf_length,
                       (unsigned long)PromRW_BodyLength);
    PromRW_DebugDump("protobuf", PromRW_Proto, protobuf_length);
    PromRW_DebugDump("snappy", &PromRW_Body[PromRW_BodyStart], PromRW_BodyLength);

    return PromRW_StartConnection();
}


/* TEST ADAPTATION: The full original 27-metric/history APIs and convenience senders are
 * retained below but disabled for this one-metric firmware test.
 * PromRW_SendMetric and all its TCP, authentication, protobuf, Snappy and HTTP helpers remain active.
 */
/* STAGE 3: Activate only PromRW_SendSungrowMetrics() for one 27-series POST.
 * Previous one-metric test directive preserved for reference: #if 0
 */
#if 1
err_t PromRW_SendSungrowMetrics(const char *device_name, const PromRW_SungrowMetrics_t *metrics, uint64_t timestamp_ms)
{
    size_t protobuf_length;

    if (PromRW_Busy != 0U)
    {
        return ERR_INPROGRESS;
    }

    if ((device_name == NULL) || (metrics == NULL))
    {
        return ERR_ARG;
    }

    if (device_name[0] == '\0')
    {
        return ERR_ARG;
    }

    if (strlen(device_name) > PROM_RW_MAX_DEVICE_NAME_LENGTH)
    {
        return ERR_VAL;
    }

    if (timestamp_ms == 0U)
    {
        return ERR_VAL;
    }

    PromRW_BodyStart = 0U;
    PromRW_ActiveTimeoutMs = PROM_RW_TIMEOUT_MS;

    /* Build all 27 TimeSeries into one protobuf WriteRequest. */
    protobuf_length = PromRW_BuildSungrowProtobuf(PromRW_Proto, sizeof(PromRW_Proto), device_name, metrics, timestamp_ms);

    if ((protobuf_length == 0U) || (protobuf_length > sizeof(PromRW_Proto)))
    {
        return ERR_VAL;
    }

    /* Compress the complete batch once. */
    if (!PromRW_CompressBody(PromRW_Proto, protobuf_length, 0U))
    {
        return ERR_VAL;
    }

    /* Build one HTTP request for the complete timestamp snapshot. */
    PromRW_HeaderLength = PromRW_BuildHttpHeader(PromRW_Header, sizeof(PromRW_Header), PromRW_BodyLength);

    if (PromRW_HeaderLength == 0U)
    {
        return ERR_VAL;
    }

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] SEND live ts=%llu proto=%lu body=%lu\r\n",
                       (unsigned long long)timestamp_ms,
                       (unsigned long)protobuf_length,
                       (unsigned long)PromRW_BodyLength);
    PromRW_DebugDump("protobuf", PromRW_Proto, protobuf_length);
    PromRW_DebugDump("snappy", &PromRW_Body[PromRW_BodyStart], PromRW_BodyLength);

    return PromRW_StartConnection();
}


#endif /* STAGE 3: End of enabled 27-metric live API. */

/* STAGE 3: Do not enable the historical large-buffer send path yet.
 * Original functions below are preserved but intentionally disabled.
 */
#if 0
err_t PromRW_SendSungrowHistory(const char *device_name, const PromRW_SungrowSample_t *rows, uint32_t row_count)
{
    size_t protobuf_length;

    if (PromRW_Busy != 0U)
    {
        return ERR_INPROGRESS;
    }

    if ((device_name == NULL) || (rows == NULL))
    {
        return ERR_ARG;
    }

    if ((row_count == 0U) || (row_count > PROM_RW_HISTORY_MAX_ROWS))
    {
        return ERR_ARG;
    }

    if ((device_name[0] == '\0') || (strlen(device_name) > PROM_RW_MAX_DEVICE_NAME_LENGTH))
    {
        return ERR_VAL;
    }

    /*
     * Build the large protobuf directly inside the final body buffer.
     * The reserved bytes before it are filled with the Snappy literal prefix later.
     */
    protobuf_length = PromRW_BuildSungrowHistoryProtobuf(&PromRW_Body[PROM_RW_SNAPPY_PREFIX_RESERVE], sizeof(PromRW_Body) - PROM_RW_SNAPPY_PREFIX_RESERVE, device_name, rows, row_count);

    if (protobuf_length == 0U)
    {
        return ERR_MEM;
    }

    PromRW_DebugDump("history protobuf",
                     &PromRW_Body[PROM_RW_SNAPPY_PREFIX_RESERVE],
                     protobuf_length);

    /*
     * Real Snappy compression is attempted first. If it does not fit in the
     * compression workspace or is not smaller, this safely falls back to the
     * previous literal-only representation without rebuilding the protobuf.
     */
    if (!PromRW_CompressBody(&PromRW_Body[PROM_RW_SNAPPY_PREFIX_RESERVE],
                             protobuf_length,
                             1U))
    {
        return ERR_VAL;
    }

    PromRW_HeaderLength = PromRW_BuildHttpHeader(PromRW_Header, sizeof(PromRW_Header), PromRW_BodyLength);

    if (PromRW_HeaderLength == 0U)
    {
        return ERR_VAL;
    }

    PromRW_ActiveTimeoutMs = PROM_RW_HISTORY_TIMEOUT_MS;

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] SEND history rows=%lu first_ts=%llu last_ts=%llu proto=%lu body=%lu\r\n",
                       (unsigned long)row_count,
                       (unsigned long long)rows[0].timestamp_ms,
                       (unsigned long long)rows[row_count - 1U].timestamp_ms,
                       (unsigned long)protobuf_length,
                       (unsigned long)PromRW_BodyLength);
    PromRW_DebugDump("history snappy",
                     &PromRW_Body[PromRW_BodyStart],
                     PromRW_BodyLength);

    return PromRW_StartConnection();
}


err_t PromRW_SendTotalPowerYield(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("total_power_yield", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendDailyPowerYield(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("daily_power_yield", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendTotalActivePower(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("total_active_power", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendGridFrequency(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("grid_frequency", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendInternalTemperature(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("internal_temperature", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendTotalApparentPower(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("total_apparent_power", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendTotalDcPower(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("total_dc_power", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendWorkState(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("work_state", device_name, NULL, NULL, value, timestamp_ms);
}


err_t PromRW_SendMpptVoltage(const char *device_name, uint8_t input, double value, uint64_t timestamp_ms)
{
    char input_text[2];

    if ((input < 1U) || (input > 9U))
    {
        return ERR_ARG;
    }

    input_text[0] = (char)('0' + input);
    input_text[1] = '\0';

    return PromRW_SendMetric("mppt_v", device_name, "input", input_text, value, timestamp_ms);
}


err_t PromRW_SendMpptCurrent(const char *device_name, uint8_t input, double value, uint64_t timestamp_ms)
{
    char input_text[2];

    if ((input < 1U) || (input > 9U))
    {
        return ERR_ARG;
    }

    input_text[0] = (char)('0' + input);
    input_text[1] = '\0';

    return PromRW_SendMetric("mppt_a", device_name, "input", input_text, value, timestamp_ms);
}


err_t PromRW_SendTotalReactivePower(const char *device_name, double value, uint64_t timestamp_ms)
{
    return PromRW_SendMetric("total_reactive_power", device_name, NULL, NULL, value, timestamp_ms);
}


#endif /* TEST ADAPTATION: original batch/history/convenience senders preserved above */

err_t PromRW_RetryLast(void)
{
    if (PromRW_Busy != 0U)
    {
        return ERR_INPROGRESS;
    }

    if ((PromRW_Result != PROM_RW_RESULT_RETRY) || (PromRW_BodyLength == 0U) || (PromRW_HeaderLength == 0U))
    {
        return ERR_VAL;
    }

    PromRW_DebugPrintf(PROM_RW_DEBUG_LEVEL1,
                       "[PRW][L1] RETRY body=%lu last_status=%u last_err=%d\r\n",
                       (unsigned long)PromRW_BodyLength,
                       (unsigned)PromRW_LastHttpStatus,
                       (int)PromRW_LastTcpError);

    return PromRW_StartConnection();
}


PromRW_Action_t PromRW_GetRecommendedAction(void)
{
    return PromRW_InspectResponse();
}


uint8_t PromRW_IsBusy(void)
{
    return PromRW_Busy;
}


PromRW_Result_t PromRW_GetResult(void)
{
    return PromRW_Result;
}


/* ========================================================================== */
/* TEST: one Remote Write POST containing all 27 Sungrow metric series.         */
/* Keep the existing NetApp call PromRW_TestSendOnce(timestamp_ms).             */
/* All raw TCP operations occur in lwIP's tcpip_thread via tcpip_callback().    */
/* ========================================================================== */

/* These are synthetic test values, not live inverter measurements. */
static const PromRW_SungrowMetrics_t PromRW_TestMetrics27 =
{
    .total_power_yield     = 12345.6,
    .daily_power_yield     = 12.3,
    .total_active_power    = 1880.0,
    .grid_frequency        = 50.0,
    .internal_temperature  = 31.7,
    .total_apparent_power  = 1975.0,
    .total_dc_power        = 2020.0,
    .work_state            = 1.0,
    .mppt_v                = {300.1, 301.2, 302.3, 303.4, 304.5, 305.6, 306.7, 307.8, 308.9},
    .mppt_a                = {3.1, 3.2, 3.3, 3.4, 3.5, 3.6, 3.7, 3.8, 3.9},
    .total_reactive_power  = 15.0
};

volatile uint8_t PromRW_TestScheduled = 0U;
volatile err_t PromRW_TestQueueResult = ERR_OK;
volatile err_t PromRW_TestSendResult = ERR_INPROGRESS;
volatile uint64_t PromRW_TestTimestampMs = 0ULL;

static void PromRW_TestSendInTcpipThread(void *argument)
{
    (void)argument;

    /* One compressed Protobuf WriteRequest containing 27 time series. */
    PromRW_TestSendResult = PromRW_SendSungrowMetrics(
        "stm32h723_batch_test",
        &PromRW_TestMetrics27,
        PromRW_TestTimestampMs);
}

err_t PromRW_TestSendOnce(uint64_t unix_timestamp_ms)
{
    err_t result;

    /* RTC timestamp must be UTC milliseconds (2024-01-01 or later). */
    if (unix_timestamp_ms < 1704067200000ULL)
    {
        return ERR_VAL;
    }

    /* Queue exactly one test batch per reset. */
    if (PromRW_TestScheduled != 0U)
    {
        return ERR_INPROGRESS;
    }

    if (PromRW_IsBusy() != 0U)
    {
        return ERR_INPROGRESS;
    }

    PromRW_TestScheduled = 1U;
    PromRW_TestTimestampMs = unix_timestamp_ms;
    PromRW_TestSendResult = ERR_INPROGRESS;

    result = tcpip_callback(PromRW_TestSendInTcpipThread, NULL);
    PromRW_TestQueueResult = result;

    if (result != ERR_OK)
    {
        PromRW_TestScheduled = 0U;
        PromRW_TestSendResult = result;
    }

    return result;
}

/*
 * Retrieves the successfully transmitted test snapshot.
 * The caller provides the destination memory.
 */
uint8_t PromRW_GetSentSample(PromRW_SungrowSample_t *sample)
{
    if (sample == NULL)
    {
        return 0U;
    }

    /* Verify that the scheduled test request completed successfully. */
    if ((PromRW_TestScheduled == 0U) ||
        (PromRW_TestSendResult != ERR_OK) ||
        (PromRW_IsBusy() != 0U) ||
        (PromRW_ResponseComplete == 0U) ||
        (PromRW_GetResult() != PROM_RW_RESULT_SUCCESS))
    {
        return 0U;
    }

    /* Copy the exact timestamp and metrics used in the test request. */
    sample->timestamp_ms = PromRW_TestTimestampMs;
    sample->metrics = PromRW_TestMetrics27;

    return 1U;
}

/* ========================================================================== */
/* Persistent history: asynchronous, single-snapshot transport mailbox.       */
/* ========================================================================== */

/* Publish a completed result only from the TCP/IP thread. The memory barrier
 * ensures that NetAppTask sees the result fields before it sees DONE. */
static void PromRW_AsyncComplete(PromRW_AsyncRequest_t *request)
{
    request->action = PromRW_InspectResponse();
    request->result = PromRW_GetResult();
    request->cause = PromRW_LastFailureCause;
    request->http_status = PromRW_LastHttpStatus;
    request->http_complete = (uint8_t)((PromRW_ResponseComplete != 0U) && (PromRW_ResponseReceived != 0U) && (PromRW_ResponseMalformed == 0U));
    /* Only a complete successful HTTP response may acknowledge a sample. */
    if ((request->action == PROM_RW_ACTION_NONE) && ((request->result != PROM_RW_RESULT_SUCCESS) || (PromRW_ResponseComplete == 0U)))
    {
        request->action = PROM_RW_ACTION_RETRY_LATER;
        request->result = PROM_RW_RESULT_RETRY;
        request->cause = PROM_RW_CAUSE_TRANSPORT;
    }
    __DMB();
    request->phase = PROM_RW_ASYNC_DONE;
}

/* Start one request inside the lwIP core thread. Do not rebuild or send
 * another sample until this request has reached its terminal result. */
static void PromRW_AsyncStartInCore(void *argument)
{
    PromRW_AsyncRequest_t *request = (PromRW_AsyncRequest_t *)argument;
    __DMB();
    if (PromRW_IsBusy() != 0U)
    {
        request->start_error = ERR_INPROGRESS;
        request->result = PROM_RW_RESULT_RETRY;
        request->action = PROM_RW_ACTION_RETRY_LATER;
        request->cause = PROM_RW_CAUSE_TRANSPORT;
        request->http_status = 0U;
        request->http_complete = 0U;
        __DMB();
        request->phase = PROM_RW_ASYNC_DONE;
        return;
    }
    /* Clear the previous result before any local encoding/argument failure. */
    PromRW_ResetResponseParser();
    PromRW_Result = PROM_RW_RESULT_IDLE;
    request->start_error = PromRW_SendSungrowMetrics(request->device_name, &request->sample.metrics, request->sample.timestamp_ms);
    if ((request->start_error == ERR_ARG) || (request->start_error == ERR_VAL))
    {
        request->result = PROM_RW_RESULT_DROP;
        request->action = PROM_RW_ACTION_FATAL;
        request->cause = PROM_RW_CAUSE_NONE;
        request->http_status = 0U;
        request->http_complete = 0U;
        __DMB();
        request->phase = PROM_RW_ASYNC_DONE;
    }
    else if (PromRW_IsBusy() != 0U)
    {
        __DMB();
        request->phase = PROM_RW_ASYNC_WAITING;
    }
    else
    {
        PromRW_AsyncComplete(request);
    }
}

/* Poll inside the core, after preceding TCP callbacks have returned. This
 * prevents the task from observing an intermediate HTTP status or stale PCB. */
static void PromRW_AsyncPollInCore(void *argument)
{
    PromRW_AsyncRequest_t *request = (PromRW_AsyncRequest_t *)argument;
    if (PromRW_IsBusy() != 0U)
    {
        __DMB();
        request->phase = PROM_RW_ASYNC_WAITING;
    }
    else
    {
        PromRW_AsyncComplete(request);
    }
}

/* Copy one original sample and post a nonblocking start callback. On mailbox
 * exhaustion the caller retains ownership and decides when to retry. */
err_t PromRW_AsyncStart(PromRW_AsyncRequest_t *request, const char *device_name, const PromRW_SungrowSample_t *sample)
{
    err_t err;
    if ((request == NULL) || (device_name == NULL) || (sample == NULL) || (sample->timestamp_ms == 0U))
    {
        return ERR_ARG;
    }
    if ((request->phase != PROM_RW_ASYNC_IDLE) && (request->phase != PROM_RW_ASYNC_DONE))
    {
        return ERR_INPROGRESS;
    }
    /* A retry may pass the mailbox's own retained sample. */
    if (sample != &request->sample)
    {
        request->sample = *sample;
    }
    request->device_name = device_name;
    request->http_complete = 0U;
    request->phase = PROM_RW_ASYNC_START_QUEUED;
    __DMB();
    err = tcpip_try_callback(PromRW_AsyncStartInCore, request);
    if (err != ERR_OK)
    {
        request->phase = PROM_RW_ASYNC_IDLE;
    }
    return err;
}

/* Request one nonblocking core-side status check. If the mailbox is full,
 * keep WAITING and allow the next NetAppTask service iteration to try again. */
void PromRW_AsyncPoll(PromRW_AsyncRequest_t *request)
{
    if ((request == NULL) || (request->phase != PROM_RW_ASYNC_WAITING))
    {
        return;
    }
    request->phase = PROM_RW_ASYNC_POLL_QUEUED;
    __DMB();
    if (tcpip_try_callback(PromRW_AsyncPollInCore, request) != ERR_OK)
    {
        request->phase = PROM_RW_ASYNC_WAITING;
    }
}

/* Keep acquisition independent of the network. This is the same test data
 * already used by PromRW_TestSendOnce(), not real Modbus measurements. */
uint8_t PromRW_TestAcquire(PromRW_SungrowSample_t *sample, uint64_t timestamp_ms)
{
    if ((sample == NULL) || (timestamp_ms < 1704067200000ULL))
    {
        return 0U;
    }
    sample->timestamp_ms = timestamp_ms;
    sample->metrics = PromRW_TestMetrics27;
    return 1U;
}

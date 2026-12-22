#include "failover.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"

#define DEFAULT_SAMPLE_COUNT 500
#define MAX_SAMPLE_COUNT 3000
#define SAMPLE_PERIOD_MS 20
#define RSSI_PERIOD_MS 50
#define RSSI_INVALID 127
#define REPLAY_BATCH 24

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t generated_at[MAX_SAMPLE_COUNT];
static unsigned generated;
static unsigned sample_count;
static uint32_t boot_id;
static uint32_t run_id;
static SemaphoreHandle_t notify_lock;
static uint32_t wifi_run;
static uint16_t *stream_handle;
static uint16_t subscriber = BLE_HS_CONN_HANDLE_NONE;
static uint32_t subscription_id;
static uint16_t rssi_id;
static int8_t latest_rssi = RSSI_INVALID;
static uint64_t rssi_at;

struct __attribute__((packed)) sample {
    uint32_t run;
    uint32_t seq;
    uint64_t time_us;
    int8_t rssi;
    uint8_t rssi_age_ms;
    uint16_t rssi_id;
};

_Static_assert(sizeof(struct sample) == 20, "Notification fits the default ATT MTU");

static void sample_rssi(void *arg)
{
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        xTaskDelayUntil(&last, pdMS_TO_TICKS(RSSI_PERIOD_MS));
        taskENTER_CRITICAL(&lock);
        uint16_t connection = subscriber;
        uint32_t subscription = subscription_id;
        taskEXIT_CRITICAL(&lock);
        if (connection == BLE_HS_CONN_HANDLE_NONE) {
            continue;
        }
        int8_t rssi;
        if (ble_gap_conn_rssi(connection, &rssi) != 0) {
            rssi = RSSI_INVALID;
        }
        taskENTER_CRITICAL(&lock);
        if (subscription == subscription_id) {
            latest_rssi = rssi;
            rssi_at = esp_timer_get_time();
            if (++rssi_id == 0) {
                ++rssi_id;
            }
        }
        taskEXIT_CRITICAL(&lock);
    }
}

static void generate(void *arg)
{
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        xTaskDelayUntil(&last, pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
        struct sample sample = {0};
        uint16_t connection;
        taskENTER_CRITICAL(&lock);
        if (run_id && generated < sample_count) {
            uint64_t time_us = esp_timer_get_time();
            uint64_t age_ms = (time_us - rssi_at) / 1000;
            sample = (struct sample){
                .run = run_id, .seq = generated + 1, .time_us = time_us,
                .rssi = latest_rssi, .rssi_age_ms = age_ms < 255 ? age_ms : 255, .rssi_id = rssi_id,
            };
            generated_at[generated++] = sample.time_us;
        }
        connection = subscriber;
        taskEXIT_CRITICAL(&lock);
        if (sample.seq && connection != BLE_HS_CONN_HANDLE_NONE) {
            xSemaphoreTake(notify_lock, portMAX_DELAY);
            if (sample.run != wifi_run) {
                struct os_mbuf *packet = ble_hs_mbuf_from_flat(&sample, sizeof(sample));
                if (packet) {
                    ble_gatts_notify_custom(connection, *stream_handle, packet);
                }
            }
            xSemaphoreGive(notify_lock);
        }
    }
}

static esp_err_t start_run(httpd_req_t *request)
{
    char query[32], count_text[12];
    unsigned count = DEFAULT_SAMPLE_COUNT;
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "count", count_text, sizeof(count_text)) == ESP_OK) {
        char *end;
        unsigned long parsed = strtoul(count_text, &end, 10);
        if (end == count_text || *end || parsed < 100 || parsed > MAX_SAMPLE_COUNT) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid count");
        }
        count = (unsigned)parsed;
    }
    taskENTER_CRITICAL(&lock);
    bool ready = subscriber != BLE_HS_CONN_HANDLE_NONE && (!run_id || generated == sample_count);
    uint32_t run = run_id;
    if (ready) {
        run = ++run_id;
        generated = 0;
        sample_count = count;
    }
    taskEXIT_CRITICAL(&lock);
    if (!ready) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "Subscribe to BLE and wait for any previous run to finish");
    }
    char body[100];
    snprintf(body, sizeof(body), "{\"boot\":%" PRIu32 ",\"run\":%" PRIu32 ",\"count\":%u}",
             boot_id, run, count);
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, body);
}

static esp_err_t replay(httpd_req_t *request)
{
    char query[32], cursor[12];
    unsigned after = 0;
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "after", cursor, sizeof(cursor)) == ESP_OK) {
        char *end;
        unsigned long parsed = strtoul(cursor, &end, 10);
        if (end == cursor || *end || parsed > MAX_SAMPLE_COUNT) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid cursor");
        }
        after = (unsigned)parsed;
    }
    uint64_t samples[REPLAY_BATCH];
    taskENTER_CRITICAL(&lock);
    uint32_t run = run_id;
    unsigned produced = generated;
    unsigned n = produced > after ? produced - after : 0;
    if (n > REPLAY_BATCH) {
        n = REPLAY_BATCH;
    }
    for (unsigned i = 0; i < n; ++i) {
        samples[i] = generated_at[after + i];
    }
    taskEXIT_CRITICAL(&lock);

    // The test SoftAP allows one station. Its RSSI is measured by the C6.
    wifi_sta_list_t stations;
    char wifi_rssi[8] = "null";
    if (esp_wifi_ap_get_sta_list(&stations) == ESP_OK && stations.num == 1) {
        snprintf(wifi_rssi, sizeof(wifi_rssi), "%d", stations.sta[0].rssi);
    }
    char json[152 + REPLAY_BATCH * 22];
    int length = snprintf(json, sizeof(json),
                          "{\"boot\":%" PRIu32 ",\"run\":%" PRIu32
                          ",\"generated\":%u,\"first\":%u,\"rssi_period_ms\":%d"
                          ",\"wifi_rssi_dbm\":%s,\"times\":[",
                          boot_id, run, produced, after + 1, RSSI_PERIOD_MS, wifi_rssi);
    for (unsigned i = 0; i < n; ++i) {
        length += snprintf(json + length, sizeof(json) - length, "%s%" PRIu64, i ? "," : "", samples[i]);
    }
    snprintf(json + length, sizeof(json) - length, "]}");
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, json);
}

static esp_err_t stop_ble(httpd_req_t *request)
{
    char query[40], requested_run[12], requested_boot[12];
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "run", requested_run, sizeof(requested_run)) != ESP_OK ||
        httpd_query_key_value(query, "boot", requested_boot, sizeof(requested_boot)) != ESP_OK) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Expected boot and run");
    }

    // Wait for any current submission to NimBLE before acknowledging the stop.
    xSemaphoreTake(notify_lock, portMAX_DELAY);
    taskENTER_CRITICAL(&lock);
    uint32_t run = run_id;
    taskEXIT_CRITICAL(&lock);
    char current_run[12], current_boot[12];
    snprintf(current_run, sizeof(current_run), "%" PRIu32, run);
    snprintf(current_boot, sizeof(current_boot), "%" PRIu32, boot_id);
    bool matches = run && !strcmp(requested_run, current_run) && !strcmp(requested_boot, current_boot);
    if (matches) {
        wifi_run = run;
    }
    xSemaphoreGive(notify_lock);
    if (!matches) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "Test run no longer active");
    }

    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ble_stream_stopped\":true}");
}

void failover_init(httpd_handle_t server, uint32_t boot, uint16_t *value_handle)
{
    boot_id = boot;
    stream_handle = value_handle;
    notify_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(notify_lock ? ESP_OK : ESP_ERR_NO_MEM);
    const httpd_uri_t start = {.uri = "/failover/start", .method = HTTP_POST, .handler = start_run};
    const httpd_uri_t data = {.uri = "/failover", .method = HTTP_GET, .handler = replay};
    const httpd_uri_t stop = {.uri = "/failover/stop-ble", .method = HTTP_POST, .handler = stop_ble};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &start));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &data));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &stop));
    ESP_ERROR_CHECK(xTaskCreate(generate, "failover_data", 4096, NULL, 4, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(sample_rssi, "failover_rssi", 3072, NULL, 4, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

void failover_subscribe(uint16_t connection, uint16_t attribute, uint8_t notify)
{
    if (stream_handle && attribute == *stream_handle) {
        taskENTER_CRITICAL(&lock);
        subscriber = notify ? connection : BLE_HS_CONN_HANDLE_NONE;
        ++subscription_id;
        latest_rssi = RSSI_INVALID;
        rssi_id = 0;
        taskEXIT_CRITICAL(&lock);
    }
}

void failover_disconnect(uint16_t connection)
{
    taskENTER_CRITICAL(&lock);
    if (subscriber == connection) {
        subscriber = BLE_HS_CONN_HANDLE_NONE;
        ++subscription_id;
        latest_rssi = RSSI_INVALID;
        rssi_id = 0;
    }
    taskEXIT_CRITICAL(&lock);
}

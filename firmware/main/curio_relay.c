#include "curio_relay.h"
#include "curio_http.h"
#include "curio_app.h"
#include "curio_clock.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "esp_log.h"
#include "freertos/queue.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUEST_MAX (20 * 1024)
#define BODY_MAX (16 * 1024)
#define SEND_TIMEOUT pdMS_TO_TICKS(5000)

typedef struct {
    cJSON *metadata;
    char *body;
    size_t body_len;
    uint32_t id;
} relay_request_t;

typedef struct relay_connection relay_connection_t;
typedef struct {
    relay_connection_t *connection;
    QueueHandle_t queue;
} relay_worker_t;

struct relay_connection {
    esp_websocket_client_handle_t client;
    char *input;
    size_t input_len;
    atomic_bool stopped;
    SemaphoreHandle_t access_mutex;
    SemaphoreHandle_t done;
    curio_access_config_t sent_access;
    QueueHandle_t queues[2];
    relay_worker_t workers[3];
    unsigned worker_count;
};

static relay_connection_t *connection;
static const char *TAG = "curio_relay";

static esp_err_t sync_access(relay_connection_t *conn)
{
    xSemaphoreTake(conn->access_mutex, portMAX_DELAY);
    curio_access_config_t access;
    xSemaphoreTake(curio_app.mutex, portMAX_DELAY);
    access = curio_app.access;
    xSemaphoreGive(curio_app.mutex);
    esp_err_t result = ESP_OK;
    if (!atomic_load(&conn->stopped) &&
        (strcmp(access.admin_token, conn->sent_access.admin_token) ||
         strcmp(access.collector_token, conn->sent_access.collector_token))) {
        cJSON *json = cJSON_CreateObject();
        char *text = NULL;
        if (json && cJSON_AddStringToObject(json, "admin_token", access.admin_token) &&
            cJSON_AddStringToObject(json, "collector_token", access.collector_token))
            text = cJSON_PrintUnformatted(json);
        if (text) {
            size_t size = strlen(text);
            result = esp_websocket_client_send_text(conn->client, text, size, SEND_TIMEOUT) == size ? ESP_OK : ESP_FAIL;
            if (result == ESP_OK) conn->sent_access = access;
        } else result = ESP_ERR_NO_MEM;
        cJSON_free(text);
        cJSON_Delete(json);
    }
    xSemaphoreGive(conn->access_mutex);
    return result;
}

static void release_request(relay_request_t *request)
{
    cJSON_Delete(request->metadata);
    free(request->body);
}

static esp_err_t respond(relay_connection_t *conn, const relay_request_t *request)
{
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(request->metadata, "method");
    const cJSON *path = cJSON_GetObjectItemCaseSensitive(request->metadata, "path");
    httpd_method_t verb;
    if (!strcmp(method->valuestring, "GET")) verb = HTTP_GET;
    else if (!strcmp(method->valuestring, "PUT")) verb = HTTP_PUT;
    else if (!strcmp(method->valuestring, "POST")) verb = HTTP_POST;
    else verb = HTTP_DELETE;
    curio_http_req_t req = {
        .uri = path->valuestring, .method = verb,
        .headers = cJSON_GetObjectItemCaseSensitive(request->metadata, "headers"),
        .body = request->body, .content_len = request->body_len,
        .response = cJSON_CreateObject(),
    };
    esp_err_t result = ESP_ERR_NO_MEM;
    if (!req.response || !cJSON_AddNumberToObject(req.response, "id", request->id) ||
        !cJSON_AddNumberToObject(req.response, "status", 200) ||
        !cJSON_AddObjectToObject(req.response, "headers")) goto done;
    result = curio_http_dispatch(&req);
    char *json = result == ESP_OK ? cJSON_PrintUnformatted(req.response) : NULL;
    if (json) {
        size_t prefix = strlen(json);
        size_t size = prefix + 1 + req.output_len;
        char *packet = size <= CURIO_RELAY_RESPONSE_MAX ? curio_alloc(size) : NULL;
        if (packet) {
            memcpy(packet, json, prefix);
            packet[prefix] = '\n';
            if (req.output_len) memcpy(packet + prefix + 1, req.output, req.output_len);
            result = sync_access(conn);
            if (result == ESP_OK && !atomic_load(&conn->stopped))
                result = esp_websocket_client_send_bin(conn->client, packet, size, SEND_TIMEOUT) == size ? ESP_OK : ESP_FAIL;
            free(packet);
        } else result = ESP_ERR_NO_MEM;
    } else if (result == ESP_OK) result = ESP_ERR_NO_MEM;
    cJSON_free(json);
done:
    cJSON_Delete(req.response);
    free(req.output);
    return result;
}

static void relay_worker(void *arg)
{
    relay_worker_t *worker = arg;
    relay_connection_t *conn = worker->connection;
    relay_request_t request;
    while (xQueueReceive(worker->queue, &request, portMAX_DELAY) == pdTRUE && request.metadata) {
        if (!atomic_load(&conn->stopped) && respond(conn, &request) != ESP_OK)
            atomic_store(&conn->stopped, true);
        release_request(&request);
    }
    xSemaphoreGive(conn->done);
    vTaskDelete(NULL);
}

static esp_err_t enqueue_request(relay_connection_t *conn)
{
    char *newline = memchr(conn->input, '\n', conn->input_len);
    if (!newline || conn->input_len - (newline + 1 - conn->input) > BODY_MAX) return ESP_ERR_INVALID_SIZE;
    *newline = 0;
    if (!curio_json_valid(conn->input, newline - conn->input)) return ESP_ERR_INVALID_ARG;
    relay_request_t request = {.metadata = cJSON_Parse(conn->input)};
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(request.metadata, "id");
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(request.metadata, "method");
    const cJSON *path = cJSON_GetObjectItemCaseSensitive(request.metadata, "path");
    cJSON *headers = cJSON_GetObjectItemCaseSensitive(request.metadata, "headers");
    esp_err_t result = ESP_ERR_INVALID_ARG;
    if (!cJSON_IsNumber(id) || !(id->valuedouble >= 1 && id->valuedouble <= UINT32_MAX) ||
        id->valuedouble != (uint32_t)id->valuedouble || !cJSON_IsString(method) ||
        !cJSON_IsString(path) || path->valuestring[0] != '/' || !cJSON_IsObject(headers)) goto done;
    request.id = (uint32_t)id->valuedouble;
    request.body_len = conn->input_len - (newline + 1 - conn->input);
    request.body = curio_alloc(request.body_len + 1);
    if (!request.body) { result = ESP_ERR_NO_MEM; goto done; }
    memcpy(request.body, newline + 1, request.body_len);
    request.body[request.body_len] = 0;
    size_t path_len = strcspn(path->valuestring, "?");
    bool collector = !strcmp(method->valuestring, "POST") && path_len == strlen("/api/v2/snapshot") &&
        !strncmp(path->valuestring, "/api/v2/snapshot", path_len);
    if (xQueueSend(conn->queues[collector], &request, 0) == pdTRUE) return ESP_OK;
    char reply[80];
    int size = snprintf(reply, sizeof(reply), "{\"id\":%" PRIu32 ",\"status\":503,\"headers\":{}}\n", request.id);
    result = esp_websocket_client_send_bin(conn->client, reply, size, SEND_TIMEOUT) == size ? ESP_OK : ESP_FAIL;
done:
    release_request(&request);
    return result;
}

static void relay_event(void *arg, esp_event_base_t base, int32_t id, void *event)
{
    relay_connection_t *conn = arg;
    esp_websocket_event_data_t *data = event;
    if (id == WEBSOCKET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "connected");
        return;
    }
    if (id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED || id == WEBSOCKET_EVENT_FINISH) {
        atomic_store(&conn->stopped, true);
        return;
    }
    if (id != WEBSOCKET_EVENT_DATA || atomic_load(&conn->stopped)) return;
    if (data->op_code != 0 && data->op_code != 2) {
        if (data->op_code == 1) atomic_store(&conn->stopped, true);
        return;
    }
    if ((data->op_code == 2 && data->payload_offset == 0 && conn->input_len) ||
        data->data_len < 0 || (size_t)data->data_len > REQUEST_MAX - conn->input_len) {
        atomic_store(&conn->stopped, true);
        return;
    }
    if (data->data_len) memcpy(conn->input + conn->input_len, data->data_ptr, data->data_len);
    conn->input_len += data->data_len;
    if (data->fin && data->payload_offset + data->data_len == data->payload_len) {
        if (enqueue_request(conn) != ESP_OK) atomic_store(&conn->stopped, true);
        conn->input_len = 0;
    }
}

static void destroy_connection(relay_connection_t *conn)
{
    atomic_store(&conn->stopped, true);
    if (conn->client) esp_websocket_client_stop(conn->client);
    relay_request_t request;
    for (unsigned i = 0; i < 2; i++)
        if (conn->queues[i])
            while (xQueueReceive(conn->queues[i], &request, 0) == pdTRUE) release_request(&request);
    request = (relay_request_t){0};
    for (unsigned i = 0; i < conn->worker_count; i++)
        xQueueSend(conn->workers[i].queue, &request, portMAX_DELAY);
    for (unsigned i = 0; i < conn->worker_count; i++) xSemaphoreTake(conn->done, portMAX_DELAY);
    if (conn->client) esp_websocket_client_destroy(conn->client);
    for (unsigned i = 0; i < 2; i++) if (conn->queues[i]) vQueueDelete(conn->queues[i]);
    if (conn->access_mutex) vSemaphoreDelete(conn->access_mutex);
    if (conn->done) vSemaphoreDelete(conn->done);
    free(conn->input);
    free(conn);
}

void curio_relay_update(const curio_relay_config_t *config, bool connected)
{
    if (connection && (!connected || atomic_load(&connection->stopped))) {
        destroy_connection(connection);
        connection = NULL;
    }
    // SDK callbacks hold its websocket lock and never take access_mutex.
    if (connection && esp_websocket_client_is_connected(connection->client) && sync_access(connection) != ESP_OK)
        atomic_store(&connection->stopped, true);
    if (connection || !connected || !config->url[0] || !config->token[0] ||
        (config->verify_tls && curio_clock_now() < 1704067200)) return;
    relay_connection_t *conn = calloc(1, sizeof(*conn));
    if (!conn) return;
    atomic_init(&conn->stopped, false);
    conn->input = curio_alloc(REQUEST_MAX);
    conn->access_mutex = xSemaphoreCreateMutex();
    conn->done = xSemaphoreCreateCounting(3, 0);
    conn->queues[0] = xQueueCreate(4, sizeof(relay_request_t));
    conn->queues[1] = xQueueCreate(4, sizeof(relay_request_t));
    if (!conn->input || !conn->access_mutex || !conn->done || !conn->queues[0] || !conn->queues[1]) goto failed;
    for (unsigned i = 0; i < 3; i++) {
        conn->workers[i] = (relay_worker_t){.connection = conn, .queue = conn->queues[i != 0]};
        if (xTaskCreate(relay_worker, i ? "relay_collector" : "relay_admin", 10240,
                        &conn->workers[i], 5, NULL) != pdPASS) goto failed;
        conn->worker_count++;
    }
    char headers[160];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", config->token);
    esp_websocket_client_config_t options = {
        .uri = config->url, .headers = headers,
        .crt_bundle_attach = config->verify_tls ? esp_crt_bundle_attach : NULL,
        .skip_cert_common_name_check = !config->verify_tls,
        .disable_auto_reconnect = true, .network_timeout_ms = 5000,
        .ping_interval_sec = 20, .pingpong_timeout_sec = 10,
        .buffer_size = 2048, .task_stack = 6144,
    };
    conn->client = esp_websocket_client_init(&options);
    if (conn->client && esp_websocket_register_events(conn->client, WEBSOCKET_EVENT_ANY, relay_event, conn) == ESP_OK &&
        esp_websocket_client_start(conn->client) == ESP_OK) {
        connection = conn;
        return;
    }
failed:
    destroy_connection(conn);
    ESP_LOGW(TAG, "start failed");
}

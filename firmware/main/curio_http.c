#include "curio_http.h"
#include "esp_heap_caps.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

esp_err_t curio_http_req_get_hdr_value_str(curio_http_req_t *req, const char *name, char *value, size_t size)
{
    if (req->local) return httpd_req_get_hdr_value_str(req->local, name, value, size);
    const cJSON *item;
    cJSON_ArrayForEach(item, req->headers) {
        if (!item->string || strcasecmp(item->string, name) || !cJSON_IsString(item)) continue;
        if (strlen(item->valuestring) >= size) return ESP_ERR_INVALID_SIZE;
        strcpy(value, item->valuestring);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

int curio_http_req_recv(curio_http_req_t *req, char *buffer, size_t size)
{
    if (req->local) return httpd_req_recv(req->local, buffer, size);
    if (size > req->content_len - req->read) size = req->content_len - req->read;
    memcpy(buffer, req->body + req->read, size);
    req->read += size;
    return size;
}

esp_err_t curio_http_resp_set_status(curio_http_req_t *req, const char *status)
{
    if (req->local) return httpd_resp_set_status(req->local, status);
    cJSON *item = cJSON_GetObjectItemCaseSensitive(req->response, "status");
    cJSON_SetNumberValue(item, atoi(status));
    return ESP_OK;
}

esp_err_t curio_http_resp_set_hdr(curio_http_req_t *req, const char *name, const char *value)
{
    if (req->local) return httpd_resp_set_hdr(req->local, name, value);
    cJSON *headers = cJSON_GetObjectItemCaseSensitive(req->response, "headers");
    cJSON_DeleteItemFromObjectCaseSensitive(headers, name);
    return cJSON_AddStringToObject(headers, name, value) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t curio_http_resp_set_type(curio_http_req_t *req, const char *type)
{
    if (req->local) return httpd_resp_set_type(req->local, type);
    return curio_http_resp_set_hdr(req, "Content-Type", type);
}

esp_err_t curio_http_resp_send_chunk(curio_http_req_t *req, const char *body, ssize_t size)
{
    if (req->local) return httpd_resp_send_chunk(req->local, body, size);
    if (size == HTTPD_RESP_USE_STRLEN) size = strlen(body);
    if (size < 0 || (size_t)size > CURIO_RELAY_RESPONSE_MAX - req->output_len) return ESP_ERR_INVALID_SIZE;
    if (!size) return ESP_OK;
    char *output = heap_caps_realloc(req->output, req->output_len + size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!output) return ESP_ERR_NO_MEM;
    req->output = output;
    memcpy(output + req->output_len, body, size);
    req->output_len += size;
    return ESP_OK;
}

esp_err_t curio_http_resp_send(curio_http_req_t *req, const char *body, ssize_t size)
{
    if (req->local) return httpd_resp_send(req->local, body, size);
    return curio_http_resp_send_chunk(req, body, size);
}

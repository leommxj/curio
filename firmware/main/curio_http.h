#pragma once
#include "esp_http_server.h"
#include "cJSON.h"

#define CURIO_RELAY_RESPONSE_MAX (256 * 1024)
typedef struct {
    httpd_req_t *local;
    const char *uri;
    httpd_method_t method;
    size_t content_len;
    const char *body;
    size_t read;
    cJSON *headers;
    cJSON *response;
    char *output;
    size_t output_len;
} curio_http_req_t;

typedef struct {
    const char *uri;
    httpd_method_t method;
    esp_err_t (*handler)(curio_http_req_t *);
} curio_http_route_t;

esp_err_t curio_http_dispatch(curio_http_req_t *req);
esp_err_t curio_http_req_get_hdr_value_str(curio_http_req_t *req, const char *name, char *value, size_t size);
int curio_http_req_recv(curio_http_req_t *req, char *buffer, size_t size);
esp_err_t curio_http_resp_set_status(curio_http_req_t *req, const char *status);
esp_err_t curio_http_resp_set_type(curio_http_req_t *req, const char *type);
esp_err_t curio_http_resp_set_hdr(curio_http_req_t *req, const char *name, const char *value);
esp_err_t curio_http_resp_send(curio_http_req_t *req, const char *body, ssize_t size);
esp_err_t curio_http_resp_send_chunk(curio_http_req_t *req, const char *body, ssize_t size);

#include "curio_config_model.h"
#include "cJSON.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../firmware/modules/widgets/agents/config.h"
#include "../../firmware/modules/widgets/status/config.h"
#include "../../firmware/modules/alerts/agent_done/config.h"
#include "../../firmware/modules/alerts/metric_high/config.h"
#include "../../firmware/modules/alerts/host_offline/config.h"

static const char *minimal =
    "access:\n  admin_token: example-admin-token-0001\n  collector_token: example-collector-token-0001\n"
    "screen:\n  pages:\n    - id: home\n      widgets:\n        - type: agents\n          at: [0, 0]\n          size: [4, 6]\n";
static curio_config_t config;
static unsigned allocations, fail_at;
static void *limited_alloc(size_t size) { return ++allocations == fail_at ? NULL : malloc(size); }


static void test_defaults(void)
{
    char error[80];
    assert(curio_config_parse(minimal, strlen(minimal), &config, error, sizeof(error)) && !*error);
    assert(config.device.brightness == 75 && config.device.rotation == 0 && !config.device.auto_rotate);
    assert(!config.network.wifi_count && !strcmp(config.network.hostname, "curio"));
    assert(!*config.tls.certificate && !*config.tls.private_key);
    assert(config.display.page_count == 1 && !strcmp(config.display.default_page, "home"));
    curio_widget_config_t *w = &config.display.pages[0].widgets[0];
    assert(!strcmp(w->id, "agents-1") && !strcmp(w->title, "Agents") && w->col == 0 && w->row == 0 && w->cols == 4 && w->rows == 6);
    assert(((curio_agents_config_t *)w->options)->all_hosts && ((curio_agents_config_t *)w->options)->auto_page && !strcmp(((curio_agents_config_t *)w->options)->source_id, "herdr") && ((curio_agents_config_t *)w->options)->filter == CURIO_FILTER_ALL);
    assert(config.alerts.volume == 35 && config.alerts.vibration_strength == 60 && !config.alerts.rule_count && !config.alerts.flash_enabled);
    char *yaml = curio_config_yaml(&config);
    assert(yaml && !strstr(yaml, "revision") && strstr(yaml, "admin_token:") && strstr(yaml, "vibration_strength: 60") && strstr(yaml, "flash_enabled: false") && !strstr(yaml, "flash:") && !strstr(yaml, "vibrate:"));
    assert(strstr(yaml, "at: [0, 0]") && strstr(yaml, "size: [4, 6]") && !strstr(yaml, "slot:") && !strstr(yaml, "layout:"));
    assert(!strstr(yaml, "auto_page:") && !strstr(yaml, "source:") && !strstr(yaml, "hosts:"));
    assert(!strstr(yaml, "network:") && !strstr(yaml, "tls:"));
    assert(curio_config_parse(yaml, strlen(yaml), &config, error, sizeof(error)));
    cJSON_free(yaml);
}
static void test_roundtrip(void)
{
    const char *yaml =
      "version: 1\naccess: {admin_token: '1234567890123456', collector_token: abcdefghijklmnop}\n"
      "device: {brightness: 0, rotation: 270, auto_rotate: true}\n"
      "screen:\n  default_page: stats\n  pages:\n"
      "  - id: home\n    title: '主页: 状态'\n    widgets:\n"
      "    - {id: team, type: agents, at: [1, 2], size: [3, 4], source: custom, hosts: [one, two], filter: attention, auto_page: false, project: 'true', agent: '123'}\n"
      "  - id: stats\n    widgets:\n"
      "    - {type: metric, at: [3, 5], size: [1, 1], host: one, source: system.memory, key: usage_pct, unit: percent}\n"
      "    - {type: machine, at: [0, 0], size: [2, 2], host: one}\n"
      "    - {type: status, at: [2, 0], size: [2, 2], host: one, source: service.api}\n"
      "alerts:\n  volume: 0\n  vibration_strength: 0\n  flash_enabled: true\n  rules:\n"
      "  - {type: agent_done, duration: 0, flash: true, vibrate: true, sound: false, include_idle: false}\n"
      "  - {type: metric_high, host: one, source: system.memory, key: usage_pct, unit: percent, threshold: 90, recover: 80}\n"
      "  - {type: host_offline, enabled: false}\n";
    assert(curio_config_parse(yaml, strlen(yaml), &config, NULL, 0));
    char *emitted = curio_config_yaml(&config);
    assert(emitted && strlen(emitted) < CURIO_CONFIG_MAX_BYTES);
    assert(curio_config_parse(emitted, strlen(emitted), &config, NULL, 0));
    assert(config.alerts.rules[0].display_s == 0 && config.alerts.rules[0].vibrate && !config.alerts.rules[0].sound && !((agent_done_options_t *)config.alerts.rules[0].options)->include_idle && config.alerts.vibration_strength == 0);
    assert(config.alerts.flash_enabled && config.alerts.rules[0].flash && !config.alerts.rules[1].flash);
    assert(((metric_high_options_t *)config.alerts.rules[1].options)->hold_s == 60 && config.alerts.rules[1].display_s == 10);
    assert(((host_offline_options_t *)config.alerts.rules[2].options)->hold_s == 30 && !config.alerts.rules[2].enabled);
    const curio_widget_config_t *status = &config.display.pages[1].widgets[2];
    assert(status->type == curio_widget_type_find("status") && !strcmp(status->title, "Status"));
    assert(!strcmp(((curio_status_config_t *)status->options)->host_id, "one") && !strcmp(((curio_status_config_t *)status->options)->source_id, "service.api"));
    const curio_agents_config_t *agents = config.display.pages[0].widgets[0].options;
    assert(!strcmp(config.display.pages[0].title, "主页: 状态") && !strcmp(agents->source_id, "custom") && agents->host_count == 2 && !agents->auto_page);
    assert(!strcmp(agents->project, "true") && !strcmp(agents->agent, "123") && agents->filter == CURIO_FILTER_ATTENTION);
    char *again = curio_config_yaml(&config);
    assert(again && !strcmp(emitted, again));
    cJSON_free(again);
    assert(strstr(emitted, "duration: 0") && !strstr(emitted, "duration: 10"));
    cJSON_free(emitted);
}
static bool parse_extra(const char *suffix)
{
    size_t n = strlen(minimal) + strlen(suffix);
    char *yaml = malloc(n + 1);
    assert(yaml);
    strcpy(yaml, minimal);
    strcat(yaml, suffix);
    char error[80];
    bool ok = curio_config_parse(yaml, n, &config, error, sizeof(error));
    assert(ok || *error);
    free(yaml);
    return ok;
}
static void reject(const char *suffix)
{
    char *before = curio_config_yaml(&config);
    assert(before && !parse_extra(suffix));
    char *again = curio_config_yaml(&config);
    assert(again && !strcmp(before, again));
    cJSON_free(before);
    cJSON_free(again);
}
static void test_invalid(void)
{
    const char *bad[] = {
      "alerts: {flash_enabled: 1}\n", "alerts: {flash_enabled: 'true'}\n", "alerts: {flash_enabled: null}\n",
      "alerts: {rules: [{type: agent_done, flash: 1}]}\n", "alerts: {rules: [{type: host_offline, flash: 'true'}]}\n",
      "alerts: {rules: [{type: metric_high, host: h, source: s, key: k, unit: percent, threshold: 90, recover: 80, flash: null}]}\n",
      "unknown: 1\n", "version: 2\n", "version: 1\nversion: 1\n", "device: {brightness: 101}\n",
      "device: {rotation: 45}\n", "device: {auto_rotate: yes}\n", "device: {rotation: '90'}\n",
      "device: {brightness: 50, brightness: 60}\n", "device: {extra: 0}\n",
      "alerts: {rules: [{type: metric_high}]}\n", "alerts: {rules: [{type: host_offline, duration: -1}]}\n",
      "alerts: {rules: [{type: host_offline, hold: 4}]}\n", "alerts: {rules: [{type: agent_done, extra: true}]}\n",
      "device: &shared {brightness: 50}\n", "device: !!map {brightness: 50}\n", "device: *shared\n",
      "---\nother: document\n", "alerts: {volume: .inf}\n", "alerts: {volume: null}\n", "alerts: {vibration_strength: 101}\n", "alerts: {vibration_strength: -1}\n", "alerts: {vibration_strength: 1.5}\n", "alerts: {vibration_strength: '60'}\n", "alerts: {vibration_strength: true}\n", "alerts: {rules: [{type: agent_done, vibrate: 1}]}\n", "alerts: {rules: [{type: host_offline, vibrate: 'true'}]}\n", "alerts: {rules: [{type: metric_high, host: h, source: s, key: k, unit: percent, threshold: 90, recover: 80, vibrate: null}]}\n"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) reject(bad[i]);
    assert(!curio_config_parse(minimal, CURIO_CONFIG_MAX_BYTES + 1, &config, NULL, 0));
    const char *invalid[] = {
      "access: {admin_token: short, collector_token: abcdefghijklmnop}\nscreen: {pages: []}\n",
      "access: {admin_token: 'abcdefgh ijklmnop', collector_token: abcdefghijklmnop}\nscreen: {pages: []}\n",
      "access: {admin_token: abcdefghijklmnop, collector_token: abcdefghijklmnop}\nscreen: {pages: [{id: p, widgets: [{type: machine}]}]}\n",
      "access: {admin_token: abcdefghijklmnop, collector_token: abcdefghijklmnop}\nscreen: {pages: [{id: p, widgets: [{type: agents, unknown: true}]}]}\n"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) assert(!curio_config_parse(invalid[i], strlen(invalid[i]), &config, NULL, 0));
    const char *tokens[] = {"short", "abcdefgh ijklmnop", "abcdefghijklmno\x7f"};
    for (size_t i = 0; i < sizeof(tokens) / sizeof(*tokens); i++) {
        strcpy(config.access.admin_token, tokens[i]);
        assert(!curio_config_yaml(&config));
    }
    assert(curio_config_parse(minimal, strlen(minimal), &config, NULL, 0));
    curio_widget_config_t *widget = &config.display.pages[0].widgets[0];
    const curio_widget_type_t *registered = widget->type;
    curio_widget_type_t unknown = *registered;
    unknown.id = "unregistered";
    widget->type = &unknown;
    assert(!curio_config_yaml(&config));
    widget->type = registered;
    const char *titles[] = {"\xff", "\xed\xa0\x80", "\xf4\x90\x80\x80"};
    for (size_t i = 0; i < sizeof(titles) / sizeof(*titles); i++) {
        strcpy(config.display.pages[0].title, titles[i]);
        assert(!curio_config_yaml(&config));
    }
}

static void test_network_tls(void)
{
    const char *yaml =
        "network: {hostname: curio-desk, wifi: [{ssid: '工作室 WiFi', password: 'password123'}, {ssid: Guest}], relay: {url: 'wss://192.0.2.10:8443/relay', token: relay-token-123456}}\n"
        "tls:\n"
        "  certificate: |\n"
        "    -----BEGIN CERTIFICATE-----\n"
        "    example-certificate\n"
        "    -----END CERTIFICATE-----\n"
        "  private_key: |\n"
        "    -----BEGIN PRIVATE KEY-----\n"
        "    example-key\n"
        "    -----END PRIVATE KEY-----\n";
    assert(parse_extra(yaml));
    assert(config.network.wifi_count == 2 && !strcmp(config.network.wifi[0].ssid, "工作室 WiFi") &&
           !strcmp(config.network.wifi[0].password, "password123") &&
           !strcmp(config.network.wifi[1].ssid, "Guest") && !*config.network.wifi[1].password);
    assert(!strcmp(config.network.hostname, "curio-desk"));
    assert(!strcmp(config.network.relay.url, "wss://192.0.2.10:8443/relay") && !config.network.relay.verify_tls);
    assert(strstr(config.tls.certificate, "example-certificate\n"));
    char *out = curio_config_yaml(&config);
    assert(out && strstr(out, "certificate: |") && strstr(out, "private_key: |") &&
           strstr(out, "wifi:\n") && strstr(out, "ssid: Guest"));
    assert(curio_config_parse(out, strlen(out), &config, NULL, 0));
    char *again = curio_config_yaml(&config);
    assert(again && !strcmp(out, again));
    cJSON_free(again);
    cJSON_free(out);

    const char *invalid[] = {
        "network: {relay: {url: 'https://192.0.2.10/relay', token: relay-token-123456}}\n",
        "network: {relay: {url: 'wss:///relay', token: relay-token-123456}}\n",
        "network: {relay: {url: 'wss://192.0.2.10/relay', token: short}}\n",
        "network: {relay: {url: 'wss://192.0.2.10/relay', token: relay-token-123456, verify_tls: wrong}}\n",
        "network: null\n", "network: {ssid: old}\n", "network: {wifi: null}\n",
        "network: {wifi: bad}\n", "network: {wifi: [null]}\n",
        "network: {wifi: [{}]}\n", "network: {wifi: [{ssid: ''}]}\n",
        "network: {wifi: [{ssid: true}]}\n", "network: {wifi: [{ssid: 123}]}\n",
        "network: {wifi: [{ssid: abc, password: short}]}\n",
        "network: {wifi: [{ssid: abc, password: true}]}\n",
        "network: {wifi: [{ssid: abc, extra: x}]}\n",
        "network: {wifi: [{ssid: abc}, {ssid: abc}]}\n",
        "network: {wifi: [{ssid: a}, {ssid: b}, {ssid: c}, {ssid: d}, {ssid: e}]}\n",
        "network: {hostname: ''}\n",
        "network: {hostname: -curio}\n", "network: {hostname: curio-}\n",
        "network: {hostname: curio.local}\n", "network: {hostname: curio_name}\n",
        "network: {extra: value}\n", "tls: null\n", "tls: {}\n",
        "tls: {certificate: cert}\n", "tls: {private_key: key}\n",
        "tls: {certificate: '', private_key: key}\n",
        "tls: {certificate: cert, private_key: ''}\n",
        "tls: {certificate: cert, private_key: key, extra: x}\n"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) reject(invalid[i]);

    assert(parse_extra("network: {relay: {url: 'wss://relay.example:8443/relay', token: relay-token-123456, verify_tls: true}}\n"));
    assert(config.network.relay.verify_tls);
    assert(parse_extra("network: {wifi: []}\n"));
    assert(config.network.wifi_count == 0 && !*config.network.relay.url);
    assert(parse_extra("network: {wifi: [{ssid: one}, {ssid: two}, {ssid: three}, {ssid: four}]}\n"));
    assert(config.network.wifi_count == CURIO_WIFI_MAX_NETWORKS);

    char suffix[2300];
    char value[2100];
    memset(value, 'a', sizeof(value));
    value[32] = 0;
    snprintf(suffix, sizeof(suffix), "network: {wifi: [{ssid: '%s'}]}\n", value);
    assert(parse_extra(suffix));
    value[32] = 'a'; value[33] = 0;
    snprintf(suffix, sizeof(suffix), "network: {wifi: [{ssid: '%s'}]}\n", value);
    reject(suffix);
    memset(value, 'a', sizeof(value));
    value[63] = 0;
    snprintf(suffix, sizeof(suffix), "network: {wifi: [{ssid: radio, password: '%s'}]}\n", value);
    assert(parse_extra(suffix));
    value[63] = 'a'; value[64] = 0;
    snprintf(suffix, sizeof(suffix), "network: {wifi: [{ssid: radio, password: '%s'}]}\n", value);
    assert(parse_extra(suffix));
    assert(!strcmp(config.network.wifi[0].password, value));
    value[0] = 'g';
    snprintf(suffix, sizeof(suffix), "network: {wifi: [{ssid: radio, password: '%s'}]}\n", value);
    reject(suffix);
    value[0] = 'a'; value[64] = 'a'; value[65] = 0;
    snprintf(suffix, sizeof(suffix), "network: {wifi: [{ssid: radio, password: '%s'}]}\n", value);
    reject(suffix);
    memset(value, 'a', sizeof(value)); value[2048] = 0;
    snprintf(suffix, sizeof(suffix), "tls: {certificate: '%s', private_key: key}\n", value);
    reject(suffix);
}
static void test_static_ipv4(void)
{
    const char *valid = "network: {wifi: [{ssid: Static, ipv4: {address: 192.168.1.50, netmask: 255.255.255.0, gateway: 192.168.1.1, dns: 1.1.1.1}}, {ssid: DHCP}]}\n";
    assert(parse_extra(valid));
    assert(!strcmp(config.network.wifi[0].ipv4.address, "192.168.1.50") && !config.network.wifi[1].ipv4.address[0]);
    char *yaml = curio_config_yaml(&config);
    assert(yaml && strstr(yaml, "ipv4:") && curio_config_parse(yaml, strlen(yaml), &config, NULL, 0));
    assert(!strcmp(config.network.wifi[0].ipv4.dns, "1.1.1.1"));
    cJSON_free(yaml);
    const char *invalid[] = {
        "null", "{}", "{address: '', netmask: '', gateway: '', dns: ''}",
        "{address: 192.168.1.50, netmask: 255.255.255.0, gateway: 192.168.1.1}",
        "{address: 192.168.01.50, netmask: 255.255.255.0, gateway: 192.168.1.1, dns: 1.1.1.1}",
        "{address: 192.168.1.256, netmask: 255.255.255.0, gateway: 192.168.1.1, dns: 1.1.1.1}",
        "{address: 192.168.1.0, netmask: 255.255.255.0, gateway: 192.168.1.1, dns: 1.1.1.1}",
        "{address: 192.168.1.255, netmask: 255.255.255.0, gateway: 192.168.1.1, dns: 1.1.1.1}",
        "{address: 192.168.1.50, netmask: 255.0.255.0, gateway: 192.168.1.1, dns: 1.1.1.1}",
        "{address: 192.168.1.50, netmask: 255.255.255.254, gateway: 192.168.1.51, dns: 1.1.1.1}",
        "{address: 192.168.1.50, netmask: 255.255.255.0, gateway: 192.168.2.1, dns: 1.1.1.1}",
        "{address: 192.168.1.50, netmask: 255.255.255.0, gateway: 192.168.1.50, dns: 1.1.1.1}",
        "{address: 192.168.1.50, netmask: 255.255.255.0, gateway: 192.168.1.1, dns: 127.0.0.1}",
        "{address: 224.0.0.50, netmask: 255.255.255.0, gateway: 224.0.0.1, dns: 1.1.1.1}"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        char extra[400];
        snprintf(extra, sizeof(extra), "network: {wifi: [{ssid: Static, ipv4: %s}]}\n", invalid[i]);
        reject(extra);
    }
}
static void test_grid_fields(void)
{
    const char *invalid_widgets[] = {
        "type: agents, size: [4, 6]",
        "type: agents, at: [0, 0]",
        "type: agents, at: [0, 0], size: [4, 6], slot: 2",
        "type: agents, at: [0], size: [4, 6]",
        "type: agents, at: [0, 0, 0], size: [4, 6]",
        "type: agents, at: [0, 0], size: [4]",
        "type: agents, at: [0, 0], size: [4, 6, 1]",
        "type: agents, at: [0, '0'], size: [4, 6]",
        "type: agents, at: [false, 0], size: [4, 6]",
        "type: agents, at: [null, 0], size: [4, 6]",
        "type: agents, at: [0.5, 0], size: [3, 3]",
        "type: agents, at: [-1, 0], size: [3, 3]",
        "type: agents, at: [4294967295, 0], size: [3, 3]",
        "type: agents, at: [0, 0], size: [3, 3.5]",
        "type: agents, at: [0, 0], size: [3, '3']",
        "type: agents, at: [0, 0], size: [0, 0]",
        "type: agents, at: [0, 0], size: [2, 3]",
        "type: agents, at: [0, 0], size: [3, 2]",
        "type: agents, at: [2, 0], size: [3, 3]",
        "type: agents, at: [0, 4], size: [3, 3]",
        "type: agents, at: [0, 0], size: [5, 6]",
        "type: machine, host: one, at: [0, 0], size: [1, 2]",
        "type: machine, host: one, at: [0, 0], size: [2, 1]",
        "type: metric, host: one, source: system.cpu, key: usage_pct, at: [0, 0], size: [0, 1]",
        "type: status, host: one, at: [0, 0], size: [1, 1]",
        "type: status, source: service.api, at: [0, 0], size: [1, 1]",
        "type: status, host: one, source: service.api, key: state, at: [0, 0], size: [1, 1]",
        "type: status, host: one, source: service.api, unit: number, at: [0, 0], size: [1, 1]",
    };
    char yaml[2048];
    const char *access = "access: {admin_token: abcdefghijklmnop, collector_token: abcdefghijklmnop}\n";
    for (size_t i = 0; i < sizeof(invalid_widgets) / sizeof(*invalid_widgets); i++) {
        snprintf(yaml, sizeof(yaml), "%sscreen: {pages: [{id: home, widgets: [{%s}]}]}\n", access, invalid_widgets[i]);
        assert(!curio_config_parse(yaml, strlen(yaml), &config, NULL, 0));
    }
    const char *invalid_pages[] = {
        "{id: home, layout: focus, widgets: []}",
        "{id: home, layout: grid, widgets: []}",
        "{id: home, widgets: [{type: agents, at: [0, 0], size: [3, 3]}, {type: machine, host: one, at: [2, 2], size: [2, 2]}]}",
        "{id: home, widgets: [{id: same, type: agents, at: [0, 0], size: [3, 3]}, {id: same, type: agents, at: [0, 3], size: [3, 3]}]}",
    };
    for (size_t i = 0; i < sizeof(invalid_pages) / sizeof(*invalid_pages); i++) {
        snprintf(yaml, sizeof(yaml), "%sscreen: {pages: [%s]}\n", access, invalid_pages[i]);
        assert(!curio_config_parse(yaml, strlen(yaml), &config, NULL, 0));
    }
    snprintf(yaml, sizeof(yaml), "%sscreen: {pages: [{id: home, widgets: ["
        "{id: upper, type: agents, at: [0, 0], size: [3, 3]},"
        "{id: lower, type: agents, at: [0, 3], size: [3, 3]},"
        "{type: metric, host: one, source: system.cpu, key: usage_pct, at: [3, 0], size: [1, 6]}]}]}\n", access);
    assert(curio_config_parse(yaml, strlen(yaml), &config, NULL, 0));
    char *emitted = curio_config_yaml(&config);
    assert(emitted && strstr(emitted, "at: [0, 3]") && strstr(emitted, "size: [1, 6]"));
    assert(curio_config_parse(emitted, strlen(emitted), &config, NULL, 0));
    cJSON_free(emitted);
}
static void test_allocation_failure(void)
{
    cJSON_Hooks hooks = {limited_alloc, free};
    for (unsigned i = 1; i <= 50; i++) {
        char *before = curio_config_yaml(&config);
        assert(before);
        allocations = 0; fail_at = i;
        cJSON_InitHooks(&hooks);
        bool ok = curio_config_parse(minimal, strlen(minimal), &config, NULL, 0);
        cJSON_InitHooks(NULL);
        char *again = curio_config_yaml(&config);
        assert(again && (ok || !strcmp(before, again)));
        cJSON_free(before);
        cJSON_free(again);
    }
    assert(curio_config_parse(minimal, strlen(minimal), &config, NULL, 0));
    for (unsigned i = 1; i <= 50; i++) {
        allocations = 0; fail_at = i;
        cJSON_InitHooks(&hooks);
        char *yaml = curio_config_yaml(&config);
        cJSON_free(yaml);
        cJSON_InitHooks(NULL);
    }
}

static void test_clock(void)
{
    const char *prefix = "access: {admin_token: '1234567890123456', collector_token: abcdefghijklmnop}\nscreen: {pages: [{id: home, widgets: [{type: clock, at: [0, 0], size: [1, 1]";
    char yaml[1024];
    snprintf(yaml, sizeof(yaml), "%s}]}]}\n", prefix);
    assert(curio_config_parse(yaml, strlen(yaml), &config, NULL, 0));
    assert(!*config.display.pages[0].widgets[0].title);
    assert(!strcmp(config.device.ntp_server, "pool.ntp.org"));
    char *defaults = curio_config_yaml(&config);
    assert(defaults && !strstr(defaults, "utc_offset:") && !strstr(defaults, "seconds:") &&
           !strstr(defaults, "title:") && !strstr(defaults, "ntp_server:"));
    cJSON_free(defaults);
    strcpy(config.display.pages[0].widgets[0].title, "Office");
    char *custom = curio_config_yaml(&config);
    assert(custom && curio_config_parse(custom, strlen(custom), &config, NULL, 0));
    assert(!strcmp(config.display.pages[0].widgets[0].title, "Office"));
    cJSON_free(custom);
    snprintf(yaml, sizeof(yaml), "%s}]}]}\ndevice: {ntp_server: time.example.com}\n", prefix);
    assert(curio_config_parse(yaml, strlen(yaml), &config, NULL, 0));
    char *out = curio_config_yaml(&config);
    assert(out && strstr(out, "ntp_server: time.example.com"));
    cJSON_free(out);
    const char *servers[] = {"192.168.1.1", "2001:db8::1", "", "http://host", "some host", " host", "时间.example"};
    for (size_t i = 0; i < sizeof(servers) / sizeof(*servers); i++) {
        snprintf(yaml, sizeof(yaml), "%s}]}]}\ndevice: {ntp_server: '%s'}\n", prefix, servers[i]);
        assert(curio_config_parse(yaml, strlen(yaml), &config, NULL, 0) == (i < 2));
        strcpy(config.device.ntp_server, servers[i]);
        out = curio_config_yaml(&config);
        assert((out != NULL) == (i < 2));
        cJSON_free(out);
    }
}

int main(void)
{
    test_clock(); test_defaults(); test_roundtrip(); test_invalid(); test_network_tls(); test_static_ipv4(); test_grid_fields(); test_allocation_failure();
    curio_config_free(&config);
    puts("config tests passed");
}

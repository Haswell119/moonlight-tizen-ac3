#include "network_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define ML_NET_ERR_ARGUMENT       -1
#define ML_NET_ERR_APP_LIST       -2
#define ML_NET_ERR_NO_APPS        -3
#define ML_NET_ERR_BASELINE       -4
#define ML_NET_ERR_MEMORY         -5
#define ML_NET_ERR_URL            -6
#define ML_NET_MAX_BINARY_RESPONSE_BYTES (4U * 1024U * 1024U)

typedef struct test_state {
    const ml_network_test_config *config;
    const ml_network_test_callbacks *cb;
    uint32_t *app_ids;
    size_t app_count;
    uint32_t *baseline_ids;
    size_t baseline_count;
    double *pass_rates;
    size_t pass_rate_count;
    size_t pass_rate_capacity;
    uint64_t baseline_bytes;
    uint32_t baseline_errors;
    uint64_t total_bytes;
    uint64_t successful_requests;
    uint64_t failed_requests;
    double latency_total_ms;
    uint64_t latency_samples;
    uint64_t pass_bytes;
    double pass_started_at;
    double started_at;
    int measurement_started;
    double deadline;
    uint64_t pass_count;
} test_state;

static double now_ms(test_state *s) {
    return s->cb->now_ms ? s->cb->now_ms(s->cb->userdata) : 0;
}

static int cancelled(test_state *s) {
    return s->cb->is_cancelled && s->cb->is_cancelled(s->cb->userdata);
}

static void emit(test_state *s, ml_network_test_event_type event,
                 int completed, int was_cancelled, int error_code,
                 const char *error_message, uint32_t current_asset) {
    ml_network_test_progress p;
    double now = now_ms(s);
    double elapsed = s->measurement_started && now >= s->started_at ? now - s->started_at : 0.0;
    if (s->measurement_started && elapsed < 1.0) elapsed = 1.0;
    memset(&p, 0, sizeof(p));
    p.event = event;
    p.completed = completed;
    p.cancelled = was_cancelled;
    p.measurement_started = s->measurement_started;
    p.elapsed_ms = elapsed;
    p.bytes = s->total_bytes;
    p.successful_requests = s->successful_requests;
    p.failed_requests = s->failed_requests;
    p.average_mbps = elapsed ? (double)s->total_bytes * 8.0 / ((double)elapsed * 1000.0) : 0.0;
    p.average_latency_ms = s->latency_samples
        ? s->latency_total_ms / (double)s->latency_samples : -1.0;
    p.min_pass_mbps = 0.0;
    p.max_pass_mbps = 0.0;
    if (s->pass_rate_count) {
        size_t i;
        p.min_pass_mbps = s->pass_rates[0];
        p.max_pass_mbps = s->pass_rates[0];
        for (i = 1; i < s->pass_rate_count; ++i) {
            if (s->pass_rates[i] < p.min_pass_mbps) p.min_pass_mbps = s->pass_rates[i];
            if (s->pass_rates[i] > p.max_pass_mbps) p.max_pass_mbps = s->pass_rates[i];
        }
    }
    p.pass_count = s->pass_count;
    p.baseline_bytes = s->baseline_bytes;
    p.baseline_asset_count = (uint32_t)s->baseline_count;
    p.baseline_errors = s->baseline_errors;
    p.current_asset = current_asset;
    p.total_assets = event == ML_NETWORK_TEST_EVENT_BASELINE
        ? (uint32_t)s->app_count : (uint32_t)s->baseline_count;
    p.error_code = error_code;
    p.error_message = error_message;
    if (s->cb->on_progress) s->cb->on_progress(s->cb->userdata, &p);
}

static char *make_uid_query(test_state *s) {
    static const char uuid_pattern[] = "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx";
    static const char hex[] = "0123456789abcdef";
    unsigned char random_values[31];
    char uuid[37];
    char *query;
    size_t i, random_index = 0;
    size_t unique_id_length = strlen(s->config->unique_id);
    size_t query_length;

    if (!s->cb->random_bytes ||
        s->cb->random_bytes(s->cb->userdata, random_values, sizeof(random_values)) != 0)
        return NULL;
    for (i = 0; i < sizeof(uuid_pattern) - 1; ++i) {
        char c = uuid_pattern[i];
        if (c == 'x' || c == 'y') {
            unsigned int value = random_values[random_index++] & 0x0f;
            if (c == 'y') value = (value & 0x03) | 0x08;
            uuid[i] = hex[value];
        } else {
            uuid[i] = c;
        }
    }
    uuid[36] = '\0';

    query_length = 9 + unique_id_length + 6 + 36;
    query = (char *)malloc(query_length + 1);
    if (!query) return NULL;
    snprintf(query, query_length + 1, "uniqueid=%s&uuid=%s", s->config->unique_id, uuid);
    return query;
}

static char *make_url(test_state *s, const char *endpoint, const char *extra_query) {
    char *uid_query = make_uid_query(s);
    char *url;
    size_t n;
    if (!uid_query) return NULL;
    n = strlen(s->config->base_url_https) + 1 + strlen(endpoint) + 1 +
        strlen(uid_query) + (extra_query && extra_query[0] ? 1 + strlen(extra_query) : 0) + 1;
    url = (char *)malloc(n);
    if (!url) {
        free(uid_query);
        return NULL;
    }
    snprintf(url, n, "%s/%s?%s%s%s", s->config->base_url_https, endpoint,
             uid_query, extra_query && extra_query[0] ? "&" : "",
             extra_query && extra_query[0] ? extra_query : "");
    free(uid_query);
    return url;
}

static const char *find_tag_content_begin(const char *begin, const char *end,
                                         const char *tag, int *self_closing) {
    char prefix[48];
    const char *p;
    size_t n = strlen(tag);
    if (n + 2 >= sizeof(prefix)) return NULL;
    snprintf(prefix, sizeof(prefix), "<%s", tag);
    if (self_closing) *self_closing = 0;
    p = begin;
    while (p && p < end) {
        const char *open = strstr(p, prefix);
        const char *gt;
        char delimiter;
        if (!open || open >= end) return NULL;
        delimiter = open[n + 1];
        if (delimiter != '>' && delimiter != '/' && delimiter != ' ' &&
            delimiter != '\t' && delimiter != '\r' && delimiter != '\n') {
            p = open + n + 1;
            continue;
        }
        {
            const char *q = open + n + 1;
            char quote = 0;
            gt = NULL;
            while (q < end) {
                if (quote) { if (*q == quote) quote = 0; }
                else if (*q == '"' || *q == '\'') quote = *q;
                else if (*q == '>') { gt = q; break; }
                else if (*q == '<') return NULL;
                ++q;
            }
        }
        if (!gt) return NULL;
        if (self_closing && gt > open && gt[-1] == '/') *self_closing = 1;
        return gt + 1;
    }
    return NULL;
}

static int parse_uint_tag(const char *begin, const char *end,
                          const char *tag, uint32_t *value) {
    char close[48];
    const char *p, *q;
    int self_closing = 0;
    size_t tag_len = strlen(tag);
    if (tag_len + 3 >= sizeof(close)) return 0;
    snprintf(close, sizeof(close), "</%s>", tag);
    p = find_tag_content_begin(begin, end, tag, &self_closing);
    if (!p || self_closing) return 0;
    q = strstr(p, close);
    if (!q || q > end) return 0;
    while (p < q && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (p == q || *p < '0' || *p > '9') return 0;
    {
        uint64_t n = 0;
        while (p < q && *p >= '0' && *p <= '9') {
            if (n > (0x7fffffffU - (unsigned)(*p - '0')) / 10U) return 0;
            n = n * 10 + (unsigned)(*p - '0');
            ++p;
        }
        *value = (uint32_t)n;
    }
    return *value > 0;
}

typedef struct xml_open_tag { const char *name; size_t length; } xml_open_tag;
static int xml_name_start(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == ':' || c >= 0x80;
}
static int xml_name_char(unsigned char c) {
    return xml_name_start(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
}
static int validate_xml_structure(const char *xml, size_t length) {
    xml_open_tag *stack;
    if (length > (size_t)-1 / sizeof(*stack) - 1) return -1;
    stack = (xml_open_tag *)malloc((length + 1) * sizeof(*stack));
    size_t depth = 0, roots = 0, i = 0;
    int valid = 0;
    if (!stack) return -1;
    if (length >= 3 && (unsigned char)xml[0] == 0xef &&
        (unsigned char)xml[1] == 0xbb && (unsigned char)xml[2] == 0xbf) i = 3;
    while (i < length) {
        size_t name_start, name_length;
        char quote;
        if (xml[i] == '\0') goto done;
        if (xml[i] != '<') {
            if (depth == 0 && xml[i] != ' ' && xml[i] != '\t' && xml[i] != '\r' && xml[i] != '\n') goto done;
            ++i; continue;
        }
        if (i + 4 <= length && memcmp(xml + i, "<!--", 4) == 0) {
            const char *e = strstr(xml + i + 4, "-->");
            if (!e || (size_t)(e - xml) >= length) goto done;
            i = (size_t)(e - xml) + 3; continue;
        }
        if (i + 9 <= length && memcmp(xml + i, "<![CDATA[", 9) == 0) {
            const char *e = strstr(xml + i + 9, "]]>");
            if (depth == 0 || !e || (size_t)(e - xml) >= length) goto done;
            i = (size_t)(e - xml) + 3; continue;
        }
        if (i + 2 <= length && xml[i + 1] == '?') {
            const char *e = strstr(xml + i + 2, "?>");
            if (!e || (size_t)(e - xml) >= length) goto done;
            i = (size_t)(e - xml) + 2; continue;
        }
        if (i + 2 <= length && xml[i + 1] == '!') {
            size_t brackets = 0; quote = 0; i += 2;
            while (i < length) {
                char ch = xml[i++];
                if (quote) { if (ch == quote) quote = 0; continue; }
                if (ch == '"' || ch == '\'') quote = ch;
                else if (ch == '[') ++brackets;
                else if (ch == ']' && brackets) --brackets;
                else if (ch == '>' && brackets == 0) break;
            }
            if (i == length && xml[length - 1] != '>') goto done;
            continue;
        }
        ++i;
        if (i < length && xml[i] == '/') {
            ++i; name_start = i;
            if (i >= length || !xml_name_start((unsigned char)xml[i])) goto done;
            while (i < length && xml_name_char((unsigned char)xml[i])) ++i;
            name_length = i - name_start;
            while (i < length && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) ++i;
            if (i >= length || xml[i++] != '>' || depth == 0 ||
                stack[depth - 1].length != name_length ||
                memcmp(stack[depth - 1].name, xml + name_start, name_length) != 0) goto done;
            --depth; continue;
        }
        name_start = i;
        if (i >= length || !xml_name_start((unsigned char)xml[i])) goto done;
        while (i < length && xml_name_char((unsigned char)xml[i])) ++i;
        name_length = i - name_start;
        if (depth == 0) ++roots;
        for (;;) {
            size_t before_space = i;
            while (i < length && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) ++i;
            if (i >= length) goto done;
            if (xml[i] == '>') {
                ++i; stack[depth].name = xml + name_start; stack[depth++].length = name_length; break;
            }
            if (xml[i] == '/' && i + 1 < length && xml[i + 1] == '>') { i += 2; break; }
            if (i == before_space || !xml_name_start((unsigned char)xml[i])) goto done;
            while (i < length && xml_name_char((unsigned char)xml[i])) ++i;
            while (i < length && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) ++i;
            if (i >= length || xml[i++] != '=') goto done;
            while (i < length && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) ++i;
            if (i >= length || (xml[i] != '"' && xml[i] != '\'')) goto done;
            quote = xml[i++];
            while (i < length && xml[i] != quote) { if (xml[i] == '<') goto done; ++i; }
            if (i >= length) goto done;
            ++i;
        }
    }
    valid = depth == 0 && roots == 1;
done:
    free(stack); return valid;
}
static int has_tag(const char *begin, const char *end, const char *tag) {
    char close[48];
    const char *p, *q;
    int self_closing = 0;
    size_t n = strlen(tag);
    if (n + 3 >= sizeof(close)) return 0;
    snprintf(close, sizeof(close), "</%s>", tag);
    p = find_tag_content_begin(begin, end, tag, &self_closing);
    if (!p) return 0;
    if (self_closing) return 1;
    q = strstr(p, close);
    return q && q <= end;
}

static void sanitize_non_element_markup(char *xml, size_t length) {
    size_t i = 0;
    while (i < length) {
        size_t start, end, j;
        if (xml[i] != '<') { ++i; continue; }
        start = i;
        if (i + 4 <= length && memcmp(xml + i, "<!--", 4) == 0) {
            const char *e = strstr(xml + i + 4, "-->");
            if (!e || (size_t)(e - xml) >= length) return;
            end = (size_t)(e - xml) + 3;
            for (j = start; j < end; ++j) if (xml[j] != '\n' && xml[j] != '\r') xml[j] = ' ';
            i = end; continue;
        }
        if (i + 9 <= length && memcmp(xml + i, "<![CDATA[", 9) == 0) {
            const char *e = strstr(xml + i + 9, "]]>");
            if (!e || (size_t)(e - xml) >= length) return;
            end = (size_t)(e - xml);
            for (j = start; j < start + 9; ++j) xml[j] = ' ';
            for (j = i + 9; j < end; ++j) if (xml[j] == '<' || xml[j] == '>') xml[j] = ' ';
            for (j = end; j < end + 3; ++j) xml[j] = ' ';
            i = end + 3; continue;
        }
        if (i + 2 <= length && xml[i + 1] == '?') {
            const char *e = strstr(xml + i + 2, "?>");
            if (!e || (size_t)(e - xml) >= length) return;
            end = (size_t)(e - xml) + 2;
            for (j = start; j < end; ++j) if (xml[j] != '\n' && xml[j] != '\r') xml[j] = ' ';
            i = end; continue;
        }
        if (i + 2 <= length && xml[i + 1] == '!') {
            size_t brackets = 0; char quote = 0; i += 2;
            while (i < length) {
                char ch = xml[i++];
                if (quote) { if (ch == quote) quote = 0; continue; }
                if (ch == '"' || ch == '\'') quote = ch;
                else if (ch == '[') ++brackets;
                else if (ch == ']' && brackets) --brackets;
                else if (ch == '>' && brackets == 0) break;
            }
            end = i;
            for (j = start; j < end; ++j) if (xml[j] != '\n' && xml[j] != '\r') xml[j] = ' ';
            continue;
        }
        ++i;
    }
}
static int root_has_status_200(const char *xml, size_t length) {
    size_t i = 0, name_start, name_length;
    char quote;
    if (length >= 3 && (unsigned char)xml[0] == 0xef &&
        (unsigned char)xml[1] == 0xbb && (unsigned char)xml[2] == 0xbf) i = 3;
    while (i < length) {
        if (xml[i] != '<') { ++i; continue; }
        if (i + 4 <= length && memcmp(xml + i, "<!--", 4) == 0) {
            const char *e = strstr(xml + i + 4, "-->");
            if (!e || (size_t)(e - xml) >= length) return 0;
            i = (size_t)(e - xml) + 3; continue;
        }
        if (i + 2 <= length && xml[i + 1] == '?') {
            const char *e = strstr(xml + i + 2, "?>");
            if (!e || (size_t)(e - xml) >= length) return 0;
            i = (size_t)(e - xml) + 2; continue;
        }
        if (i + 2 <= length && xml[i + 1] == '!') {
            size_t brackets = 0; quote = 0; i += 2;
            while (i < length) {
                char ch = xml[i++];
                if (quote) { if (ch == quote) quote = 0; continue; }
                if (ch == '"' || ch == '\'') quote = ch;
                else if (ch == '[') ++brackets;
                else if (ch == ']' && brackets) --brackets;
                else if (ch == '>' && brackets == 0) break;
            }
            continue;
        }
        ++i;
        if (i >= length || xml[i] == '/') return 0;
        name_start = i;
        if (!xml_name_start((unsigned char)xml[i])) return 0;
        while (i < length && xml_name_char((unsigned char)xml[i])) ++i;
        name_length = i - name_start;
        if (name_length != 4 || memcmp(xml + name_start, "root", 4) != 0) return 0;
        while (i < length) {
            size_t attr_start, attr_length, value_start, value_length;
            while (i < length && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) ++i;
            if (i >= length || xml[i] == '>' || (xml[i] == '/' && i + 1 < length && xml[i + 1] == '>')) return 0;
            attr_start = i;
            if (!xml_name_start((unsigned char)xml[i])) return 0;
            while (i < length && xml_name_char((unsigned char)xml[i])) ++i;
            attr_length = i - attr_start;
            while (i < length && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) ++i;
            if (i >= length || xml[i++] != '=') return 0;
            while (i < length && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) ++i;
            if (i >= length || (xml[i] != '"' && xml[i] != '\'')) return 0;
            quote = xml[i++]; value_start = i;
            while (i < length && xml[i] != quote) ++i;
            if (i >= length) return 0;
            value_length = i - value_start;
            if (attr_length == 11 && memcmp(xml + attr_start, "status_code", 11) == 0)
                return value_length == 3 && memcmp(xml + value_start, "200", 3) == 0;
            ++i;
        }
        return 0;
    }
    return 0;
}

static int parse_app_list(test_state *s, const unsigned char *body, size_t length) {
    char *xml;
    const char *p, *end;
    size_t capacity = 0;
    int result = 0;
    if (!body || !length) return ML_NET_ERR_APP_LIST;
    xml = (char *)malloc(length + 1);
    if (!xml) return ML_NET_ERR_MEMORY;
    memcpy(xml, body, length);
    xml[length] = '\0';
    p = xml;
    end = xml + length;
    {
        int xml_valid = validate_xml_structure(xml, length);
        if (xml_valid < 0) { result = ML_NET_ERR_MEMORY; goto done; }
        if (!xml_valid) { result = ML_NET_ERR_APP_LIST; goto done; }
    }
    if (!root_has_status_200(xml, length)) { result = ML_NET_ERR_APP_LIST; goto done; }
    sanitize_non_element_markup(xml, length);

    while (p < end) {
        const char *app = strstr(p, "<App");
        const char *app_end;
        uint32_t id;
        size_t i;
        int duplicate = 0;
        if (!app || app >= end) break;
        if (app + 4 < end && app[4] != '>' && app[4] != ' ' && app[4] != '\t' &&
            app[4] != '\r' && app[4] != '\n' && app[4] != '/') {
            p = app + 4;
            continue;
        }
        app_end = strstr(app, "</App>");
        if (!app_end || app_end > end) { result = ML_NET_ERR_APP_LIST; goto done; }
        if (!has_tag(app, app_end, "AppTitle") ||
            !parse_uint_tag(app, app_end, "ID", &id)) {
            result = ML_NET_ERR_APP_LIST;
            goto done;
        }
        if (parse_uint_tag(app, app_end, "ID", &id)) {
            for (i = 0; i < s->app_count; ++i)
                if (s->app_ids[i] == id) { duplicate = 1; break; }
            if (!duplicate) {
                if (s->app_count == capacity) {
                    size_t next = capacity ? capacity * 2 : 16;
                    uint32_t *grown = (uint32_t *)realloc(s->app_ids, next * sizeof(uint32_t));
                    if (!grown) { result = ML_NET_ERR_MEMORY; goto done; }
                    s->app_ids = grown;
                    capacity = next;
                }
                s->app_ids[s->app_count++] = id;
            }
        }
        p = app_end + 6;
    }
    result = s->app_count ? 0 : ML_NET_ERR_NO_APPS;
done:
    free(xml);
    return result;
}

static int perform_request(test_state *s, const char *url, int want_body,
                           ml_network_test_response *response) {
    int rc;
    memset(response, 0, sizeof(*response));
    if (cancelled(s)) return 1;
    rc = s->cb->request(s->cb->userdata, url, s->config->ppk, want_body, response);
    if (cancelled(s) && rc != 0) {
        if (response->body && s->cb->release_body)
            s->cb->release_body(s->cb->userdata, response->body);
        response->body = NULL;
        return 1;
    }
    if (response->internal_error != 0) {
        if (response->body && s->cb->release_body)
            s->cb->release_body(s->cb->userdata, response->body);
        response->body = NULL;
        return response->internal_error;
    }
    if (rc != 0 || response->transport_error != 0 || response->http_status < 200 ||
        response->http_status >= 300) {
        if (response->body && s->cb->release_body)
            s->cb->release_body(s->cb->userdata, response->body);
        response->body = NULL;
        return -1;
    }
    return 0;
}

static int download_asset(test_state *s, uint32_t app_id,
                          size_t *bytes, double *elapsed_ms) {
    char query[256];
    char *url;
    ml_network_test_response response;
    int rc;
    snprintf(query, sizeof(query), "appid=%u&AssetType=2&AssetIdx=0", app_id);
    url = make_url(s, "appasset", query);
    if (!url) return ML_NET_ERR_URL;
    rc = perform_request(s, url, 0, &response);
    free(url);
    if (rc != 0) {
        *bytes = 0;
        *elapsed_ms = response.elapsed_ms;
        return rc;
    }
    *bytes = response.bytes_received;
    *elapsed_ms = response.elapsed_ms;
    if (response.body && s->cb->release_body)
        s->cb->release_body(s->cb->userdata, response.body);
    if (*bytes > ML_NET_MAX_BINARY_RESPONSE_BYTES) return -1;
    return *bytes ? 0 : -1;
}

static int add_pass_rate(test_state *s, double now) {
    double elapsed = now > s->pass_started_at ? now - s->pass_started_at : 1.0;
    double rate = (double)s->pass_bytes * 8.0 / (elapsed * 1000.0);
    if (s->pass_rate_count == s->pass_rate_capacity) {
        size_t next = s->pass_rate_capacity ? s->pass_rate_capacity * 2 : 8;
        double *grown = (double *)realloc(s->pass_rates, next * sizeof(double));
        if (!grown) return ML_NET_ERR_MEMORY;
        s->pass_rates = grown;
        s->pass_rate_capacity = next;
    }
    s->pass_rates[s->pass_rate_count++] = rate;
    ++s->pass_count;
    s->pass_bytes = 0;
    s->pass_started_at = now;
    return 0;
}

int ml_network_test_run(const ml_network_test_config *config,
                        const ml_network_test_callbacks *callbacks) {
    test_state s;
    ml_network_test_response response;
    char *url = NULL;
    size_t i;
    int rc = 0;
    uint32_t duration;

    if (!config || !callbacks || !callbacks->request || !callbacks->now_ms ||
        !config->base_url_https || !config->base_url_https[0] ||
        !config->ppk || !config->ppk[0] ||
        !config->unique_id || !config->unique_id[0] || strlen(config->unique_id) > 128 || !callbacks->random_bytes)
        return ML_NET_ERR_ARGUMENT;
    memset(&s, 0, sizeof(s));
    s.config = config;
    s.cb = callbacks;
    duration = config->duration_ms ? config->duration_ms : ML_NETWORK_TEST_DEFAULT_DURATION_MS;
    if (duration < ML_NETWORK_TEST_MIN_DURATION_MS)
        duration = ML_NETWORK_TEST_MIN_DURATION_MS;

    url = make_url(&s, "applist", NULL);
    if (!url) { rc = ML_NET_ERR_URL; goto done; }
    rc = perform_request(&s, url, 1, &response);
    free(url); url = NULL;
    if (rc != 0) {
        rc = cancelled(&s) ? 1 : ML_NET_ERR_APP_LIST;
        goto done;
    }
    if (!response.body || !response.body_length) {
        rc = ML_NET_ERR_APP_LIST;
    } else {
        rc = parse_app_list(&s, response.body, response.body_length);
    }
    if (response.body && callbacks->release_body)
        callbacks->release_body(callbacks->userdata, response.body);
    response.body = NULL;
    if (rc != 0) goto done;

    s.baseline_ids = (uint32_t *)malloc(s.app_count * sizeof(uint32_t));
    if (!s.baseline_ids) { rc = ML_NET_ERR_MEMORY; goto done; }
    for (i = 0; i < s.app_count; ++i) {
        size_t bytes = 0;
        double elapsed = 0;
        if (cancelled(&s)) { rc = 1; goto done; }
        rc = download_asset(&s, s.app_ids[i], &bytes, &elapsed);
        if (rc == 0) {
            s.baseline_ids[s.baseline_count++] = s.app_ids[i];
            s.baseline_bytes += bytes;
        } else if (rc == 1 && cancelled(&s)) {
            rc = 1;
            break;
        } else if (rc < 0 && rc != -1) {
            goto done;
        } else {
            ++s.baseline_errors;
            rc = 0;
        }
    }
    if (cancelled(&s)) { rc = 1; goto done; }
    if (s.baseline_errors || !s.baseline_count) { rc = ML_NET_ERR_BASELINE; goto done; }

    s.started_at = now_ms(&s);
    s.measurement_started = 1;
    s.deadline = s.started_at + duration;
    s.pass_started_at = s.started_at;
    emit(&s, ML_NETWORK_TEST_EVENT_MEASUREMENT_STARTED, 0, 0, 0, NULL, 0);

    i = 0;
    while (!cancelled(&s) && now_ms(&s) < s.deadline) {
        size_t bytes = 0;
        double elapsed = 0;
        uint32_t app_id = s.baseline_ids[i];
        rc = download_asset(&s, app_id, &bytes, &elapsed);
        if (rc == 0) {
            s.total_bytes += bytes;
            s.pass_bytes += bytes;
            ++s.successful_requests;
            s.latency_total_ms += elapsed;
            ++s.latency_samples;
        } else if (rc == -1) {
            ++s.failed_requests;
            if (elapsed >= 0) {
                s.latency_total_ms += elapsed;
                ++s.latency_samples;
            }
        } else if (rc < 0) {
            goto done;
        }
        rc = 0;
        ++i;
        if (i >= s.baseline_count) {
            rc = add_pass_rate(&s, now_ms(&s));
            if (rc != 0) goto done;
            i = 0;
        }
        emit(&s, ML_NETWORK_TEST_EVENT_PROGRESS, 0, 0, 0, NULL, (uint32_t)i);
    }
    rc = cancelled(&s) ? 1 : 0;

done:
    if (url) free(url);
    if (rc == 0 || rc == 1) {
        emit(&s, ML_NETWORK_TEST_EVENT_COMPLETED, 1, rc == 1, 0, NULL, 0);
    } else {
        const char *message = rc == ML_NET_ERR_APP_LIST
            ? "Failed to retrieve the host application list."
            : rc == ML_NET_ERR_NO_APPS
            ? "The host did not return any applications to test."
            : rc == ML_NET_ERR_BASELINE
            ? "The required data could not be retrieved from the host. The test has been aborted."
            : rc == ML_NET_ERR_MEMORY
            ? "Not enough memory to run the network test."
            : rc == ML_NET_ERR_URL
            ? "Could not construct a request for the host."
            : "The network test could not be completed.";
        emit(&s, ML_NETWORK_TEST_EVENT_FAILED, 1, 0, rc, message, 0);
    }
    free(s.app_ids);
    free(s.baseline_ids);
    free(s.pass_rates);
    return rc;
}

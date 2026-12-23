#include "../common/network_test.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct fake_host {
    double now;
    unsigned int random_seed;
    unsigned int random_calls;
    size_t random_bytes_requested;
    int random_failure;
    unsigned int random_failure_on_call;
    unsigned int large_asset_on_asset_request;
    unsigned int internal_error_on_asset_request;
    unsigned int requests;
    unsigned int asset_requests;
    unsigned int released_bodies;
    uint32_t fail_asset_id;
    uint32_t fail_on_asset_request;
    uint32_t cancel_after_asset_request;
    int cancel_after_app_list;
    int cancelled;
    int malformed_status;
    int single_quoted_status;
    int malformed_xml;
    int missing_app_title;
    int empty_app_title;
    int cdata_app;
    int comment_fake_app;
    int status_only_in_text;
    ml_network_test_progress last_progress;
    ml_network_test_progress first_measurement_progress;
    unsigned int progress_events;
    unsigned int measurement_progress_events;
    unsigned int completed_events;
    unsigned int failed_events;
} fake_host;

static const char *valid_app_list =
    "<root status_code=\"200\">"
    "<App><ID>11</ID><AppTitle>One</AppTitle></App>"
    "<App><ID>22</ID><AppTitle>Two</AppTitle></App>"
    "<App><ID>11</ID><AppTitle>Duplicate</AppTitle></App>"
    "</root>";

static int fake_request(void *userdata, const char *url, const char *ppk,
                        int want_body, ml_network_test_response *response) {
    fake_host *host = (fake_host *)userdata;
    const char *asset;
    uint32_t app_id = 0;
    (void)ppk;
    memset(response, 0, sizeof(*response));
    {
        const char *uuid = strstr(url, "uuid=");
        size_t i;
        assert(uuid != NULL);
        uuid += 5;
        assert(strlen(uuid) >= 36);
        assert(uuid[8] == '-' && uuid[13] == '-' && uuid[18] == '-' && uuid[23] == '-');
        assert(uuid[14] == '4');
        assert(uuid[19] == '8' || uuid[19] == '9' || uuid[19] == 'a' || uuid[19] == 'b');
        for (i = 0; i < 36; ++i) {
            if (i == 8 || i == 13 || i == 18 || i == 23) continue;
            assert((uuid[i] >= '0' && uuid[i] <= '9') ||
                   (uuid[i] >= 'a' && uuid[i] <= 'f'));
        }
    }
    ++host->requests;
    host->now += 100.0;
    response->elapsed_ms = 12.5;
    response->http_status = 200;

    assert(strstr(url, "uniqueid=test-client&uuid=") != NULL);
    assert(strstr(url, "uuid=") != NULL);

    if (strstr(url, "/applist?") != NULL) {
        char *body;
        const char *xml = valid_app_list;
        assert(want_body == 1);
        if (host->malformed_status == 1) xml =
            "<root status_code=\"2000\"><App><ID>11</ID></App></root>";
        else if (host->malformed_status == 2) xml =
            "<root status_code=200x><App><ID>11</ID></App></root>";
        else if (host->single_quoted_status) xml =
            "<root status_code='200'><App><ID>11</ID><AppTitle>One</AppTitle></App></root>";
        else if (host->malformed_xml) xml =
            "<root status_code=\"200\"><App><ID>11</ID><AppTitle>One</AppTitle></App><App><ID>22</ID>";
        else if (host->missing_app_title) xml =
            "<root status_code=\"200\"><App><ID>11</ID></App></root>";
        else if (host->empty_app_title) xml =
            "<root status_code=\"200\"><App><ID>11</ID><AppTitle></AppTitle></App></root>";
        else if (host->cdata_app) xml =
            "<root status_code=\"200\"><App><ID><![CDATA[11]]></ID>"
            "<AppTitle><![CDATA[One]]></AppTitle></App></root>";
        else if (host->comment_fake_app) xml =
            "<root status_code=\"200\"><!-- <App><ID>99</ID><AppTitle>Fake</AppTitle></App> -->"
            "<App><ID>11</ID><AppTitle>One</AppTitle></App></root>";
        else if (host->status_only_in_text) xml =
            "<root><App><ID>11</ID><AppTitle>status_code=\"200\"</AppTitle></App></root>";
        body = (char *)malloc(strlen(xml) + 1);
        assert(body != NULL);
        strcpy(body, xml);
        response->body = (unsigned char *)body;
        response->body_length = strlen(body);
        response->bytes_received = response->body_length;
        if (host->cancel_after_app_list) host->cancelled = 1;
        return 0;
    }

    assert(strstr(url, "/appasset?") != NULL);
    assert(want_body == 0);
    ++host->asset_requests;
    asset = strstr(url, "appid=");
    assert(asset != NULL);
    app_id = (uint32_t)strtoul(asset + 6, NULL, 10);
    if (host->internal_error_on_asset_request == host->asset_requests) {
        response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY;
        return -1;
    }
    if (host->fail_asset_id == app_id ||
        host->fail_on_asset_request == host->asset_requests) {
        response->http_status = 0;
        response->transport_error = 1;
        if (host->cancel_after_asset_request == host->asset_requests)
            host->cancelled = 1;
        return -1;
    }
    response->bytes_received = host->large_asset_on_asset_request == host->asset_requests
        ? (5U * 1024U * 1024U + 1U) : (app_id == 11 ? 100 : 200);
    if (host->cancel_after_asset_request == host->asset_requests)
        host->cancelled = 1;
    return 0;
}

static void fake_release_body(void *userdata, unsigned char *body) {
    fake_host *host = (fake_host *)userdata;
    ++host->released_bodies;
    free(body);
}

static int fake_random_bytes(void *userdata, unsigned char *buffer, size_t length) {
    fake_host *host = (fake_host *)userdata;
    size_t i;
    ++host->random_calls;
    host->random_bytes_requested += length;
    if (host->random_failure || host->random_failure_on_call == host->random_calls) return -1;
    for (i = 0; i < length; ++i)
        buffer[i] = (unsigned char)(host->random_seed + (unsigned int)i);
    ++host->random_seed;
    return 0;
}

static double fake_now_ms(void *userdata) {
    return ((fake_host *)userdata)->now;
}

static int fake_is_cancelled(void *userdata) {
    return ((fake_host *)userdata)->cancelled;
}

static void fake_progress(void *userdata, const ml_network_test_progress *progress) {
    fake_host *host = (fake_host *)userdata;
    host->last_progress = *progress;
    if (progress->event == ML_NETWORK_TEST_EVENT_PROGRESS) {
        if (host->measurement_progress_events == 0)
            host->first_measurement_progress = *progress;
        ++host->measurement_progress_events;
    }
    if (progress->event == ML_NETWORK_TEST_EVENT_COMPLETED)
        ++host->completed_events;
    if (progress->event == ML_NETWORK_TEST_EVENT_FAILED)
        ++host->failed_events;
    ++host->progress_events;
}

static int run_test(fake_host *host, uint32_t duration_ms) {
    ml_network_test_callbacks callbacks;
    ml_network_test_config config;
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.userdata = host;
    callbacks.request = fake_request;
    callbacks.release_body = fake_release_body;
    callbacks.random_bytes = fake_random_bytes;
    callbacks.now_ms = fake_now_ms;
    callbacks.is_cancelled = fake_is_cancelled;
    callbacks.on_progress = fake_progress;
    config.base_url_https = "https://host:47984";
    config.unique_id = "test-client";
    config.ppk = "test-pin";
    config.duration_ms = duration_ms;
    return ml_network_test_run(&config, &callbacks);
}

static void reset_host(fake_host *host) {
    memset(host, 0, sizeof(*host));
    host->random_seed = 1;
}

int main(void) {
    fake_host host;
    int result;

    reset_host(&host);
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.asset_requests == 12); /* two baseline plus ten measured */
    assert(host.random_calls == host.requests);
    assert(host.random_bytes_requested == (size_t)host.random_calls * 31);
    assert(host.released_bodies == 1);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_COMPLETED);
    assert(host.last_progress.completed == 1);
    assert(host.last_progress.cancelled == 0);
    assert(host.last_progress.measurement_started == 1);
    assert(host.last_progress.baseline_asset_count == 2);
    assert(host.last_progress.baseline_errors == 0);
    assert(host.last_progress.successful_requests == 10);
    assert(host.last_progress.failed_requests == 0);
    assert(host.last_progress.bytes == 1500);
    assert(host.last_progress.pass_count == 5);
    assert(host.last_progress.average_latency_ms == 12.5);
    assert(host.measurement_progress_events == 10);
    assert(host.first_measurement_progress.current_asset == 1);
    assert(host.last_progress.current_asset == 0);

    reset_host(&host);
    host.random_failure = 1;
    result = run_test(&host, 1000);
    assert(result == -6);
    assert(host.requests == 0);
    assert(host.random_calls == 1);
    assert(host.random_bytes_requested == 31);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_FAILED);

    reset_host(&host);
    host.fail_asset_id = 22;
    result = run_test(&host, 1000);
    assert(result == -4);
    assert(host.asset_requests == 2);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_FAILED);
    assert(host.last_progress.baseline_errors == 1);
    assert(host.last_progress.measurement_started == 0);

    reset_host(&host);
    host.cancel_after_app_list = 1;
    result = run_test(&host, 1000);
    assert(result == 1);
    assert(host.asset_requests == 0);
    assert(host.last_progress.cancelled == 1);
    assert(host.last_progress.measurement_started == 0);

    reset_host(&host);
    host.cancel_after_asset_request = 1;
    result = run_test(&host, 1000);
    assert(result == 1);
    assert(host.asset_requests == 1);
    assert(host.last_progress.cancelled == 1);
    assert(host.last_progress.measurement_started == 0);

    reset_host(&host);
    host.cancel_after_asset_request = 3;
    result = run_test(&host, 1000);
    assert(result == 1);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_COMPLETED);
    assert(host.last_progress.cancelled == 1);
    assert(host.last_progress.successful_requests == 1);

    reset_host(&host);
    host.fail_on_asset_request = 3;
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.last_progress.successful_requests == 9);
    assert(host.last_progress.failed_requests == 1);
    assert(host.last_progress.bytes == 1400);
    assert(host.last_progress.pass_count == 5);

    reset_host(&host);
    host.malformed_status = 1;
    result = run_test(&host, 1000);
    assert(result == -2);
    assert(host.asset_requests == 0);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_FAILED);

    reset_host(&host);
    host.malformed_status = 2;
    result = run_test(&host, 1000);
    assert(result == -2);
    assert(host.asset_requests == 0);


    reset_host(&host);
    host.random_failure_on_call = 2; /* first baseline appasset URL */
    result = run_test(&host, 1000);
    assert(result == -6);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_FAILED);
    assert(host.last_progress.baseline_errors == 0);

    reset_host(&host);
    host.random_failure_on_call = 4; /* first measured appasset URL */
    result = run_test(&host, 1000);
    assert(result == -6);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_FAILED);
    assert(host.last_progress.failed_requests == 0);

    reset_host(&host);
    host.large_asset_on_asset_request = 1; /* large baseline image is valid test traffic */
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.last_progress.baseline_errors == 0);
    assert(host.last_progress.baseline_bytes == (5U * 1024U * 1024U + 1U + 200U));

    reset_host(&host);
    host.large_asset_on_asset_request = 3; /* large measured image remains successful */
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.last_progress.failed_requests == 0);
    assert(host.last_progress.successful_requests == 10);
    assert(host.last_progress.bytes == (5U * 1024U * 1024U + 1U + 1400U));

    reset_host(&host);
    host.malformed_xml = 1;
    result = run_test(&host, 1000);
    assert(result == -2);
    assert(host.asset_requests == 0);

    reset_host(&host);
    host.missing_app_title = 1;
    result = run_test(&host, 1000);
    assert(result == -2);
    assert(host.asset_requests == 0);


    reset_host(&host);
    host.internal_error_on_asset_request = 1;
    result = run_test(&host, 1000);
    assert(result == ML_NETWORK_TEST_ERROR_MEMORY);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_FAILED);
    assert(host.last_progress.baseline_errors == 0);

    reset_host(&host);
    host.internal_error_on_asset_request = 3;
    result = run_test(&host, 1000);
    assert(result == ML_NETWORK_TEST_ERROR_MEMORY);
    assert(host.last_progress.event == ML_NETWORK_TEST_EVENT_FAILED);
    assert(host.last_progress.failed_requests == 0);

    reset_host(&host);
    host.comment_fake_app = 1;
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.last_progress.baseline_asset_count == 1);

    reset_host(&host);
    host.status_only_in_text = 1;
    result = run_test(&host, 1000);
    assert(result == -2);
    assert(host.asset_requests == 0);


    reset_host(&host);
    host.empty_app_title = 1;
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.last_progress.baseline_asset_count == 1);


    reset_host(&host);
    host.cdata_app = 1;
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.last_progress.baseline_asset_count == 1);

    reset_host(&host);
    host.single_quoted_status = 1;
    result = run_test(&host, 1000);
    assert(result == 0);
    assert(host.last_progress.baseline_asset_count == 1);
    assert(host.last_progress.successful_requests == 10);

    puts("network_test_harness: all checks passed");
    return 0;
}

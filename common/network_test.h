/*
 * network_test.h - shared, backend-independent host download test.
 *
 * This module owns the test algorithm. Backends provide synchronous HTTP,
 * monotonic time, cancellation and progress callbacks. Asset response bodies
 * are consumed and discarded by the backend adapter; only byte counts cross
 * this interface.
 */
#ifndef MOONLIGHT_NETWORK_TEST_H
#define MOONLIGHT_NETWORK_TEST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ML_NETWORK_TEST_DEFAULT_DURATION_MS 30000
#define ML_NETWORK_TEST_MIN_DURATION_MS 1000
#define ML_NETWORK_TEST_ERROR_MEMORY -5

typedef struct ml_network_test_response {
    int http_status;
    int transport_error;
    int internal_error; /* ML_NETWORK_TEST_ERROR_*; never classify as a network failure. */
    size_t bytes_received;
    double elapsed_ms;
    /* Set only for the app-list request. Caller owns body until release_body. */
    unsigned char *body;
    size_t body_length;
} ml_network_test_response;

typedef enum ml_network_test_event_type {
    ML_NETWORK_TEST_EVENT_BASELINE = 1,
    ML_NETWORK_TEST_EVENT_MEASUREMENT_STARTED = 2,
    ML_NETWORK_TEST_EVENT_PROGRESS = 3,
    ML_NETWORK_TEST_EVENT_COMPLETED = 4,
    ML_NETWORK_TEST_EVENT_FAILED = 5
} ml_network_test_event_type;

typedef struct ml_network_test_progress {
    ml_network_test_event_type event;
    int completed;
    int cancelled;
    int measurement_started;
    double elapsed_ms;
    uint64_t bytes;
    uint64_t successful_requests;
    uint64_t failed_requests;
    double average_mbps;
    double average_latency_ms; /* -1 when no samples */
    double min_pass_mbps;
    double max_pass_mbps;
    uint64_t pass_count;
    uint64_t baseline_bytes;
    uint32_t baseline_asset_count;
    uint32_t baseline_errors;
    uint32_t current_asset; /* zero-based next asset; wraps to zero after a full pass */
    uint32_t total_assets;
    int error_code;
    const char *error_message; /* static string; valid during callback */
} ml_network_test_progress;

typedef struct ml_network_test_callbacks {
    void *userdata;
    /*
     * Perform one request. For app-list requests, set want_body=1 and return
     * the XML body. For asset requests, want_body=0: consume/discard the
     * response in the backend and report bytes_received without allocating
     * or returning its body.
     * Return 0 when transport completed (HTTP status is still checked here),
     * nonzero on transport failure.
     */
    int (*request)(void *userdata, const char *url, const char *ppk,
                   int want_body, ml_network_test_response *response);
    void (*release_body)(void *userdata, unsigned char *body);
    int (*random_bytes)(void *userdata, unsigned char *buffer, size_t length);
    double (*now_ms)(void *userdata);
    int (*is_cancelled)(void *userdata);
    void (*on_progress)(void *userdata, const ml_network_test_progress *progress);
} ml_network_test_callbacks;

typedef struct ml_network_test_config {
    const char *base_url_https;
    const char *unique_id; /* Existing NvHTTP getUid() value; UUID is generated per request. */
    const char *ppk;
    uint32_t duration_ms;
} ml_network_test_config;

/* Returns 0 on success, 1 when cancelled, or a negative error code. */
int ml_network_test_run(const ml_network_test_config *config,
                        const ml_network_test_callbacks *callbacks);

#ifdef __cplusplus
}
#endif
#endif

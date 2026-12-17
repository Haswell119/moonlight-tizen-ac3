/*
 * Private HTTP bridge for the legacy GameStream pairing implementation.
 * Upstream libgamestream HTTP declarations remain unchanged.
 */
#pragma once

#include <http.h>
#include <http/http_compat.h>

/* Map the legacy pairing context API to the project-owned HTTP adapter. */
#define http_request_context_create ml_http_request_context_create
#define http_request_context_cancel ml_http_request_context_cancel
#define http_request_context_reset ml_http_request_context_reset
#define http_request_context_free ml_http_request_context_free
#define http_request_with_context ml_http_request_with_context

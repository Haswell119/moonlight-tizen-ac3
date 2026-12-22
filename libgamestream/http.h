/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015 Iwan Timmer
 *
 * Moonlight is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * Moonlight is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Moonlight; if not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _HTTP_DATA {
  char *memory;
  size_t size;
  /* Optional streaming mode: consume the response without retaining its body. */
  size_t bytes_received;
  int discard_body;
} HTTP_DATA, *PHTTP_DATA;

typedef struct _HTTP_REQUEST_CONTEXT HTTP_REQUEST_CONTEXT;

PHTTP_DATA http_create_data();
int http_request(const char* url, const char* ppkstr, PHTTP_DATA data);
/* Uses the process-global cancellation flag without resetting it on entry. */
int http_request_with_global_cancel(const char* url, const char* ppkstr, PHTTP_DATA data);
int http_request_with_global_cancel_timeouts(const char* url, const char* ppkstr, PHTTP_DATA data,
                                             int connect_timeout_ms, int request_timeout_ms);
/* Same deadlines, but reset the process-global cancel flag on request entry. */
int http_request_with_timeouts(const char* url, const char* ppkstr, PHTTP_DATA data,
                               int connect_timeout_ms, int request_timeout_ms);
void http_cancel_request(void);
void http_reset_cancel(void);
/* Independent cancellation and timeout for background requests. This does not
 * read or modify the legacy process-wide cancellation flag. */
HTTP_REQUEST_CONTEXT* http_request_context_create(void);
void http_request_context_cancel(HTTP_REQUEST_CONTEXT* context);
void http_request_context_reset(HTTP_REQUEST_CONTEXT* context);
void http_request_context_free(HTTP_REQUEST_CONTEXT* context);
int http_request_with_context(const char* url, const char* ppkstr, PHTTP_DATA data,
                              HTTP_REQUEST_CONTEXT* context, int timeout_ms);
/* Like http_request_with_context, but counts and discards response bytes. */
int http_request_with_context_discard(const char* url, const char* ppkstr, PHTTP_DATA data,
                                      HTTP_REQUEST_CONTEXT* context, int timeout_ms);
void http_free_data(PHTTP_DATA data);

#ifdef __cplusplus
}
#endif

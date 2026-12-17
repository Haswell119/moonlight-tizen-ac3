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

#ifdef __cplusplus
extern "C" {
#endif

enum {
  GS_SERVER_FAMILY_UNKNOWN = 0,
  GS_SERVER_FAMILY_NVIDIA = 1,
  GS_SERVER_FAMILY_COMPATIBLE = 2
};

typedef struct {
  int server_major_version;
  const char* app_version;
  const char* gfe_version;
  int server_family;
  unsigned short https_port;
} GS_PAIRING_SERVER_INFO;

int gs_pair_ex(const GS_PAIRING_SERVER_INFO* server_info, const char* address,
               unsigned short httpPort, const char* pin, char** server_cert_der_string);
/* Compatibility symbol; cannot complete pairing without the extended metadata contract. */
int gs_pair(int serverMajorVersion, const char* address, unsigned short httpPort,
            const char* pin, char** server_cert_der_string);
void gs_pair_cancel(void);

#ifdef __cplusplus
}
#endif

/**
 *  Copyright (C) 2011-2012  Juho Vähä-Herttua
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

#ifndef HTTPD_H
#define HTTPD_H

#include "logger.h"
#include "http_request.h"
#include "http_response.h"

typedef struct httpd_s httpd_t;

struct httpd_callbacks_s {
	void* opaque;
	/* Optional Linux control-socket RTT observation, in microseconds. */
	void (*conn_rtt)(void *ptr, unsigned usec);
	void* (*conn_init)(void *opaque, unsigned char *local, int locallen, unsigned char *remote, int remotelen);
	void  (*conn_request)(void *ptr, http_request_t *request, http_response_t **response);
	void  (*conn_destroy)(void *ptr);
	/* Optional: the connection's socket, valid until conn_destroy returns. */
	void  (*conn_socket)(void *ptr, int fd);
	/* HAP: return 1 once to switch this connection to encrypted control after
	 * the current (plaintext) response has been sent. */
	int   (*conn_hap)(void *ptr);
	/* Return 1 to keep the socket after this response: the callback holds its own
	 * dup of fd, and the server forgets the connection without shutting it down. */
	int   (*conn_detach)(void *ptr, int fd);
	/* HAP: derive the control-channel keys (outgoing/incoming) from the shared key. */
	int   (*conn_hap_keys)(void *ptr, unsigned char out_key[32], unsigned char in_key[32]);
};
typedef struct httpd_callbacks_s httpd_callbacks_t;


httpd_t *httpd_init(logger_t *logger, httpd_callbacks_t *callbacks, int max_connections);

int httpd_is_running(httpd_t *httpd);

int httpd_start(httpd_t *httpd, unsigned short *port);
void httpd_stop(httpd_t *httpd);

void httpd_destroy(httpd_t *httpd);


#endif

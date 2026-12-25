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

#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "http_request.h"
#include "llhttp/llhttp.h"

struct http_request_s {
    llhttp_t parser;
    llhttp_settings_t parser_settings;

    const char *method;
    char method_prefix[32];
    size_t prefix_len;
    int method_sent;
    const char *override_method;
    char *url;

    char **headers;
    int headers_size;
    int headers_index;

    char *data;
    int datalen;
    size_t capacity;

    int complete;
};

static int
on_url(llhttp_t *parser, const char *at, size_t length)
{
    http_request_t *request = parser->data;
    int urllen = request->url ? strlen(request->url) : 0;

    request->url = realloc(request->url, urllen+length+1);
    assert(request->url);

    request->url[urllen] = '\0';
    strncat(request->url, at, length);
    return 0;
}

static int
on_header_field(llhttp_t *parser, const char *at, size_t length)
{
    http_request_t *request = parser->data;

    /* Check if our index is a value */
    if (request->headers_index%2 == 1) {
        request->headers_index++;
    }

    /* Allocate space for new field-value pair */
    if (request->headers_index == request->headers_size) {
        request->headers_size += 2;
        request->headers = realloc(request->headers,
                                   request->headers_size*sizeof(char*));
        assert(request->headers);
        request->headers[request->headers_index] = NULL;
        request->headers[request->headers_index+1] = NULL;
    }

    /* Allocate space in the current header string */
    if (request->headers[request->headers_index] == NULL) {
        request->headers[request->headers_index] = calloc(1, length+1);
    } else {
        request->headers[request->headers_index] = realloc(
                request->headers[request->headers_index],
                strlen(request->headers[request->headers_index])+length+1
        );
    }
    assert(request->headers[request->headers_index]);

    strncat(request->headers[request->headers_index], at, length);
    return 0;
}

static int
on_header_value(llhttp_t *parser, const char *at, size_t length)
{
    http_request_t *request = parser->data;

    /* Check if our index is a field */
    if (request->headers_index%2 == 0) {
        request->headers_index++;
    }

    /* Allocate space in the current header string */
    if (request->headers[request->headers_index] == NULL) {
        request->headers[request->headers_index] = calloc(1, length+1);
    } else {
        request->headers[request->headers_index] = realloc(
                request->headers[request->headers_index],
                strlen(request->headers[request->headers_index])+length+1
        );
    }
    assert(request->headers[request->headers_index]);

    strncat(request->headers[request->headers_index], at, length);
    return 0;
}

static int
on_body(llhttp_t *parser, const char *at, size_t length)
{
    http_request_t *request = parser->data;

    /* Photo uploads can span thousands of reads on the TV. */
    size_t needed = request->datalen + length;
    if (request->url && !strcmp(request->url, "/photo") && needed > 8u*1024*1024)
        return -1;
    if (!length) return 0;
    if (needed > request->capacity) {
        size_t cap = request->capacity ? request->capacity * 2 : 4096;
        if (cap < needed) cap = needed;
        char *data = realloc(request->data, cap);
        if (!data) return -1;
        request->capacity = cap;
        request->data = data;
    }

    memcpy(request->data+request->datalen, at, length);
    request->datalen += length;
    return 0;
}

static int
on_message_complete(llhttp_t *parser)
{
    http_request_t *request = parser->data;

    request->method = request->override_method ? request->override_method
                                                  : llhttp_method_name(request->parser.method);
    request->complete = 1;
    return HPE_PAUSED;
}

http_request_t *
http_request_init(void)
{
    http_request_t *request;

    request = calloc(1, sizeof(http_request_t));
    if (!request) {
        return NULL;
    }

    llhttp_settings_init(&request->parser_settings);
    request->parser_settings.on_url = &on_url;
    request->parser_settings.on_header_field = &on_header_field;
    request->parser_settings.on_header_value = &on_header_value;
    request->parser_settings.on_body = &on_body;
    request->parser_settings.on_message_complete = &on_message_complete;

    llhttp_init(&request->parser, HTTP_REQUEST, &request->parser_settings);
    request->parser.data = request;

    return request;
}

void
http_request_destroy(http_request_t *request)
{
    int i;

    if (request) {
        free(request->url);
        for (i=0; i<request->headers_size; i++) {
            free(request->headers[i]);
        }
        free(request->headers);
        free(request->data);
        free(request);
    }
}

/* A method token can span multiple TCP reads or HAP frames. Buffer only
 * that token, then stream the remainder to llhttp without copying the body. */
int
http_request_consume(http_request_t *request, const char *data, int datalen)
{
    static const struct { const char *original; const char *replacement; } methods[] = {
        { "SETRATEANCHORTIME", "SET_PARAMETER" },
        { "FLUSHBUFFERED", "SET_PARAMETER" },
        { "SETPEERSX", "SETUP" },
        { "SETPEERS", "SETUP" },
    };

    assert(request);
    if (request->complete || datalen < 0) return -1;
    int supplied = datalen;
    if (!request->method_sent) {
        while (datalen > 0 && *data >= 'A' && *data <= 'Z' &&
               request->prefix_len < sizeof(request->method_prefix)) {
            request->method_prefix[request->prefix_len++] = *data++;
            datalen--;
        }
        if (!datalen)
            return supplied;

        const char *token = request->method_prefix;
        size_t len = request->prefix_len;
        request->method_sent = 1;
        for (size_t i = 0; *data == ' ' && i < sizeof(methods)/sizeof(methods[0]); i++) {
            if (len == strlen(methods[i].original) && !memcmp(token, methods[i].original, len)) {
                request->override_method = methods[i].original;
                token = methods[i].replacement;
                len = strlen(token);
                break;
            }
        }
        if (len) {
            int ret = llhttp_execute(&request->parser, token, len);
            if (ret != HPE_OK)
                return -1;
        }
    }
    int ret = llhttp_execute(&request->parser, data, datalen);
    if (ret == HPE_OK) return supplied;
    if (ret != HPE_PAUSED || !request->complete) return -1;
    /* The translated RTSP method may have a different length. The pause
     * position belongs to the unmodified remainder of this input. */
    const char *next = llhttp_get_error_pos(&request->parser);
    if (!next || next < data || next > data + datalen) return -1;
    llhttp_resume(&request->parser);
    return supplied - datalen + (int)(next - data);
}

int
http_request_add_data(http_request_t *request, const char *data, int datalen)
{
    return http_request_consume(request, data, datalen) == datalen ? HPE_OK : HPE_USER;
}

int
http_request_is_complete(http_request_t *request)
{
    assert(request);
    return request->complete;
}

int
http_request_has_error(http_request_t *request)
{
    assert(request);
    return (llhttp_get_errno(&request->parser) != HPE_OK);
}

const char *
http_request_get_error_name(http_request_t *request)
{
    assert(request);
    return llhttp_errno_name(llhttp_get_errno(&request->parser));
}

const char *
http_request_get_error_description(http_request_t *request)
{
    assert(request);
    return llhttp_get_error_reason(&request->parser);
}

const char *
http_request_get_method(http_request_t *request)
{
    assert(request);
    return request->method;
}

const char *
http_request_get_url(http_request_t *request)
{
    assert(request);
    return request->url;
}

const char *
http_request_get_header(http_request_t *request, const char *name)
{
    int i;

    assert(request);

    for (i=0; i<request->headers_size; i+=2) {
        if (!strcasecmp(request->headers[i], name)) {
            return request->headers[i+1];
        }
    }
    return NULL;
}

const char *
http_request_get_data(http_request_t *request, int *datalen)
{
    assert(request);

    if (datalen) {
        *datalen = request->datalen;
    }
    return request->data;
}

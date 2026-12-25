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
#include <stdio.h>
#include <assert.h>

#include "httpd.h"
#ifdef __linux__
#include <netinet/tcp.h>
#include <stddef.h>
#endif
#include "netutils.h"
#include "netaddr.h"
#include "http_request.h"
#include "compat.h"
#include "logger.h"
#include "crypto.h"
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

struct http_connection_s {
    int connected;
    int detached;               /* the socket lives on elsewhere */

    int socket_fd;
    void *user_data;
    http_request_t *request;

    /* HAP control-channel encryption (AirPlay 2), enabled after Pair Setup/Verify */
    int hap;
    uint8_t hap_out_key[32];
    uint8_t hap_in_key[32];
    uint64_t hap_out_ctr;
    uint64_t hap_in_ctr;
    uint8_t hap_inbuf[8192];
    int hap_inlen;
};
typedef struct http_connection_s http_connection_t;

struct httpd_s {
    logger_t *logger;
    httpd_callbacks_t callbacks;

    int max_connections;
    int open_connections;
    http_connection_t *connections;

    /* These variables only edited mutex locked */
    int running;
    int joined;
    thread_handle_t thread;
    mutex_handle_t run_mutex;

    /* Server fds for accepting connections */
    int server_fd4;
    int server_fd6;
};

httpd_t *
httpd_init(logger_t *logger, httpd_callbacks_t *callbacks, int max_connections)
{
    httpd_t *httpd;

    assert(logger);
    assert(callbacks);
    assert(max_connections > 0);

    /* Allocate the httpd_t structure */
    httpd = calloc(1, sizeof(httpd_t));
    if (!httpd) {
        return NULL;
    }

    httpd->max_connections = max_connections;
    httpd->connections = calloc(max_connections, sizeof(http_connection_t));
    if (!httpd->connections) {
        free(httpd);
        return NULL;
    }

    /* Use the logger provided */
    httpd->logger = logger;

    /* Save callback pointers */
    memcpy(&httpd->callbacks, callbacks, sizeof(httpd_callbacks_t));

    /* Initial status joined */
    httpd->running = 0;
    httpd->joined = 1;

    return httpd;
}

void
httpd_destroy(httpd_t *httpd)
{
    if (httpd) {
        httpd_stop(httpd);

        free(httpd->connections);
        free(httpd);
    }
}

static int
httpd_add_connection(httpd_t *httpd, int fd, unsigned char *local, int local_len, unsigned char *remote, int remote_len)
{
    void *user_data;
    int i;

    for (i=0; i<httpd->max_connections; i++) {
        if (!httpd->connections[i].connected) {
            break;
        }
    }
    if (i == httpd->max_connections) {
        /* This code should never be reached, we do not select server_fds when full */
        logger_log(httpd->logger, LOGGER_INFO, "Max connections reached");
        return -1;
    }

    user_data = httpd->callbacks.conn_init(httpd->callbacks.opaque, local, local_len, remote, remote_len);
    if (!user_data) {
        logger_log(httpd->logger, LOGGER_ERR, "Error initializing HTTP request handler");
        return -1;
    }

    if (httpd->callbacks.conn_socket) httpd->callbacks.conn_socket(user_data, fd);
    httpd->open_connections++;
    httpd->connections[i].socket_fd = fd;
    httpd->connections[i].connected = 1;
    httpd->connections[i].detached = 0;
    httpd->connections[i].user_data = user_data;
    httpd->connections[i].hap = 0;
    httpd->connections[i].hap_inlen = 0;
    httpd->connections[i].hap_out_ctr = 0;
    httpd->connections[i].hap_in_ctr = 0;
    return 0;
}

static int
httpd_accept_connection(httpd_t *httpd, int server_fd, int is_ipv6)
{
    struct sockaddr_storage remote_saddr;
    socklen_t remote_saddrlen;
    struct sockaddr_storage local_saddr;
    socklen_t local_saddrlen;
    unsigned char *local, *remote;
    int local_len, remote_len;
    int ret, fd;

    remote_saddrlen = sizeof(remote_saddr);
    fd = accept(server_fd, (struct sockaddr *)&remote_saddr, &remote_saddrlen);
    if (fd == -1) {
        /* FIXME: Error happened */
        return -1;
    }

    local_saddrlen = sizeof(local_saddr);
    ret = getsockname(fd, (struct sockaddr *)&local_saddr, &local_saddrlen);
    if (ret == -1) {
        shutdown(fd, SHUT_RDWR);
        closesocket(fd);
        return 0;
    }

    logger_log(httpd->logger, LOGGER_INFO, "Accepted %s client on socket %d",
               (is_ipv6 ? "IPv6"  : "IPv4"), fd);
    local = netutils_get_address(&local_saddr, &local_len);
    remote = netutils_get_address(&remote_saddr, &remote_len);

    ret = httpd_add_connection(httpd, fd, local, local_len, remote, remote_len);
    if (ret == -1) {
        shutdown(fd, SHUT_RDWR);
        closesocket(fd);
        return 0;
    }
    return 1;
}

static void
httpd_remove_connection(httpd_t *httpd, http_connection_t *connection)
{
    if (connection->request) {
        http_request_destroy(connection->request);
        connection->request = NULL;
    }
    httpd->callbacks.conn_destroy(connection->user_data);
    if (!connection->detached) shutdown(connection->socket_fd, SHUT_WR);
    closesocket(connection->socket_fd);
    connection->connected = 0;
    httpd->open_connections--;
}

/* Temporary capture aid for a live AirPlay 2 session: append every byte the
 * RTSP server receives to /tmp/rpiplay-rtsp.bin, each chunk prefixed with a
 * 4-byte big-endian length. Captures the plaintext handshake (OPTIONS, /info,
 * pair-setup, pair-verify) and, after pair-verify, the encrypted control
 * channel, so the HAP framing can be decoded offline with the logged secret. */
static void
httpd_trace_dump(const char *buf, int len)
{
    FILE *f;
    unsigned char hdr[4];

    if (len <= 0) return;
    f = fopen("/tmp/rpiplay-rtsp.bin", "ab");
    if (!f) return;
    hdr[0] = (unsigned char) (len >> 24);
    hdr[1] = (unsigned char) (len >> 16);
    hdr[2] = (unsigned char) (len >> 8);
    hdr[3] = (unsigned char) (len);
    fwrite(hdr, 1, 4, f);
    fwrite(buf, 1, len, f);
    fclose(f);
}

/* HAP control-channel helpers (AirPlay 2). Frames are
 * [u16le length][ciphertext(length)][16-byte tag], nonce 00000000||u64le counter,
 * AAD = the 2-byte length. */
static int
httpd_send_all(int fd, const unsigned char *buf, int len)
{
    int w = 0;
    while (w < len) {
        int r = send(fd, buf + w, len - w, 0);
        if (r <= 0)
            return -1;
        w += r;
    }
    return 0;
}

static int httpd_plain(httpd_t *, http_connection_t *, const char *, int);

static int
httpd_receive(httpd_t *httpd, http_connection_t *conn, const char *buffer, int len)
{
    if (len < 0) return -1;
    if (!conn->hap) return httpd_plain(httpd, conn, buffer, len);
    int off = 0;

    if (len > (int)sizeof(conn->hap_inbuf) - conn->hap_inlen)
        return -1;
    memcpy(conn->hap_inbuf + conn->hap_inlen, buffer, len);
    conn->hap_inlen += len;

    while (conn->hap_inlen - off >= 2) {
        unsigned blen = conn->hap_inbuf[off] | (conn->hap_inbuf[off + 1] << 8);
        int total = 2 + (int) blen + 16;
        unsigned char nonce[12] = { 0 }, plain[1024];
        uint64_t c = conn->hap_in_ctr;
        int n, i;

        if (blen > sizeof(plain))
            return -1;
        if (conn->hap_inlen - off < total)
            break;
        for (i = 0; i < 8; i++)
            nonce[4 + i] = (unsigned char) ((c >> (8 * i)) & 0xff);
        n = chacha20_poly1305_decrypt_aad(conn->hap_in_key, nonce,
                                          conn->hap_inbuf + off, 2,
                                          conn->hap_inbuf + off + 2, (int) blen,
                                          conn->hap_inbuf + off + 2 + blen, plain);
        if (n < 0)
            return -1;
        conn->hap_in_ctr++;
        if (httpd_plain(httpd, conn, (const char *)plain, n) < 0)
            return -1;
        off += total;
    }

    if (off > 0) {
        if (conn->hap_inlen > off) {
            memmove(conn->hap_inbuf, conn->hap_inbuf + off, conn->hap_inlen - off);
            conn->hap_inlen -= off;
        } else {
            conn->hap_inlen = 0;
        }
    }
    return 0;
}

static int
httpd_hap_send(http_connection_t *conn, const char *data, int datalen)
{
    int off = 0;
    while (off < datalen) {
        int blk = datalen - off;
        unsigned char lenb[2], nonce[12] = { 0 }, tag[16], ct[1024];
        uint64_t c = conn->hap_out_ctr;
        int i;

        if (blk > 0x400) blk = 0x400;
        lenb[0] = (unsigned char) (blk & 0xff);
        lenb[1] = (unsigned char) ((blk >> 8) & 0xff);
        for (i = 0; i < 8; i++)
            nonce[4 + i] = (unsigned char) ((c >> (8 * i)) & 0xff);
        if (chacha20_poly1305_encrypt_aad(conn->hap_out_key, nonce, lenb, 2,
                                          (const unsigned char *) data + off, blk, ct, tag) < 0)
            return -1;
        if (httpd_send_all(conn->socket_fd, lenb, 2) != 0 ||
            httpd_send_all(conn->socket_fd, ct, blk) != 0 ||
            httpd_send_all(conn->socket_fd, tag, 16) != 0)
            return -1;
        conn->hap_out_ctr++;
        off += blk;
    }
    return 0;
}

/* Neither TCP reads nor encrypted frame boundaries delimit RTSP commands.
 * Dispatch each complete command before feeding the next method token. */
static int
httpd_plain(httpd_t *httpd, http_connection_t *conn, const char *data, int length)
{
    while (length > 0) {
        if (!conn->request) conn->request = http_request_init();
        if (!conn->request) return -1;
        int used = http_request_consume(conn->request, data, length);
        if (used <= 0 || used > length) {
            logger_log(httpd->logger, LOGGER_ERR, "httpd parse failed: %s",
                       http_request_get_error_name(conn->request));
            return -1;
        }
        data += used;
        length -= used;
        if (!http_request_is_complete(conn->request)) continue;

        http_response_t *response = NULL;
#if defined(__linux__) && defined(TCP_INFO)
        if (httpd->callbacks.conn_rtt) {
            struct tcp_info info = {0};
            socklen_t size = sizeof(info);
            if (!getsockopt(conn->socket_fd, IPPROTO_TCP, TCP_INFO, &info, &size) &&
                size >= offsetof(struct tcp_info,tcpi_rtt) + sizeof(info.tcpi_rtt) &&
                !info.tcpi_retransmits && info.tcpi_rtt)
                httpd->callbacks.conn_rtt(conn->user_data, info.tcpi_rtt);
        }
#endif
        httpd->callbacks.conn_request(conn->user_data, conn->request, &response);
        http_request_destroy(conn->request);
        conn->request = NULL;
        if (!response) return -1;
        int bytes;
        const char *reply = http_response_get_data(response, &bytes);
        int result = conn->hap ? httpd_hap_send(conn, reply, bytes) :
            httpd_send_all(conn->socket_fd, (const unsigned char *)reply, bytes);
        int disconnect = http_response_get_disconnect(response);
        http_response_destroy(response);
        if (result || disconnect) return -1;
        if (!conn->hap && httpd->callbacks.conn_detach &&
            httpd->callbacks.conn_detach(conn->user_data, conn->socket_fd)) {
            conn->detached = 1;
            return -1;
        }

        /* Never treat a plaintext suffix after pair-verify as authenticated. */
        if (!conn->hap && httpd->callbacks.conn_hap &&
            httpd->callbacks.conn_hap(conn->user_data)) {
            if (!httpd->callbacks.conn_hap_keys ||
                httpd->callbacks.conn_hap_keys(conn->user_data, conn->hap_out_key,
                                               conn->hap_in_key) != 0)
                return -1;
            conn->hap = 1;
            conn->hap_out_ctr = conn->hap_in_ctr = 0;
            conn->hap_inlen = 0;
            logger_log(httpd->logger, LOGGER_INFO, "HAP control channel encryption enabled");
            if (length) return httpd_receive(httpd, conn, data, length);
        }
    }
    return 0;
}

static THREAD_RETVAL
httpd_thread(void *arg)
{
    httpd_t *httpd = arg;
    char buffer[1024];
    int i;

    assert(httpd);

    while (1) {
        fd_set rfds;
        struct timeval tv;
        int nfds=0;
        int ret;

        MUTEX_LOCK(httpd->run_mutex);
        if (!httpd->running) {
            MUTEX_UNLOCK(httpd->run_mutex);
            break;
        }
        MUTEX_UNLOCK(httpd->run_mutex);

        /* Set timeout value to 5ms */
        tv.tv_sec = 1;
        tv.tv_usec = 5000;

        /* Get the correct nfds value and set rfds */
        FD_ZERO(&rfds);
        if (httpd->open_connections < httpd->max_connections) {
            if (httpd->server_fd4 != -1) {
                FD_SET(httpd->server_fd4, &rfds);
                if (nfds <= httpd->server_fd4) {
                    nfds = httpd->server_fd4+1;
                }
            }
            if (httpd->server_fd6 != -1) {
                FD_SET(httpd->server_fd6, &rfds);
                if (nfds <= httpd->server_fd6) {
                    nfds = httpd->server_fd6+1;
                }
            }
        }
        for (i=0; i<httpd->max_connections; i++) {
            int socket_fd;
            if (!httpd->connections[i].connected) {
                continue;
            }
            socket_fd = httpd->connections[i].socket_fd;
            FD_SET(socket_fd, &rfds);
            if (nfds <= socket_fd) {
                nfds = socket_fd+1;
            }
        }

        ret = select(nfds, &rfds, NULL, NULL, &tv);
        if (ret == 0) {
            /* Timeout happened */
            continue;
        } else if (ret == -1) {
            logger_log(httpd->logger, LOGGER_ERR, "httpd error in select");
            break;
        }

        if (httpd->open_connections < httpd->max_connections &&
            httpd->server_fd4 != -1 && FD_ISSET(httpd->server_fd4, &rfds)) {
            ret = httpd_accept_connection(httpd, httpd->server_fd4, 0);
            if (ret == -1) {
                logger_log(httpd->logger, LOGGER_ERR, "httpd error in accept ipv4");
                break;
            } else if (ret == 0) {
                continue;
            }
        }
        if (httpd->open_connections < httpd->max_connections &&
            httpd->server_fd6 != -1 && FD_ISSET(httpd->server_fd6, &rfds)) {
            ret = httpd_accept_connection(httpd, httpd->server_fd6, 1);
            if (ret == -1) {
                logger_log(httpd->logger, LOGGER_ERR, "httpd error in accept ipv6");
                break;
            } else if (ret == 0) {
                continue;
            }
        }
        for (i=0; i<httpd->max_connections; i++) {
            http_connection_t *connection = &httpd->connections[i];

            if (!connection->connected) {
                continue;
            }
            if (!FD_ISSET(connection->socket_fd, &rfds)) {
                continue;
            }

            logger_log(httpd->logger, LOGGER_DEBUG, "httpd receiving on socket %d", connection->socket_fd);
            ret = recv(connection->socket_fd, buffer, sizeof(buffer), 0);
            if (ret > 0 && getenv("RPIPLAY_TRACE"))
                httpd_trace_dump(buffer, ret);
            if (ret == 0) {
                logger_log(httpd->logger, LOGGER_INFO, "Connection closed for socket %d", connection->socket_fd);
                httpd_remove_connection(httpd, connection);
                continue;
            }

            if (ret < 0 || httpd_receive(httpd, connection, buffer, ret) < 0)
                httpd_remove_connection(httpd, connection);
        }
    }

    /* Remove all connections that are still connected */
    for (i=0; i<httpd->max_connections; i++) {
        http_connection_t *connection = &httpd->connections[i];

        if (!connection->connected) {
            continue;
        }
        logger_log(httpd->logger, LOGGER_INFO, "Removing connection for socket %d", connection->socket_fd);
        httpd_remove_connection(httpd, connection);
    }

    /* Close server sockets since they are not used any more */
    if (httpd->server_fd4 != -1) {
        shutdown(httpd->server_fd4, SHUT_RDWR);
        closesocket(httpd->server_fd4);
        httpd->server_fd4 = -1;
    }
    if (httpd->server_fd6 != -1) {
        shutdown(httpd->server_fd6, SHUT_RDWR);
        closesocket(httpd->server_fd6);
        httpd->server_fd6 = -1;
    }

    // Ensure running reflects the actual state
    MUTEX_LOCK(httpd->run_mutex);
    httpd->running = 0;
    MUTEX_UNLOCK(httpd->run_mutex);

    logger_log(httpd->logger, LOGGER_DEBUG, "Exiting HTTP thread");

    return 0;
}

int
httpd_start(httpd_t *httpd, unsigned short *port)
{
    /* How many connection attempts are kept in queue */
    int backlog = 5;

    assert(httpd);
    assert(port);

    MUTEX_LOCK(httpd->run_mutex);
    if (httpd->running || !httpd->joined) {
        MUTEX_UNLOCK(httpd->run_mutex);
        return 0;
    }

    httpd->server_fd4 = netutils_init_socket(port, 0, 0);
    if (httpd->server_fd4 == -1) {
        logger_log(httpd->logger, LOGGER_ERR, "Error initialising socket %d", SOCKET_GET_ERROR());
        MUTEX_UNLOCK(httpd->run_mutex);
        return -1;
    }
    if (listen(httpd->server_fd4, backlog) == -1) {
        logger_log(httpd->logger, LOGGER_ERR, "Error listening to IPv4 socket");
        closesocket(httpd->server_fd4);
        httpd->server_fd4 = -1;
        MUTEX_UNLOCK(httpd->run_mutex);
        return -2;
    }
    /* The same port on IPv6. Without it, or without IPv6, carry on. */
    httpd->server_fd6 = netaddr_ipv6_enabled() ? netutils_init_socket(port, 1, 0) : -1;
    if (httpd->server_fd6 != -1 && listen(httpd->server_fd6, backlog) == -1) {
        closesocket(httpd->server_fd6);
        httpd->server_fd6 = -1;
    }
    if (httpd->server_fd6 != -1)
        logger_log(httpd->logger, LOGGER_INFO, "Listening on IPv6 port %u too", *port);
    logger_log(httpd->logger, LOGGER_INFO, "Initialized server socket(s)");

    /* Set values correctly and create new thread */
    httpd->running = 1;
    httpd->joined = 0;
    THREAD_CREATE(httpd->thread, httpd_thread, httpd);
    MUTEX_UNLOCK(httpd->run_mutex);

    return 1;
}

int
httpd_is_running(httpd_t *httpd)
{
    int running;

    assert(httpd);

    MUTEX_LOCK(httpd->run_mutex);
    running = httpd->running || !httpd->joined;
    MUTEX_UNLOCK(httpd->run_mutex);

    return running;
}

void
httpd_stop(httpd_t *httpd)
{
    assert(httpd);

    MUTEX_LOCK(httpd->run_mutex);
    if (!httpd->running || httpd->joined) {
        MUTEX_UNLOCK(httpd->run_mutex);
        return;
    }
    httpd->running = 0;
    MUTEX_UNLOCK(httpd->run_mutex);

    THREAD_JOIN(httpd->thread);

    MUTEX_LOCK(httpd->run_mutex);
    httpd->joined = 1;
    MUTEX_UNLOCK(httpd->run_mutex);
}


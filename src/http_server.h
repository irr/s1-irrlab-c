// http_server.h — the libmicrohttpd plumbing shared by the proxy router and
// the tests' mock servers: route table, request decoding, buffered and
// streamed responses, and an in-flight counter for graceful shutdown.
#ifndef S1_HTTP_SERVER_H
#define S1_HTTP_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "str.h"

typedef struct s1_http_request {
    const char *path;  // without the query string
    const char *method;
    s1_header_list headers;
    char *body;  // NUL-terminated; NULL when there was no body
    size_t body_len;
} s1_http_request;

// A response is either a buffered body or a streaming provider. The provider
// fills `buf` with up to `cap` bytes and reports the count through `out`;
// returning false (or writing zero bytes) ends the stream.
typedef struct s1_http_response {
    int status;
    // Buffered body; ownership moves to the server.
    char *body;
    size_t body_len;
    const char *content_type;
    bool (*provider)(void *cls, char *buf, size_t cap, size_t *out);
    void *provider_cls;
    // Frees `provider_cls` once the stream is done. Owned by the server, not
    // by this struct: see the note in s1_http_server_start.
    void (*provider_free)(void *cls);
    s1_header_list headers;
} s1_http_response;

void s1_http_response_init(s1_http_response *res);
// Take ownership of `body`.
void s1_http_response_set_body(s1_http_response *res, char *body, size_t len,
                               const char *content_type);
void s1_http_response_set_provider(s1_http_response *res, const char *content_type,
                                   bool (*provider)(void *cls, char *buf, size_t cap, size_t *out),
                                   void *cls, void (*provider_free)(void *cls));
void s1_http_response_set_header(s1_http_response *res, const char *name, const char *value);
void s1_http_response_free(s1_http_response *res);

typedef struct {
    const char *path;
    const char *method;  // NULL matches any method
    void (*handler)(void *cls, s1_http_request *req, s1_http_response *res);
} s1_route;

typedef struct {
    const s1_route *routes;
    size_t route_count;
    // Called when no route matches; NULL gives a bare 404.
    void (*fallback)(void *cls, s1_http_request *req, s1_http_response *res);
    void *cls;
    size_t max_body;  // 0 means no limit; past it the request gets a 413
    unsigned thread_pool_size;
} s1_http_server_config;

typedef struct s1_http_server s1_http_server;

// Binds and starts listening. `port` of 0 picks an ephemeral one, readable
// afterwards with s1_http_server_port. Returns NULL on failure, with *error
// set to a heap description.
s1_http_server *s1_http_server_start(const s1_http_server_config *config, const char *host,
                                     uint16_t port, char **error);

// The port actually bound; 0 when the server is not listening.
uint16_t s1_http_server_port(const s1_http_server *server);

// Requests being handled right now.
size_t s1_http_server_in_flight(const s1_http_server *server);

// Wait until nothing is in flight, at most `timeout_ms`. True when drained.
bool s1_http_server_drain(s1_http_server *server, long timeout_ms);

// Stop accepting and release the daemon. In-flight requests are cut; use
// s1_http_server_drain first for a graceful shutdown.
void s1_http_server_stop(s1_http_server *server);

#endif  // S1_HTTP_SERVER_H

#include "http_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <microhttpd.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// Default worker pool, matching the C++ build's CPPHTTPLIB_THREAD_POOL_COUNT.
#define S1_HTTP_SERVER_DEFAULT_THREADS 32
// How many bytes libmicrohttpd asks a streaming provider for at a time.
#define S1_HTTP_SERVER_BLOCK_SIZE 16384

// ---- response -------------------------------------------------------------

void s1_http_response_init(s1_http_response *res) {
    memset(res, 0, sizeof(*res));
    res->status = 200;
    res->content_type = "text/plain";
}

void s1_http_response_set_body(s1_http_response *res, char *body, size_t len,
                               const char *content_type) {
    free(res->body);
    res->body = body;
    res->body_len = len;
    res->content_type = content_type;
    res->provider = NULL;
    res->provider_cls = NULL;
    res->provider_free = NULL;
}

void s1_http_response_set_provider(s1_http_response *res, const char *content_type,
                                   bool (*provider)(void *cls, char *buf, size_t cap, size_t *out),
                                   void *cls, void (*provider_free)(void *cls)) {
    free(res->body);
    res->body = NULL;
    res->body_len = 0;
    res->content_type = content_type;
    res->provider = provider;
    res->provider_cls = cls;
    res->provider_free = provider_free;
}

void s1_http_response_set_header(s1_http_response *res, const char *name, const char *value) {
    s1_header_list_push(&res->headers, name, value);
}

void s1_http_response_free(s1_http_response *res) {
    free(res->body);
    res->body = NULL;
    s1_header_list_free(&res->headers);
}

// ---- server ---------------------------------------------------------------

struct s1_http_server {
    // Held by value: the caller's config may be a stack temporary.
    s1_http_server_config config;
    struct MHD_Daemon *daemon;
    uint16_t port;

    // In-flight tracking for a graceful shutdown. Counted from the moment the
    // request headers land until the request is finished, so streamed replies
    // are covered too.
    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t in_flight;
};

// Per-connection state, kept alive across the handler's repeated calls.
typedef struct {
    s1_str body;
    size_t total;
    bool rejected;
} conn_state;

static enum MHD_Result header_cb(void *cls, enum MHD_ValueKind kind, const char *key,
                                 const char *value) {
    (void)kind;
    s1_header_list *list = cls;
    if (key == NULL || value == NULL) return MHD_YES;
    s1_header_list_push(list, key, value);
    return MHD_YES;
}

// Wrap a streaming provider for libmicrohttpd's content reader.
typedef struct {
    bool (*provider)(void *cls, char *buf, size_t cap, size_t *out);
    void *cls;
    void (*provider_free)(void *cls);
    bool done;
} crc_ctx;

static ssize_t mhd_content_reader(void *cls, uint64_t pos, char *buf, size_t max) {
    (void)pos;
    crc_ctx *ctx = cls;
    if (ctx->done) return MHD_CONTENT_READER_END_OF_STREAM;

    size_t written = 0;
    if (!ctx->provider(ctx->cls, buf, max, &written) || written == 0) {
        ctx->done = true;
        return MHD_CONTENT_READER_END_OF_STREAM;
    }
    return (ssize_t)written;
}

static void mhd_content_reader_free(void *cls) {
    crc_ctx *ctx = cls;
    if (ctx->provider_free != NULL) ctx->provider_free(ctx->cls);
    free(ctx);
}

static void add_headers(struct MHD_Response *response, const s1_header_list *headers) {
    for (size_t i = 0; i < headers->count; ++i) {
        MHD_add_response_header(response, headers->items[i].name, headers->items[i].value);
    }
}

// True when the handler already put a Content-Type in the header list; MHD
// would then send two.
static bool has_content_type(const s1_header_list *headers) {
    for (size_t i = 0; i < headers->count; ++i) {
        if (strcasecmp(headers->items[i].name, "content-type") == 0) return true;
    }
    return false;
}

static void queue_buffered(struct MHD_Connection *conn, s1_http_response *res) {
    // MUST_COPY: libmicrohttpd takes its own copy, so the buffer can be freed
    // as soon as this call returns.
    struct MHD_Response *response = MHD_create_response_from_buffer(
        res->body_len, res->body != NULL ? res->body : (void *)"", MHD_RESPMEM_MUST_COPY);
    if (response == NULL) return;
    if (res->content_type != NULL && !has_content_type(&res->headers)) {
        MHD_add_response_header(response, "Content-Type", res->content_type);
    }
    add_headers(response, &res->headers);
    MHD_queue_response(conn, res->status, response);
    MHD_destroy_response(response);
}

static void queue_streamed(struct MHD_Connection *conn, s1_http_response *res) {
    crc_ctx *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) return;
    ctx->provider = res->provider;
    ctx->cls = res->provider_cls;
    ctx->provider_free = res->provider_free;

    struct MHD_Response *response =
        MHD_create_response_from_callback(MHD_SIZE_UNKNOWN, S1_HTTP_SERVER_BLOCK_SIZE,
                                          mhd_content_reader, ctx, mhd_content_reader_free);
    if (response == NULL) {
        mhd_content_reader_free(ctx);
        return;
    }
    if (res->content_type != NULL && !has_content_type(&res->headers)) {
        MHD_add_response_header(response, "Content-Type", res->content_type);
    }
    add_headers(response, &res->headers);
    MHD_queue_response(conn, res->status, response);
    MHD_destroy_response(response);
}

static void queue_status(struct MHD_Connection *conn, int status, const char *body) {
    struct MHD_Response *response =
        MHD_create_response_from_buffer(strlen(body), (void *)body, MHD_RESPMEM_MUST_COPY);
    if (response == NULL) return;
    MHD_add_response_header(response, "Content-Type", "text/plain");
    MHD_queue_response(conn, status, response);
    MHD_destroy_response(response);
}

static enum MHD_Result access_cb(void *cls, struct MHD_Connection *conn, const char *url,
                                 const char *method, const char *version, const char *upload_data,
                                 size_t *upload_data_size, void **con_cls) {
    (void)version;
    s1_http_server *server = cls;
    conn_state *state = *con_cls;

    // Headers phase: start accumulating the body and mark the request as
    // being handled.
    if (state == NULL) {
        state = calloc(1, sizeof(*state));
        if (state == NULL) return MHD_NO;
        s1_str_init(&state->body);
        *con_cls = state;
        *upload_data_size = 0;

        pthread_mutex_lock(&server->mu);
        server->in_flight++;
        pthread_mutex_unlock(&server->mu);
        return MHD_YES;
    }

    // Body chunk.
    if (upload_data != NULL && *upload_data_size > 0) {
        size_t n = *upload_data_size;
        *upload_data_size = 0;
        if (server->config.max_body > 0 && state->total + n > server->config.max_body) {
            state->rejected = true;  // keep reading, report the cap at the end
        } else if (!state->rejected) {
            if (s1_str_append(&state->body, upload_data, n) != 0) state->rejected = true;
            state->total += n;
        }
        return MHD_YES;
    }

    // Completion.
    if (state->rejected) {
        queue_status(conn, MHD_HTTP_CONTENT_TOO_LARGE, "request entity too large");
        return MHD_YES;
    }

    char *path_copy = NULL;
    const char *query = strchr(url, '?');
    path_copy = query != NULL ? s1_fmt("%.*s", (int)(query - url), url) : s1_dup(url);
    if (path_copy == NULL) return MHD_NO;

    s1_http_request req;
    memset(&req, 0, sizeof(req));
    req.path = path_copy;
    req.method = method;
    s1_header_list_init(&req.headers);
    MHD_get_connection_values(conn, MHD_HEADER_KIND, header_cb, &req.headers);
    req.body_len = state->body.len;
    // Ownership of the accumulated buffer moves into the request.
    req.body = state->body.data != NULL ? state->body.data : s1_dup("");
    state->body.data = NULL;
    state->body.len = 0;
    state->body.cap = 0;

    s1_http_response res;
    s1_http_response_init(&res);

    const s1_route *chosen = NULL;
    for (size_t i = 0; i < server->config.route_count; ++i) {
        const s1_route *route = &server->config.routes[i];
        if (route->method != NULL && strcasecmp(route->method, method) != 0) continue;
        if (strcmp(route->path, path_copy) != 0) continue;
        chosen = route;
        break;
    }

    if (chosen != NULL) {
        chosen->handler(server->config.cls, &req, &res);
    } else if (server->config.fallback != NULL) {
        server->config.fallback(server->config.cls, &req, &res);
    } else {
        res.status = 404;
        s1_http_response_set_body(&res, s1_dup("not found"), 9, "text/plain");
    }

    if (res.provider != NULL) {
        queue_streamed(conn, &res);
    } else {
        queue_buffered(conn, &res);
    }

    s1_http_response_free(&res);
    free(req.body);
    s1_header_list_free(&req.headers);
    free(path_copy);
    return MHD_YES;
}

static void request_finished(void *cls, struct MHD_Connection *conn, void **con_cls,
                             enum MHD_RequestTerminationCode code) {
    (void)cls;
    (void)conn;
    (void)code;
    s1_http_server *server = cls;
    conn_state *state = *con_cls;
    if (state == NULL) return;

    s1_str_free(&state->body);
    free(state);
    *con_cls = NULL;

    pthread_mutex_lock(&server->mu);
    if (server->in_flight > 0) server->in_flight--;
    pthread_cond_broadcast(&server->cv);
    pthread_mutex_unlock(&server->mu);
}

s1_http_server *s1_http_server_start(const s1_http_server_config *config, const char *host,
                                     uint16_t port, char **error) {
    if (error != NULL) *error = NULL;

    s1_http_server *server = calloc(1, sizeof(*server));
    if (server == NULL) {
        if (error != NULL) *error = s1_dup("out of memory");
        return NULL;
    }
    server->config = *config;
    server->port = port;
    pthread_mutex_init(&server->mu, NULL);
    pthread_cond_init(&server->cv, NULL);

    unsigned threads =
        config->thread_pool_size > 0 ? config->thread_pool_size : S1_HTTP_SERVER_DEFAULT_THREADS;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host != NULL ? host : "127.0.0.1", &addr.sin_addr) != 1) {
        pthread_mutex_destroy(&server->mu);
        pthread_cond_destroy(&server->cv);
        free(server);
        if (error != NULL)
            *error = s1_fmt("cannot parse the listen address `%s`", host != NULL ? host : "");
        return NULL;
    }

    server->daemon = MHD_start_daemon(
        MHD_USE_INTERNAL_POLLING_THREAD, 0, NULL, NULL, access_cb, server,
        // SOCK_ADDR_LEN takes the length first, then the pointer — the reverse
        // of bind(). The deprecated SOCK_ADDR takes the pointer alone.
        MHD_OPTION_SOCK_ADDR_LEN, (socklen_t)sizeof(addr), &addr, MHD_OPTION_THREAD_POOL_SIZE,
        threads, MHD_OPTION_NOTIFY_COMPLETED, request_finished, server, MHD_OPTION_END);
    if (server->daemon == NULL) {
        pthread_mutex_destroy(&server->mu);
        pthread_cond_destroy(&server->cv);
        free(server);
        if (error != NULL) *error = s1_dup("cannot bind the listening socket");
        return NULL;
    }

    const union MHD_DaemonInfo *info =
        MHD_get_daemon_info(server->daemon, MHD_DAEMON_INFO_BIND_PORT);
    if (info != NULL) server->port = info->port;
    return server;
}

uint16_t s1_http_server_port(const s1_http_server *server) {
    return server != NULL ? server->port : 0;
}

size_t s1_http_server_in_flight(const s1_http_server *server) {
    if (server == NULL) return 0;
    s1_http_server *mutable_server = (s1_http_server *)server;
    pthread_mutex_lock(&mutable_server->mu);
    size_t n = mutable_server->in_flight;
    pthread_mutex_unlock(&mutable_server->mu);
    return n;
}

bool s1_http_server_drain(s1_http_server *server, long timeout_ms) {
    pthread_mutex_lock(&server->mu);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += deadline.tv_nsec / 1000000000L;
        deadline.tv_nsec %= 1000000000L;
    }
    while (server->in_flight > 0) {
        if (pthread_cond_timedwait(&server->cv, &server->mu, &deadline) == ETIMEDOUT) {
            pthread_mutex_unlock(&server->mu);
            return false;
        }
    }
    pthread_mutex_unlock(&server->mu);
    return true;
}

void s1_http_server_stop(s1_http_server *server) {
    if (server == NULL) return;
    if (server->daemon != NULL) {
        MHD_stop_daemon(server->daemon);
        server->daemon = NULL;
    }
    pthread_mutex_destroy(&server->mu);
    pthread_cond_destroy(&server->cv);
    free(server);
}

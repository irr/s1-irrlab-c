// mock.c — see mock.h. Built on the same http_server the proxy runs on.
#include "mock.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http_server.h"

#define MOCK_ROUTE_COUNT 3

static const char *const kMockRoutes[MOCK_ROUTE_COUNT] = {S1_MOCK_DECISIONS, S1_MOCK_CHAT,
                                                          S1_MOCK_MESSAGES};

typedef struct {
    const char *path;
    s1_mock_responder fn;
    void *cls;
} mock_route;

struct s1_mock {
    s1_http_server *server;
    mock_route routes[MOCK_ROUTE_COUNT];

    pthread_mutex_t mu;
    s1_mock_record *recorded;
    size_t count;
    size_t cap;
};

static void respond(s1_mock_reply *reply, int status, char *body, const char *content_type) {
    reply->status = status;
    reply->body = body;
    reply->content_type = content_type;
}

void s1_mock_respond_json(s1_mock_reply *reply, int status, const cJSON *body) {
    char *text = s1_json_dump(body);
    respond(reply, status, text != NULL ? text : s1_dup("{}"), "application/json");
}

void s1_mock_respond_raw(s1_mock_reply *reply, int status, const char *body,
                         const char *content_type) {
    respond(reply, status, s1_dup(body != NULL ? body : ""), content_type);
}

static void record(s1_mock *mock, const s1_http_request *req) {
    pthread_mutex_lock(&mock->mu);
    if (mock->count == mock->cap) {
        size_t cap = mock->cap ? mock->cap * 2 : 8;
        s1_mock_record *items = realloc(mock->recorded, cap * sizeof(*items));
        if (items == NULL) {
            pthread_mutex_unlock(&mock->mu);
            return;
        }
        mock->recorded = items;
        mock->cap = cap;
    }
    s1_mock_record *entry = &mock->recorded[mock->count++];
    entry->path = s1_dup(req->path);
    s1_header_list_init(&entry->headers);
    for (size_t i = 0; i < req->headers.count; ++i) {
        s1_header_list_push(&entry->headers, req->headers.items[i].name,
                            req->headers.items[i].value);
    }
    entry->body = s1_dup(req->body != NULL ? req->body : "");
    pthread_mutex_unlock(&mock->mu);
}

static void mock_handler(void *cls, s1_http_request *req, s1_http_response *res) {
    s1_mock *mock = cls;
    record(mock, req);

    const mock_route *chosen = NULL;
    for (size_t i = 0; i < MOCK_ROUTE_COUNT; ++i) {
        if (strcmp(mock->routes[i].path, req->path) == 0) {
            chosen = &mock->routes[i];
            break;
        }
    }

    s1_mock_reply reply;
    memset(&reply, 0, sizeof(reply));
    reply.status = 404;
    reply.body = s1_dup("");
    reply.content_type = "text/plain";
    if (chosen != NULL && chosen->fn != NULL) {
        s1_mock_request view;
        view.path = req->path;
        view.headers = &req->headers;
        view.body = req->body;
        chosen->fn(chosen->cls, &view, &reply);
    }

    res->status = reply.status;
    s1_http_response_set_body(res, reply.body, reply.body != NULL ? strlen(reply.body) : 0,
                              reply.content_type);
}

s1_mock *s1_mock_new(void) {
    s1_mock *mock = calloc(1, sizeof(*mock));
    if (mock == NULL) return NULL;
    pthread_mutex_init(&mock->mu, NULL);

    for (size_t i = 0; i < MOCK_ROUTE_COUNT; ++i) {
        mock->routes[i].path = kMockRoutes[i];
    }

    static const s1_route kMockRoutesTable[MOCK_ROUTE_COUNT] = {
        {S1_MOCK_DECISIONS, "POST", mock_handler},
        {S1_MOCK_CHAT, "POST", mock_handler},
        {S1_MOCK_MESSAGES, "POST", mock_handler},
    };

    s1_http_server_config config;
    memset(&config, 0, sizeof(config));
    config.routes = kMockRoutesTable;
    config.route_count = MOCK_ROUTE_COUNT;
    config.cls = mock;
    config.max_body = 64u * 1024u * 1024u;
    config.thread_pool_size = 4;

    char *error = NULL;
    mock->server = s1_http_server_start(&config, "127.0.0.1", 0, &error);
    if (mock->server == NULL) {
        fprintf(stderr, "mock server: %s\n", error != NULL ? error : "cannot start");
        free(error);
        pthread_mutex_destroy(&mock->mu);
        free(mock);
        return NULL;
    }
    return mock;
}

void s1_mock_drain(s1_mock *mock, long timeout_ms) {
    if (mock == NULL) return;
    s1_http_server_drain(mock->server, timeout_ms);
}

void s1_mock_free(s1_mock *mock) {
    if (mock == NULL) return;
    // A responder may still be running (a slow script, or a client that gave
    // up); let it finish before the server goes away.
    s1_mock_drain(mock, 5000);
    s1_http_server_stop(mock->server);
    for (size_t i = 0; i < mock->count; ++i) {
        free(mock->recorded[i].path);
        s1_header_list_free(&mock->recorded[i].headers);
        free(mock->recorded[i].body);
    }
    free(mock->recorded);
    pthread_mutex_destroy(&mock->mu);
    free(mock);
}

void s1_mock_set(s1_mock *mock, const char *route, s1_mock_responder fn, void *cls) {
    for (size_t i = 0; i < MOCK_ROUTE_COUNT; ++i) {
        if (strcmp(mock->routes[i].path, route) == 0) {
            mock->routes[i].fn = fn;
            mock->routes[i].cls = cls;
            return;
        }
    }
    fprintf(stderr, "mock: unknown route `%s`\n", route != NULL ? route : "");
}

char *s1_mock_uri(const s1_mock *mock) {
    return s1_fmt("http://127.0.0.1:%u", (unsigned)s1_http_server_port(mock->server));
}

size_t s1_mock_count(const s1_mock *mock, const char *path) {
    pthread_mutex_lock(&((s1_mock *)mock)->mu);
    size_t n = 0;
    for (size_t i = 0; i < mock->count; ++i) {
        if (strcmp(mock->recorded[i].path, path) == 0) ++n;
    }
    pthread_mutex_unlock(&((s1_mock *)mock)->mu);
    return n;
}

const s1_mock_record *s1_mock_records(const s1_mock *mock, size_t *out_count) {
    pthread_mutex_lock(&((s1_mock *)mock)->mu);
    *out_count = mock->count;
    pthread_mutex_unlock(&((s1_mock *)mock)->mu);
    return mock->recorded;
}

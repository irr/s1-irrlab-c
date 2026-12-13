// mock.h — in-process HTTP mocks standing in for the decider and both model
// tiers: scriptable per-route responders, everything else 404s, and every
// request is recorded so a test can assert on what the proxy actually sent.
#ifndef S1_MOCK_H
#define S1_MOCK_H

#include <stdbool.h>
#include <stddef.h>

#include "json.h"
#include "str.h"

// What a responder sees: borrowed from the request being served.
typedef struct {
    const char *path;
    const s1_header_list *headers;
    const char *body;
} s1_mock_request;

// What is kept afterwards: owned copies.
typedef struct {
    char *path;
    s1_header_list headers;
    char *body;
} s1_mock_record;

// What the responder wants sent back. `body` is taken over by the mock.
typedef struct {
    int status;
    char *body;
    const char *content_type;
} s1_mock_reply;

typedef void (*s1_mock_responder)(void *cls, const s1_mock_request *req, s1_mock_reply *reply);

typedef struct s1_mock s1_mock;

// The three routes a mock serves; anything else is a 404, the way an unmatched
// wiremock mount behaved.
#define S1_MOCK_DECISIONS "/v1/decisions"
#define S1_MOCK_CHAT "/v1/chat/completions"
#define S1_MOCK_MESSAGES "/v1/messages"

s1_mock *s1_mock_new(void);
// Wait until no request is being handled, at most `timeout_ms`. Call before
// freeing anything a responder still points at.
void s1_mock_drain(s1_mock *mock, long timeout_ms);
void s1_mock_free(s1_mock *mock);

// Install the responder for one route; NULL restores the bare 404.
void s1_mock_set(s1_mock *mock, const char *route, s1_mock_responder fn, void *cls);

// "http://127.0.0.1:<port>", heap string.
char *s1_mock_uri(const s1_mock *mock);

// Requests recorded for `path`, oldest first.
size_t s1_mock_count(const s1_mock *mock, const char *path);
// Every recorded request, oldest first.
const s1_mock_record *s1_mock_records(const s1_mock *mock, size_t *out_count);

// Fill `reply` with a JSON body.
void s1_mock_respond_json(s1_mock_reply *reply, int status, const cJSON *body);
// Fill `reply` with bytes as they are.
void s1_mock_respond_raw(s1_mock_reply *reply, int status, const char *body,
                         const char *content_type);

#endif  // S1_MOCK_H

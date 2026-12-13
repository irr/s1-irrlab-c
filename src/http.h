// http.h — the libcurl wrapper every outbound request goes through: blocking
// POST/GET helpers (decider, buffered tier replies) and s1_stream, a streamed
// POST whose response head and body chunks are delivered while the transfer
// runs. Timeouts map directly onto the ones reqwest applied: a whole-request
// timeout and a connect timeout.
#ifndef S1_HTTP_H
#define S1_HTTP_H

#include <stdbool.h>
#include <stddef.h>

#include "str.h"

typedef struct {
    // A response arrived from the server (any status). False means the request
    // could not be completed: refused, timed out, broken mid-transfer.
    bool ok;
    long status;
    // NUL-terminated, plus the exact byte count.
    char *body;
    size_t body_len;
    s1_header_list headers;  // in arrival order, final response only
    char *error;             // curl's error text when !ok
} s1_reply;

// Blocking POST with a JSON body; reads the whole response.
// `timeout_ms` / `connect_timeout_ms` of 0 mean "no limit".
s1_reply s1_http_post(const char *url, const char *body, const s1_header_list *headers,
                      long timeout_ms, long connect_timeout_ms);

// Blocking GET (health probes, tests).
s1_reply s1_http_get(const char *url, long timeout_ms);

void s1_reply_free(s1_reply *reply);

// ---- streamed POST --------------------------------------------------------

// A POST transfer decoupled into a head phase (status + headers, used for
// routing and failover decisions before any byte is forwarded) and a body
// phase (chunks consumed by the response provider while the transfer runs).
// The transfer runs on its own thread; s1_stream_cancel aborts it at any point,
// also unblocking a socket stuck mid-transfer.
typedef struct {
    bool ok;  // transport reached the server
    long status;
    s1_header_list headers;
    char *error;  // when !ok
} s1_stream_head;

typedef struct s1_stream s1_stream;

// Starts the transfer on a worker thread and returns immediately.
s1_stream *s1_stream_start(const char *url, const char *body, const s1_header_list *headers,
                           long timeout_ms, long connect_timeout_ms);

// Cancels the transfer and joins the worker; safe to call twice.
void s1_stream_free(s1_stream *stream);

// Blocks until the response head arrived or the request failed. Returns false
// only when the head could not be published (out of memory).
// Blocks until the response head arrived or the request failed. Returns false
// only when the head could not be published (out of memory). Ownership of
// `out->headers` moves to the caller.
bool s1_stream_wait_head(s1_stream *stream, s1_stream_head *out);
// Releases the error text; the caller keeps owning the headers.
void s1_stream_head_free(s1_stream_head *head);

// Blocks up to `timeout_ms` (< 0 waits forever) for the next body chunk. Returns
// true and hands out a heap chunk in *out; returns false when the body ended
// (*timed_out = false) or the wait elapsed (*timed_out = true).
bool s1_stream_next(s1_stream *stream, char **out, size_t *len, long timeout_ms, bool *timed_out);

// Whether the body finished and every chunk was consumed.
bool s1_stream_finished(s1_stream *stream);

// Whether the transfer completed without error or cancellation.
bool s1_stream_body_ok(s1_stream *stream);
// Heap copy of the failure text, or NULL while the transfer is clean.
char *s1_stream_error(s1_stream *stream);

// Abort the transfer and discard the rest of the body.
void s1_stream_cancel(s1_stream *stream);

// Read the remaining body to completion as one heap string; NULL on OOM.
char *s1_stream_drain(s1_stream *stream);

#endif  // S1_HTTP_H

// upstream.h — the two model tiers and the HTTP client that talks to each.
// Port of src/upstream.rs; streaming requests are driven by the server through
// the URLs and headers exposed here.
#ifndef S1_UPSTREAM_H
#define S1_UPSTREAM_H

#include <stdbool.h>
#include <stdint.h>

#include "config.h"
#include "http.h"
#include "json.h"
#include "str.h"

typedef enum { S1_TIER_TOP, S1_TIER_FLASH } s1_tier;

const char *s1_tier_str(s1_tier tier);
s1_tier s1_other_tier(s1_tier tier);

// Connect timeout every upstream request uses.
#define S1_UPSTREAM_CONNECT_TIMEOUT_MS 15000L

// Client headers that must reach a Messages-capable upstream. Nothing else, in
// particular no credentials, is forwarded.
typedef struct {
    char *version;  // NULL when the client sent none
    char *beta;     // NULL when the client sent none
} s1_messages_headers;

void s1_messages_headers_init(s1_messages_headers *h);
// Lift the two dialect headers out of a client header list.
void s1_messages_headers_extract(s1_messages_headers *h, const s1_header_list *client);
void s1_messages_headers_free(s1_messages_headers *h);
// Dialect headers for the upstream request (always a version, defaulting like
// the Rust code, plus the beta when the client sent one).
void s1_messages_headers_apply(const s1_messages_headers *h, s1_header_list *out);

// One upstream, reachable both as a chat-completions server and, for servers
// that serve it, as an Anthropic Messages server (both paths hang off the
// configured base_url).
typedef struct {
    char *model;
    bool has_max_output_tokens;
    uint64_t max_output_tokens;

    char *chat_url;
    char *messages_url;
    char *api_key;    // NULL when the tier has no key
    long timeout_ms;  // whole-request limit, 0 = wait forever
} s1_upstream;

s1_upstream s1_upstream_new(const s1_tier_config *cfg);
void s1_upstream_free(s1_upstream *up);

// POST a chat-completions body, reading the whole response. The caller's own
// credentials are never forwarded; only this tier's configured key (if any) is
// sent.
s1_reply s1_upstream_send(const s1_upstream *up, const cJSON *body);

// The client's Messages body retargeted at this tier: its model name and
// output-token cap; everything else travels untouched. Ownership moves out.
cJSON *s1_upstream_native_body(const s1_upstream *up, const cJSON *request);

// Authorization (if configured) for an upstream request. Caller frees.
s1_header_list s1_upstream_auth_headers(const s1_upstream *up);
// Authorization plus the dialect headers for a native Messages request.
s1_header_list s1_upstream_messages_headers(const s1_upstream *up,
                                            const s1_messages_headers *dialect);

#endif  // S1_UPSTREAM_H

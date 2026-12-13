#include "upstream.h"

#include <stdlib.h>
#include <string.h>

static const char *const kDefaultVersion = "2023-06-01";

const char *s1_tier_str(s1_tier tier) { return tier == S1_TIER_TOP ? "top" : "flash"; }

s1_tier s1_other_tier(s1_tier tier) { return tier == S1_TIER_TOP ? S1_TIER_FLASH : S1_TIER_TOP; }

// ---- dialect headers ------------------------------------------------------

void s1_messages_headers_init(s1_messages_headers *h) {
    h->version = NULL;
    h->beta = NULL;
}

void s1_messages_headers_extract(s1_messages_headers *h, const s1_header_list *client) {
    const char *version = s1_header_get(client, "anthropic-version");
    const char *beta = s1_header_get(client, "anthropic-beta");
    free(h->version);
    free(h->beta);
    h->version = version != NULL ? s1_dup(version) : NULL;
    h->beta = beta != NULL ? s1_dup(beta) : NULL;
}

void s1_messages_headers_free(s1_messages_headers *h) {
    free(h->version);
    h->version = NULL;
    free(h->beta);
    h->beta = NULL;
}

void s1_messages_headers_apply(const s1_messages_headers *h, s1_header_list *out) {
    s1_header_list_push(out, "anthropic-version",
                        h->version != NULL ? h->version : kDefaultVersion);
    if (h->beta != NULL) s1_header_list_push(out, "anthropic-beta", h->beta);
}

// ---- one upstream ---------------------------------------------------------

s1_upstream s1_upstream_new(const s1_tier_config *cfg) {
    s1_upstream up;
    memset(&up, 0, sizeof(up));
    up.model = s1_dup(cfg->model);
    up.has_max_output_tokens = cfg->has_max_output_tokens;
    up.max_output_tokens = cfg->max_output_tokens;
    up.chat_url = s1_fmt("%s/chat/completions", cfg->base_url);
    up.messages_url = s1_fmt("%s/messages", cfg->base_url);
    up.api_key = cfg->api_key != NULL ? s1_dup(cfg->api_key) : NULL;
    up.timeout_ms = cfg->has_timeout_secs ? (long)cfg->timeout_secs * 1000 : 0;
    return up;
}

void s1_upstream_free(s1_upstream *up) {
    free(up->model);
    up->model = NULL;
    free(up->chat_url);
    up->chat_url = NULL;
    free(up->messages_url);
    up->messages_url = NULL;
    free(up->api_key);
    up->api_key = NULL;
}

s1_header_list s1_upstream_auth_headers(const s1_upstream *up) {
    s1_header_list headers;
    s1_header_list_init(&headers);
    if (up->api_key != NULL) {
        char *value = s1_fmt("Bearer %s", up->api_key);
        if (value != NULL) s1_header_list_push(&headers, "Authorization", value);
        free(value);
    }
    return headers;
}

s1_header_list s1_upstream_messages_headers(const s1_upstream *up,
                                            const s1_messages_headers *dialect) {
    s1_header_list headers = s1_upstream_auth_headers(up);
    s1_messages_headers_apply(dialect, &headers);
    return headers;
}

s1_reply s1_upstream_send(const s1_upstream *up, const cJSON *body) {
    char *text = s1_json_dump(body);
    s1_header_list headers = s1_upstream_auth_headers(up);
    s1_reply reply = s1_http_post(up->chat_url, text != NULL ? text : "{}", &headers,
                                  up->timeout_ms, S1_UPSTREAM_CONNECT_TIMEOUT_MS);
    s1_header_list_free(&headers);
    free(text);
    return reply;
}

cJSON *s1_upstream_native_body(const s1_upstream *up, const cJSON *request) {
    cJSON *body = s1_json_copy(request);
    if (body == NULL) return NULL;
    s1_json_set(body, "model", s1_json_text(up->model));
    if (up->has_max_output_tokens) {
        uint64_t requested = 0;
        if (s1_json_get_u64(body, "max_tokens", &requested)) {
            uint64_t capped = requested < up->max_output_tokens ? requested : up->max_output_tokens;
            s1_json_set(body, "max_tokens", s1_json_num((double)capped));
        }
    }
    return body;
}

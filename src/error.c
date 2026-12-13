#include "error.h"

#include <stdlib.h>
#include <string.h>

#include "str.h"
#include "utf8.h"

static bool is_client_error(int status) { return status >= 400 && status < 500; }

static const char *anthropic_kind(int status) {
    switch (status) {
        case 400:
        case 422:
            return "invalid_request_error";
        case 401:
            return "authentication_error";
        case 403:
            return "permission_error";
        case 404:
            return "not_found_error";
        case 413:
            return "request_too_large";
        case 429:
            return "rate_limit_error";
        case 503:
        case 529:
            return "overloaded_error";
        default:
            return "api_error";
    }
}

const char *s1_protocol_str(s1_protocol protocol) {
    return protocol == S1_PROTO_OPENAI ? "openai" : "anthropic";
}

cJSON *s1_anthropic_error(int status, const char *message) {
    cJSON *inner = s1_json_obj();
    s1_json_set(inner, "type", s1_json_text(anthropic_kind(status)));
    s1_json_set(inner, "message", s1_json_text(message));

    cJSON *body = s1_json_obj();
    s1_json_set(body, "type", s1_json_text("error"));
    s1_json_set(body, "error", inner);
    return body;
}

cJSON *s1_api_error_body(s1_protocol protocol, int status, const char *message) {
    if (protocol == S1_PROTO_ANTHROPIC) return s1_anthropic_error(status, message);

    cJSON *inner = s1_json_obj();
    s1_json_set(inner, "message", s1_json_text(message));
    s1_json_set(inner, "type",
                s1_json_text(is_client_error(status) ? "invalid_request_error" : "api_error"));
    s1_json_set(inner, "param", s1_json_null());
    s1_json_set(inner, "code", s1_json_null());

    cJSON *body = s1_json_obj();
    s1_json_set(body, "error", inner);
    return body;
}

char *s1_upstream_message(const char *body) {
    cJSON *parsed = s1_json_parse(body);
    // The first candidate that EXISTS is taken, whatever its type; only a
    // string is used, otherwise the whole body becomes the message (the
    // or_else chain in the Rust original behaves exactly this way).
    const cJSON *found = NULL;
    if (parsed != NULL) {
        const cJSON *candidates[] = {
            s1_json_ptr(parsed, "/error/message"),
            s1_json_has(parsed, "error") ? cJSON_GetObjectItemCaseSensitive(parsed, "error") : NULL,
            s1_json_has(parsed, "message") ? cJSON_GetObjectItemCaseSensitive(parsed, "message")
                                           : NULL,
            s1_json_has(parsed, "detail") ? cJSON_GetObjectItemCaseSensitive(parsed, "detail")
                                          : NULL,
        };
        for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
            if (candidates[i] != NULL) {
                found = candidates[i];
                break;
            }
        }
    }

    const char *text = NULL;
    if (!s1_json_str(found, &text)) text = body;

    char *trimmed = s1_utf8_trim_copy(s1_sv_cstr(text));
    char *result = NULL;
    if (trimmed == NULL) {
        result = NULL;
    } else if (trimmed[0] == '\0') {
        free(trimmed);
        result = s1_dup("upstream returned an error");
    } else {
        s1_sv view = s1_sv_cstr(trimmed);
        result = s1_utf8_take(view, 2000);
        free(trimmed);
    }

    cJSON_Delete(parsed);
    return result;
}

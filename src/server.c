#include "server.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "anthropic/mod.h"
#include "anthropic/request.h"
#include "anthropic/response.h"
#include "anthropic/stream.h"
#include "decider.h"
#include "error.h"
#include "http.h"
#include "http_server.h"
#include "json.h"
#include "log.h"
#include "openai.h"
#include "str.h"
#include "upstream.h"
#include "utf8.h"

/// Shared per-instance state: the configuration, the decider and both tiers.
typedef struct {
    s1_config cfg;
    s1_decider *decider;
    s1_upstream top;
    s1_upstream flash;
} state;

static s1_upstream *state_upstream(state *s, s1_tier tier) {
    return tier == S1_TIER_TOP ? &s->top : &s->flash;
}

// ---- constants ------------------------------------------------------------

enum {
    kMaxBodyBytes = 64u * 1024u * 1024u,
    kPingEveryMs = 15000,
    // A wedged upstream must not hold a connection forever.
    kStreamWaitMs = 24L * 60 * 60 * 1000,
};

/// Listed by /v1/models for clients that insist on picking a model; the
/// requested model name never affects routing.
static const char *const kVirtualModel = "s1-auto";

static bool hop_by_hop(const char *name) {
    char *lower = s1_dup(name);
    if (lower == NULL) return false;
    for (char *p = lower; *p != '\0'; ++p) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    bool hop = strcmp(lower, "connection") == 0 || strcmp(lower, "content-length") == 0 ||
               strcmp(lower, "keep-alive") == 0 || strcmp(lower, "transfer-encoding") == 0 ||
               strcmp(lower, "upgrade") == 0;
    free(lower);
    return hop;
}

static bool is_success(long status) { return status >= 200 && status <= 299; }

/// Failures that say the model is unavailable, not that the request is wrong:
/// the other tier may well succeed.
static bool model_failed_status(long status) {
    return status >= 500 || status == 401 || status == 403 || status == 404 || status == 408 ||
           status == 429;
}

/// Status codes that say the upstream does not serve Messages at all (as
/// opposed to rejecting this particular request).
static bool native_unsupported(long status) {
    return status == 404 || status == 405 || status == 501;
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Shortest round-trip form of a double.
static char *fmt_double(double value) {
    for (int prec = 1; prec <= 17; ++prec) {
        char *text = s1_fmt("%.*g", prec, value);
        if (text == NULL) return NULL;
        if (strtod(text, NULL) == value) return text;
        free(text);
    }
    return s1_fmt("%.17g", value);
}

// ---- response plumbing ----------------------------------------------------

static void render_api_error(s1_http_response *res, s1_protocol protocol, int status,
                             const char *message) {
    res->status = status;
    cJSON *body = s1_api_error_body(protocol, status, message);
    char *text = s1_json_dump(body);
    cJSON_Delete(body);
    s1_http_response_set_body(res, text != NULL ? text : s1_dup("{}"),
                              text != NULL ? strlen(text) : 2, "application/json");
}

/// Tell the caller which tier answered and why.
static void stamp(s1_http_response *res, const s1_decision *decision) {
    s1_http_response_set_header(res, "x-s1-tier", s1_tier_str(decision->tier));
    char *header = s1_decision_header(decision);
    if (header != NULL) s1_http_response_set_header(res, "x-s1-decision", header);
    free(header);
}

static void log_routed(s1_protocol protocol, const s1_decision *decision, long status,
                       int64_t started) {
    if (!s1_log_enabled(S1_LOG_INFO)) return;
    int64_t total = monotonic_ms() - started;

    char *p_top = decision->has_p_top ? fmt_double(decision->p_top) : NULL;
    S1_LOG(S1_LOG_INFO,
           "routed protocol=%s tier=%s p_top=%s source=%s failover_from=%s decider_ms=%lld "
           "status=%ld total_ms=%lld",
           s1_protocol_str(protocol), s1_tier_str(decision->tier), p_top != NULL ? p_top : "null",
           s1_source_str(decision->source),
           decision->has_failed_over_from ? s1_tier_str(decision->failed_over_from) : "null",
           (long long)decision->elapsed_ms, status, (long long)total);
    free(p_top);
}

typedef struct {
    bool ok;
    cJSON *value;
    char *message;
} parsed_body;

static parsed_body parse_object(const char *body) {
    parsed_body out;
    memset(&out, 0, sizeof(out));
    cJSON *value = s1_json_parse(body);
    if (value == NULL) {
        out.message = s1_fmt("invalid JSON body: parse error");
        return out;
    }
    if (!cJSON_IsObject(value)) {
        cJSON_Delete(value);
        out.message = s1_dup("request body must be a JSON object");
        return out;
    }
    out.ok = true;
    out.value = value;
    return out;
}

static void parsed_body_free(parsed_body *parsed) {
    cJSON_Delete(parsed->value);
    parsed->value = NULL;
    free(parsed->message);
    parsed->message = NULL;
}

// The decision is always resolved (decider, cache or fallback) before any
// upstream call.
typedef struct {
    bool ok;
    s1_decision decision;
} decision_outcome;

static decision_outcome decide(state *s, s1_protocol protocol, const s1_conversation *conv,
                               s1_http_response *res) {
    s1_decide_result result = s1_decider_decide(s->decider, conv);
    if (!result.ok) {
        char *message = s1_fmt("routing decision failed: %s",
                               result.error.message != NULL ? result.error.message : "");
        render_api_error(res, protocol, 503, message);
        free(message);
        s1_decide_result_free(&result);
        decision_outcome out;
        out.ok = false;
        return out;
    }
    decision_outcome out;
    out.ok = true;
    out.decision = result.decision;
    s1_decide_result_free(&result);
    return out;
}

// Forward an upstream head + streaming body to the client verbatim.
typedef struct {
    s1_stream *call;
    s1_str pending;
} forward_ctx;

static bool forward_provider(void *cls, char *buf, size_t cap, size_t *out) {
    forward_ctx *ctx = cls;
    if (ctx->pending.len == 0) {
        char *chunk = NULL;
        size_t len = 0;
        bool timed_out = false;
        if (!s1_stream_next(ctx->call, &chunk, &len, kStreamWaitMs, &timed_out)) return false;
        s1_str_append(&ctx->pending, chunk, len);
        free(chunk);
    }
    size_t n = ctx->pending.len < cap ? ctx->pending.len : cap;
    memcpy(buf, ctx->pending.data, n);
    memmove(ctx->pending.data, ctx->pending.data + n, ctx->pending.len - n);
    ctx->pending.len -= n;
    ctx->pending.data[ctx->pending.len] = '\0';
    *out = n;
    return true;
}

static void forward_ctx_free(void *cls) {
    forward_ctx *ctx = cls;
    s1_str_free(&ctx->pending);
    s1_stream_free(ctx->call);
    free(ctx);
}

static void forward_stream(s1_http_response *res, long status, const s1_header_list *headers,
                           s1_stream *call) {
    res->status = (int)status;
    // The upstream's Content-Type goes into the response's own header list:
    // that list outlives this function, while `headers` does not.
    bool have_type = false;
    for (size_t i = 0; i < headers->count; ++i) {
        if (hop_by_hop(headers->items[i].name)) continue;
        char *lower = s1_dup(headers->items[i].name);
        if (lower == NULL) continue;
        for (char *p = lower; *p != '\0'; ++p) {
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        }
        if (strcmp(lower, "content-type") == 0) {
            s1_http_response_set_header(res, "Content-Type", headers->items[i].value);
            have_type = true;
            free(lower);
            continue;
        }
        free(lower);
        s1_http_response_set_header(res, headers->items[i].name, headers->items[i].value);
    }

    forward_ctx *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        s1_stream_free(call);
        return;
    }
    ctx->call = call;
    s1_str_init(&ctx->pending);
    s1_http_response_set_provider(res, have_type ? NULL : "application/octet-stream",
                                  forward_provider, ctx, forward_ctx_free);
}

// ---- chat-completions route -----------------------------------------------

typedef enum { S1_CHAT_FORWARDED, S1_CHAT_DEAD } s1_chat_kind;

typedef struct {
    s1_chat_kind kind;
    s1_stream *call;
    long status;
    s1_header_list headers;
    char *message;  // Dead: transport error text
} chat_dispatch;

static void chat_dispatch_free(chat_dispatch *d) {
    s1_stream_free(d->call);
    d->call = NULL;
    s1_header_list_free(&d->headers);
    free(d->message);
    d->message = NULL;
}

/// Send to the decided tier. With on_error = "ha", a failing model is replaced
/// by the other tier, and `decision` is updated to say so.
static chat_dispatch attempt_chat(state *s, s1_tier tier, const cJSON *request) {
    s1_upstream *up = state_upstream(s, tier);
    cJSON *body = s1_json_copy(request);
    s1_openai_prepare(body, up);
    char *text = s1_json_dump(body);
    cJSON_Delete(body);

    s1_header_list headers = s1_upstream_auth_headers(up);
    s1_stream *call = s1_stream_start(up->chat_url, text != NULL ? text : "{}", &headers,
                                      up->timeout_ms, S1_UPSTREAM_CONNECT_TIMEOUT_MS);
    s1_header_list_free(&headers);
    free(text);

    chat_dispatch out;
    memset(&out, 0, sizeof(out));
    if (call == NULL) {
        out.kind = S1_CHAT_DEAD;
        out.message = s1_dup("cannot start the request");
        return out;
    }
    s1_stream_head head;
    memset(&head, 0, sizeof(head));
    s1_stream_wait_head(call, &head);
    if (!head.ok) {
        s1_stream_free(call);
        out.kind = S1_CHAT_DEAD;
        out.message = s1_dup(head.error != NULL ? head.error : "request failed");
        s1_stream_head_free(&head);
        return out;
    }
    out.kind = S1_CHAT_FORWARDED;
    out.call = call;
    out.status = head.status;
    out.headers = head.headers;
    s1_stream_head_free(&head);
    return out;
}

static chat_dispatch dispatch_chat(state *s, s1_decision *decision, const cJSON *request) {
    chat_dispatch result = attempt_chat(s, decision->tier, request);
    if (s->cfg.decider.on_error == S1_ON_ERROR_HA) {
        const char *reason = NULL;
        char *owned = NULL;
        if (result.kind == S1_CHAT_DEAD) {
            reason = result.message;
        } else if (model_failed_status(result.status)) {
            owned = s1_fmt("HTTP %ld", result.status);
            reason = owned;
        }
        if (reason != NULL) {
            s1_tier failed = decision->tier;
            S1_LOG(S1_LOG_WARN, "model failed, failing over failed=%s failover=%s reason=%s",
                   s1_tier_str(failed), s1_tier_str(s1_other_tier(failed)), reason);
            free(owned);
            if (result.call != NULL) s1_stream_cancel(result.call);
            decision->tier = s1_other_tier(failed);
            decision->has_failed_over_from = true;
            decision->failed_over_from = failed;
            chat_dispatch_free(&result);
            result = attempt_chat(s, decision->tier, request);
        }
    }
    return result;
}

static void handle_chat(void *cls, s1_http_request *req, s1_http_response *res) {
    (void)req->method;
    state *s = cls;
    const s1_protocol protocol = S1_PROTO_OPENAI;
    int64_t started = monotonic_ms();

    parsed_body parsed = parse_object(req->body);
    if (!parsed.ok) {
        render_api_error(res, protocol, 400, parsed.message);
        parsed_body_free(&parsed);
        return;
    }

    s1_conversation conv = s1_openai_conversation(parsed.value);
    decision_outcome decided = decide(s, protocol, &conv, res);
    s1_conversation_free(&conv);
    if (!decided.ok) {
        parsed_body_free(&parsed);
        return;
    }
    s1_decision *decision = &decided.decision;

    chat_dispatch dispatch = dispatch_chat(s, decision, parsed.value);
    parsed_body_free(&parsed);

    if (dispatch.kind == S1_CHAT_DEAD) {
        S1_LOG(S1_LOG_WARN, "upstream unreachable protocol=openai tier=%s error=%s",
               s1_tier_str(decision->tier), dispatch.message != NULL ? dispatch.message : "");
        char *message = s1_fmt("%s tier request failed: %s", s1_tier_str(decision->tier),
                               dispatch.message != NULL ? dispatch.message : "");
        render_api_error(res, protocol, 502, message);
        free(message);
        stamp(res, decision);
        chat_dispatch_free(&dispatch);
        return;
    }

    log_routed(protocol, decision, dispatch.status, started);
    // Success or error, the upstream already speaks the caller's protocol.
    forward_stream(res, dispatch.status, &dispatch.headers, dispatch.call);
    dispatch.call = NULL;
    stamp(res, decision);
    chat_dispatch_free(&dispatch);
}

// ---- messages route -------------------------------------------------------

typedef enum { S1_TIER_ANSWERED, S1_TIER_DEAD, S1_TIER_BAD } s1_tier_kind;
typedef enum { S1_ANSWER_NATIVE, S1_ANSWER_CHAT_STREAM, S1_ANSWER_CHAT_BUFFERED } s1_answer;

/// How a tier answered a Messages request.
typedef struct {
    s1_tier_kind kind;
    s1_answer answer;
    long status;
    s1_header_list headers;
    s1_stream *call;  // Native or ChatStream
    char *buffered;   // ChatBuffered body
    char *message;    // Dead / Bad text
} tier_reply;

static void tier_reply_free(tier_reply *r) {
    s1_stream_free(r->call);
    r->call = NULL;
    s1_header_list_free(&r->headers);
    free(r->buffered);
    r->buffered = NULL;
    free(r->message);
    r->message = NULL;
}

/// Failures that say the model is unavailable, not that the request is wrong:
/// the other tier may well succeed.
static const char *tier_reply_failed(const tier_reply *r, char **owned) {
    *owned = NULL;
    if (r->kind == S1_TIER_DEAD) return r->message;
    if (r->kind == S1_TIER_BAD) return NULL;
    if (model_failed_status(r->status)) {
        *owned = s1_fmt("HTTP %ld", r->status);
        return *owned;
    }
    return NULL;
}

/// Ask one tier, preferring the Messages API it was addressed on and
/// transparently converting to chat-completions if it refuses the dialect.
static tier_reply ask_tier(state *s, s1_tier tier, const cJSON *request,
                           const s1_messages_headers *dialect) {
    s1_upstream *up = state_upstream(s, tier);
    tier_reply out;
    memset(&out, 0, sizeof(out));
    out.kind = S1_TIER_DEAD;

    cJSON *native = s1_upstream_native_body(up, request);
    char *text = s1_json_dump(native);
    cJSON_Delete(native);

    s1_header_list headers = s1_upstream_messages_headers(up, dialect);
    s1_stream *call = s1_stream_start(up->messages_url, text != NULL ? text : "{}", &headers,
                                      up->timeout_ms, S1_UPSTREAM_CONNECT_TIMEOUT_MS);
    s1_header_list_free(&headers);
    free(text);

    if (call == NULL) {
        out.message = s1_dup("cannot start the request");
        return out;
    }
    s1_stream_head head;
    memset(&head, 0, sizeof(head));
    s1_stream_wait_head(call, &head);
    if (!head.ok) {
        s1_stream_free(call);
        out.message = s1_dup(head.error != NULL ? head.error : "request failed");
        s1_stream_head_free(&head);
        return out;
    }
    if (!native_unsupported(head.status)) {
        out.kind = S1_TIER_ANSWERED;
        out.answer = S1_ANSWER_NATIVE;
        out.status = head.status;
        out.headers = head.headers;
        out.call = call;
        s1_stream_head_free(&head);
        return out;
    }
    // No Messages API here; fall back to the converted path. The head's headers
    // were moved out by s1_stream_wait_head and nothing takes them over now.
    s1_header_list_free(&head.headers);
    s1_stream_head_free(&head);
    s1_stream_cancel(call);
    s1_stream_free(call);
    s1_to_chat_result converted =
        s1_anthropic_to_chat(request, up->model, up->has_max_output_tokens, up->max_output_tokens);
    if (!converted.ok) {
        out.kind = S1_TIER_BAD;
        out.message = s1_dup(converted.error != NULL ? converted.error : "translation failed");
        s1_to_chat_result_free(&converted);
        return out;
    }

    cJSON *chat = converted.value;
    bool stream = false;
    s1_json_get_bool(chat, "stream", &stream);
    char *chat_text = s1_json_dump(chat);
    s1_to_chat_result_free(&converted);  // owns `chat`

    if (stream) {
        s1_header_list auth = s1_upstream_auth_headers(up);
        s1_stream *stream_call =
            s1_stream_start(up->chat_url, chat_text != NULL ? chat_text : "{}", &auth,
                            up->timeout_ms, S1_UPSTREAM_CONNECT_TIMEOUT_MS);
        s1_header_list_free(&auth);
        free(chat_text);
        if (stream_call == NULL) {
            out.message = s1_dup("cannot start the request");
            return out;
        }
        s1_stream_head chat_head;
        memset(&chat_head, 0, sizeof(chat_head));
        s1_stream_wait_head(stream_call, &chat_head);
        if (!chat_head.ok) {
            s1_stream_free(stream_call);
            out.message = s1_dup(chat_head.error != NULL ? chat_head.error : "request failed");
            s1_stream_head_free(&chat_head);
            return out;
        }
        out.kind = S1_TIER_ANSWERED;
        out.answer = S1_ANSWER_CHAT_STREAM;
        out.status = chat_head.status;
        out.headers = chat_head.headers;
        out.call = stream_call;
        s1_stream_head_free(&chat_head);
        return out;
    }

    cJSON *chat_body = s1_json_parse(chat_text != NULL ? chat_text : "{}");
    s1_reply reply = s1_upstream_send(up, chat_body);
    cJSON_Delete(chat_body);
    free(chat_text);
    if (!reply.ok) {
        out.message = s1_dup(reply.error != NULL ? reply.error : "request failed");
        s1_reply_free(&reply);
        return out;
    }
    out.kind = S1_TIER_ANSWERED;
    out.answer = S1_ANSWER_CHAT_BUFFERED;
    out.status = reply.status;
    out.buffered = reply.body;
    reply.body = NULL;
    s1_reply_free(&reply);
    return out;
}

/// Translate an upstream SSE body into an Anthropic SSE body, with pings when
/// the upstream stays silent and a closing batch when it ends.
typedef struct {
    s1_stream *call;
    s1_stream_translator *translator;
    s1_sse_parser *parser;
    s1_str pending;
    int64_t ping_deadline;
    bool started;
    bool loop_done;
    bool finalized;
    bool failed;
    char *fail_message;
} translated_ctx;

static void translated_emit(translated_ctx *ctx, s1_event_list events) {
    for (size_t i = 0; i < events.count; ++i) {
        char *frame = s1_sse_event_encode(&events.items[i]);
        if (frame != NULL) s1_str_append_cstr(&ctx->pending, frame);
        free(frame);
    }
    s1_event_list_free(&events);
}

static bool translated_provider(void *cls, char *buf, size_t cap, size_t *out) {
    translated_ctx *ctx = cls;
    if (ctx->finalized && ctx->pending.len == 0) return false;

    if (!ctx->started) {
        ctx->started = true;
        translated_emit(ctx, s1_stream_translator_start(ctx->translator));
    }

    while (ctx->pending.len == 0 && !ctx->loop_done) {
        int64_t now = monotonic_ms();
        int64_t remaining = ctx->ping_deadline - now;
        if (remaining <= 0) {
            s1_sse_event ping;
            ping.event = "ping";
            ping.data = s1_json_obj();
            s1_json_set(ping.data, "type", s1_json_text("ping"));
            char *frame = s1_sse_event_encode(&ping);
            if (frame != NULL) s1_str_append_cstr(&ctx->pending, frame);
            free(frame);
            s1_sse_event_free(&ping);
            ctx->ping_deadline = monotonic_ms() + kPingEveryMs;
            continue;
        }

        char *chunk = NULL;
        size_t len = 0;
        bool timed_out = false;
        if (!s1_stream_next(ctx->call, &chunk, &len, (long)remaining, &timed_out)) {
            if (timed_out) continue;
            ctx->loop_done = true;  // upstream stream ended
            break;
        }
        s1_sse_parser_feed(ctx->parser, chunk, len);
        free(chunk);

        size_t frames = 0;
        char **data = s1_sse_parser_drain(ctx->parser, &frames);
        for (size_t i = 0; i < frames; ++i) {
            char *trimmed = s1_utf8_trim_copy(s1_sv_cstr(data[i]));
            bool done = trimmed != NULL && strcmp(trimmed, "[DONE]") == 0;
            free(trimmed);
            if (done) {
                ctx->loop_done = true;
                break;
            }

            cJSON *parsed = s1_json_parse(data[i]);
            if (parsed == NULL) continue;

            const cJSON *error = cJSON_GetObjectItemCaseSensitive(parsed, "error");
            if (error != NULL) {
                cJSON *wrapped = s1_json_obj();
                s1_json_set(wrapped, "error", s1_json_copy(error));
                char *dump = s1_json_dump(wrapped);
                ctx->fail_message = s1_upstream_message(dump != NULL ? dump : "{}");
                free(dump);
                cJSON_Delete(wrapped);
                ctx->failed = true;
                ctx->loop_done = true;
                cJSON_Delete(parsed);
                break;
            }

            translated_emit(ctx, s1_stream_translator_on_chunk(ctx->translator, parsed));
            cJSON_Delete(parsed);
        }
        for (size_t i = 0; i < frames; ++i) free(data[i]);
        free(data);

        ctx->ping_deadline = monotonic_ms() + kPingEveryMs;
    }

    if (ctx->loop_done && !ctx->finalized) {
        ctx->finalized = true;
        if (ctx->failed) {
            S1_LOG(S1_LOG_WARN, "anthropic stream aborted message=%s",
                   ctx->fail_message != NULL ? ctx->fail_message : "");
            s1_sse_event error = s1_stream_translator_error_event(ctx->fail_message);
            char *frame = s1_sse_event_encode(&error);
            if (frame != NULL) s1_str_append_cstr(&ctx->pending, frame);
            free(frame);
            s1_sse_event_free(&error);
        } else {
            translated_emit(ctx, s1_stream_translator_finish(ctx->translator));
        }
    }

    if (ctx->pending.len == 0) return false;
    size_t n = ctx->pending.len < cap ? ctx->pending.len : cap;
    memcpy(buf, ctx->pending.data, n);
    memmove(ctx->pending.data, ctx->pending.data + n, ctx->pending.len - n);
    ctx->pending.len -= n;
    ctx->pending.data[ctx->pending.len] = '\0';
    *out = n;
    return true;
}

static void translated_ctx_free(void *cls) {
    translated_ctx *ctx = cls;
    s1_stream_free(ctx->call);
    s1_stream_translator_free(ctx->translator);
    s1_sse_parser_free(ctx->parser);
    s1_str_free(&ctx->pending);
    free(ctx->fail_message);
    free(ctx);
}

static void forward_translated_stream(s1_http_response *res, const char *model, s1_stream *call) {
    res->status = 200;
    s1_http_response_set_header(res, "cache-control", "no-cache");

    translated_ctx *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        s1_stream_free(call);
        return;
    }
    ctx->call = call;
    ctx->translator = s1_stream_translator_new(model);
    ctx->parser = s1_sse_parser_new();
    s1_str_init(&ctx->pending);
    ctx->ping_deadline = monotonic_ms() + kPingEveryMs;
    if (ctx->translator == NULL || ctx->parser == NULL) {
        translated_ctx_free(ctx);
        return;
    }
    s1_http_response_set_provider(res, "text/event-stream", translated_provider, ctx,
                                  translated_ctx_free);
}

static void handle_messages(void *cls, s1_http_request *req, s1_http_response *res) {
    (void)req->method;
    state *s = cls;
    const s1_protocol protocol = S1_PROTO_ANTHROPIC;
    int64_t started = monotonic_ms();

    parsed_body parsed = parse_object(req->body);
    if (!parsed.ok) {
        render_api_error(res, protocol, 400, parsed.message);
        parsed_body_free(&parsed);
        return;
    }

    s1_conversation conv = s1_anthropic_conversation(parsed.value);
    decision_outcome decided = decide(s, protocol, &conv, res);
    s1_conversation_free(&conv);
    if (!decided.ok) {
        parsed_body_free(&parsed);
        return;
    }
    s1_decision *decision = &decided.decision;

    s1_messages_headers dialect;
    s1_messages_headers_init(&dialect);
    s1_messages_headers_extract(&dialect, &req->headers);

    tier_reply reply = ask_tier(s, decision->tier, parsed.value, &dialect);
    if (s->cfg.decider.on_error == S1_ON_ERROR_HA) {
        char *owned = NULL;
        const char *reason = tier_reply_failed(&reply, &owned);
        if (reason != NULL) {
            s1_tier failed = decision->tier;
            S1_LOG(S1_LOG_WARN, "model failed, failing over failed=%s failover=%s reason=%s",
                   s1_tier_str(failed), s1_tier_str(s1_other_tier(failed)), reason);
            free(owned);
            if (reply.call != NULL) s1_stream_cancel(reply.call);
            decision->tier = s1_other_tier(failed);
            decision->has_failed_over_from = true;
            decision->failed_over_from = failed;
            tier_reply_free(&reply);
            reply = ask_tier(s, decision->tier, parsed.value, &dialect);
        }
    }

    parsed_body_free(&parsed);
    s1_messages_headers_free(&dialect);

    if (reply.kind == S1_TIER_DEAD) {
        S1_LOG(S1_LOG_WARN, "upstream unreachable protocol=anthropic tier=%s error=%s",
               s1_tier_str(decision->tier), reply.message != NULL ? reply.message : "");
        char *message = s1_fmt("%s tier request failed: %s", s1_tier_str(decision->tier),
                               reply.message != NULL ? reply.message : "");
        render_api_error(res, protocol, 502, message);
        free(message);
        stamp(res, decision);
        tier_reply_free(&reply);
        return;
    }
    if (reply.kind == S1_TIER_BAD) {
        render_api_error(res, protocol, 400, reply.message != NULL ? reply.message : "");
        tier_reply_free(&reply);
        return;
    }

    s1_upstream *up = state_upstream(s, decision->tier);
    log_routed(protocol, decision, reply.status, started);

    if (!is_success(reply.status)) {
        // An error arrived in one dialect; hand it to the client in the shape
        // the client expects.
        char *text = reply.call != NULL ? s1_stream_drain(reply.call) : s1_dup(reply.buffered);
        char *message = s1_upstream_message(text != NULL ? text : "");
        render_api_error(res, protocol, (int)reply.status, message != NULL ? message : "");
        free(message);
        free(text);
        stamp(res, decision);
        tier_reply_free(&reply);
        return;
    }

    if (reply.answer == S1_ANSWER_NATIVE) {
        // Verbatim Messages traffic.
        forward_stream(res, reply.status, &reply.headers, reply.call);
        reply.call = NULL;
    } else if (reply.answer == S1_ANSWER_CHAT_STREAM) {
        forward_translated_stream(res, up->model, reply.call);
        reply.call = NULL;
    } else {
        cJSON *completion = s1_json_parse(reply.buffered);
        if (completion == NULL) {
            char *snippet =
                s1_utf8_take(s1_sv_cstr(reply.buffered != NULL ? reply.buffered : ""), 200);
            char *message = s1_fmt("%s tier returned an unreadable response: %s",
                                   s1_tier_str(decision->tier), snippet != NULL ? snippet : "");
            render_api_error(res, protocol, 502, message);
            free(message);
            free(snippet);
            stamp(res, decision);
            tier_reply_free(&reply);
            return;
        }
        cJSON *message = s1_anthropic_from_chat(completion, up->model);
        cJSON_Delete(completion);
        char *text = s1_json_dump(message);
        cJSON_Delete(message);
        s1_http_response_set_body(res, text != NULL ? text : s1_dup("{}"),
                                  text != NULL ? strlen(text) : 2, "application/json");
    }
    stamp(res, decision);
    tier_reply_free(&reply);
}

// ---- auxiliary routes -----------------------------------------------------

static void handle_count_tokens(void *cls, s1_http_request *req, s1_http_response *res) {
    (void)cls;
    parsed_body parsed = parse_object(req->body);
    if (!parsed.ok) {
        render_api_error(res, S1_PROTO_ANTHROPIC, 400, parsed.message);
        parsed_body_free(&parsed);
        return;
    }
    cJSON *body = s1_json_obj();
    s1_json_set(body, "input_tokens",
                s1_json_num((double)s1_anthropic_estimate_tokens(parsed.value)));
    char *text = s1_json_dump(body);
    cJSON_Delete(body);
    parsed_body_free(&parsed);
    s1_http_response_set_body(res, text != NULL ? text : s1_dup("{}"),
                              text != NULL ? strlen(text) : 2, "application/json");
}

static void handle_models(void *cls, s1_http_request *req, s1_http_response *res) {
    (void)req;
    state *s = cls;

    const char *ids[3] = {kVirtualModel, s->top.model, s->flash.model};
    cJSON *data = s1_json_arr();
    const char *previous = NULL;
    for (size_t i = 0; i < 3; ++i) {
        // Consecutive duplicates collapse, the way std::unique did.
        if (previous != NULL && strcmp(previous, ids[i]) == 0) continue;
        previous = ids[i];
        cJSON *entry = s1_json_obj();
        s1_json_set(entry, "id", s1_json_text(ids[i]));
        s1_json_set(entry, "object", s1_json_text("model"));
        s1_json_set(entry, "type", s1_json_text("model"));
        s1_json_set(entry, "display_name", s1_json_text(ids[i]));
        s1_json_set(entry, "created", s1_json_num(0));
        s1_json_set(entry, "created_at", s1_json_text("1970-01-01T00:00:00Z"));
        s1_json_set(entry, "owned_by", s1_json_text("s1-irrlab"));
        s1_json_add(data, entry);
    }

    cJSON *body = s1_json_obj();
    s1_json_set(body, "object", s1_json_text("list"));
    s1_json_set(body, "data", data);
    s1_json_set(body, "has_more", s1_json_bool(false));
    char *text = s1_json_dump(body);
    cJSON_Delete(body);
    s1_http_response_set_body(res, text != NULL ? text : s1_dup("{}"),
                              text != NULL ? strlen(text) : 2, "application/json");
}

static void handle_health(void *cls, s1_http_request *req, s1_http_response *res) {
    (void)req;
    state *s = cls;

    cJSON *top = s1_json_obj();
    s1_json_set(top, "base_url", s1_json_text(s->cfg.top.base_url));
    s1_json_set(top, "model", s1_json_text(s->cfg.top.model));
    s1_json_set(top, "api_key", s1_json_bool(s->cfg.top.api_key != NULL));

    cJSON *flash = s1_json_obj();
    s1_json_set(flash, "base_url", s1_json_text(s->cfg.flash.base_url));
    s1_json_set(flash, "model", s1_json_text(s->cfg.flash.model));
    s1_json_set(flash, "api_key", s1_json_bool(s->cfg.flash.api_key != NULL));

    cJSON *decider = s1_json_obj();
    s1_json_set(decider, "url", s1_json_text(s->cfg.decider.url));
    s1_json_set(decider, "model", s1_json_text(s->cfg.decider.model));
    s1_json_set(decider, "threshold", s1_json_num(s->cfg.decider.threshold));
    s1_json_set(decider, "timeout_ms", s1_json_num((double)s->cfg.decider.timeout_ms));
    s1_json_set(decider, "sticky_ttl_secs", s1_json_num((double)s->cfg.decider.sticky_ttl_secs));

    cJSON *body = s1_json_obj();
    s1_json_set(body, "status", s1_json_text("ok"));
    s1_json_set(body, "top", top);
    s1_json_set(body, "flash", flash);
    s1_json_set(body, "decider", decider);
    char *text = s1_json_dump(body);
    cJSON_Delete(body);
    s1_http_response_set_body(res, text != NULL ? text : s1_dup("{}"),
                              text != NULL ? strlen(text) : 2, "application/json");
}

// Everything else: the axum fallback, shaping the 404 for the caller's
// dialect. Only untouched routing failures (404, empty body) are replaced;
// error bodies produced by the handlers above pass through.
static void handle_fallback(void *cls, s1_http_request *req, s1_http_response *res) {
    (void)cls;
    s1_protocol protocol =
        strncmp(req->path, "/v1/messages", 12) == 0 ? S1_PROTO_ANTHROPIC : S1_PROTO_OPENAI;
    char *message = s1_fmt("no route for %s", req->path);
    render_api_error(res, protocol, 404, message);
    free(message);
}

// ---- server lifecycle -----------------------------------------------------

static const s1_route kRoutes[] = {
    {"/health", "GET", handle_health},
    {"/v1/models", "GET", handle_models},
    {"/v1/chat/completions", "POST", handle_chat},
    {"/v1/messages", "POST", handle_messages},
    {"/v1/messages/count_tokens", "POST", handle_count_tokens},
};

struct s1_server {
    state *state;
    s1_http_server *http;
};

s1_server *s1_server_start(const s1_config *cfg, const char *host, uint16_t port, char **error) {
    s1_server *server = calloc(1, sizeof(*server));
    if (server == NULL) {
        if (error != NULL) *error = s1_dup("out of memory");
        return NULL;
    }

    server->state = calloc(1, sizeof(*server->state));
    if (server->state == NULL) {
        free(server);
        if (error != NULL) *error = s1_dup("out of memory");
        return NULL;
    }
    server->state->cfg = *cfg;
    server->state->decider = s1_decider_new(&cfg->decider);
    server->state->top = s1_upstream_new(&cfg->top);
    server->state->flash = s1_upstream_new(&cfg->flash);
    if (server->state->decider == NULL) {
        s1_upstream_free(&server->state->top);
        s1_upstream_free(&server->state->flash);
        free(server->state);
        free(server);
        if (error != NULL) *error = s1_dup("out of memory");
        return NULL;
    }

    s1_http_server_config http_config;
    memset(&http_config, 0, sizeof(http_config));
    http_config.routes = kRoutes;
    http_config.route_count = sizeof(kRoutes) / sizeof(kRoutes[0]);
    http_config.fallback = handle_fallback;
    http_config.cls = server->state;
    http_config.max_body = kMaxBodyBytes;
    http_config.thread_pool_size = 0;  // the default pool

    server->http = s1_http_server_start(&http_config, host, port, error);
    if (server->http == NULL) {
        s1_decider_free(server->state->decider);
        s1_upstream_free(&server->state->top);
        s1_upstream_free(&server->state->flash);
        free(server->state);
        free(server);
        return NULL;
    }
    return server;
}

uint16_t s1_server_port(const s1_server *server) {
    return server != NULL ? s1_http_server_port(server->http) : 0;
}

size_t s1_server_in_flight(const s1_server *server) {
    return server != NULL ? s1_http_server_in_flight(server->http) : 0;
}

bool s1_server_drain(s1_server *server, long timeout_ms) {
    return server != NULL && s1_http_server_drain(server->http, timeout_ms);
}

void s1_server_stop(s1_server *server) {
    if (server == NULL) return;
    // Let the requests already being handled finish before the state they read
    // (config, tiers, decider) goes away.
    s1_server_drain(server, 5000);
    s1_http_server_stop(server->http);
    if (server->state != NULL) {
        s1_decider_free(server->state->decider);
        s1_upstream_free(&server->state->top);
        s1_upstream_free(&server->state->flash);
        free(server->state);
    }
    free(server);
}

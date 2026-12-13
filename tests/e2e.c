// End-to-end tests: the real router on an ephemeral port, with in-process mock
// servers standing in for the decider and both model tiers. Port of
// tests/e2e.cpp.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "http.h"
#include "json.h"
#include "mock.h"
#include "server.h"
#include "str.h"
#include "test_util.h"

// ------------------------------------------------------------ small helpers ---

static const cJSON *key_at(const cJSON *obj, const char *key) {
    return obj != NULL ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
}

static const cJSON *item_at(const cJSON *arr, size_t i) {
    return arr != NULL ? cJSON_GetArrayItem(arr, (int)i) : NULL;
}

static bool value_str_is(const cJSON *value, const char *want) {
    const char *got = NULL;
    return s1_json_str(value, &got) && got != NULL && strcmp(got, want) == 0;
}

static bool json_str_is(const cJSON *obj, const char *key, const char *want) {
    return value_str_is(key_at(obj, key), want);
}

static bool json_num_is(const cJSON *obj, const char *key, double want) {
    const cJSON *item = key_at(obj, key);
    double got = 0;
    return item != NULL && s1_json_f64(item, &got) && got == want;
}

/// wiremock's body_partial_json: every expected key/value (recursively, arrays
/// element-wise) is present in the actual body.
static bool json_subset(const cJSON *expected, const cJSON *actual) {
    if (cJSON_IsObject(expected)) {
        if (!cJSON_IsObject(actual)) return false;
        for (const cJSON *it = expected->child; it != NULL; it = it->next) {
            const cJSON *got = cJSON_GetObjectItemCaseSensitive(actual, it->string);
            if (got == NULL) return false;
            if (!json_subset(it, got)) return false;
        }
        return true;
    }
    if (cJSON_IsArray(expected)) {
        if (!cJSON_IsArray(actual)) return false;
        if (cJSON_GetArraySize(actual) != cJSON_GetArraySize(expected)) return false;
        const cJSON *want = expected->child;
        const cJSON *got = actual->child;
        for (; want != NULL && got != NULL; want = want->next, got = got->next) {
            if (!json_subset(want, got)) return false;
        }
        return true;
    }
    return s1_json_eq(expected, actual);
}

static cJSON *parse_body(const char *body) {
    cJSON *value = s1_json_parse(body != NULL ? body : "");
    return value != NULL ? value : s1_json_obj();
}

// ------------------------------------------------------------------ mocks ---

/// One scriptable answer per route: an optional Authorization header and body
/// subset the request must match, an optional delay, and the reply to send.
typedef struct {
    const char *auth;
    cJSON *expected;  // owned
    long delay_ms;
    int status;
    cJSON *json;  // owned
    char *raw;    // owned
    const char *content_type;
} mock_script;

static mock_script *script_new(void) {
    mock_script *script = calloc(1, sizeof(*script));
    script->status = 404;
    return script;
}

static void script_free(mock_script *script) {
    cJSON_Delete(script->expected);
    cJSON_Delete(script->json);
    free(script->raw);
    free(script);
}

static void script_responder(void *cls, const s1_mock_request *req, s1_mock_reply *reply) {
    mock_script *script = cls;
    if (script->delay_ms > 0) usleep((useconds_t)script->delay_ms * 1000);

    if (script->auth != NULL) {
        const char *got = s1_header_get(req->headers, "authorization");
        if (got == NULL || strcmp(got, script->auth) != 0) {
            reply->status = 404;
            return;
        }
    }
    if (script->expected != NULL) {
        cJSON *body = parse_body(req->body);
        bool matches = json_subset(script->expected, body);
        cJSON_Delete(body);
        if (!matches) {
            reply->status = 404;
            return;
        }
    }

    if (script->raw != NULL) {
        s1_mock_respond_raw(reply, script->status, script->raw, script->content_type);
        return;
    }
    char *text = script->json != NULL ? s1_json_dump(script->json) : NULL;
    cJSON *body = parse_body(text);
    s1_mock_respond_json(reply, script->status, body);
    cJSON_Delete(body);
    free(text);
}

// ---------------------------------------------------------------- harness ---

typedef struct {
    s1_mock *decider;
    s1_mock *top;
    s1_mock *flash;
    s1_config_result parsed;
    s1_server *server;
    char *uri;
    double decide_p;
    mock_script **scripts;
    size_t script_count;
    size_t script_cap;
} harness;

static void harness_add_script(harness *h, mock_script *script) {
    if (h->script_count == h->script_cap) {
        size_t cap = h->script_cap ? h->script_cap * 2 : 8;
        mock_script **items = realloc(h->scripts, cap * sizeof(*items));
        if (items == NULL) return;
        h->scripts = items;
        h->script_cap = cap;
    }
    h->scripts[h->script_count++] = script;
}

static void harness_destroy_mocks(harness *h) {
    s1_mock_free(h->flash);
    s1_mock_free(h->top);
    s1_mock_free(h->decider);
}

static harness *harness_new(void (*tweak)(s1_config *)) {
    harness *h = calloc(1, sizeof(*h));
    if (h == NULL) return NULL;
    h->decider = s1_mock_new();
    h->top = s1_mock_new();
    h->flash = s1_mock_new();
    if (h->decider == NULL || h->top == NULL || h->flash == NULL) {
        harness_destroy_mocks(h);
        free(h);
        return NULL;
    }

    char *decider_uri = s1_mock_uri(h->decider);
    char *top_uri = s1_mock_uri(h->top);
    char *flash_uri = s1_mock_uri(h->flash);
    char *text = s1_fmt(
        "[server]\nhost = \"127.0.0.1\"\nport = 0\n\n"
        "[top]\nbase_url = \"%s/v1\"\napi_key = \"top-secret\"\n"
        "model = \"top-model\"\n\n"
        "[flash]\nbase_url = \"%s/v1\"\nmodel = \"flash-model\"\n\n"
        "[decider]\nurl = \"%s/v1/decisions\"\ntimeout_ms = 1000\n",
        top_uri, flash_uri, decider_uri);
    free(decider_uri);
    free(top_uri);
    free(flash_uri);

    if (!s1_config_parse(text, s1_env_process, &h->parsed)) {
        fprintf(stderr, "harness config: %s\n",
                h->parsed.error.message != NULL ? h->parsed.error.message : "?");
        free(text);
        harness_destroy_mocks(h);
        free(h);
        return NULL;
    }
    free(text);

    if (tweak != NULL) tweak(&h->parsed.value);

    char *error = NULL;
    h->server = s1_server_start(&h->parsed.value, "127.0.0.1", 0, &error);
    if (h->server == NULL) {
        fprintf(stderr, "harness server: %s\n", error != NULL ? error : "?");
        free(error);
        s1_config_result_free(&h->parsed);
        harness_destroy_mocks(h);
        free(h);
        return NULL;
    }
    h->uri = s1_fmt("http://127.0.0.1:%u", (unsigned)s1_server_port(h->server));
    return h;
}

static void harness_free(harness *h) {
    if (h == NULL) return;
    // Stop the proxy first, then let every mock request finish: a responder may
    // still be running and pointing at the scripts freed below.
    s1_server_stop(h->server);
    s1_mock_drain(h->decider, 5000);
    s1_mock_drain(h->top, 5000);
    s1_mock_drain(h->flash, 5000);
    for (size_t i = 0; i < h->script_count; ++i) script_free(h->scripts[i]);
    free(h->scripts);
    harness_destroy_mocks(h);
    s1_config_result_free(&h->parsed);
    free(h->uri);
    free(h);
}

// ---- the tweaks the tests need ----

static void tweak_threshold(s1_config *cfg) { cfg->decider.threshold = 0.8; }

static void tweak_fail(s1_config *cfg) {
    free(cfg->decider.url);
    cfg->decider.url = s1_dup("http://127.0.0.1:1/v1/decisions");
    cfg->decider.on_error = S1_ON_ERROR_FAIL;
}

static void tweak_ha(s1_config *cfg) { cfg->decider.on_error = S1_ON_ERROR_HA; }

static void tweak_ha_and_down(s1_config *cfg) {
    cfg->decider.on_error = S1_ON_ERROR_HA;
    free(cfg->decider.url);
    cfg->decider.url = s1_dup("http://127.0.0.1:1/v1/decisions");
    free(cfg->top.base_url);
    cfg->top.base_url = s1_dup("http://127.0.0.1:1/v1");
}

// ---- requests through the proxy ----

typedef struct {
    int status;
    char *body;
    size_t body_len;
    s1_header_list headers;
} reply;

static const char *header_of(const reply *r, const char *name) {
    const char *value = s1_header_get(&r->headers, name);
    return value != NULL ? value : "";
}

static cJSON *reply_json(const reply *r) { return parse_body(r->body); }

static void reply_free(reply *r) {
    free(r->body);
    r->body = NULL;
    s1_header_list_free(&r->headers);
}

static reply do_request(harness *h, const char *route, const char *body, bool post) {
    char *url = s1_fmt("%s%s", h->uri, route);
    s1_header_list headers;
    s1_header_list_init(&headers);
    if (post) {
        s1_header_list_push(&headers, "authorization", "Bearer client-key");
        s1_header_list_push(&headers, "x-api-key", "client-key");
    }
    s1_reply res = post ? s1_http_post(url, body != NULL ? body : "{}", &headers, 60000, 30000)
                        : s1_http_get(url, 60000);
    free(url);
    s1_header_list_free(&headers);

    reply out;
    out.status = (int)res.status;
    out.body = res.body;
    out.body_len = res.body_len;
    out.headers = res.headers;
    res.body = NULL;
    res.body_len = 0;
    res.headers.items = NULL;
    res.headers.count = 0;
    res.headers.cap = 0;
    s1_reply_free(&res);
    return out;
}

static reply harness_post(harness *h, const char *route, const cJSON *body) {
    char *text = s1_json_dump(body);
    reply out = do_request(h, route, text, true);
    free(text);
    return out;
}

static reply harness_get(harness *h, const char *route) {
    return do_request(h, route, NULL, false);
}

// The decider answers every request with this p(top).
static void decide_responder(void *cls, const s1_mock_request *req, s1_mock_reply *reply) {
    (void)req;
    double p = ((harness *)cls)->decide_p;
    const char *choice = p >= 0.5 ? "top" : "flash";

    cJSON *probabilities = s1_json_obj();
    s1_json_set(probabilities, "flash", s1_json_num(1.0 - p));
    s1_json_set(probabilities, "top", s1_json_num(p));
    cJSON *tier = s1_json_obj();
    s1_json_set(tier, "type", s1_json_text("choice"));
    s1_json_set(tier, "choice", s1_json_text(choice));
    s1_json_set(tier, "confidence", s1_json_num(p > 1.0 - p ? p : 1.0 - p));
    s1_json_set(tier, "probabilities", probabilities);
    cJSON *answers = s1_json_obj();
    s1_json_set(answers, "tier", tier);
    cJSON *usage = s1_json_obj();
    s1_json_set(usage, "input_tokens", s1_json_num(200));
    s1_json_set(usage, "output_tokens", s1_json_num(0));
    cJSON *body = s1_json_obj();
    s1_json_set(body, "model", s1_json_text("clef-flash"));
    s1_json_set(body, "answers", answers);
    s1_json_set(body, "usage", usage);

    s1_mock_respond_json(reply, 200, body);
    cJSON_Delete(body);
}

static void harness_decide(harness *h, double p_top) {
    h->decide_p = p_top;
    s1_mock_set(h->decider, S1_MOCK_DECISIONS, decide_responder, h);
}

// ---- bodies the mocks hand back ----

static cJSON *completion_body(const char *text) {
    cJSON *message = s1_json_obj();
    s1_json_set(message, "role", s1_json_text("assistant"));
    s1_json_set(message, "content", s1_json_text(text));
    cJSON *choice = s1_json_obj();
    s1_json_set(choice, "index", s1_json_num(0));
    s1_json_set(choice, "finish_reason", s1_json_text("stop"));
    s1_json_set(choice, "message", message);
    cJSON *usage = s1_json_obj();
    s1_json_set(usage, "prompt_tokens", s1_json_num(9));
    s1_json_set(usage, "completion_tokens", s1_json_num(3));
    s1_json_set(usage, "total_tokens", s1_json_num(12));
    cJSON *body = s1_json_obj();
    s1_json_set(body, "id", s1_json_text("chatcmpl-1"));
    s1_json_set(body, "object", s1_json_text("chat.completion"));
    s1_json_set(body, "choices", s1_json_add(s1_json_arr(), choice));
    s1_json_set(body, "usage", usage);
    return body;
}

static cJSON *chat_request(const char *prompt) {
    cJSON *message = s1_json_obj();
    s1_json_set(message, "role", s1_json_text("user"));
    s1_json_set(message, "content", s1_json_text(prompt));
    cJSON *body = s1_json_obj();
    s1_json_set(body, "model", s1_json_text("anything"));
    s1_json_set(body, "messages", s1_json_add(s1_json_arr(), message));
    return body;
}

// A chat-completions mock that answers `completion` when the body matches
// `expected` (subset), else 404 — wiremock's match + mount.
static void chat_mock(harness *h, s1_mock *tier, cJSON *expected, int status, cJSON *completion) {
    mock_script *script = script_new();
    script->expected = expected;
    script->status = status;
    script->json = completion;
    s1_mock_set(tier, S1_MOCK_CHAT, script_responder, script);
    harness_add_script(h, script);
}

// The SSE body the passthrough mock hands back, and the test compares it to.
static const char kSse[] =
    "data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\ndata: [DONE]\n\n";

// The SSE passthrough mock: a streaming request gets the upstream body
// verbatim, anything else is an upstream error.
static void passthrough_responder(void *cls, const s1_mock_request *req, s1_mock_reply *reply) {
    (void)cls;
    cJSON *expected = s1_json_parse("{\"stream\": true}");
    cJSON *body = parse_body(req->body);
    bool matches = json_subset(expected, body);
    cJSON_Delete(expected);
    cJSON_Delete(body);
    if (matches) {
        s1_mock_respond_raw(reply, 200, kSse, "text/event-stream");
        return;
    }
    cJSON *error = s1_json_parse("{\"error\": {\"message\": \"slow down\"}}");
    s1_mock_respond_json(reply, 429, error);
    cJSON_Delete(error);
}

// ---- SSE frames ----

typedef struct {
    char *event;
    cJSON *data;
} sse_frame;

static sse_frame *parse_sse(const char *text, size_t *out_count) {
    sse_frame *frames = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t len = strlen(text);
    size_t start = 0;
    while (start < len) {
        const char *found = strstr(text + start, "\n\n");
        size_t stop = found != NULL ? (size_t)(found - text) : len;
        size_t frame_len = stop - start;
        char *frame = malloc(frame_len + 1);
        memcpy(frame, text + start, frame_len);
        frame[frame_len] = '\0';
        start = found != NULL ? stop + 2 : len;
        if (frame_len == 0) {
            free(frame);
            continue;
        }
        char *nl = strchr(frame, '\n');
        if (nl == NULL) {
            free(frame);
            continue;
        }
        sse_frame entry;
        entry.event = s1_fmt("%.*s", (int)(nl - frame - 7), frame + 7);  // after "event: "
        entry.data = parse_body(nl + 7);                                 // after "data: "
        if (count == cap) {
            cap = cap ? cap * 2 : 8;
            sse_frame *items = realloc(frames, cap * sizeof(*items));
            if (items == NULL) {
                free(entry.event);
                cJSON_Delete(entry.data);
                free(frame);
                break;
            }
            frames = items;
        }
        frames[count++] = entry;
        free(frame);
    }
    *out_count = count;
    return frames;
}

static void sse_frames_free(sse_frame *frames, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(frames[i].event);
        cJSON_Delete(frames[i].data);
    }
    free(frames);
}

// ----------------------------------------------------------------- tests ---

TEST_CASE("complex prompt goes to top with its key and model") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.9);

    mock_script *script = script_new();
    script->auth = "Bearer top-secret";
    script->expected = s1_json_parse("{\"model\": \"top-model\", \"temperature\": 0.2}");
    script->status = 200;
    script->json = completion_body("from top");
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, script);
    harness_add_script(h, script);

    mock_script *flash_script = script_new();
    flash_script->status = 200;
    flash_script->json = completion_body("from flash");
    s1_mock_set(h->flash, S1_MOCK_CHAT, script_responder, flash_script);
    harness_add_script(h, flash_script);

    cJSON *request = chat_request("design a distributed lock service");
    s1_json_set(request, "temperature", s1_json_num(0.2));
    reply response = harness_post(h, "/v1/chat/completions", request);

    CHECK(response.status == 200);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "top") == 0);
    CHECK(strcmp(header_of(&response, "x-s1-decision"), "p=0.9000;src=decider") == 0);
    cJSON *body = reply_json(&response);
    CHECK(value_str_is(key_at(key_at(item_at(key_at(body, "choices"), 0), "message"), "content"),
                       "from top"));
    cJSON_Delete(body);
    reply_free(&response);
    cJSON_Delete(request);

    // The decider saw the prompt, and was asked the tier question.
    size_t count = 0;
    const s1_mock_record *asked = s1_mock_records(h->decider, &count);
    REQUIRE(count == 1);
    cJSON *ask = parse_body(asked[0].body);
    CHECK(json_str_is(key_at(ask, "state"), "latest_user_request",
                      "design a distributed lock service"));
    CHECK(json_str_is(key_at(key_at(ask, "questions"), "tier"), "type", "choice"));
    const cJSON *criteria = key_at(key_at(key_at(ask, "questions"), "tier"), "criteria");
    CHECK(cJSON_IsString(key_at(criteria, "top")));
    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 1);
    CHECK(s1_mock_count(h->flash, S1_MOCK_CHAT) == 0);

    harness_free(h);
}

TEST_CASE("simple prompt goes to flash without credentials") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.1);

    mock_script *top_script = script_new();
    top_script->status = 200;
    top_script->json = completion_body("from top");
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, top_script);
    harness_add_script(h, top_script);

    chat_mock(h, h->flash, s1_json_parse("{\"model\": \"flash-model\"}"), 200,
              completion_body("from flash"));

    cJSON *request = chat_request("say hi");
    reply response = harness_post(h, "/v1/chat/completions", request);

    CHECK(strcmp(header_of(&response, "x-s1-tier"), "flash") == 0);
    size_t count = 0;
    const s1_mock_record *seen = s1_mock_records(h->flash, &count);
    REQUIRE(count == 1);
    CHECK(s1_header_get(&seen[0].headers, "authorization") == NULL);
    CHECK(s1_header_get(&seen[0].headers, "x-api-key") == NULL);
    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 0);

    reply_free(&response);
    cJSON_Delete(request);
    harness_free(h);
}

TEST_CASE("threshold is configurable") {
    harness *h = harness_new(tweak_threshold);
    REQUIRE(h != NULL);
    harness_decide(h, 0.7);
    chat_mock(h, h->flash, s1_json_obj(), 200, completion_body("from flash"));

    cJSON *request = chat_request("medium task");
    reply response = harness_post(h, "/v1/chat/completions", request);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "flash") == 0);

    reply_free(&response);
    cJSON_Delete(request);
    harness_free(h);
}

TEST_CASE("decider failures fall back to top") {
    struct failure {
        int status;
        const char *body;
        int delay_ms;
    };
    const struct failure failures[] = {
        {400, "{\"error\": \"schema requires too many tokens\"}", 0},
        {200, "{\"answers\": {}}", 0},
        {200, "{\"answers\": {\"tier\": {\"choice\": \"top\"}}}", 1500},
    };
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        CAPTURE("status=%d", failures[i].status);
        harness *h = harness_new(NULL);
        REQUIRE(h != NULL);

        mock_script *script = script_new();
        script->status = failures[i].status;
        script->raw = s1_dup(failures[i].body);
        script->content_type = "application/json";
        script->delay_ms = failures[i].delay_ms;
        s1_mock_set(h->decider, S1_MOCK_DECISIONS, script_responder, script);
        harness_add_script(h, script);

        chat_mock(h, h->top, s1_json_obj(), 200, completion_body("from top"));

        cJSON *request = chat_request("say hi");
        reply response = harness_post(h, "/v1/chat/completions", request);
        CHECK(response.status == 200);
        CHECK(strcmp(header_of(&response, "x-s1-tier"), "top") == 0);
        CHECK(strcmp(header_of(&response, "x-s1-decision"), "src=fallback") == 0);
        CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 1);

        reply_free(&response);
        cJSON_Delete(request);
        harness_free(h);
    }
}

TEST_CASE("unreachable decider can fail the request instead") {
    harness *h = harness_new(tweak_fail);
    REQUIRE(h != NULL);
    chat_mock(h, h->top, s1_json_obj(), 200, completion_body("x"));

    cJSON *chat = chat_request("hi");
    reply openai = harness_post(h, "/v1/chat/completions", chat);
    CHECK(openai.status == 503);
    cJSON *openai_body = reply_json(&openai);
    CHECK(cJSON_IsString(key_at(key_at(openai_body, "error"), "message")));
    cJSON_Delete(openai_body);
    reply_free(&openai);
    cJSON_Delete(chat);

    cJSON *message = s1_json_obj();
    s1_json_set(message, "max_tokens", s1_json_num(10));
    cJSON *turn = s1_json_obj();
    s1_json_set(turn, "role", s1_json_text("user"));
    s1_json_set(turn, "content", s1_json_text("hi"));
    s1_json_set(message, "messages", s1_json_add(s1_json_arr(), turn));
    reply anthropic = harness_post(h, "/v1/messages", message);
    CHECK(anthropic.status == 503);
    cJSON *body = reply_json(&anthropic);
    CHECK(json_str_is(body, "type", "error"));
    CHECK(json_str_is(key_at(body, "error"), "type", "overloaded_error"));
    cJSON_Delete(body);
    reply_free(&anthropic);
    cJSON_Delete(message);

    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 0);
    harness_free(h);
}

TEST_CASE("ha fails over to the other tier when the model errors") {
    harness *h = harness_new(tweak_ha);
    REQUIRE(h != NULL);
    harness_decide(h, 0.9);

    mock_script *top_script = script_new();
    top_script->status = 503;
    top_script->raw = s1_dup("overloaded");
    top_script->content_type = "text/plain";
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, top_script);
    harness_add_script(h, top_script);

    chat_mock(h, h->flash, s1_json_parse("{\"model\": \"flash-model\"}"), 200,
              completion_body("from flash"));

    cJSON *request = chat_request("refactor everything");
    reply response = harness_post(h, "/v1/chat/completions", request);
    CHECK(response.status == 200);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "flash") == 0);
    CHECK(strcmp(header_of(&response, "x-s1-decision"), "p=0.9000;src=decider;failover_from=top") ==
          0);
    cJSON *body = reply_json(&response);
    CHECK(value_str_is(key_at(key_at(item_at(key_at(body, "choices"), 0), "message"), "content"),
                       "from flash"));
    cJSON_Delete(body);
    reply_free(&response);
    cJSON_Delete(request);
    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 1);
    CHECK(s1_mock_count(h->flash, S1_MOCK_CHAT) == 1);

    harness_free(h);
}

TEST_CASE("ha survives decider and top tier both being down") {
    harness *h = harness_new(tweak_ha_and_down);
    REQUIRE(h != NULL);
    chat_mock(h, h->flash, s1_json_parse("{\"model\": \"flash-model\"}"), 200,
              completion_body("still here"));

    cJSON *chat = chat_request("hi");
    reply openai = harness_post(h, "/v1/chat/completions", chat);
    CHECK(openai.status == 200);
    CHECK(strcmp(header_of(&openai, "x-s1-decision"), "src=fallback;failover_from=top") == 0);
    reply_free(&openai);
    cJSON_Delete(chat);

    // The Anthropic body is rebuilt for the tier that actually answers.
    cJSON *message = s1_json_obj();
    s1_json_set(message, "max_tokens", s1_json_num(10));
    cJSON *turn = s1_json_obj();
    s1_json_set(turn, "role", s1_json_text("user"));
    s1_json_set(turn, "content", s1_json_text("hi"));
    s1_json_set(message, "messages", s1_json_add(s1_json_arr(), turn));
    reply anthropic = harness_post(h, "/v1/messages", message);
    CHECK(anthropic.status == 200);
    CHECK(strcmp(header_of(&anthropic, "x-s1-tier"), "flash") == 0);
    cJSON *body = reply_json(&anthropic);
    CHECK(json_str_is(body, "model", "flash-model"));
    CHECK(value_str_is(key_at(item_at(key_at(body, "content"), 0), "text"), "still here"));
    cJSON_Delete(body);
    reply_free(&anthropic);
    cJSON_Delete(message);

    CHECK(s1_mock_count(h->flash, S1_MOCK_CHAT) == 2);
    harness_free(h);
}

TEST_CASE("ha does not retry requests the model rejected") {
    harness *h = harness_new(tweak_ha);
    REQUIRE(h != NULL);
    harness_decide(h, 0.9);

    mock_script *top_script = script_new();
    top_script->status = 400;
    top_script->json = s1_json_parse("{\"error\": {\"message\": \"bad tool schema\"}}");
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, top_script);
    harness_add_script(h, top_script);

    mock_script *flash_script = script_new();
    flash_script->status = 200;
    flash_script->json = completion_body("x");
    s1_mock_set(h->flash, S1_MOCK_CHAT, script_responder, flash_script);
    harness_add_script(h, flash_script);

    cJSON *request = chat_request("hi");
    reply response = harness_post(h, "/v1/chat/completions", request);
    CHECK(response.status == 400);
    CHECK(strcmp(header_of(&response, "x-s1-decision"), "p=0.9000;src=decider") == 0);
    reply_free(&response);
    cJSON_Delete(request);
    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 1);
    CHECK(s1_mock_count(h->flash, S1_MOCK_CHAT) == 0);

    harness_free(h);
}

TEST_CASE("ha reports the last error when both tiers fail") {
    harness *h = harness_new(tweak_ha);
    REQUIRE(h != NULL);
    harness_decide(h, 0.1);

    mock_script *flash_script = script_new();
    flash_script->status = 500;
    flash_script->json = s1_json_obj();
    s1_mock_set(h->flash, S1_MOCK_CHAT, script_responder, flash_script);
    harness_add_script(h, flash_script);

    mock_script *top_script = script_new();
    top_script->status = 429;
    top_script->json = s1_json_parse("{\"error\": {\"message\": \"slow down\"}}");
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, top_script);
    harness_add_script(h, top_script);

    cJSON *request = chat_request("hi");
    reply response = harness_post(h, "/v1/chat/completions", request);
    CHECK(response.status == 429);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "top") == 0);
    CHECK(strcmp(header_of(&response, "x-s1-decision"),
                 "p=0.1000;src=decider;failover_from=flash") == 0);
    reply_free(&response);
    cJSON_Delete(request);
    CHECK(s1_mock_count(h->flash, S1_MOCK_CHAT) == 1);
    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 1);

    harness_free(h);
}

TEST_CASE("without ha a failing model is not replaced") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.9);

    mock_script *top_script = script_new();
    top_script->status = 503;
    top_script->json = s1_json_obj();
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, top_script);
    harness_add_script(h, top_script);

    mock_script *flash_script = script_new();
    flash_script->status = 200;
    flash_script->json = completion_body("x");
    s1_mock_set(h->flash, S1_MOCK_CHAT, script_responder, flash_script);
    harness_add_script(h, flash_script);

    cJSON *request = chat_request("hi");
    reply response = harness_post(h, "/v1/chat/completions", request);
    CHECK(response.status == 503);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "top") == 0);
    reply_free(&response);
    cJSON_Delete(request);
    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 1);
    CHECK(s1_mock_count(h->flash, S1_MOCK_CHAT) == 0);

    harness_free(h);
}

TEST_CASE("tool loop reuses the decision and new turns ask again") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.9);
    chat_mock(h, h->top, s1_json_obj(), 200, completion_body("ok"));

    cJSON *first = chat_request("refactor the parser");

    cJSON *call = s1_json_obj();
    s1_json_set(call, "id", s1_json_text("c1"));
    s1_json_set(call, "type", s1_json_text("function"));
    cJSON *function = s1_json_obj();
    s1_json_set(function, "name", s1_json_text("read"));
    s1_json_set(function, "arguments", s1_json_text("{}"));
    s1_json_set(call, "function", function);
    cJSON *assistant = s1_json_obj();
    s1_json_set(assistant, "role", s1_json_text("assistant"));
    s1_json_set(assistant, "content", s1_json_null());
    s1_json_set(assistant, "tool_calls", s1_json_add(s1_json_arr(), call));
    cJSON *follow_up = s1_json_copy(first);
    s1_json_add(cJSON_GetObjectItemCaseSensitive(follow_up, "messages"), assistant);

    cJSON *tool = s1_json_obj();
    s1_json_set(tool, "role", s1_json_text("tool"));
    s1_json_set(tool, "tool_call_id", s1_json_text("c1"));
    s1_json_set(tool, "content", s1_json_text("fn parse() {}"));
    s1_json_add(cJSON_GetObjectItemCaseSensitive(follow_up, "messages"), tool);

    cJSON *next_turn = s1_json_copy(follow_up);
    cJSON *done = s1_json_obj();
    s1_json_set(done, "role", s1_json_text("assistant"));
    s1_json_set(done, "content", s1_json_text("done"));
    s1_json_add(cJSON_GetObjectItemCaseSensitive(next_turn, "messages"), done);
    cJSON *thanks = s1_json_obj();
    s1_json_set(thanks, "role", s1_json_text("user"));
    s1_json_set(thanks, "content", s1_json_text("thanks"));
    s1_json_add(cJSON_GetObjectItemCaseSensitive(next_turn, "messages"), thanks);

    reply a = harness_post(h, "/v1/chat/completions", first);
    reply b = harness_post(h, "/v1/chat/completions", follow_up);
    CHECK(strcmp(header_of(&a, "x-s1-decision"), "p=0.9000;src=decider") == 0);
    CHECK(strcmp(header_of(&b, "x-s1-decision"), "p=0.9000;src=cache") == 0);
    CHECK(s1_mock_count(h->decider, S1_MOCK_DECISIONS) == 1);
    reply_free(&a);
    reply_free(&b);

    reply c = harness_post(h, "/v1/chat/completions", next_turn);
    CHECK(strcmp(header_of(&c, "x-s1-decision"), "p=0.9000;src=decider") == 0);
    CHECK(s1_mock_count(h->decider, S1_MOCK_DECISIONS) == 2);
    reply_free(&c);

    cJSON_Delete(first);
    cJSON_Delete(follow_up);
    cJSON_Delete(next_turn);
    harness_free(h);
}

TEST_CASE("openai stream and upstream errors pass through untouched") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.1);

    s1_mock_set(h->flash, S1_MOCK_CHAT, passthrough_responder, NULL);

    cJSON *streaming = chat_request("say hi");
    s1_json_set(streaming, "stream", s1_json_bool(true));
    reply streamed = harness_post(h, "/v1/chat/completions", streaming);
    CHECK(strcmp(header_of(&streamed, "content-type"), "text/event-stream") == 0);
    CHECK(streamed.body != NULL && strcmp(streamed.body, kSse) == 0);
    reply_free(&streamed);
    cJSON_Delete(streaming);

    cJSON *request = chat_request("say hi again");
    reply response = harness_post(h, "/v1/chat/completions", request);
    CHECK(response.status == 429);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "flash") == 0);
    cJSON *body = reply_json(&response);
    CHECK(json_str_is(key_at(body, "error"), "message", "slow down"));
    cJSON_Delete(body);
    reply_free(&response);
    cJSON_Delete(request);

    harness_free(h);
}

TEST_CASE("anthropic request is translated both ways") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.1);

    cJSON *expected = s1_json_parse(
        "{\"model\": \"flash-model\", \"max_tokens\": 256, \"messages\": ["
        "{\"role\": \"system\", \"content\": \"be terse\"},"
        "{\"role\": \"user\", \"content\": \"what is in main.rs?\"}], \"tools\": "
        "[{\"type\": \"function\", \"function\": {\"name\": \"read\", "
        "\"parameters\": {\"type\": \"object\"}}}]}");
    cJSON *completion = s1_json_parse(
        "{\"choices\": [{\"index\": 0, \"finish_reason\": \"tool_calls\", \"message\": "
        "{\"role\": \"assistant\", \"content\": null, \"tool_calls\": ["
        "{\"id\": \"call_1\", \"type\": \"function\", \"function\": {\"name\": \"read\", "
        "\"arguments\": \"{\\\"path\\\":\\\"main.rs\\\"}\"}}]}}], \"usage\": "
        "{\"prompt_tokens\": 30, \"completion_tokens\": 8}}");
    chat_mock(h, h->flash, expected, 200, completion);

    cJSON *turn = s1_json_obj();
    s1_json_set(turn, "role", s1_json_text("user"));
    cJSON *block = s1_json_obj();
    s1_json_set(block, "type", s1_json_text("text"));
    s1_json_set(block, "text", s1_json_text("what is in main.rs?"));
    s1_json_set(turn, "content", s1_json_add(s1_json_arr(), block));
    cJSON *tool = s1_json_obj();
    s1_json_set(tool, "name", s1_json_text("read"));
    s1_json_set(tool, "input_schema", s1_json_parse("{\"type\": \"object\"}"));
    cJSON *message = s1_json_obj();
    s1_json_set(message, "model", s1_json_text("claude-something"));
    s1_json_set(message, "max_tokens", s1_json_num(256));
    s1_json_set(message, "system", s1_json_text("be terse"));
    s1_json_set(message, "tools", s1_json_add(s1_json_arr(), tool));
    s1_json_set(message, "messages", s1_json_add(s1_json_arr(), turn));

    reply response = harness_post(h, "/v1/messages", message);
    CHECK(response.status == 200);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "flash") == 0);
    cJSON *body = reply_json(&response);
    CHECK(json_str_is(body, "type", "message"));
    CHECK(json_str_is(body, "role", "assistant"));
    CHECK(json_str_is(body, "model", "flash-model"));
    CHECK(json_str_is(body, "stop_reason", "tool_use"));
    CHECK(s1_json_eq(key_at(body, "content"),
                     s1_json_parse("[{\"type\": \"tool_use\", \"id\": \"call_1\", "
                                   "\"name\": \"read\", \"input\": {\"path\": \"main.rs\"}}]")));
    CHECK(json_num_is(key_at(body, "usage"), "input_tokens", 30));
    CHECK(json_num_is(key_at(body, "usage"), "output_tokens", 8));
    cJSON_Delete(body);
    reply_free(&response);
    cJSON_Delete(message);
    CHECK(s1_mock_count(h->flash, S1_MOCK_CHAT) == 1);

    harness_free(h);
}

TEST_CASE("anthropic stream is translated to message events") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.9);

    static const char *const kUpstream[] = {
        "{\"choices\": [{\"index\": 0, \"delta\": {\"role\": \"assistant\", "
        "\"content\": \"\"}}]}",
        "{\"choices\": [{\"index\": 0, \"delta\": {\"content\": \"Hel\"}}]}",
        "{\"choices\": [{\"index\": 0, \"delta\": {\"content\": \"lo\"}}]}",
        "{\"choices\": [{\"index\": 0, \"delta\": {}, \"finish_reason\": \"stop\"}]}",
        "{\"choices\": [], \"usage\": {\"prompt_tokens\": 11, \"completion_tokens\": 2}}",
    };

    mock_script *script = script_new();
    script->expected = s1_json_parse(
        "{\"stream\": true, \"stream_options\": "
        "{\"include_usage\": true}}");
    script->status = 200;
    script->content_type = "text/event-stream";
    s1_str body;
    s1_str_init(&body);
    for (size_t i = 0; i < sizeof(kUpstream) / sizeof(kUpstream[0]); ++i) {
        s1_str_append_fmt(&body, "data: %s\n\n", kUpstream[i]);
    }
    s1_str_append_cstr(&body, "data: [DONE]\n\n");
    script->raw = s1_str_detach(&body);
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, script);
    harness_add_script(h, script);

    cJSON *turn = s1_json_obj();
    s1_json_set(turn, "role", s1_json_text("user"));
    s1_json_set(turn, "content", s1_json_text("greet me"));
    cJSON *message = s1_json_obj();
    s1_json_set(message, "max_tokens", s1_json_num(64));
    s1_json_set(message, "stream", s1_json_bool(true));
    s1_json_set(message, "messages", s1_json_add(s1_json_arr(), turn));

    reply response = harness_post(h, "/v1/messages", message);
    CHECK(strcmp(header_of(&response, "content-type"), "text/event-stream") == 0);
    CHECK(strcmp(header_of(&response, "x-s1-tier"), "top") == 0);

    size_t frame_count = 0;
    sse_frame *frames = parse_sse(response.body != NULL ? response.body : "", &frame_count);
    const char *const want[] = {"message_start",       "content_block_start", "content_block_delta",
                                "content_block_delta", "content_block_stop",  "message_delta",
                                "message_stop"};
    REQUIRE(frame_count == 7);
    bool names_ok = true;
    for (size_t i = 0; i < frame_count; ++i) {
        if (strcmp(frames[i].event, want[i]) != 0) names_ok = false;
    }
    CHECK(names_ok);

    s1_str said;
    s1_str_init(&said);
    for (size_t i = 0; i < frame_count; ++i) {
        const char *text = NULL;
        if (s1_json_get_str(key_at(frames[i].data, "delta"), "text", &text)) {
            s1_str_append_cstr(&said, text);
        }
    }
    CHECK(said.data != NULL && strcmp(said.data, "Hello") == 0);
    s1_str_free(&said);

    CHECK(value_str_is(key_at(key_at(frames[0].data, "message"), "model"), "top-model"));
    CHECK(value_str_is(key_at(key_at(frames[5].data, "delta"), "stop_reason"), "end_turn"));
    CHECK(json_num_is(key_at(frames[5].data, "usage"), "output_tokens", 2));
    sse_frames_free(frames, frame_count);

    reply_free(&response);
    cJSON_Delete(message);
    CHECK(s1_mock_count(h->top, S1_MOCK_CHAT) == 1);

    harness_free(h);
}

TEST_CASE("anthropic callers get anthropic shaped errors") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);
    harness_decide(h, 0.9);

    mock_script *top_script = script_new();
    top_script->status = 429;
    top_script->json = s1_json_parse("{\"error\": {\"message\": \"slow down\"}}");
    s1_mock_set(h->top, S1_MOCK_CHAT, script_responder, top_script);
    harness_add_script(h, top_script);

    cJSON *turn = s1_json_obj();
    s1_json_set(turn, "role", s1_json_text("user"));
    s1_json_set(turn, "content", s1_json_text("hi"));
    cJSON *message = s1_json_obj();
    s1_json_set(message, "max_tokens", s1_json_num(10));
    s1_json_set(message, "messages", s1_json_add(s1_json_arr(), turn));

    reply upstream_error = harness_post(h, "/v1/messages", message);
    CHECK(upstream_error.status == 429);
    cJSON *body = reply_json(&upstream_error);
    CHECK(s1_json_eq(body, s1_json_parse("{\"type\": \"error\", \"error\": "
                                         "{\"type\": \"rate_limit_error\", "
                                         "\"message\": \"slow down\"}}")));
    cJSON_Delete(body);
    reply_free(&upstream_error);

    cJSON *bad = s1_json_obj();
    s1_json_set(bad, "messages", s1_json_text("nope"));
    reply bad_request = harness_post(h, "/v1/messages", bad);
    CHECK(bad_request.status == 400);
    cJSON *bad_body = reply_json(&bad_request);
    CHECK(json_str_is(key_at(bad_body, "error"), "type", "invalid_request_error"));
    cJSON_Delete(bad_body);
    reply_free(&bad_request);
    cJSON_Delete(bad);
    cJSON_Delete(message);

    harness_free(h);
}

TEST_CASE("auxiliary endpoints") {
    harness *h = harness_new(NULL);
    REQUIRE(h != NULL);

    reply models = harness_get(h, "/v1/models");
    cJSON *models_body = reply_json(&models);
    const cJSON *data = key_at(models_body, "data");
    REQUIRE(cJSON_IsArray(data));
    CHECK(cJSON_GetArraySize(data) == 3);
    CHECK(json_str_is(item_at(data, 0), "id", "s1-auto"));
    CHECK(json_str_is(item_at(data, 1), "id", "top-model"));
    CHECK(json_str_is(item_at(data, 2), "id", "flash-model"));
    cJSON_Delete(models_body);
    reply_free(&models);

    reply health = harness_get(h, "/health");
    CHECK(health.body != NULL && strstr(health.body, "\"status\":\"ok\"") != NULL);
    CHECK(health.body != NULL && strstr(health.body, "top-secret") == NULL);
    reply_free(&health);

    cJSON *turn = s1_json_obj();
    s1_json_set(turn, "role", s1_json_text("user"));
    s1_json_set(turn, "content", s1_json_text("hello there"));
    cJSON *count = s1_json_obj();
    s1_json_set(count, "messages", s1_json_add(s1_json_arr(), turn));
    reply counted = harness_post(h, "/v1/messages/count_tokens", count);
    cJSON *counted_body = reply_json(&counted);
    double tokens = 0;
    CHECK(s1_json_f64(key_at(counted_body, "input_tokens"), &tokens) && tokens > 0);
    cJSON_Delete(counted_body);
    reply_free(&counted);
    cJSON_Delete(count);
    CHECK(s1_mock_count(h->decider, S1_MOCK_DECISIONS) == 0);

    reply missing = harness_post(h, "/v1/responses", s1_json_obj());
    CHECK(missing.status == 404);
    reply_free(&missing);

    harness_free(h);
}

int main(int argc, char **argv) { return s1_test_main(argc, argv); }

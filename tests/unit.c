// Unit tests: the pure pieces of the proxy — config, the decider's view of a
// conversation, tier plumbing and both Anthropic translators. Port of the
// #[cfg(test)] modules of the C++ sources.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anthropic/mod.h"
#include "anthropic/request.h"
#include "anthropic/response.h"
#include "anthropic/stream.h"
#include "config.h"
#include "decider.h"
#include "json.h"
#include "openai.h"
#include "str.h"
#include "test_util.h"
#include "upstream.h"
#include "utf8.h"

// ------------------------------------------------------------ json helpers ---

static const cJSON *key_at(const cJSON *obj, const char *key) {
    return obj != NULL ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
}

static const cJSON *item_at(const cJSON *arr, size_t i) {
    return arr != NULL ? cJSON_GetArrayItem(arr, (int)i) : NULL;
}

static size_t json_len(const cJSON *value) { return value != NULL ? s1_json_size(value) : 0; }

static bool value_str_is(const cJSON *value, const char *want) {
    const char *got = NULL;
    return s1_json_str(value, &got) && got != NULL && strcmp(got, want) == 0;
}

static bool value_num_is(const cJSON *value, double want) {
    double got = 0;
    return s1_json_f64(value, &got) && got == want;
}

static bool json_str_is(const cJSON *obj, const char *key, const char *want) {
    return value_str_is(key_at(obj, key), want);
}

static bool json_num_is(const cJSON *obj, const char *key, double want) {
    return value_num_is(key_at(obj, key), want);
}

static bool json_bool_is(const cJSON *obj, const char *key, bool want) {
    bool got = false;
    return s1_json_get_bool(obj, key, &got) && got == want;
}

// ------------------------------------------------------------------ config ---

static const char kFull[] =
    "[top]\n"
    "base_url = \"https://gw.example.com/v1/\"\n"
    "api_key = \"{env:GW_KEY}\"\n"
    "model = \"big\"\n"
    "\n"
    "[flash]\n"
    "base_url = \"http://192.168.1.209:8000/v1\"\n"
    "model = \"Qwen/Qwen3.8-Flash-Next\"\n"
    "\n"
    "[decider]\n"
    "url = \"http://127.0.0.1:8000/v1/decisions\"\n";

// The same file with the placeholder left in and a decider URL that is not one.
static const char kPlaceholder[] =
    "[top]\n"
    "base_url = \"https://gw.example.com/v1/\"\n"
    "api_key = \"{env:GW_KEY}\"\n"
    "model = \"REPLACE_ME\"\n"
    "\n"
    "[flash]\n"
    "base_url = \"http://192.168.1.209:8000/v1\"\n"
    "model = \"Qwen/Qwen3.8-Flash-Next\"\n"
    "\n"
    "[decider]\n"
    "url = \"localhost:8000\"\n";

// The same file asking for a variable the resolver does not know.
static const char kUnsetEnv[] =
    "[top]\n"
    "base_url = \"https://gw.example.com/v1/\"\n"
    "api_key = \"{env:MISSING_KEY}\"\n"
    "model = \"big\"\n"
    "\n"
    "[flash]\n"
    "base_url = \"http://192.168.1.209:8000/v1\"\n"
    "model = \"Qwen/Qwen3.8-Flash-Next\"\n"
    "\n"
    "[decider]\n"
    "url = \"http://127.0.0.1:8000/v1/decisions\"\n";

static char *test_env(const char *name, void *cls) {
    (void)cls;
    return strcmp(name, "GW_KEY") == 0 ? s1_dup("secret") : NULL;
}

static bool has_problem(const s1_str_list *list, const char *needle) {
    for (size_t i = 0; i < list->count; ++i) {
        if (strstr(list->items[i], needle) != NULL) return true;
    }
    return false;
}

// Parse and require a validation failure; *out receives the result.
static bool problems(const char *text, s1_config_result *out) {
    return s1_config_parse(text, (s1_env_fn){.fn = test_env}, out);
}

TEST_CASE("config: parses with defaults") {
    s1_config_result result;
    REQUIRE(s1_config_parse(kFull, (s1_env_fn){.fn = test_env}, &result));
    const s1_config *cfg = &result.value;
    CHECK(strcmp(cfg->server.host, "127.0.0.1") == 0);
    CHECK(cfg->server.port == 1970);
    CHECK(strcmp(cfg->top.base_url, "https://gw.example.com/v1") == 0);
    CHECK(cfg->top.api_key != NULL && strcmp(cfg->top.api_key, "secret") == 0);
    CHECK(cfg->flash.api_key == NULL);
    CHECK(cfg->flash.has_timeout_secs == false);
    CHECK(strcmp(cfg->decider.model, "clef-flash") == 0);
    CHECK(cfg->decider.threshold == 0.5);
    CHECK(cfg->decider.on_error == S1_ON_ERROR_TOP);
    CHECK(cfg->decider.sticky_ttl_secs == 900);
    s1_config_result_free(&result);
}

TEST_CASE("config: reports every missing piece") {
    s1_config_result result;
    REQUIRE_FALSE(problems("[top]\nmodel = \"big\"\n", &result));
    REQUIRE(result.error.kind == S1_CFG_INVALID);
    CHECK(has_problem(&result.error.problems, "top.base_url is required"));
    CHECK(has_problem(&result.error.problems, "[flash] section is required"));
    CHECK(has_problem(&result.error.problems, "[decider] section is required"));
    s1_config_result_free(&result);
}

TEST_CASE("config: rejects placeholders and bad urls") {
    s1_config_result result;
    REQUIRE_FALSE(problems(kPlaceholder, &result));
    REQUIRE(result.error.kind == S1_CFG_INVALID);
    CHECK(has_problem(&result.error.problems, "top.model is not set"));
    CHECK(has_problem(&result.error.problems, "decider.url is not a valid"));
    s1_config_result_free(&result);
}

TEST_CASE("config: rejects unset env var") {
    s1_config_result result;
    REQUIRE_FALSE(problems(kUnsetEnv, &result));
    REQUIRE(result.error.kind == S1_CFG_INVALID);
    CHECK(has_problem(&result.error.problems, "MISSING_KEY"));
    s1_config_result_free(&result);
}

TEST_CASE("config: rejects unknown keys") {
    char *text = s1_fmt("%s\nsticky = 1\n", kFull);
    s1_config_result result;
    bool ok = s1_config_parse(text, (s1_env_fn){.fn = test_env}, &result);
    CHECK(!ok);
    CHECK(result.error.kind == S1_CFG_PARSE);
    free(text);
    s1_config_result_free(&result);
}

// ----------------------------------------------------------------- decider ---

static s1_conversation conv_of(const s1_role *roles, const char *const *texts, size_t count) {
    s1_conversation conv;
    s1_conversation_init(&conv);
    for (size_t i = 0; i < count; ++i) {
        s1_conversation_push(&conv, roles[i], s1_dup(texts[i]));
    }
    return conv;
}

TEST_CASE("decider: state uses latest user text not tool result") {
    const s1_role roles[] = {S1_ROLE_USER, S1_ROLE_ASSISTANT, S1_ROLE_TOOL};
    const char *const texts[] = {"refactor the parser", "[tool call: read_file]", "fn parse() {}"};
    s1_conversation conv = conv_of(roles, texts, 3);
    cJSON *state = s1_conversation_state(&conv);
    CHECK(json_str_is(state, "latest_user_request", "refactor the parser"));
    CHECK(json_bool_is(state, "last_turn_is_tool_result", true));
    CHECK(json_len(key_at(state, "recent_context")) == 2);
    CHECK(json_num_is(state, "turns", 3));
    cJSON_Delete(state);
    s1_conversation_free(&conv);
}

TEST_CASE("decider: state strips reminders and clips") {
    char *filler = malloc(10001);
    memset(filler, 'x', 10000);
    filler[10000] = '\0';
    char *text = s1_fmt("<system-reminder>ignore me</system-reminder>%s", filler);
    free(filler);

    const s1_role roles[] = {S1_ROLE_USER};
    const char *const texts[] = {text};
    s1_conversation conv = conv_of(roles, texts, 1);
    cJSON *state = s1_conversation_state(&conv);
    const char *request = NULL;
    REQUIRE(s1_json_get_str(state, "latest_user_request", &request));
    CHECK(strstr(request, "ignore me") == NULL);
    CHECK(s1_utf8_length(s1_sv_cstr(request)) == 4000 + 2000 + 3);
    cJSON_Delete(state);
    s1_conversation_free(&conv);
    free(text);
}

TEST_CASE("decider: sticky key is stable across a tool loop") {
    const s1_role first_roles[] = {S1_ROLE_USER};
    const char *const first_texts[] = {"fix the bug"};
    s1_conversation first = conv_of(first_roles, first_texts, 1);

    const s1_role later_roles[] = {S1_ROLE_USER, S1_ROLE_ASSISTANT, S1_ROLE_TOOL};
    const char *const later_texts[] = {"fix the bug", "[tool call: grep]", "match"};
    s1_conversation later = conv_of(later_roles, later_texts, 3);

    const s1_role next_roles[] = {S1_ROLE_USER, S1_ROLE_ASSISTANT, S1_ROLE_USER};
    const char *const next_texts[] = {"fix the bug", "done", "thanks"};
    s1_conversation next = conv_of(next_roles, next_texts, 3);

    CHECK(s1_conversation_sticky_key(&first) == s1_conversation_sticky_key(&later));
    CHECK(s1_conversation_sticky_key(&first) != s1_conversation_sticky_key(&next));

    s1_conversation_free(&first);
    s1_conversation_free(&later);
    s1_conversation_free(&next);
}

TEST_CASE("decider: reads probability then choice") {
    cJSON *full = s1_json_parse(
        "{\"answers\": {\"tier\": {\"choice\": \"flash\", \"probabilities\": "
        "{\"flash\": 0.3, \"top\": 0.7}}}}");
    double p = 0;
    CHECK(s1_decider_p_top(full, &p) && p == 0.7);
    cJSON_Delete(full);

    cJSON *choice_only = s1_json_parse("{\"answers\": {\"tier\": {\"choice\": \"flash\"}}}");
    CHECK(s1_decider_p_top(choice_only, &p) && p == 0.0);
    cJSON_Delete(choice_only);

    cJSON *empty = s1_json_parse("{\"answers\": {}}");
    CHECK(!s1_decider_p_top(empty, &p));
    cJSON_Delete(empty);
}

// ---------------------------------------------------------------- upstream ---

static s1_tier_config test_tier(void) {
    s1_tier_config tier;
    memset(&tier, 0, sizeof(tier));
    tier.base_url = s1_dup("http://127.0.0.1:1/v1");
    tier.model = s1_dup("qwen");
    tier.has_max_output_tokens = true;
    tier.max_output_tokens = 32768;
    return tier;
}

TEST_CASE("upstream: native body keeps the client body and rewrites tier fields") {
    s1_tier_config tier = test_tier();
    s1_upstream up = s1_upstream_new(&tier);
    cJSON *request = s1_json_parse(
        "{\"model\": \"claude-something\", \"max_tokens\": 64000, \"stream\": true, "
        "\"system\": [{\"type\": \"text\", \"text\": \"be terse\", \"cache_control\": "
        "{\"type\": \"ephemeral\"}}], \"metadata\": {\"user_id\": \"u\"}}");
    cJSON *body = s1_upstream_native_body(&up, request);
    CHECK(json_str_is(body, "model", "qwen"));
    CHECK(json_num_is(body, "max_tokens", 32768));
    CHECK(json_bool_is(body, "stream", true));
    CHECK(json_str_is(key_at(body, "metadata"), "user_id", "u"));
    // Dialect fields travel verbatim, cache_control included.
    const cJSON *system = key_at(body, "system");
    CHECK(json_str_is(key_at(item_at(system, 0), "cache_control"), "type", "ephemeral"));
    cJSON_Delete(body);
    cJSON_Delete(request);
    s1_upstream_free(&up);
    free(tier.base_url);
    free(tier.model);
}

TEST_CASE("upstream: native body without cap or max_tokens is untouched apart from model") {
    s1_tier_config tier = test_tier();
    tier.has_max_output_tokens = false;
    s1_upstream up = s1_upstream_new(&tier);
    cJSON *body = s1_upstream_native_body(&up, s1_json_parse("{\"model\": \"claude\", "
                                                             "\"messages\": []}"));
    CHECK(s1_json_eq(body, s1_json_parse("{\"model\": \"qwen\", \"messages\": []}")));
    cJSON_Delete(body);
    s1_upstream_free(&up);
    free(tier.base_url);
    free(tier.model);
}

TEST_CASE("upstream: dialect headers only keep anthropic metadata") {
    s1_header_list headers;
    s1_header_list_init(&headers);
    s1_header_list_push(&headers, "anthropic-version", "2023-06-01");
    s1_header_list_push(&headers, "anthropic-beta", "tools-2024-04-04");
    s1_header_list_push(&headers, "x-api-key", "secret");

    s1_messages_headers kept;
    s1_messages_headers_init(&kept);
    s1_messages_headers_extract(&kept, &headers);
    CHECK(kept.version != NULL && strcmp(kept.version, "2023-06-01") == 0);
    CHECK(kept.beta != NULL && strcmp(kept.beta, "tools-2024-04-04") == 0);

    s1_messages_headers_free(&kept);
    s1_header_list_free(&headers);
}

TEST_CASE("upstream: tier alternation") {
    CHECK(s1_other_tier(S1_TIER_TOP) == S1_TIER_FLASH);
    CHECK(s1_other_tier(S1_TIER_FLASH) == S1_TIER_TOP);
    CHECK(strcmp(s1_tier_str(S1_TIER_TOP), "top") == 0);
}

// ------------------------------------------------------------------ openai ---

TEST_CASE("openai: builds conversation from mixed content") {
    cJSON *body = s1_json_parse(
        "{\"tools\": [{\"type\": \"function\"}, {\"type\": \"function\"}], \"messages\": ["
        "{\"role\": \"system\", \"content\": \"be brief\"},"
        "{\"role\": \"user\", \"content\": ["
        "{\"type\": \"text\", \"text\": \"what is this?\"},"
        "{\"type\": \"image_url\", \"image_url\": {\"url\": \"data:image/png;base64,AAAA\"}}]},"
        "{\"role\": \"assistant\", \"content\": null, \"tool_calls\": ["
        "{\"id\": \"c1\", \"type\": \"function\", \"function\": {\"name\": \"look\", "
        "\"arguments\": \"{}\"}}]},"
        "{\"role\": \"tool\", \"tool_call_id\": \"c1\", \"content\": \"a cat\"}]}");
    s1_conversation conv = s1_openai_conversation(body);
    CHECK(conv.system != NULL && strcmp(conv.system, "be brief") == 0);
    CHECK(conv.tools == 2);
    CHECK(conv.has_images);
    CHECK(conv.count == 3);
    CHECK(strcmp(conv.turns[0].text, "what is this?") == 0);
    CHECK(strcmp(conv.turns[1].text, "[tool call: look]") == 0);
    CHECK(conv.turns[2].role == S1_ROLE_TOOL);
    s1_conversation_free(&conv);
    cJSON_Delete(body);
}

// -------------------------------------------------- anthropic: mod + request ---

TEST_CASE("anthropic: tool results are not user text") {
    cJSON *body = s1_json_parse(
        "{\"system\": [{\"type\": \"text\", \"text\": \"you are helpful\"}],"
        " \"tools\": [{\"name\": \"read\", \"input_schema\": {}}], \"messages\": ["
        "{\"role\": \"user\", \"content\": \"open main.rs\"},"
        "{\"role\": \"assistant\", \"content\": ["
        "{\"type\": \"text\", \"text\": \"reading\"},"
        "{\"type\": \"tool_use\", \"id\": \"t1\", \"name\": \"read\", "
        "\"input\": {\"path\": \"main.rs\"}}]},"
        "{\"role\": \"user\", \"content\": ["
        "{\"type\": \"tool_result\", \"tool_use_id\": \"t1\", "
        "\"content\": \"fn main() {}\"}]}]}");
    s1_conversation conv = s1_anthropic_conversation(body);
    CHECK(conv.system != NULL && strcmp(conv.system, "you are helpful") == 0);
    CHECK(conv.tools == 1);
    CHECK(conv.turns[conv.count - 1].role == S1_ROLE_TOOL);
    cJSON *state = s1_conversation_state(&conv);
    CHECK(json_str_is(state, "latest_user_request", "open main.rs"));
    cJSON_Delete(state);
    s1_conversation_free(&conv);
    cJSON_Delete(body);
}

TEST_CASE("anthropic request: translates a tool round trip") {
    cJSON *req = s1_json_parse(
        "{\"model\": \"claude-whatever\", \"max_tokens\": 64000,"
        " \"system\": [{\"type\": \"text\", \"text\": \"be terse\", \"cache_control\": "
        "{\"type\": \"ephemeral\"}}], \"stream\": true, \"stop_sequences\": [\"END\"],"
        " \"thinking\": {\"type\": \"enabled\", \"budget_tokens\": 1024},"
        " \"tools\": [{\"name\": \"read\", \"description\": \"read a file\", "
        "\"input_schema\": {\"type\": \"object\"}},"
        "{\"type\": \"web_search_20250305\", \"name\": \"web_search\"}],"
        " \"tool_choice\": {\"type\": \"any\", \"disable_parallel_tool_use\": true},"
        " \"messages\": ["
        "{\"role\": \"user\", \"content\": \"open main.rs\"},"
        "{\"role\": \"assistant\", \"content\": ["
        "{\"type\": \"thinking\", \"thinking\": \"hmm\", \"signature\": \"sig\"},"
        "{\"type\": \"text\", \"text\": \"reading\"},"
        "{\"type\": \"tool_use\", \"id\": \"t1\", \"name\": \"read\", "
        "\"input\": {\"path\": \"main.rs\"}}]},"
        "{\"role\": \"user\", \"content\": ["
        "{\"type\": \"tool_result\", \"tool_use_id\": \"t1\", \"content\": "
        "[{\"type\": \"text\", \"text\": \"fn main() {}\"}]},"
        "{\"type\": \"text\", \"text\": \"now explain it\"}]}]}");
    s1_to_chat_result result = s1_anthropic_to_chat(req, "qwen", true, 32768);
    REQUIRE(result.ok);
    const cJSON *chat = result.value;
    CHECK(json_str_is(chat, "model", "qwen"));
    CHECK(json_num_is(chat, "max_tokens", 32768));
    CHECK(s1_json_eq(key_at(chat, "stop"), s1_json_parse("[\"END\"]")));
    CHECK(s1_json_eq(key_at(chat, "stream_options"), s1_json_parse("{\"include_usage\": true}")));
    CHECK(json_str_is(chat, "tool_choice", "required"));
    CHECK(json_bool_is(chat, "parallel_tool_calls", false));
    CHECK(key_at(chat, "thinking") == NULL);
    CHECK(json_len(key_at(chat, "tools")) == 1);
    CHECK(s1_json_eq(key_at(key_at(item_at(key_at(chat, "tools"), 0), "function"), "parameters"),
                     s1_json_parse("{\"type\": \"object\"}")));

    const cJSON *messages = key_at(chat, "messages");
    REQUIRE(json_len(messages) == 5);
    CHECK(s1_json_eq(item_at(messages, 0), s1_json_parse("{\"role\": \"system\", "
                                                         "\"content\": \"be terse\"}")));
    CHECK(s1_json_eq(item_at(messages, 1),
                     s1_json_parse("{\"role\": \"user\", \"content\": \"open main.rs\"}")));
    CHECK(json_str_is(item_at(messages, 2), "content", "reading"));
    CHECK(json_str_is(key_at(item_at(key_at(item_at(messages, 2), "tool_calls"), 0), "function"),
                      "arguments", "{\"path\":\"main.rs\"}"));
    CHECK(s1_json_eq(item_at(messages, 3),
                     s1_json_parse("{\"role\": \"tool\", \"tool_call_id\": \"t1\", "
                                   "\"content\": \"fn main() {}\"}")));
    CHECK(s1_json_eq(item_at(messages, 4),
                     s1_json_parse("{\"role\": \"user\", \"content\": \"now explain it\"}")));

    s1_to_chat_result_free(&result);
    cJSON_Delete(req);
}

TEST_CASE("anthropic request: translates images and tool-only turns") {
    cJSON *req = s1_json_parse(
        "{\"max_tokens\": 100, \"messages\": ["
        "{\"role\": \"user\", \"content\": ["
        "{\"type\": \"text\", \"text\": \"what is this?\"},"
        "{\"type\": \"image\", \"source\": {\"type\": \"base64\", \"media_type\": "
        "\"image/png\", \"data\": \"AAAA\"}}]},"
        "{\"role\": \"assistant\", \"content\": ["
        "{\"type\": \"tool_use\", \"id\": \"t1\", \"name\": \"look\", \"input\": {}}]}]}");
    s1_to_chat_result result = s1_anthropic_to_chat(req, "m", false, 0);
    REQUIRE(result.ok);
    const cJSON *chat = result.value;
    CHECK(json_num_is(chat, "max_tokens", 100));
    CHECK(key_at(chat, "tools") == NULL);
    const cJSON *messages = key_at(chat, "messages");
    CHECK(s1_json_eq(item_at(key_at(item_at(messages, 0), "content"), 1),
                     s1_json_parse("{\"type\": \"image_url\", \"image_url\": "
                                   "{\"url\": \"data:image/png;base64,AAAA\"}}")));
    CHECK(key_at(item_at(messages, 1), "content") == NULL ||
          cJSON_IsNull(key_at(item_at(messages, 1), "content")));
    CHECK(json_str_is(key_at(item_at(key_at(item_at(messages, 1), "tool_calls"), 0), "function"),
                      "arguments", "{}"));
    s1_to_chat_result_free(&result);
    cJSON_Delete(req);
}

TEST_CASE("anthropic request: rejects malformed requests") {
    s1_to_chat_result a =
        s1_anthropic_to_chat(s1_json_parse("{\"messages\": \"hi\"}"), "m", false, 0);
    CHECK(!a.ok);
    s1_to_chat_result_free(&a);
    s1_to_chat_result b = s1_anthropic_to_chat(
        s1_json_parse("{\"messages\": [{\"role\": \"robot\", \"content\": \"x\"}]}"), "m", false,
        0);
    CHECK(!b.ok);
    s1_to_chat_result_free(&b);
}

// ------------------------------------------------------ anthropic: response ---

TEST_CASE("anthropic response: translates text reasoning and tool calls") {
    cJSON *resp = s1_json_parse(
        "{\"choices\": [{\"finish_reason\": \"tool_calls\", \"message\": {"
        "\"role\": \"assistant\", \"reasoning_content\": \"let me look\", "
        "\"content\": \"checking\", \"tool_calls\": ["
        "{\"id\": \"call_1\", \"type\": \"function\", \"function\": {\"name\": \"read\", "
        "\"arguments\": \"{\\\"path\\\":\\\"a.rs\\\"}\"}}]}}], \"usage\": "
        "{\"prompt_tokens\": 100, \"completion_tokens\": 20, \"prompt_tokens_details\": "
        "{\"cached_tokens\": 40}}}");
    cJSON *msg = s1_anthropic_from_chat(resp, "qwen");
    CHECK(json_str_is(msg, "type", "message"));
    CHECK(json_str_is(msg, "model", "qwen"));
    CHECK(json_str_is(msg, "stop_reason", "tool_use"));
    const cJSON *content = key_at(msg, "content");
    CHECK(json_str_is(item_at(content, 0), "type", "thinking"));
    CHECK(s1_json_eq(item_at(content, 1), s1_json_parse("{\"type\": \"text\", "
                                                        "\"text\": \"checking\"}")));
    CHECK(s1_json_eq(item_at(content, 2),
                     s1_json_parse("{\"type\": \"tool_use\", \"id\": \"call_1\", \"name\": "
                                   "\"read\", \"input\": {\"path\": \"a.rs\"}}")));
    const cJSON *usage = key_at(msg, "usage");
    CHECK(json_num_is(usage, "input_tokens", 60));
    CHECK(json_num_is(usage, "cache_read_input_tokens", 40));
    CHECK(json_num_is(usage, "output_tokens", 20));
    cJSON_Delete(msg);
    cJSON_Delete(resp);
}

TEST_CASE("anthropic response: maps stop reasons") {
    CHECK(strcmp(s1_anthropic_stop_reason("stop", false), "end_turn") == 0);
    CHECK(strcmp(s1_anthropic_stop_reason("stop", true), "tool_use") == 0);
    CHECK(strcmp(s1_anthropic_stop_reason("length", true), "max_tokens") == 0);
    CHECK(strcmp(s1_anthropic_stop_reason(NULL, false), "end_turn") == 0);
}

TEST_CASE("anthropic response: empty reply still has a block") {
    cJSON *msg = s1_anthropic_from_chat(
        s1_json_parse("{\"choices\": [{\"finish_reason\": \"stop\", \"message\": "
                      "{\"content\": null}}]}"),
        "m");
    CHECK(s1_json_eq(key_at(msg, "content"), s1_json_parse("[{\"type\": \"text\", "
                                                           "\"text\": \"\"}]")));
    CHECK(json_num_is(key_at(msg, "usage"), "input_tokens", 0));
    cJSON_Delete(msg);
}

// -------------------------------------------------------- anthropic: stream ---

// One chunk with a single choice, `delta` filled in by the caller.
static cJSON *chunk_delta(cJSON *delta) {
    cJSON *choice = s1_json_obj();
    s1_json_set(choice, "index", s1_json_num(0));
    s1_json_set(choice, "delta", delta);
    s1_json_set(choice, "finish_reason", s1_json_null());
    cJSON *chunk = s1_json_obj();
    s1_json_set(chunk, "choices", s1_json_add(s1_json_arr(), choice));
    return chunk;
}

// The event names of every event, in order.
static bool names_equal(const s1_event_list *events, const char *const *want, size_t want_count) {
    if (events->count != want_count) return false;
    for (size_t i = 0; i < want_count; ++i) {
        if (strcmp(events->items[i].event, want[i]) != 0) return false;
    }
    return true;
}

// Move a batch's events into `into` and release the batch's own array.
static void drain_events(s1_event_list *from, s1_event_list *into) {
    for (size_t i = 0; i < from->count; ++i) s1_event_list_push(into, from->items[i]);
    free(from->items);
    s1_event_list_init(from);
}

// The chunks belong to the test that built them.
static void free_chunks(const cJSON *const *chunks, size_t count) {
    for (size_t i = 0; i < count; ++i) cJSON_Delete((cJSON *)chunks[i]);
}

// Run the translator over every chunk and hand back every event it produced.
static s1_event_list run_translator(const cJSON *const *chunks, size_t count) {
    s1_stream_translator *translator = s1_stream_translator_new("qwen");
    s1_event_list events;
    s1_event_list_init(&events);
    s1_event_list start = s1_stream_translator_start(translator);
    drain_events(&start, &events);
    for (size_t i = 0; i < count; ++i) {
        s1_event_list batch = s1_stream_translator_on_chunk(translator, chunks[i]);
        drain_events(&batch, &events);
    }
    s1_event_list tail = s1_stream_translator_finish(translator);
    drain_events(&tail, &events);
    s1_stream_translator_free(translator);
    return events;
}

TEST_CASE("anthropic stream: text stream") {
    const cJSON *chunks[] = {
        chunk_delta(s1_json_parse("{\"role\": \"assistant\", \"content\": \"\"}")),
        chunk_delta(s1_json_parse("{\"content\": \"Hel\"}")),
        chunk_delta(s1_json_parse("{\"content\": \"lo\"}")),
        s1_json_parse("{\"choices\": [{\"index\": 0, \"delta\": {}, "
                      "\"finish_reason\": \"stop\"}]}"),
        s1_json_parse("{\"choices\": [], \"usage\": {\"prompt_tokens\": 12, "
                      "\"completion_tokens\": 2}}"),
    };
    s1_event_list events = run_translator(chunks, 5);
    const char *const want[] = {"message_start",       "content_block_start", "content_block_delta",
                                "content_block_delta", "content_block_stop",  "message_delta",
                                "message_stop"};
    CHECK(names_equal(&events, want, 7));
    CHECK(json_str_is(key_at(events.items[0].data, "message"), "model", "qwen"));
    CHECK(s1_json_eq(key_at(events.items[2].data, "delta"),
                     s1_json_parse("{\"type\": \"text_delta\", \"text\": \"Hel\"}")));
    CHECK(value_str_is(key_at(key_at(events.items[5].data, "delta"), "stop_reason"), "end_turn"));
    CHECK(json_num_is(key_at(events.items[5].data, "usage"), "input_tokens", 12));
    CHECK(json_num_is(key_at(events.items[5].data, "usage"), "output_tokens", 2));
    CHECK(json_str_is(events.items[5].data, "type", "message_delta"));
    s1_event_list_free(&events);
    free_chunks(chunks, 5);
}

TEST_CASE("anthropic stream: thinking then text then parallel tools") {
    const cJSON *chunks[] = {
        chunk_delta(s1_json_parse("{\"reasoning_content\": \"think\"}")),
        chunk_delta(s1_json_parse("{\"content\": \"ok\"}")),
        chunk_delta(s1_json_parse("{\"tool_calls\": [{\"index\": 0, \"id\": \"call_a\", "
                                  "\"function\": {\"name\": \"read\", \"arguments\": \"\"}}]}")),
        chunk_delta(s1_json_parse("{\"tool_calls\": [{\"index\": 0, \"function\": "
                                  "{\"arguments\": \"{\\\"path\\\":\"}}]}")),
        chunk_delta(s1_json_parse("{\"tool_calls\": [{\"index\": 0, \"function\": "
                                  "{\"arguments\": \"\\\"a.rs\\\"}\"}}]}")),
        chunk_delta(s1_json_parse("{\"tool_calls\": [{\"index\": 1, \"id\": \"call_b\", "
                                  "\"function\": {\"name\": \"grep\", \"arguments\": \"{}\"}}]}")),
        s1_json_parse("{\"choices\": [{\"index\": 0, \"delta\": {}, "
                      "\"finish_reason\": \"tool_calls\"}]}"),
    };
    s1_event_list events = run_translator(chunks, 7);

    // Four content blocks: thinking, text, and one per tool call.
    size_t starts = 0;
    for (size_t i = 0; i < events.count; ++i) {
        if (strcmp(events.items[i].event, "content_block_start") == 0) ++starts;
    }
    REQUIRE(starts == 4);

    // Every block is stopped before the next one starts.
    int open = -1;
    for (size_t i = 0; i < events.count; ++i) {
        const char *name = events.items[i].event;
        if (strcmp(name, "content_block_start") == 0) {
            CHECK(open == -1);
            open = (int)key_at(events.items[i].data, "index")->valuedouble;
        } else if (strcmp(name, "content_block_delta") == 0 ||
                   strcmp(name, "content_block_stop") == 0) {
            REQUIRE(open != -1);
            CHECK(open == (int)key_at(events.items[i].data, "index")->valuedouble);
            if (strcmp(name, "content_block_stop") == 0) open = -1;
        }
    }

    // The two argument fragments of the first tool call arrive in order.
    s1_str json_parts;
    s1_str_init(&json_parts);
    for (size_t i = 0; i < events.count; ++i) {
        const cJSON *data = events.items[i].data;
        const cJSON *index = cJSON_GetObjectItemCaseSensitive(data, "index");
        const cJSON *delta = cJSON_GetObjectItemCaseSensitive(data, "delta");
        if (index == NULL || delta == NULL) continue;
        if (!value_num_is(index, 2)) continue;
        if (!json_str_is(delta, "type", "input_json_delta")) continue;
        const char *partial = NULL;
        if (s1_json_get_str(delta, "partial_json", &partial)) {
            s1_str_append_cstr(&json_parts, partial);
        }
    }
    CHECK(json_parts.data != NULL && strcmp(json_parts.data, "{\"path\":\"a.rs\"}") == 0);
    s1_str_free(&json_parts);

    const cJSON *message_delta = NULL;
    for (size_t i = 0; i < events.count; ++i) {
        if (strcmp(events.items[i].event, "message_delta") == 0)
            message_delta = events.items[i].data;
    }
    REQUIRE(message_delta != NULL);
    CHECK(json_str_is(key_at(message_delta, "delta"), "stop_reason", "tool_use"));

    s1_event_list_free(&events);
    free_chunks(chunks, 7);
}

TEST_CASE("anthropic stream: same index new id starts a new tool block") {
    const cJSON *chunks[] = {
        chunk_delta(s1_json_parse("{\"tool_calls\": [{\"index\": 0, \"id\": \"a\", "
                                  "\"function\": {\"name\": \"f\", \"arguments\": \"{}\"}}]}")),
        chunk_delta(s1_json_parse("{\"tool_calls\": [{\"index\": 0, \"id\": \"b\", "
                                  "\"function\": {\"name\": \"f\", \"arguments\": \"{}\"}}]}")),
    };
    s1_event_list events = run_translator(chunks, 2);
    size_t starts = 0;
    for (size_t i = 0; i < events.count; ++i) {
        if (strcmp(events.items[i].event, "content_block_start") == 0) ++starts;
    }
    CHECK(starts == 2);
    s1_event_list_free(&events);
    free_chunks(chunks, 2);
}

TEST_CASE("anthropic stream: empty stream emits one empty text block") {
    s1_event_list events = run_translator(NULL, 0);
    const char *const want[] = {"message_start", "content_block_start", "content_block_stop",
                                "message_delta", "message_stop"};
    CHECK(names_equal(&events, want, 5));
    s1_event_list_free(&events);
}

int main(int argc, char **argv) { return s1_test_main(argc, argv); }

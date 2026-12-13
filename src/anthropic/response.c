#include "response.h"

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../str.h"

// The original drew from a thread_local mt19937_64 seeded by
// std::random_device. Here the state is a thread_local xorshift128+ seeded from
// getrandom(); only the shape of the output matters, not the exact sequence.
typedef struct {
    uint64_t state[2];
} rng;

static _Thread_local rng g_rng;
static _Thread_local bool g_rng_ready;

static uint64_t rng_next(void) {
    if (!g_rng_ready) {
        uint8_t seed[sizeof(g_rng.state)];
        ssize_t got = 0;
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            got = read(fd, seed, sizeof(seed));
            close(fd);
        }
        if (got != (ssize_t)sizeof(seed)) {
            // Fall back to the clock and address space.
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            seed[0] = (uint64_t)ts.tv_nsec;
            seed[1] = (uint64_t)(uintptr_t)&g_rng;
        }
        memcpy(g_rng.state, seed, sizeof(seed));
        if (g_rng.state[0] == 0) g_rng.state[0] = 0x9E3779B97F4A7C15ULL;
        if (g_rng.state[1] == 0) g_rng.state[1] = 0xBF58476D1CE4E5B9ULL;
        g_rng_ready = true;
    }
    uint64_t x = g_rng.state[0];
    const uint64_t y = g_rng.state[1];
    g_rng.state[0] = y;
    x ^= x << 23;
    g_rng.state[1] = x ^ y ^ (x >> 17) ^ (y >> 26);
    return g_rng.state[1] + y;
}

// 32 hex chars of a v4-format UUID.
static char *new_uuid_simple(void) {
    uint64_t words[2];
    words[0] = rng_next();
    words[1] = rng_next();

    // The bytes are read explicitly rather than through a reinterpret_cast, so
    // the result does not depend on host endianness.
    uint8_t bytes[16];
    for (int i = 0; i < 2; ++i) {
        for (int b = 0; b < 8; ++b) {
            bytes[i * 8 + b] = (uint8_t)(words[i] >> (8 * b));
        }
    }
    bytes[6] = (uint8_t)((bytes[6] & 0x0F) | 0x40);
    bytes[8] = (uint8_t)((bytes[8] & 0x3F) | 0x80);

    static const char *const kHex = "0123456789abcdef";
    s1_str out;
    s1_str_init(&out);
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        s1_str_append_fmt(&out, "%c%c", kHex[bytes[i] >> 4], kHex[bytes[i] & 0x0F]);
    }
    return s1_str_detach(&out);
}

char *s1_anthropic_message_id(void) {
    char *id = new_uuid_simple();
    if (id == NULL) return NULL;
    char *out = s1_fmt("msg_%s", id);
    free(id);
    return out;
}

char *s1_anthropic_tool_use_id(void) {
    char *id = new_uuid_simple();
    if (id == NULL) return NULL;
    char *out = s1_fmt("toolu_%s", id);
    free(id);
    return out;
}

const char *s1_anthropic_stop_reason(const char *finish_reason, bool has_tool_use) {
    if (finish_reason != NULL && strcmp(finish_reason, "length") == 0) return "max_tokens";
    if (finish_reason != NULL &&
        (strcmp(finish_reason, "tool_calls") == 0 || strcmp(finish_reason, "function_call") == 0)) {
        return "tool_use";
    }
    if (has_tool_use) return "tool_use";
    return "end_turn";
}

const char *s1_anthropic_reasoning(const cJSON *message) {
    static const char *const kKeys[] = {"reasoning_content", "reasoning"};
    for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) {
        const char *text = NULL;
        if (s1_json_get_str(message, kKeys[i], &text) && text[0] != '\0') return text;
    }
    return NULL;
}

static uint64_t u64_at(const cJSON *value, const char *pointer) {
    if (value == NULL) return 0;
    const cJSON *found = s1_json_ptr(value, pointer);
    if (found == NULL) return 0;
    uint64_t out = 0;
    if (!s1_json_u64(found, &out)) return 0;
    return out;
}

cJSON *s1_anthropic_usage(const cJSON *usage_value) {
    uint64_t cached = u64_at(usage_value, "/prompt_tokens_details/cached_tokens");
    uint64_t prompt = u64_at(usage_value, "/prompt_tokens");

    cJSON *out = s1_json_obj();
    s1_json_set(out, "input_tokens", s1_json_num((double)(prompt >= cached ? prompt - cached : 0)));
    s1_json_set(out, "output_tokens",
                s1_json_num((double)u64_at(usage_value, "/completion_tokens")));
    s1_json_set(out, "cache_creation_input_tokens", s1_json_num(0));
    s1_json_set(out, "cache_read_input_tokens", s1_json_num((double)cached));
    return out;
}

cJSON *s1_anthropic_from_chat(const cJSON *resp, const char *model) {
    const cJSON *choice = s1_json_ptr(resp, "/choices/0");
    const cJSON *message =
        choice != NULL ? cJSON_GetObjectItemCaseSensitive(choice, "message") : NULL;

    cJSON *content = s1_json_arr();
    if (message != NULL) {
        const char *thinking = s1_anthropic_reasoning(message);
        if (thinking != NULL) {
            cJSON *block = s1_json_obj();
            s1_json_set(block, "type", s1_json_text("thinking"));
            s1_json_set(block, "thinking", s1_json_text(thinking));
            s1_json_set(block, "signature", s1_json_text(""));
            s1_json_add(content, block);
        }
    }

    s1_str text;
    s1_str_init(&text);
    if (message != NULL) {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(message, "content");
        const char *plain = NULL;
        if (s1_json_str(value, &plain)) {
            s1_str_append_cstr(&text, plain);
        } else if (cJSON_IsArray(value)) {
            // Text parts are concatenated with no separator, like the Rust
            // Vec<&str> collect.
            for (cJSON *part = value->child; part != NULL; part = part->next) {
                const char *piece = NULL;
                if (s1_json_get_str(part, "text", &piece)) s1_str_append_cstr(&text, piece);
            }
        }
    }
    if (text.len > 0) {
        cJSON *block = s1_json_obj();
        s1_json_set(block, "type", s1_json_text("text"));
        s1_json_set(block, "text", s1_json_text(text.data != NULL ? text.data : ""));
        s1_json_add(content, block);
    }
    s1_str_free(&text);

    bool has_tool_use = false;
    const cJSON *calls =
        message != NULL ? cJSON_GetObjectItemCaseSensitive(message, "tool_calls") : NULL;
    if (cJSON_IsArray(calls)) {
        for (cJSON *call = calls->child; call != NULL; call = call->next) {
            cJSON *input = s1_json_obj();
            const char *arguments = NULL;
            if (s1_json_get_str_at(call, "/function/arguments", &arguments)) {
                cJSON *parsed = s1_json_parse(arguments);
                if (parsed != NULL && cJSON_IsObject(parsed)) {
                    cJSON_Delete(input);
                    input = parsed;
                } else {
                    cJSON_Delete(parsed);
                }
            }

            char *id = s1_anthropic_tool_use_id();
            const char *given = NULL;
            if (s1_json_get_str(call, "id", &given) && given[0] != '\0') {
                free(id);
                id = s1_dup(given);
            }

            const char *name = NULL;
            s1_json_get_str_at(call, "/function/name", &name);

            cJSON *block = s1_json_obj();
            s1_json_set(block, "type", s1_json_text("tool_use"));
            s1_json_set(block, "id", s1_json_text(id != NULL ? id : ""));
            free(id);
            s1_json_set(block, "name", s1_json_text(name != NULL ? name : ""));
            s1_json_set(block, "input", input);
            s1_json_add(content, block);
            has_tool_use = true;
        }
    }
    if (content->child == NULL) {
        cJSON *block = s1_json_obj();
        s1_json_set(block, "type", s1_json_text("text"));
        s1_json_set(block, "text", s1_json_text(""));
        s1_json_add(content, block);
    }

    const char *finish = NULL;
    if (choice != NULL) s1_json_get_str(choice, "finish_reason", &finish);
    const cJSON *usage_value = cJSON_GetObjectItemCaseSensitive(resp, "usage");

    cJSON *out = s1_json_obj();
    char *id = s1_anthropic_message_id();
    s1_json_set(out, "id", s1_json_text(id != NULL ? id : ""));
    free(id);
    s1_json_set(out, "type", s1_json_text("message"));
    s1_json_set(out, "role", s1_json_text("assistant"));
    s1_json_set(out, "model", s1_json_text(model));
    s1_json_set(out, "content", content);
    s1_json_set(out, "stop_reason", s1_json_text(s1_anthropic_stop_reason(finish, has_tool_use)));
    s1_json_set(out, "stop_sequence", s1_json_null());
    s1_json_set(out, "usage", s1_anthropic_usage(usage_value));
    return out;
}

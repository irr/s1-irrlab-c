#include "openai.h"

#include <stdlib.h>
#include <string.h>

#include "str.h"
#include "utf8.h"

// Text of a message's `content` (string or parts) and whether it carries media.
// Mirrors the Rust content_text: parts without a string `text` field mark the
// message as carrying media (images, audio, ...).
static void content_text(const cJSON *content, char **out_text, bool *out_media) {
    *out_text = s1_dup("");
    *out_media = false;
    if (content == NULL) return;

    const char *text = NULL;
    if (s1_json_str(content, &text)) {
        free(*out_text);
        *out_text = s1_dup(text);
        return;
    }
    if (!cJSON_IsArray(content)) return;

    s1_str accumulated;
    s1_str_init(&accumulated);
    for (cJSON *part = content->child; part != NULL; part = part->next) {
        const char *piece = NULL;
        if (s1_json_get_str(part, "text", &piece)) {
            if (accumulated.len > 0) s1_str_append_cstr(&accumulated, "\n");
            s1_str_append_cstr(&accumulated, piece);
        } else {
            *out_media = true;
        }
    }
    free(*out_text);
    *out_text = s1_str_detach(&accumulated);
    if (*out_text == NULL) *out_text = s1_dup("");
}

s1_conversation s1_openai_conversation(const cJSON *body) {
    s1_conversation conv;
    s1_conversation_init(&conv);

    const cJSON *tools = cJSON_GetObjectItemCaseSensitive(body, "tools");
    if (cJSON_IsArray(tools)) conv.tools = s1_json_size(tools);

    const cJSON *messages = cJSON_GetObjectItemCaseSensitive(body, "messages");
    if (!cJSON_IsArray(messages)) return conv;

    s1_str system;
    s1_str_init(&system);

    for (cJSON *message = messages->child; message != NULL; message = message->next) {
        char *text = NULL;
        bool media = false;
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(message, "content");
        content_text(content, &text, &media);

        conv.has_images = conv.has_images || media;

        const char *role = NULL;
        if (!s1_json_get_str(message, "role", &role)) {
            free(text);
            continue;
        }
        if (strcmp(role, "system") == 0 || strcmp(role, "developer") == 0) {
            if (system.len > 0) s1_str_append_cstr(&system, "\n\n");
            s1_str_append_cstr(&system, text);
            free(text);
        } else if (strcmp(role, "user") == 0) {
            s1_conversation_push(&conv, S1_ROLE_USER, text);
        } else if (strcmp(role, "assistant") == 0) {
            // Tool-call markers are appended to the assistant's own text.
            s1_str accumulated;
            s1_str_init(&accumulated);
            s1_str_append_cstr(&accumulated, text != NULL ? text : "");
            free(text);

            const cJSON *calls = cJSON_GetObjectItemCaseSensitive(message, "tool_calls");
            if (cJSON_IsArray(calls)) {
                for (cJSON *call = calls->child; call != NULL; call = call->next) {
                    const char *name = NULL;
                    s1_json_get_str_at(call, "/function/name", &name);
                    char *suffix = s1_fmt("\n[tool call: %s]", name != NULL ? name : "?");
                    if (suffix != NULL) s1_str_append_cstr(&accumulated, suffix);
                    free(suffix);
                }
            }

            char *trimmed = s1_utf8_trim_copy(s1_sv_cstr(accumulated.data));
            s1_str_free(&accumulated);
            s1_conversation_push(&conv, S1_ROLE_ASSISTANT, trimmed != NULL ? trimmed : s1_dup(""));
        } else if (strcmp(role, "tool") == 0 || strcmp(role, "function") == 0) {
            s1_conversation_push(&conv, S1_ROLE_TOOL, text);
        } else {
            free(text);
        }
    }

    conv.system = s1_str_detach(&system);
    return conv;
}

void s1_openai_prepare(cJSON *body, const s1_upstream *up) {
    s1_json_set(body, "model", s1_json_text(up->model));
    if (!up->has_max_output_tokens) return;

    uint64_t limit = up->max_output_tokens;
    static const char *const kKeys[] = {"max_tokens", "max_completion_tokens"};
    for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) {
        uint64_t requested = 0;
        if (s1_json_get_u64(body, kKeys[i], &requested) && requested > limit) {
            s1_json_set(body, kKeys[i], s1_json_num((double)limit));
        }
    }
}

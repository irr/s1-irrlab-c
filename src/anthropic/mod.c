#include "mod.h"

#include <stdlib.h>
#include <string.h>

#include "../str.h"
#include "../utf8.h"
#include "request.h"

s1_conversation s1_anthropic_conversation(const cJSON *body) {
    s1_conversation conv;
    s1_conversation_init(&conv);

    conv.system = s1_anthropic_system_text(cJSON_GetObjectItemCaseSensitive(body, "system"));
    if (conv.system == NULL) conv.system = s1_dup("");

    const cJSON *tools = cJSON_GetObjectItemCaseSensitive(body, "tools");
    if (cJSON_IsArray(tools)) conv.tools = s1_json_size(tools);

    const cJSON *messages = cJSON_GetObjectItemCaseSensitive(body, "messages");
    if (!cJSON_IsArray(messages)) return conv;

    for (cJSON *message = messages->child; message != NULL; message = message->next) {
        const char *role_text = NULL;
        s1_json_get_str(message, "role", &role_text);
        s1_role role = role_text != NULL && strcmp(role_text, "assistant") == 0 ? S1_ROLE_ASSISTANT
                                                                                : S1_ROLE_USER;

        const cJSON *content = cJSON_GetObjectItemCaseSensitive(message, "content");
        if (content == NULL) continue;

        const char *plain = NULL;
        if (s1_json_str(content, &plain)) {
            s1_conversation_push(&conv, role, s1_dup(plain));
            continue;
        }
        if (!cJSON_IsArray(content)) continue;

        s1_str_list text;
        s1_str_list_init(&text);
        for (cJSON *block = content->child; block != NULL; block = block->next) {
            const char *type = NULL;
            if (!s1_json_get_str(block, "type", &type)) continue;

            if (strcmp(type, "text") == 0) {
                const char *body_text = NULL;
                if (s1_json_get_str(block, "text", &body_text)) s1_str_list_push(&text, body_text);
            } else if (strcmp(type, "image") == 0 || strcmp(type, "document") == 0) {
                conv.has_images = true;
            } else if (strcmp(type, "tool_use") == 0) {
                const char *name = NULL;
                s1_json_get_str(block, "name", &name);
                char *marker = s1_fmt("[tool call: %s]", name != NULL ? name : "?");
                if (marker != NULL) s1_str_list_push_owned(&text, marker);
            } else if (strcmp(type, "tool_result") == 0) {
                s1_tool_result result = s1_anthropic_tool_result_content(
                    cJSON_GetObjectItemCaseSensitive(block, "content"));
                conv.has_images =
                    conv.has_images || (result.images != NULL && result.images->child != NULL);
                cJSON_Delete(result.images);
                // Ownership of the text moves into the conversation.
                s1_conversation_push(&conv, S1_ROLE_TOOL, result.text);
            }
        }
        if (text.count > 0) {
            s1_str joined;
            s1_str_init(&joined);
            for (size_t i = 0; i < text.count; ++i) {
                if (i > 0) s1_str_append_cstr(&joined, "\n");
                s1_str_append_cstr(&joined, text.items[i]);
            }
            char *out = s1_str_detach(&joined);
            s1_str_free(&joined);
            s1_conversation_push(&conv, role, out != NULL ? out : s1_dup(""));
        }
        s1_str_list_free(&text);
    }
    return conv;
}

uint64_t s1_anthropic_estimate_tokens(const cJSON *body) {
    static const char *const kKeys[] = {"system", "messages", "tools"};
    uint64_t chars = 0;
    for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(body, kKeys[i]);
        if (value == NULL) continue;
        char *dump = s1_json_dump(value);
        if (dump != NULL) {
            chars += (uint64_t)s1_utf8_length(s1_sv_cstr(dump));
            free(dump);
        }
    }
    uint64_t tokens = (chars + 3) / 4;
    return tokens > 0 ? tokens : 1;
}

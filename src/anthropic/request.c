#include "request.h"

#include <stdlib.h>
#include <string.h>

#include "../str.h"
#include "../utf8.h"

// An image block as a chat-completions part: base64 sources become data URLs,
// url sources pass through, anything else is dropped. Returns NULL to drop.
static cJSON *image_part(const cJSON *block) {
    const cJSON *source = cJSON_GetObjectItemCaseSensitive(block, "source");
    if (!cJSON_IsObject(source)) return NULL;

    const char *kind = NULL;
    s1_json_get_str(source, "type", &kind);

    char *url = NULL;
    if (kind != NULL && strcmp(kind, "base64") == 0) {
        const char *media_type = NULL;
        const char *data = NULL;
        if (s1_json_get_str(source, "media_type", &media_type) &&
            s1_json_get_str(source, "data", &data)) {
            url = s1_fmt("data:%s;base64,%s", media_type, data);
        }
    } else if (kind != NULL && strcmp(kind, "url") == 0) {
        const char *source_url = NULL;
        if (s1_json_get_str(source, "url", &source_url)) url = s1_dup(source_url);
    }
    if (url == NULL) return NULL;

    cJSON *image_url = s1_json_obj();
    s1_json_set(image_url, "url", s1_json_text(url));
    free(url);

    cJSON *part = s1_json_obj();
    s1_json_set(part, "type", s1_json_text("image_url"));
    s1_json_set(part, "image_url", image_url);
    return part;
}

// A user message becomes one `tool` message per tool result, followed by a
// `user` message with whatever text and images remain. Tool messages go first
// because chat completions requires them directly after the assistant's calls.
static void push_user(cJSON *out, const cJSON *content) {
    const char *text = NULL;
    if (s1_json_str(content, &text)) {
        cJSON *message = s1_json_obj();
        s1_json_set(message, "role", s1_json_text("user"));
        s1_json_set(message, "content", s1_json_text(text));
        s1_json_add(out, message);
        return;
    }
    if (!cJSON_IsArray(content)) return;

    s1_vec parts;
    s1_vec_init(&parts);
    for (cJSON *block = content->child; block != NULL; block = block->next) {
        const char *type = NULL;
        if (!s1_json_get_str(block, "type", &type)) continue;

        if (strcmp(type, "text") == 0) {
            const char *body = NULL;
            if (s1_json_get_str(block, "text", &body)) {
                cJSON *part = s1_json_obj();
                s1_json_set(part, "type", s1_json_text("text"));
                s1_json_set(part, "text", s1_json_text(body));
                s1_vec_push(&parts, part);
            }
        } else if (strcmp(type, "image") == 0) {
            cJSON *part = image_part(block);
            if (part != NULL) s1_vec_push(&parts, part);
        } else if (strcmp(type, "document") == 0) {
            cJSON *part = s1_json_obj();
            s1_json_set(part, "type", s1_json_text("text"));
            s1_json_set(part, "text",
                        s1_json_text("[document omitted: not supported by this model]"));
            s1_vec_push(&parts, part);
        } else if (strcmp(type, "tool_result") == 0) {
            s1_tool_result result = s1_anthropic_tool_result_content(
                cJSON_GetObjectItemCaseSensitive(block, "content"));

            const cJSON *call_id = cJSON_GetObjectItemCaseSensitive(block, "tool_use_id");
            cJSON *message = s1_json_obj();
            s1_json_set(message, "role", s1_json_text("tool"));
            s1_json_set(message, "tool_call_id",
                        call_id != NULL ? s1_json_copy(call_id) : s1_json_null());
            s1_json_set(message, "content", s1_json_text(result.text != NULL ? result.text : ""));
            free(result.text);
            s1_json_add(out, message);

            for (cJSON *image = result.images != NULL ? result.images->child : NULL; image != NULL;
                 image = image->next) {
                s1_vec_push(&parts, s1_json_copy(image));
            }
            cJSON_Delete(result.images);
        }
    }
    if (parts.count == 0) {
        s1_vec_free(&parts);
        return;
    }

    bool all_text = true;
    for (size_t i = 0; i < parts.count; ++i) {
        const char *type = NULL;
        if (!s1_json_get_str(parts.items[i], "type", &type) || strcmp(type, "text") != 0) {
            all_text = false;
            break;
        }
    }

    cJSON *content_value = NULL;
    if (all_text) {
        s1_str joined;
        s1_str_init(&joined);
        for (size_t i = 0; i < parts.count; ++i) {
            if (i > 0) s1_str_append_cstr(&joined, "\n\n");
            const char *body = NULL;
            s1_json_get_str(parts.items[i], "text", &body);
            s1_str_append_cstr(&joined, body != NULL ? body : "");
        }
        content_value = s1_json_text(joined.data != NULL ? joined.data : "");
        s1_str_free(&joined);
    } else {
        content_value = s1_json_arr();
        for (size_t i = 0; i < parts.count; ++i) {
            s1_json_add(content_value, (cJSON *)parts.items[i]);
        }
    }

    for (size_t i = 0; i < parts.count; ++i) {
        if (!all_text) continue;
        cJSON_Delete(parts.items[i]);
    }
    s1_vec_free(&parts);

    cJSON *message = s1_json_obj();
    s1_json_set(message, "role", s1_json_text("user"));
    s1_json_set(message, "content", content_value);
    s1_json_add(out, message);
}

// Assistant text blocks become `content`, `tool_use` blocks become
// `tool_calls`; thinking blocks have no chat-completions equivalent.
static cJSON *assistant(const cJSON *content) {
    s1_str text;
    s1_str_init(&text);
    cJSON *calls = s1_json_arr();

    const char *plain = NULL;
    if (s1_json_str(content, &plain)) {
        s1_str_append_cstr(&text, plain);
    } else if (cJSON_IsArray(content)) {
        for (cJSON *block = content->child; block != NULL; block = block->next) {
            const char *type = NULL;
            if (!s1_json_get_str(block, "type", &type)) continue;

            if (strcmp(type, "text") == 0) {
                const char *body = NULL;
                if (s1_json_get_str(block, "text", &body)) s1_str_append_cstr(&text, body);
            } else if (strcmp(type, "tool_use") == 0) {
                const cJSON *input = cJSON_GetObjectItemCaseSensitive(block, "input");
                char *arguments = s1_json_dump(input != NULL ? input : s1_json_obj());

                const cJSON *id = cJSON_GetObjectItemCaseSensitive(block, "id");
                const cJSON *name = cJSON_GetObjectItemCaseSensitive(block, "name");

                cJSON *function = s1_json_obj();
                s1_json_set(function, "name", name != NULL ? s1_json_copy(name) : s1_json_null());
                s1_json_set(function, "arguments",
                            s1_json_text(arguments != NULL ? arguments : "{}"));
                free(arguments);

                cJSON *call = s1_json_obj();
                s1_json_set(call, "id", id != NULL ? s1_json_copy(id) : s1_json_null());
                s1_json_set(call, "type", s1_json_text("function"));
                s1_json_set(call, "function", function);
                s1_json_add(calls, call);
            }
        }
    }

    cJSON *message = s1_json_obj();
    s1_json_set(message, "role", s1_json_text("assistant"));
    if (text.len == 0 && calls->child != NULL) {
        s1_json_set(message, "content", s1_json_null());
    } else {
        s1_json_set(message, "content", s1_json_text(text.data != NULL ? text.data : ""));
    }
    s1_str_free(&text);
    if (calls->child != NULL) {
        s1_json_set(message, "tool_calls", calls);
    } else {
        cJSON_Delete(calls);
    }
    return message;
}

// Client tools only: server tools (web search, etc.) carry no `input_schema`
// and cannot run on a chat-completions upstream.
static cJSON *tools(const cJSON *value) {
    cJSON *out = s1_json_arr();
    if (!cJSON_IsArray(value)) return out;

    for (cJSON *tool = value->child; tool != NULL; tool = tool->next) {
        if (!cJSON_IsObject(tool)) continue;
        const cJSON *schema = cJSON_GetObjectItemCaseSensitive(tool, "input_schema");
        if (schema == NULL) continue;
        // A tool without a name cannot be called either; skip it rather than
        // failing the whole request.
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(tool, "name");
        if (name == NULL) continue;

        cJSON *function = s1_json_obj();
        s1_json_set(function, "name", s1_json_copy(name));
        const cJSON *description = cJSON_GetObjectItemCaseSensitive(tool, "description");
        if (cJSON_IsString(description)) {
            s1_json_set(function, "description", s1_json_copy(description));
        }
        s1_json_set(function, "parameters", s1_json_copy(schema));

        cJSON *entry = s1_json_obj();
        s1_json_set(entry, "type", s1_json_text("function"));
        s1_json_set(entry, "function", function);
        s1_json_add(out, entry);
    }
    return out;
}

// The mapped tool_choice, or NULL when there is none.
static cJSON *map_tool_choice(const cJSON *choice) {
    const char *type = NULL;
    if (!s1_json_get_str(choice, "type", &type)) return NULL;

    if (strcmp(type, "auto") == 0) return s1_json_text("auto");
    if (strcmp(type, "any") == 0) return s1_json_text("required");
    if (strcmp(type, "none") == 0) return s1_json_text("none");
    if (strcmp(type, "tool") == 0) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(choice, "name");
        if (name == NULL) return NULL;
        cJSON *function = s1_json_obj();
        s1_json_set(function, "name", s1_json_copy(name));
        cJSON *mapped = s1_json_obj();
        s1_json_set(mapped, "type", s1_json_text("function"));
        s1_json_set(mapped, "function", function);
        return mapped;
    }
    return NULL;
}

s1_to_chat_result s1_anthropic_to_chat(const cJSON *req, const char *model, bool has_max_output,
                                       uint64_t max_output) {
    s1_to_chat_result result;
    memset(&result, 0, sizeof(result));

    const cJSON *messages = cJSON_GetObjectItemCaseSensitive(req, "messages");
    if (!cJSON_IsArray(messages)) {
        result.error = s1_dup("`messages` must be an array");
        return result;
    }

    cJSON *out = s1_json_arr();
    char *system = s1_anthropic_system_text(cJSON_GetObjectItemCaseSensitive(req, "system"));
    if (system != NULL && system[0] != '\0') {
        cJSON *message = s1_json_obj();
        s1_json_set(message, "role", s1_json_text("system"));
        s1_json_set(message, "content", s1_json_text(system));
        s1_json_add(out, message);
    }
    free(system);

    bool failed = false;
    size_t index = 0;
    for (cJSON *message = messages->child; message != NULL; message = message->next, ++index) {
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(message, "content");
        const char *role = NULL;
        if (!s1_json_get_str(message, "role", &role)) {
            result.error = s1_fmt("messages[%zu].role is required", index);
            failed = true;
            break;
        }
        if (strcmp(role, "user") == 0) {
            push_user(out, content);
        } else if (strcmp(role, "assistant") == 0) {
            s1_json_add(out, assistant(content));
        } else if (strcmp(role, "system") == 0) {
            char *text = s1_anthropic_system_text(content);
            cJSON *entry = s1_json_obj();
            s1_json_set(entry, "role", s1_json_text("system"));
            s1_json_set(entry, "content", s1_json_text(text != NULL ? text : ""));
            free(text);
            s1_json_add(out, entry);
        } else {
            result.error = s1_fmt("messages[%zu].role `%s` is not supported", index, role);
            failed = true;
            break;
        }
    }
    if (failed) {
        cJSON_Delete(out);
        return result;
    }

    cJSON *chat = s1_json_obj();
    s1_json_set(chat, "model", s1_json_text(model));
    s1_json_set(chat, "messages", out);

    uint64_t max_tokens = 0;
    if (s1_json_get_u64(req, "max_tokens", &max_tokens)) {
        uint64_t capped = has_max_output && max_tokens > max_output ? max_output : max_tokens;
        s1_json_set(chat, "max_tokens", s1_json_num((double)capped));
    }

    static const char *const kNumeric[] = {"temperature", "top_p"};
    for (size_t i = 0; i < sizeof(kNumeric) / sizeof(kNumeric[0]); ++i) {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(req, kNumeric[i]);
        if (cJSON_IsNumber(value)) s1_json_set(chat, kNumeric[i], s1_json_copy(value));
    }

    const cJSON *stops = cJSON_GetObjectItemCaseSensitive(req, "stop_sequences");
    if (cJSON_IsArray(stops) && stops->child != NULL) {
        s1_json_set(chat, "stop", s1_json_copy(stops));
    }

    bool stream = false;
    if (s1_json_get_bool(req, "stream", &stream) && stream) {
        s1_json_set(chat, "stream", s1_json_bool(true));
        cJSON *options = s1_json_obj();
        s1_json_set(options, "include_usage", s1_json_bool(true));
        s1_json_set(chat, "stream_options", options);
    }

    cJSON *translated = tools(cJSON_GetObjectItemCaseSensitive(req, "tools"));
    if (translated->child != NULL) {
        s1_json_set(chat, "tools", translated);
        const cJSON *choice = cJSON_GetObjectItemCaseSensitive(req, "tool_choice");
        if (choice != NULL) {
            cJSON *mapped = map_tool_choice(choice);
            if (mapped != NULL) s1_json_set(chat, "tool_choice", mapped);
            bool disable_parallel = false;
            if (s1_json_get_bool(choice, "disable_parallel_tool_use", &disable_parallel) &&
                disable_parallel) {
                s1_json_set(chat, "parallel_tool_calls", s1_json_bool(false));
            }
        }
    } else {
        cJSON_Delete(translated);
    }

    result.ok = true;
    result.value = chat;
    return result;
}

void s1_to_chat_result_free(s1_to_chat_result *result) {
    cJSON_Delete(result->value);
    result->value = NULL;
    free(result->error);
    result->error = NULL;
}

char *s1_anthropic_system_text(const cJSON *system) {
    if (system == NULL) return s1_dup("");

    const char *text = NULL;
    if (s1_json_str(system, &text)) return s1_dup(text);
    if (!cJSON_IsArray(system)) return s1_dup("");

    s1_str joined;
    s1_str_init(&joined);
    bool first = true;
    for (cJSON *block = system->child; block != NULL; block = block->next) {
        const char *body = NULL;
        if (!s1_json_get_str(block, "text", &body)) continue;
        if (!first) s1_str_append_cstr(&joined, "\n\n");
        first = false;
        s1_str_append_cstr(&joined, body);
    }
    char *out = s1_str_detach(&joined);
    s1_str_free(&joined);
    return out != NULL ? out : s1_dup("");
}

s1_tool_result s1_anthropic_tool_result_content(const cJSON *content) {
    s1_tool_result result;
    result.text = s1_dup("");
    result.images = s1_json_arr();
    if (content == NULL) return result;

    const char *text = NULL;
    if (s1_json_str(content, &text)) {
        free(result.text);
        result.text = s1_dup(text);
        return result;
    }
    if (!cJSON_IsArray(content)) return result;

    s1_str joined;
    s1_str_init(&joined);
    bool first = true;
    for (cJSON *block = content->child; block != NULL; block = block->next) {
        const char *type = NULL;
        if (!s1_json_get_str(block, "type", &type)) continue;

        if (strcmp(type, "text") == 0) {
            const char *body = NULL;
            if (s1_json_get_str(block, "text", &body)) {
                if (!first) s1_str_append_cstr(&joined, "\n");
                first = false;
                s1_str_append_cstr(&joined, body);
            }
        } else if (strcmp(type, "image") == 0) {
            cJSON *part = image_part(block);
            if (part != NULL) s1_json_add(result.images, part);
        }
    }

    free(result.text);
    result.text = s1_str_detach(&joined);
    s1_str_free(&joined);
    if (result.text == NULL) result.text = s1_dup("");
    return result;
}

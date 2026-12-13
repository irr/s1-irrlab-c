#include "stream.h"

#include <stdlib.h>
#include <string.h>

#include "../log.h"
#include "../str.h"
#include "response.h"

// new_event appends "type" last, after index/content_block: the wire order is
// a contract clients depend on.
static s1_sse_event new_event(const char *event, cJSON *data) {
    s1_json_set(data, "type", s1_json_text(event));
    s1_sse_event out;
    out.event = event;
    out.data = data;
    return out;
}

char *s1_sse_event_encode(const s1_sse_event *event) {
    char *dump = s1_json_dump(event->data);
    char *out = s1_fmt("event: %s\ndata: %s\n\n", event->event, dump != NULL ? dump : "{}");
    free(dump);
    return out;
}

void s1_sse_event_free(s1_sse_event *event) {
    cJSON_Delete(event->data);
    event->data = NULL;
}

// ---- event list -----------------------------------------------------------

void s1_event_list_init(s1_event_list *list) {
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

void s1_event_list_push(s1_event_list *list, s1_sse_event event) {
    if (list->count + 1 > list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        s1_sse_event *items = realloc(list->items, cap * sizeof(*items));
        if (items == NULL) {
            s1_sse_event_free(&event);
            return;
        }
        list->items = items;
        list->cap = cap;
    }
    list->items[list->count++] = event;
}

void s1_event_list_free(s1_event_list *list) {
    for (size_t i = 0; i < list->count; ++i) s1_sse_event_free(&list->items[i]);
    free(list->items);
    s1_event_list_init(list);
}

// ---- SSE frame parser -----------------------------------------------------

struct s1_sse_parser {
    s1_str buffer;
    s1_str_list ready;
    s1_str_list data_lines;
};

s1_sse_parser *s1_sse_parser_new(void) {
    s1_sse_parser *p = calloc(1, sizeof(*p));
    if (p == NULL) return NULL;
    s1_str_init(&p->buffer);
    s1_str_list_init(&p->ready);
    s1_str_list_init(&p->data_lines);
    return p;
}

void s1_sse_parser_free(s1_sse_parser *parser) {
    if (parser == NULL) return;
    s1_str_free(&parser->buffer);
    s1_str_list_free(&parser->ready);
    s1_str_list_free(&parser->data_lines);
    free(parser);
}

static void parser_line(s1_sse_parser *p, const char *text, size_t len) {
    if (len == 0) {
        // A blank line ends the frame.
        if (p->data_lines.count > 0) {
            s1_str joined;
            s1_str_init(&joined);
            for (size_t i = 0; i < p->data_lines.count; ++i) {
                if (i > 0) s1_str_append_cstr(&joined, "\n");
                s1_str_append_cstr(&joined, p->data_lines.items[i]);
            }
            s1_str_list_push_owned(&p->ready, s1_str_detach(&joined));
            s1_str_free(&joined);
        }
        s1_str_list_free(&p->data_lines);
        return;
    }
    if (text[0] == ':') return;  // comment / keep-alive

    const char *colon = memchr(text, ':', len);
    size_t field_len = colon != NULL ? (size_t)(colon - text) : len;
    if (field_len != 4 || memcmp(text, "data", 4) != 0) return;

    if (colon == NULL) {
        s1_str_list_push(&p->data_lines, "");
        return;
    }
    const char *value = colon + 1;
    size_t value_len = len - field_len - 1;
    if (value_len > 0 && value[0] == ' ') {
        value++;
        value_len--;
    }
    char *copy = malloc(value_len + 1);
    if (copy == NULL) return;
    memcpy(copy, value, value_len);
    copy[value_len] = '\0';
    s1_str_list_push_owned(&p->data_lines, copy);
}

void s1_sse_parser_feed(s1_sse_parser *parser, const char *data, size_t len) {
    s1_str_append(&parser->buffer, data, len);
}

char **s1_sse_parser_drain(s1_sse_parser *parser, size_t *count) {
    *count = 0;

    // Extract complete lines; a trailing lone \r may be half of a \r\n.
    size_t pos = 0;
    while (pos < parser->buffer.len) {
        size_t end = (size_t)-1;
        size_t skip = 0;
        for (size_t i = pos; i < parser->buffer.len; ++i) {
            char c = parser->buffer.data[i];
            if (c == '\n') {
                end = i;
                skip = 1;
                break;
            }
            if (c == '\r') {
                if (i + 1 == parser->buffer.len) break;  // wait for a possible \n
                end = i;
                skip = parser->buffer.data[i + 1] == '\n' ? 2 : 1;
                break;
            }
        }
        if (end == (size_t)-1) break;  // incomplete line
        parser_line(parser, parser->buffer.data + pos, end - pos);
        pos = end + skip;
    }

    if (pos > 0) {
        memmove(parser->buffer.data, parser->buffer.data + pos, parser->buffer.len - pos);
        parser->buffer.len -= pos;
        parser->buffer.data[parser->buffer.len] = '\0';
    }

    *count = parser->ready.count;
    char **out = parser->ready.items;
    parser->ready.items = NULL;
    parser->ready.count = 0;
    parser->ready.cap = 0;
    return out;
}

// ---- stream translator ----------------------------------------------------

typedef enum { S1_OPEN_NONE, S1_OPEN_THINKING, S1_OPEN_TEXT, S1_OPEN_TOOL } s1_open_kind;

// The content block currently receiving deltas.
typedef struct {
    s1_open_kind kind;
    uint64_t index;
    char *id;
} s1_open;

struct s1_stream_translator {
    char *model;
    s1_open open;
    // Blocks started so far; the open block's index is `blocks - 1`.
    size_t blocks;
    // Upstream tool-call indices that already have a block.
    uint64_t *tools_seen;
    size_t tools_seen_count;
    size_t tools_seen_cap;
    char *finish_reason;
    cJSON *usage;
};

s1_stream_translator *s1_stream_translator_new(const char *model) {
    s1_stream_translator *t = calloc(1, sizeof(*t));
    if (t == NULL) return NULL;
    t->model = s1_dup(model != NULL ? model : "");
    t->open.kind = S1_OPEN_NONE;
    return t;
}

void s1_stream_translator_free(s1_stream_translator *translator) {
    if (translator == NULL) return;
    free(translator->model);
    free(translator->open.id);
    free(translator->tools_seen);
    free(translator->finish_reason);
    cJSON_Delete(translator->usage);
    free(translator);
}

static void translator_close_block(s1_stream_translator *t, s1_event_list *out) {
    if (t->open.kind == S1_OPEN_NONE) return;
    free(t->open.id);
    t->open.id = NULL;
    t->open.kind = S1_OPEN_NONE;

    cJSON *data = s1_json_obj();
    s1_json_set(data, "index", s1_json_num((double)(t->blocks - 1)));
    s1_event_list_push(out, new_event("content_block_stop", data));
}

static void translator_open_block(s1_stream_translator *t, s1_event_list *out, s1_open open,
                                  cJSON *block) {
    translator_close_block(t, out);
    free(t->open.id);
    t->open = open;

    cJSON *data = s1_json_obj();
    s1_json_set(data, "index", s1_json_num((double)t->blocks));
    s1_json_set(data, "content_block", block);
    s1_event_list_push(out, new_event("content_block_start", data));
    t->blocks += 1;
}

static void translator_delta(s1_stream_translator *t, s1_event_list *out, cJSON *delta_value) {
    cJSON *data = s1_json_obj();
    s1_json_set(data, "index", s1_json_num((double)(t->blocks - 1)));
    s1_json_set(data, "delta", delta_value);
    s1_event_list_push(out, new_event("content_block_delta", data));
}

static void translator_mark_tool_seen(s1_stream_translator *t, uint64_t index) {
    for (size_t i = 0; i < t->tools_seen_count; ++i) {
        if (t->tools_seen[i] == index) return;
    }
    if (t->tools_seen_count + 1 > t->tools_seen_cap) {
        size_t cap = t->tools_seen_cap ? t->tools_seen_cap * 2 : 8;
        uint64_t *items = realloc(t->tools_seen, cap * sizeof(*items));
        if (items == NULL) return;
        t->tools_seen = items;
        t->tools_seen_cap = cap;
    }
    t->tools_seen[t->tools_seen_count++] = index;
}

static bool translator_tool_seen(s1_stream_translator *t, uint64_t index) {
    for (size_t i = 0; i < t->tools_seen_count; ++i) {
        if (t->tools_seen[i] == index) return true;
    }
    return false;
}

static void translator_tool_delta(s1_stream_translator *t, s1_event_list *out, const cJSON *call) {
    uint64_t index = 0;
    s1_json_get_u64(call, "index", &index);

    char *id = NULL;
    const char *given = NULL;
    if (s1_json_get_str(call, "id", &given) && given[0] != '\0') id = s1_dup(given);

    // Continues the open block unless the index changes, or a new id shows up
    // on the same index (some gateways number every parallel call 0).
    bool continues = t->open.kind == S1_OPEN_TOOL && t->open.index == index &&
                     (id == NULL || (t->open.id != NULL && strcmp(id, t->open.id) == 0));
    if (!continues) {
        if (id == NULL && translator_tool_seen(t, index)) {
            S1_LOG(S1_LOG_WARN, "dropping tool-call delta for an already closed block index=%llu",
                   (unsigned long long)index);
            free(id);
            return;
        }
        // The block id is either the one the chunk carried or a fresh one we
        // generated; only the generated one is ours to free.
        char *generated = NULL;
        if (id == NULL) generated = s1_anthropic_tool_use_id();
        const char *block_id = id != NULL ? id : generated;
        const char *name = NULL;
        s1_json_get_str_at(call, "/function/name", &name);

        cJSON *block = s1_json_obj();
        s1_json_set(block, "type", s1_json_text("tool_use"));
        s1_json_set(block, "id", s1_json_text(block_id != NULL ? block_id : ""));
        s1_json_set(block, "name", s1_json_text(name != NULL ? name : ""));
        s1_json_set(block, "input", s1_json_obj());

        translator_mark_tool_seen(t, index);

        s1_open open;
        open.kind = S1_OPEN_TOOL;
        open.index = index;
        open.id = s1_dup(block_id);
        translator_open_block(t, out, open, block);
        free(generated);
    }
    free(id);

    const char *arguments = NULL;
    if (s1_json_get_str_at(call, "/function/arguments", &arguments) && arguments[0] != '\0') {
        cJSON *delta_value = s1_json_obj();
        s1_json_set(delta_value, "type", s1_json_text("input_json_delta"));
        s1_json_set(delta_value, "partial_json", s1_json_text(arguments));
        translator_delta(t, out, delta_value);
    }
}

s1_event_list s1_stream_translator_start(s1_stream_translator *t) {
    s1_event_list out;
    s1_event_list_init(&out);

    cJSON *usage = s1_anthropic_usage(NULL);
    cJSON *message = s1_json_obj();
    char *id = s1_anthropic_message_id();
    s1_json_set(message, "id", s1_json_text(id != NULL ? id : ""));
    free(id);
    s1_json_set(message, "type", s1_json_text("message"));
    s1_json_set(message, "role", s1_json_text("assistant"));
    s1_json_set(message, "model", s1_json_text(t->model));
    s1_json_set(message, "content", s1_json_arr());
    s1_json_set(message, "stop_reason", s1_json_null());
    s1_json_set(message, "stop_sequence", s1_json_null());
    s1_json_set(message, "usage", usage);

    cJSON *data = s1_json_obj();
    s1_json_set(data, "message", message);
    s1_event_list_push(&out, new_event("message_start", data));
    return out;
}

s1_event_list s1_stream_translator_on_chunk(s1_stream_translator *t, const cJSON *chunk) {
    s1_event_list out;
    s1_event_list_init(&out);

    const cJSON *usage = cJSON_GetObjectItemCaseSensitive(chunk, "usage");
    if (cJSON_IsObject(usage)) {
        cJSON_Delete(t->usage);
        t->usage = s1_json_copy(usage);
    }

    const cJSON *choice = s1_json_ptr(chunk, "/choices/0");
    if (choice == NULL) return out;

    const char *reason = NULL;
    if (s1_json_get_str(choice, "finish_reason", &reason)) {
        free(t->finish_reason);
        t->finish_reason = s1_dup(reason);
    }

    const cJSON *delta_value = cJSON_GetObjectItemCaseSensitive(choice, "delta");
    if (delta_value == NULL) return out;

    const char *thinking = s1_anthropic_reasoning(delta_value);
    if (thinking != NULL) {
        if (t->open.kind != S1_OPEN_THINKING) {
            cJSON *block = s1_json_obj();
            s1_json_set(block, "type", s1_json_text("thinking"));
            s1_json_set(block, "thinking", s1_json_text(""));
            s1_json_set(block, "signature", s1_json_text(""));
            s1_open open = {S1_OPEN_THINKING, 0, NULL};
            translator_open_block(t, &out, open, block);
        }
        cJSON *delta_obj = s1_json_obj();
        s1_json_set(delta_obj, "type", s1_json_text("thinking_delta"));
        s1_json_set(delta_obj, "thinking", s1_json_text(thinking));
        translator_delta(t, &out, delta_obj);
    }

    const char *text = NULL;
    if (s1_json_get_str(delta_value, "content", &text) && text[0] != '\0') {
        if (t->open.kind != S1_OPEN_TEXT) {
            cJSON *block = s1_json_obj();
            s1_json_set(block, "type", s1_json_text("text"));
            s1_json_set(block, "text", s1_json_text(""));
            s1_open open = {S1_OPEN_TEXT, 0, NULL};
            translator_open_block(t, &out, open, block);
        }
        cJSON *delta_obj = s1_json_obj();
        s1_json_set(delta_obj, "type", s1_json_text("text_delta"));
        s1_json_set(delta_obj, "text", s1_json_text(text));
        translator_delta(t, &out, delta_obj);
    }

    const cJSON *calls = cJSON_GetObjectItemCaseSensitive(delta_value, "tool_calls");
    if (cJSON_IsArray(calls)) {
        for (cJSON *call = calls->child; call != NULL; call = call->next) {
            translator_tool_delta(t, &out, call);
        }
    }
    return out;
}

s1_event_list s1_stream_translator_finish(s1_stream_translator *t) {
    s1_event_list out;
    s1_event_list_init(&out);

    if (t->blocks == 0) {
        cJSON *block = s1_json_obj();
        s1_json_set(block, "type", s1_json_text("text"));
        s1_json_set(block, "text", s1_json_text(""));
        s1_open open = {S1_OPEN_TEXT, 0, NULL};
        translator_open_block(t, &out, open, block);
    }
    translator_close_block(t, &out);

    const char *reason = s1_anthropic_stop_reason(t->finish_reason, t->tools_seen_count > 0);
    cJSON *delta = s1_json_obj();
    s1_json_set(delta, "stop_reason", s1_json_text(reason));
    s1_json_set(delta, "stop_sequence", s1_json_null());
    cJSON *data = s1_json_obj();
    s1_json_set(data, "delta", delta);
    s1_json_set(data, "usage", s1_anthropic_usage(t->usage));
    s1_event_list_push(&out, new_event("message_delta", data));

    s1_event_list_push(&out, new_event("message_stop", s1_json_obj()));
    return out;
}

s1_sse_event s1_stream_translator_error_event(const char *message) {
    cJSON *inner = s1_json_obj();
    s1_json_set(inner, "type", s1_json_text("api_error"));
    s1_json_set(inner, "message", s1_json_text(message != NULL ? message : ""));
    cJSON *data = s1_json_obj();
    s1_json_set(data, "error", inner);
    return new_event("error", data);
}
